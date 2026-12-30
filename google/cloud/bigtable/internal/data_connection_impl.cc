// Copyright 2022 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "google/cloud/bigtable/internal/data_connection_impl.h"
#include "google/cloud/bigtable/internal/async_bulk_apply.h"
#include "google/cloud/bigtable/internal/async_row_reader.h"
#include "google/cloud/bigtable/internal/async_row_sampler.h"
#include "google/cloud/bigtable/internal/bulk_mutator.h"
#include "google/cloud/bigtable/internal/default_row_reader.h"
#include "google/cloud/bigtable/internal/defaults.h"
#include "google/cloud/bigtable/internal/grpc_metrics_exporter.h"
#include "google/cloud/bigtable/internal/logging_result_set_reader.h"
#include "google/cloud/bigtable/internal/operation_context.h"
#include "google/cloud/bigtable/internal/partial_result_set_reader.h"
#include "google/cloud/bigtable/internal/partial_result_set_resume.h"
#include "google/cloud/bigtable/internal/partial_result_set_source.h"
#include "google/cloud/bigtable/internal/query_plan.h"
#include "google/cloud/bigtable/internal/retry_traits.h"
#include "google/cloud/bigtable/internal/rpc_policy_parameters.h"
#include "google/cloud/bigtable/options.h"
#include "google/cloud/bigtable/result_source_interface.h"
#include "google/cloud/bigtable/retry_policy.h"
#include "google/cloud/background_threads.h"
#include "google/cloud/common_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/idempotency.h"
#include "google/cloud/internal/algorithm.h"
#include "google/cloud/internal/async_retry_loop.h"
#include "google/cloud/internal/getenv.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/retry_loop.h"
#include "google/cloud/internal/streaming_read_rpc.h"
#include "google/cloud/universe_domain_options.h"
#include <memory>
#include <string>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::bigtable::internal::EffectiveAppProfileId;

// Keep the raw option value for OperationContextFactory and config-manager
// lookups so client-side metric labels stay consistent with
// GrpcMetricsExporter and MakeClientResourceLabels; use EffectiveAppProfileId()
// on outgoing RPC requests so `x-goog-request-params` always carries
// `app_profile_id`.
inline std::string const& app_profile_id(Options const& options) {
  return options.get<bigtable::AppProfileIdOption>();
}

inline std::unique_ptr<bigtable::DataRetryPolicy> retry_policy(
    Options const& options) {
  return options.get<bigtable::DataRetryPolicyOption>()->clone();
}

inline std::unique_ptr<bigtable::DataRetryPolicy>
execute_query_plan_refresh_retry_policy(Options const& options) {
  return options
      .get<bigtable::experimental::ExecuteQueryPlanRefreshRetryPolicyOption>()
      ->clone();
}

inline std::unique_ptr<bigtable::DataRetryPolicy>
query_plan_refresh_function_retry_policy(Options const& options) {
  return options
      .get<bigtable::experimental::QueryPlanRefreshFunctionRetryPolicyOption>()
      ->clone();
}

inline std::unique_ptr<BackoffPolicy> backoff_policy(Options const& options) {
  return options.get<bigtable::DataBackoffPolicyOption>()->clone();
}

inline std::unique_ptr<bigtable::IdempotentMutationPolicy> idempotency_policy(
    Options const& options) {
  return options.get<bigtable::IdempotentMutationPolicyOption>()->clone();
}

inline bool enable_server_retries(Options const& options) {
  return options.get<EnableServerRetriesOption>();
}

inline bool RpcStreamTracingEnabled() {
  return internal::Contains(
      internal::CurrentOptions().get<LoggingComponentsOption>(), "rpc-streams");
}

inline TracingOptions const& RpcTracingOptions() {
  return internal::CurrentOptions().get<GrpcTracingOptionsOption>();
}

// This function allows for ReadRow and ReadRowsFull to provide an instance of
// an OperationContext specific to that operation.
bigtable::RowReader ReadRowsHelper(
    std::shared_ptr<BigtableStub>& stub,
    internal::ImmutableOptions const& current,
    bigtable::ReadRowsParams
        params,  // NOLINT(performance-unnecessary-value-param)
    std::shared_ptr<OperationContext>
        operation_context) {  // NOLINT(performance-unnecessary-value-param)
  if (params.app_profile_id.empty()) {
    params.app_profile_id = EffectiveAppProfileId(params.app_profile_id);
  }
  auto impl = std::make_shared<DefaultRowReader>(
      stub, std::move(params.app_profile_id), std::move(params.table_name),
      std::move(params.row_set), params.rows_limit, std::move(params.filter),
      params.reverse, retry_policy(*current), backoff_policy(*current),
      enable_server_retries(*current), std::move(operation_context));
  return MakeRowReader(std::move(impl));
}

bool IsStatusMetadataIndicatingRetryPolicyExhausted(Status const& status) {
  return internal::Contains(
      status.error_info().metadata(),
      std::pair<std::string const, std::string>("gcloud-cpp.retry.reason",
                                                "retry-policy-exhausted"));
}

class DefaultPartialResultSetReader
    : public bigtable_internal::PartialResultSetReader {
 public:
  DefaultPartialResultSetReader(
      std::shared_ptr<grpc::ClientContext> context,
      std::shared_ptr<OperationContext> operation_context,
      std::unique_ptr<internal::StreamingReadRpc<
          google::bigtable::v2::ExecuteQueryResponse>>
          reader)
      : context_(std::move(context)),
        operation_context_(std::move(operation_context)),
        reader_(std::move(reader)) {}

  ~DefaultPartialResultSetReader() override = default;

  void TryCancel() override { context_->TryCancel(); }

  bool Read(std::optional<std::string> const&,
            bigtable_internal::UnownedPartialResultSet& result_set) override {
    while (true) {
      google::bigtable::v2::ExecuteQueryResponse response;
      std::optional<google::cloud::Status> status = reader_->Read(&response);

      if (status.has_value()) {
        // Stream has ended or an error occurred.
        operation_context_->PostCall(*context_, status.value());
        final_status_ = *std::move(status);
        return false;
      }

      // Message successfully read into response.
      if (response.has_results()) {
        result_set.result = std::move(*response.mutable_results());
        result_set.resumption = false;
        return true;
      }

      // Throw an error when ExecuteQueryResponse returns metadata.
      if (response.has_metadata()) {
        final_status_ = internal::InternalError(
            "Expected results response, but received: METADATA",
            GCP_ERROR_INFO());
        operation_context_->PostCall(*context_, final_status_);
        return false;
      }

      final_status_ = internal::InternalError(
          "Empty ExecuteQueryResponse received from stream", GCP_ERROR_INFO());
      operation_context_->PostCall(*context_, final_status_);
      return false;
    }
  }

  grpc::ClientContext const& context() const override { return *context_; }

  Status Finish() override { return final_status_; }

 private:
  std::shared_ptr<grpc::ClientContext> context_;
  std::shared_ptr<OperationContext> operation_context_;
  std::unique_ptr<
      internal::StreamingReadRpc<google::bigtable::v2::ExecuteQueryResponse>>
      reader_;
  Status final_status_;
};

template <typename ResultType>
ResultType MakeStatusOnlyResult(Status status) {
  return ResultType(
      std::make_unique<StatusOnlyResultSetSource>(std::move(status)));
}

std::string_view InstanceNameFromTableName(std::string_view table_name) {
  auto pos = table_name.rfind("/tables");
  if (pos == std::string_view::npos) return {};
  return table_name.substr(0, pos);
}

Status ValidateResultSetMetadata(
    google::bigtable::v2::ResultSetMetadata const& metadata) {
  google::bigtable::v2::ProtoSchema const& proto_schema =
      metadata.proto_schema();
  if (proto_schema.columns_size() == 0) {
    return internal::InternalError("ResultSetMetadata columns cannot be empty",
                                   GCP_ERROR_INFO());
  }
  for (google::bigtable::v2::ColumnMetadata const& column :
       proto_schema.columns()) {
    if (!column.has_type() ||
        column.type().kind_case() == google::bigtable::v2::Type::KIND_NOT_SET) {
      return internal::InternalError("Column type cannot be empty",
                                     GCP_ERROR_INFO());
    }
  }
  return Status{};
}
}  // namespace

bigtable::Row TransformReadModifyWriteRowResponse(
    google::bigtable::v2::ReadModifyWriteRowResponse response) {
  std::vector<bigtable::Cell> cells;
  auto& row = *response.mutable_row();
  for (auto& family : *row.mutable_families()) {
    for (auto& column : *family.mutable_columns()) {
      for (auto& cell : *column.mutable_cells()) {
        std::vector<std::string> labels;
        std::move(cell.mutable_labels()->begin(), cell.mutable_labels()->end(),
                  std::back_inserter(labels));
        cells.emplace_back(row.key(), family.name(), column.qualifier(),
                           cell.timestamp_micros(),
                           std::move(*cell.mutable_value()), std::move(labels));
      }
    }
  }

  return bigtable::Row(std::move(*row.mutable_key()), std::move(cells));
}

DataConnectionImpl::DataConnectionImpl(
    std::unique_ptr<BackgroundThreads> background,
    std::unique_ptr<StubManager> stub_manager,
    std::unique_ptr<OperationContextFactory> operation_context_factory,
    std::shared_ptr<MutateRowsLimiter> limiter, Options options)
    : background_(std::move(background)),
      stub_manager_(std::move(stub_manager)),
      operation_context_factory_(std::move(operation_context_factory)),
      limiter_(std::move(limiter)),
      options_(MergeOptions(std::move(options), DataConnection::options())),
      enable_config_polling_(
          options_.get<EnableClientConfigurationManagerOption>()) {
  if (enable_config_polling_ && options_.has<InstanceChannelAffinityOption>()) {
    std::string const& default_app_profile = app_profile_id(options_);
    for (bigtable::InstanceResource const& instance :
         options_.get<InstanceChannelAffinityOption>()) {
      (void)EnsureClientConfigurationManager(instance.FullName(),
                                             default_app_profile);
    }
  }
}

DataConnectionImpl::~DataConnectionImpl() {
  decltype(config_managers_) managers;
  {
    std::unique_lock<std::shared_mutex> lk(config_managers_mu_);
    shutting_down_ = true;
    managers.swap(config_managers_);
  }
  for (auto& [key, manager] : managers) {
    manager->Shutdown();
  }
}

std::shared_ptr<ClientConfigurationManager>
DataConnectionImpl::GetClientConfigurationManager(
    std::string_view instance_name, std::string_view app_profile) const {
  if (!enable_config_polling_ || instance_name.empty()) return nullptr;
  std::shared_lock<std::shared_mutex> lk(config_managers_mu_);
  auto iter = config_managers_.find(std::make_pair(instance_name, app_profile));
  if (iter == config_managers_.end()) return nullptr;
  return iter->second;
}

std::shared_ptr<ClientConfigurationManager>
DataConnectionImpl::EnsureClientConfigurationManager(
    std::string_view instance_name, std::string_view app_profile) {
  if (!enable_config_polling_ || instance_name.empty()) return nullptr;

  std::pair<std::string_view, std::string_view> const lookup_key{instance_name,
                                                                 app_profile};
  {
    std::shared_lock<std::shared_mutex> lk(config_managers_mu_);
    if (shutting_down_) return nullptr;
    if (auto iter = config_managers_.find(lookup_key);
        iter != config_managers_.end()) {
      return iter->second;
    }
  }

  std::shared_ptr<BigtableStub> stub = stub_manager_->GetStub(instance_name);
  std::shared_ptr<ClientConfigurationManager> candidate =
      ClientConfigurationManager::Create(background_->cq(), std::move(stub),
                                         std::string{instance_name},
                                         std::string{app_profile}, options_);

  std::shared_ptr<ClientConfigurationManager> manager;
  bool inserted = false;
  {
    std::unique_lock<std::shared_mutex> lk(config_managers_mu_);
    if (shutting_down_) return nullptr;
    auto [iter, was_inserted] = config_managers_.emplace(
        ConfigManagerKey{std::string{instance_name}, std::string{app_profile}},
        std::move(candidate));
    manager = iter->second;
    inserted = was_inserted;
  }

  if (inserted) manager->Start();
  return manager;
}

std::shared_ptr<BigtableStub> DataConnectionImpl::ResolveStubForOperation(
    std::string_view instance_name, std::string_view app_profile) {
  (void)EnsureClientConfigurationManager(instance_name, app_profile);
  return stub_manager_->GetStub(instance_name);
}

DataConnectionImpl::DataConnectionImpl(
    std::unique_ptr<BackgroundThreads> background,
    std::shared_ptr<BigtableStub> stub,
    std::unique_ptr<OperationContextFactory> operation_context_factory,
    std::shared_ptr<MutateRowsLimiter> limiter, Options options)
    : DataConnectionImpl(std::move(background),
                         std::make_unique<StubManager>(std::move(stub)),
                         std::move(operation_context_factory),
                         std::move(limiter), std::move(options)) {}

Status DataConnectionImpl::Apply(std::string const& table_name,
                                 bigtable::SingleRowMutation mut) {
  auto current = google::cloud::internal::SaveCurrentOptions();
  google::bigtable::v2::MutateRowRequest request;
  request.set_app_profile_id(EffectiveAppProfileId(*current));
  request.set_table_name(table_name);
  mut.MoveTo(request);

  auto idempotent_policy = idempotency_policy(*current);
  bool const is_idempotent = std::all_of(
      request.mutations().begin(), request.mutations().end(),
      [&idempotent_policy](google::bigtable::v2::Mutation const& m) {
        return idempotent_policy->is_idempotent(m);
      });

  auto operation_context = operation_context_factory_->MutateRow(
      table_name, app_profile_id(*current));

  std::shared_ptr<BigtableStub> stub = ResolveStubForOperation(
      InstanceNameFromTableName(table_name), app_profile_id(*current));
  auto sor = google::cloud::internal::RetryLoop(
      retry_policy(*current), backoff_policy(*current),
      is_idempotent ? Idempotency::kIdempotent : Idempotency::kNonIdempotent,
      [stub, &operation_context](
          grpc::ClientContext& context, Options const& options,
          google::bigtable::v2::MutateRowRequest const& request) {
        operation_context->PreCall(context);
        auto s = stub->MutateRow(context, options, request, *operation_context);
        operation_context->PostCall(context, s.status());
        return s;
      },
      *current, request, __func__);
  operation_context->OnDone(sor.status());
  if (!sor) return std::move(sor).status();
  return Status{};
}

future<Status> DataConnectionImpl::AsyncApply(std::string const& table_name,
                                              bigtable::SingleRowMutation mut) {
  auto current = google::cloud::internal::SaveCurrentOptions();
  google::bigtable::v2::MutateRowRequest request;
  request.set_app_profile_id(EffectiveAppProfileId(*current));
  request.set_table_name(table_name);
  mut.MoveTo(request);

  auto idempotent_policy = idempotency_policy(*current);
  bool const is_idempotent = std::all_of(
      request.mutations().begin(), request.mutations().end(),
      [&idempotent_policy](google::bigtable::v2::Mutation const& m) {
        return idempotent_policy->is_idempotent(m);
      });

  auto operation_context = operation_context_factory_->MutateRow(
      table_name, app_profile_id(*current));
  auto retry = retry_policy(*current);
  auto backoff = backoff_policy(*current);
  std::shared_ptr<BigtableStub> stub = ResolveStubForOperation(
      InstanceNameFromTableName(table_name), app_profile_id(*current));
  return google::cloud::internal::AsyncRetryLoop(
             std::move(retry), std::move(backoff),
             is_idempotent ? Idempotency::kIdempotent
                           : Idempotency::kNonIdempotent,
             background_->cq(),
             [stub = std::move(stub), operation_context](
                 CompletionQueue& cq,
                 std::shared_ptr<grpc::ClientContext> context,
                 google::cloud::internal::ImmutableOptions options,
                 google::bigtable::v2::MutateRowRequest const& request) {
               operation_context->PreCall(*context);
               auto f = stub->AsyncMutateRow(cq, context, std::move(options),
                                             request, operation_context);
               return f.then(
                   [operation_context, context = std::move(context)](auto f) {
                     auto s = f.get();
                     operation_context->PostCall(*context, s.status());
                     return s;
                   });
             },
             std::move(current), request, __func__)
      .then([operation_context](
                future<StatusOr<google::bigtable::v2::MutateRowResponse>> f) {
        auto sor = f.get();
        operation_context->OnDone(sor.status());
        if (!sor) return std::move(sor).status();
        return Status{};
      });
}

std::vector<bigtable::FailedMutation> DataConnectionImpl::BulkApply(
    std::string const& table_name, bigtable::BulkMutation mut) {
  auto current = google::cloud::internal::SaveCurrentOptions();
  if (mut.empty()) return {};
  auto operation_context = operation_context_factory_->MutateRows(
      table_name, app_profile_id(*current));
  BulkMutator mutator(EffectiveAppProfileId(*current), table_name,
                      *idempotency_policy(*current), std::move(mut),
                      operation_context);
  // We wait to allocate the policies until they are needed as a
  // micro-optimization.
  std::unique_ptr<bigtable::DataRetryPolicy> retry;
  std::unique_ptr<BackoffPolicy> backoff;
  Status status;
  std::shared_ptr<BigtableStub> stub = ResolveStubForOperation(
      InstanceNameFromTableName(table_name), app_profile_id(*current));
  while (true) {
    status = mutator.MakeOneRequest(*stub, *limiter_, *current);
    if (!mutator.HasPendingMutations()) break;
    if (!retry) retry = retry_policy(*current);
    if (!backoff) backoff = backoff_policy(*current);
    auto delay = internal::Backoff(status, "BulkApply", *retry, *backoff,
                                   Idempotency::kIdempotent,
                                   enable_server_retries(*current));
    if (!delay) break;
    std::this_thread::sleep_for(*delay);
  }
  operation_context->OnDone(status);
  return std::move(mutator).OnRetryDone();
}

future<std::vector<bigtable::FailedMutation>>
DataConnectionImpl::AsyncBulkApply(std::string const& table_name,
                                   bigtable::BulkMutation mut) {
  auto current = google::cloud::internal::SaveCurrentOptions();
  auto operation_context = operation_context_factory_->MutateRows(
      table_name, app_profile_id(*current));
  return AsyncBulkApplier::Create(
      background_->cq(),
      ResolveStubForOperation(InstanceNameFromTableName(table_name),
                              app_profile_id(*current)),
      limiter_, retry_policy(*current), backoff_policy(*current),
      enable_server_retries(*current), *idempotency_policy(*current),
      EffectiveAppProfileId(*current), table_name, std::move(mut),
      std::move(operation_context));
}

bigtable::RowReader DataConnectionImpl::ReadRowsFull(
    bigtable::ReadRowsParams params) {
  auto current = google::cloud::internal::SaveCurrentOptions();
  auto operation_context = operation_context_factory_->ReadRows(
      params.table_name, params.app_profile_id);
  std::shared_ptr<BigtableStub> stub = ResolveStubForOperation(
      InstanceNameFromTableName(params.table_name), params.app_profile_id);
  return ReadRowsHelper(stub, current, std::move(params),
                        std::move(operation_context));
}

StatusOr<std::pair<bool, bigtable::Row>> DataConnectionImpl::ReadRow(
    std::string const& table_name, std::string row_key,
    bigtable::Filter filter) {
  auto current = google::cloud::internal::SaveCurrentOptions();
  bigtable::RowSet row_set(std::move(row_key));
  std::int64_t const rows_limit = 1;
  // TODO(sdhart): ensure OperationContext::OnDone is called correctly.
  // TODO(sdhart): add ReadRow tests once we call
  //  OperationContextFactory::ReadRow to create the operation_context.
  auto operation_context =
      operation_context_factory_->ReadRow(table_name, app_profile_id(*current));
  std::shared_ptr<BigtableStub> stub = ResolveStubForOperation(
      InstanceNameFromTableName(table_name), app_profile_id(*current));

  auto reader =
      ReadRowsHelper(stub, current,
                     bigtable::ReadRowsParams{
                         table_name, app_profile_id(*current),
                         std::move(row_set), rows_limit, std::move(filter)},
                     std::move(operation_context));

  auto it = reader.begin();
  if (it == reader.end()) return std::make_pair(false, bigtable::Row("", {}));
  if (!*it) return it->status();
  auto result = std::make_pair(true, std::move(**it));
  if (++it != reader.end()) {
    if (!*it) return it->status();
    return internal::InternalError(
        "internal error - RowReader returned more than one row in ReadRow(, "
        ")",
        GCP_ERROR_INFO());
  }
  return result;
}

StatusOr<bigtable::MutationBranch> DataConnectionImpl::CheckAndMutateRow(
    std::string const& table_name, std::string row_key, bigtable::Filter filter,
    std::vector<bigtable::Mutation> true_mutations,
    std::vector<bigtable::Mutation> false_mutations) {
  auto current = google::cloud::internal::SaveCurrentOptions();
  google::bigtable::v2::CheckAndMutateRowRequest request;
  request.set_app_profile_id(EffectiveAppProfileId(*current));
  request.set_table_name(table_name);
  request.set_row_key(std::move(row_key));
  *request.mutable_predicate_filter() = std::move(filter).as_proto();
  for (auto& m : true_mutations) {
    *request.add_true_mutations() = std::move(m.op);
  }
  for (auto& m : false_mutations) {
    *request.add_false_mutations() = std::move(m.op);
  }
  auto const idempotency = idempotency_policy(*current)->is_idempotent(request)
                               ? Idempotency::kIdempotent
                               : Idempotency::kNonIdempotent;
  auto operation_context = operation_context_factory_->CheckAndMutateRow(
      table_name, app_profile_id(*current));
  std::shared_ptr<BigtableStub> stub = ResolveStubForOperation(
      InstanceNameFromTableName(table_name), app_profile_id(*current));
  auto sor = google::cloud::internal::RetryLoop(
      retry_policy(*current), backoff_policy(*current), idempotency,
      [stub, &operation_context](
          grpc::ClientContext& context, Options const& options,
          google::bigtable::v2::CheckAndMutateRowRequest const& request) {
        operation_context->PreCall(context);
        auto s = stub->CheckAndMutateRow(context, options, request,
                                         *operation_context);
        operation_context->PostCall(context, s.status());
        return s;
      },
      *current, request, __func__);
  operation_context->OnDone(sor.status());
  if (!sor) return std::move(sor).status();
  auto response = *std::move(sor);
  return response.predicate_matched()
             ? bigtable::MutationBranch::kPredicateMatched
             : bigtable::MutationBranch::kPredicateNotMatched;
}

future<StatusOr<bigtable::MutationBranch>>
DataConnectionImpl::AsyncCheckAndMutateRow(
    std::string const& table_name, std::string row_key, bigtable::Filter filter,
    std::vector<bigtable::Mutation> true_mutations,
    std::vector<bigtable::Mutation> false_mutations) {
  auto current = google::cloud::internal::SaveCurrentOptions();
  google::bigtable::v2::CheckAndMutateRowRequest request;
  request.set_app_profile_id(EffectiveAppProfileId(*current));
  request.set_table_name(table_name);
  request.set_row_key(std::move(row_key));
  *request.mutable_predicate_filter() = std::move(filter).as_proto();
  for (auto& m : true_mutations) {
    *request.add_true_mutations() = std::move(m.op);
  }
  for (auto& m : false_mutations) {
    *request.add_false_mutations() = std::move(m.op);
  }
  auto const idempotency = idempotency_policy(*current)->is_idempotent(request)
                               ? Idempotency::kIdempotent
                               : Idempotency::kNonIdempotent;

  auto retry = retry_policy(*current);
  auto backoff = backoff_policy(*current);
  auto operation_context = operation_context_factory_->CheckAndMutateRow(
      table_name, app_profile_id(*current));
  std::shared_ptr<BigtableStub> stub = ResolveStubForOperation(
      InstanceNameFromTableName(table_name), app_profile_id(*current));
  return google::cloud::internal::AsyncRetryLoop(
             std::move(retry), std::move(backoff), idempotency,
             background_->cq(),
             [stub, operation_context](
                 CompletionQueue& cq,
                 std::shared_ptr<grpc::ClientContext> context,
                 google::cloud::internal::ImmutableOptions options,
                 google::bigtable::v2::CheckAndMutateRowRequest const&
                     request) {
               operation_context->PreCall(*context);
               auto f = stub->AsyncCheckAndMutateRow(
                   cq, context, std::move(options), request, operation_context);
               return f.then(
                   [operation_context, context = std::move(context)](auto f) {
                     auto s = f.get();
                     operation_context->PostCall(*context, s.status());
                     return s;
                   });
             },
             std::move(current), request, __func__)
      .then(
          [operation_context](
              future<StatusOr<google::bigtable::v2::CheckAndMutateRowResponse>>
                  f) -> StatusOr<bigtable::MutationBranch> {
            auto sor = f.get();
            operation_context->OnDone(sor.status());
            if (!sor) return std::move(sor).status();
            auto response = *std::move(sor);
            return response.predicate_matched()
                       ? bigtable::MutationBranch::kPredicateMatched
                       : bigtable::MutationBranch::kPredicateNotMatched;
          });
}

StatusOr<std::vector<bigtable::RowKeySample>> DataConnectionImpl::SampleRows(
    std::string const& table_name) {
  auto current = google::cloud::internal::SaveCurrentOptions();
  google::bigtable::v2::SampleRowKeysRequest request;
  request.set_app_profile_id(EffectiveAppProfileId(*current));
  request.set_table_name(table_name);

  std::vector<bigtable::RowKeySample> samples;
  std::unique_ptr<bigtable::DataRetryPolicy> retry;
  std::unique_ptr<BackoffPolicy> backoff;
  auto operation_context = operation_context_factory_->SampleRowKeys(
      table_name, app_profile_id(*current));
  std::shared_ptr<BigtableStub> stub = ResolveStubForOperation(
      InstanceNameFromTableName(table_name), app_profile_id(*current));
  while (true) {
    auto context = std::make_shared<grpc::ClientContext>();
    internal::ConfigureContext(*context, *current);
    operation_context->PreCall(*context);
    auto stream =
        stub->SampleRowKeys(context, *current, request, operation_context);

    std::optional<Status> status;
    while (true) {
      google::bigtable::v2::SampleRowKeysResponse r;
      status = stream->Read(&r);
      if (status.has_value()) {
        break;
      }
      bigtable::RowKeySample row_sample;
      row_sample.offset_bytes = r.offset_bytes();
      row_sample.row_key = std::move(*r.mutable_row_key());
      samples.emplace_back(std::move(row_sample));
    }
    operation_context->PostCall(*context, *status);
    if (status->ok()) break;
    // We wait to allocate the policies until they are needed as a
    // micro-optimization.
    if (!retry) retry = retry_policy(*current);
    if (!backoff) backoff = backoff_policy(*current);
    auto delay = internal::Backoff(*status, "SampleRows", *retry, *backoff,
                                   Idempotency::kIdempotent,
                                   enable_server_retries(*current));
    if (!delay) {
      operation_context->OnDone(delay.status());
      return std::move(delay).status();
    }
    // A new stream invalidates previously returned samples.
    samples.clear();
    std::this_thread::sleep_for(*delay);
  }
  operation_context->OnDone({});
  return samples;
}

future<StatusOr<std::vector<bigtable::RowKeySample>>>
DataConnectionImpl::AsyncSampleRows(std::string const& table_name) {
  auto current = google::cloud::internal::SaveCurrentOptions();
  auto operation_context = operation_context_factory_->SampleRowKeys(
      table_name, app_profile_id(*current));
  return AsyncRowSampler::Create(
      background_->cq(),
      ResolveStubForOperation(InstanceNameFromTableName(table_name),
                              app_profile_id(*current)),
      retry_policy(*current), backoff_policy(*current),
      enable_server_retries(*current), EffectiveAppProfileId(*current),
      table_name, std::move(operation_context));
}

StatusOr<bigtable::Row> DataConnectionImpl::ReadModifyWriteRow(
    google::bigtable::v2::ReadModifyWriteRowRequest request) {
  auto current = google::cloud::internal::SaveCurrentOptions();
  if (current->has<bigtable::AppProfileIdOption>()) {
    request.set_app_profile_id(app_profile_id(*current));
  }
  auto operation_context = operation_context_factory_->ReadModifyWriteRow(
      request.table_name(), request.app_profile_id());
  auto stub =
      ResolveStubForOperation(InstanceNameFromTableName(request.table_name()),
                              request.app_profile_id());
  if (request.app_profile_id().empty()) {
    request.set_app_profile_id(EffectiveAppProfileId(request.app_profile_id()));
  }
  auto sor = google::cloud::internal::RetryLoop(
      retry_policy(*current), backoff_policy(*current),
      Idempotency::kNonIdempotent,
      [stub, operation_context](
          grpc::ClientContext& context, Options const& options,
          google::bigtable::v2::ReadModifyWriteRowRequest const& request) {
        operation_context->PreCall(context);
        auto result = stub->ReadModifyWriteRow(context, options, request,
                                               *operation_context);
        operation_context->PostCall(context, result.status());
        return result;
      },
      *current, request, __func__);
  operation_context->OnDone(sor.status());
  if (!sor) return std::move(sor).status();
  return TransformReadModifyWriteRowResponse(*std::move(sor));
}

future<StatusOr<bigtable::Row>> DataConnectionImpl::AsyncReadModifyWriteRow(
    google::bigtable::v2::ReadModifyWriteRowRequest request) {
  auto current = google::cloud::internal::SaveCurrentOptions();
  if (current->has<bigtable::AppProfileIdOption>()) {
    request.set_app_profile_id(app_profile_id(*current));
  }
  auto operation_context = operation_context_factory_->ReadModifyWriteRow(
      request.table_name(), request.app_profile_id());
  auto retry = retry_policy(*current);
  auto backoff = backoff_policy(*current);
  auto stub =
      ResolveStubForOperation(InstanceNameFromTableName(request.table_name()),
                              request.app_profile_id());
  if (request.app_profile_id().empty()) {
    request.set_app_profile_id(EffectiveAppProfileId(request.app_profile_id()));
  }
  return google::cloud::internal::AsyncRetryLoop(
             std::move(retry), std::move(backoff), Idempotency::kNonIdempotent,
             background_->cq(),
             [stub, operation_context](
                 CompletionQueue& cq,
                 std::shared_ptr<grpc::ClientContext> context,
                 google::cloud::internal::ImmutableOptions options,
                 google::bigtable::v2::ReadModifyWriteRowRequest const&
                     request) {
               operation_context->PreCall(*context);
               auto f = stub->AsyncReadModifyWriteRow(
                   cq, context, std::move(options), request, operation_context);
               return f.then(
                   [operation_context, context = std::move(context)](auto f) {
                     auto s = f.get();
                     operation_context->PostCall(*context, s.status());
                     return s;
                   });
             },
             std::move(current), request, __func__)
      .then(
          [operation_context](
              future<StatusOr<google::bigtable::v2::ReadModifyWriteRowResponse>>
                  f) -> StatusOr<bigtable::Row> {
            auto sor = f.get();
            operation_context->OnDone(sor.status());
            if (!sor) return std::move(sor).status();
            return TransformReadModifyWriteRowResponse(*std::move(sor));
          });
}

void DataConnectionImpl::AsyncReadRowsHelper(
    std::string const& table_name,
    std::function<future<bool>(bigtable::Row)> on_row,
    std::function<void(Status)> on_finish, bigtable::RowSet row_set,
    std::int64_t rows_limit, bigtable::Filter filter,
    internal::ImmutableOptions const& current,
    std::shared_ptr<OperationContext> operation_context) {
  auto reverse = internal::CurrentOptions().get<bigtable::ReverseScanOption>();
  bigtable_internal::AsyncRowReader::Create(
      background_->cq(),
      ResolveStubForOperation(InstanceNameFromTableName(table_name),
                              app_profile_id(*current)),
      EffectiveAppProfileId(*current), table_name, std::move(on_row),
      std::move(on_finish), std::move(row_set), rows_limit, std::move(filter),
      reverse, retry_policy(*current), backoff_policy(*current),
      enable_server_retries(*current), std::move(operation_context));
}

void DataConnectionImpl::AsyncReadRows(
    std::string const& table_name,
    std::function<future<bool>(bigtable::Row)> on_row,
    std::function<void(Status)> on_finish, bigtable::RowSet row_set,
    std::int64_t rows_limit, bigtable::Filter filter) {
  auto current = google::cloud::internal::SaveCurrentOptions();
  auto operation_context = operation_context_factory_->ReadRows(
      table_name, app_profile_id(*current));
  AsyncReadRowsHelper(table_name, std::move(on_row), std::move(on_finish),
                      std::move(row_set), rows_limit, std::move(filter),
                      current, std::move(operation_context));
}

future<StatusOr<std::pair<bool, bigtable::Row>>>
DataConnectionImpl::AsyncReadRow(std::string const& table_name,
                                 std::string row_key, bigtable::Filter filter) {
  class AsyncReadRowHandler {
   public:
    AsyncReadRowHandler() : row_("", {}) {}

    future<StatusOr<std::pair<bool, bigtable::Row>>> GetFuture() {
      return row_promise_.get_future();
    }

    future<bool> OnRow(bigtable::Row row) {
      if (row_received_) {
        extra_row_received_ = true;
        return make_ready_future(false);
      }
      row_ = std::move(row);
      row_received_ = true;
      // Don't satisfy the promise before `OnStreamFinished`.
      //
      // The `CompletionQueue`, which this object holds a reference to, should
      // not be shut down before `OnStreamFinished` is called. In order to make
      // sure of that, satisfying the `promise<>` is deferred until then - the
      // user shouldn't shutdown the `CompletionQueue` before this whole
      // operation is done.
      //
      // Return `true` so `AsyncRowReader` drains the `rows_limit = 1` stream
      // without recording a client-side `CANCELLED` status.
      return make_ready_future(true);
    }

    void OnStreamFinished(Status status) {
      if (extra_row_received_) {
        row_promise_.set_value(internal::InternalError(
            "internal error - AsyncRowReader returned more than one row in "
            "AsyncReadRow(, )",
            GCP_ERROR_INFO()));
        return;
      }
      if (!status.ok()) {
        row_promise_.set_value(std::move(status));
        return;
      }
      if (row_received_) {
        row_promise_.set_value(std::make_pair(true, std::move(row_)));
        return;
      }
      row_promise_.set_value(std::make_pair(false, bigtable::Row("", {})));
    }

   private:
    bigtable::Row row_;
    bool row_received_{};
    bool extra_row_received_{};
    promise<StatusOr<std::pair<bool, bigtable::Row>>> row_promise_;
  };

  auto current = google::cloud::internal::SaveCurrentOptions();
  auto operation_context =
      operation_context_factory_->ReadRow(table_name, app_profile_id(*current));

  bigtable::RowSet row_set(std::move(row_key));
  std::int64_t const rows_limit = 1;
  auto handler = std::make_shared<AsyncReadRowHandler>();
  AsyncReadRowsHelper(
      table_name,
      [handler](bigtable::Row row) { return handler->OnRow(std::move(row)); },
      [handler](Status status) {
        handler->OnStreamFinished(std::move(status));
      },
      std::move(row_set), rows_limit, std::move(filter), current,
      std::move(operation_context));
  return handler->GetFuture();
}

StatusOr<bigtable::PreparedQuery> DataConnectionImpl::PrepareQuery(
    bigtable::PrepareQueryParams const& params) {
  auto current = google::cloud::internal::SaveCurrentOptions();
  google::bigtable::v2::PrepareQueryRequest request;
  auto instance_full_name = params.instance.FullName();
  request.set_instance_name(instance_full_name);
  request.set_app_profile_id(EffectiveAppProfileId(*current));
  request.set_query(params.sql_statement.sql());
  for (auto const& p : params.sql_statement.params()) {
    (*request.mutable_param_types())[p.first] = p.second.type();
  }
  auto operation_context = operation_context_factory_->PrepareQuery(
      instance_full_name, app_profile_id(*current));
  std::shared_ptr<BigtableStub> stub = ResolveStubForOperation(
      params.instance.FullName(), app_profile_id(*current));
  auto response = google::cloud::internal::RetryLoop(
      retry_policy(*current), backoff_policy(*current),
      Idempotency::kIdempotent,
      [stub, operation_context](
          grpc::ClientContext& context, Options const& options,
          google::bigtable::v2::PrepareQueryRequest const& request) {
        operation_context->PreCall(context);
        auto const& result =
            stub->PrepareQuery(context, options, request, *operation_context);
        operation_context->PostCall(context, result.status());
        return result;
      },
      *current, request, __func__);
  operation_context->OnDone(response.status());
  if (!response) {
    return std::move(response).status();
  }
  if (Status metadata_status = ValidateResultSetMetadata(response->metadata());
      !metadata_status.ok()) {
    return metadata_status;
  }
  char const* func = __func__;
  auto refresh_fn = [this, request = std::move(request), current, func]() {
    google::cloud::internal::OptionsSpan refresh_span(current);
    std::unique_ptr<bigtable::DataRetryPolicy> retry =
        query_plan_refresh_function_retry_policy(*current);
    std::unique_ptr<BackoffPolicy> backoff = backoff_policy(*current);
    std::shared_ptr<OperationContext> refresh_op_context =
        operation_context_factory_->PrepareQuery(request.instance_name(),
                                                 app_profile_id(*current));
    std::shared_ptr<BigtableStub> refresh_stub =
        stub_manager_->GetStub(request.instance_name());
    return google::cloud::internal::AsyncRetryLoop(
               std::move(retry), std::move(backoff), Idempotency::kIdempotent,
               background_->cq(),
               [refresh_stub, refresh_op_context](
                   CompletionQueue& cq,
                   std::shared_ptr<grpc::ClientContext> context,
                   google::cloud::internal::ImmutableOptions options,
                   google::bigtable::v2::PrepareQueryRequest const& request) {
                 refresh_op_context->PreCall(*context);
                 future<StatusOr<google::bigtable::v2::PrepareQueryResponse>>
                     f = refresh_stub->AsyncPrepareQuery(
                         cq, context, std::move(options), request,
                         refresh_op_context);
                 return f.then(
                     [refresh_op_context, context = std::move(context)](
                         future<StatusOr<
                             google::bigtable::v2::PrepareQueryResponse>>
                             f) {
                       StatusOr<google::bigtable::v2::PrepareQueryResponse> s =
                           f.get();
                       refresh_op_context->PostCall(*context, s.status());
                       return s;
                     });
               },
               current, request, func)
        .then([refresh_op_context](
                  future<StatusOr<google::bigtable::v2::PrepareQueryResponse>>
                      refresh_future)
                  -> StatusOr<google::bigtable::v2::PrepareQueryResponse> {
          StatusOr<google::bigtable::v2::PrepareQueryResponse>
              refresh_response = refresh_future.get();
          refresh_op_context->OnDone(refresh_response.status());
          if (!refresh_response) return refresh_response;
          if (Status metadata_status =
                  ValidateResultSetMetadata(refresh_response->metadata());
              !metadata_status.ok()) {
            return metadata_status;
          }
          return refresh_response;
        });
  };
  google::cloud::internal::OptionsSpan span(current);
  std::shared_ptr<QueryPlan> query_plan = QueryPlan::Create(
      background_->cq(), *std::move(response), std::move(refresh_fn));
  return bigtable::PreparedQuery(params.instance, params.sql_statement,
                                 std::move(query_plan));
}

future<StatusOr<bigtable::PreparedQuery>> DataConnectionImpl::AsyncPrepareQuery(
    bigtable::PrepareQueryParams const& params) {
  auto current = google::cloud::internal::SaveCurrentOptions();
  google::bigtable::v2::PrepareQueryRequest request;
  auto instance_full_name = params.instance.FullName();
  request.set_instance_name(instance_full_name);
  request.set_app_profile_id(EffectiveAppProfileId(*current));
  request.set_query(params.sql_statement.sql());
  for (auto const& p : params.sql_statement.params()) {
    (*request.mutable_param_types())[p.first] = p.second.type();
  }
  auto retry = retry_policy(*current);
  auto backoff = backoff_policy(*current);
  auto operation_context = operation_context_factory_->PrepareQuery(
      instance_full_name, app_profile_id(*current));
  char const* func = __func__;
  auto instance_name = params.instance.FullName();
  std::shared_ptr<BigtableStub> stub =
      ResolveStubForOperation(instance_name, app_profile_id(*current));
  return google::cloud::internal::AsyncRetryLoop(
             std::move(retry), std::move(backoff), Idempotency::kIdempotent,
             background_->cq(),
             [stub, operation_context](
                 CompletionQueue& cq,
                 std::shared_ptr<grpc::ClientContext> context,
                 google::cloud::internal::ImmutableOptions options,
                 google::bigtable::v2::PrepareQueryRequest const& request) {
               operation_context->PreCall(*context);
               auto f = stub->AsyncPrepareQuery(cq, context, std::move(options),
                                                request, operation_context);
               return f.then(
                   [operation_context, context = std::move(context)](auto f) {
                     auto s = f.get();
                     operation_context->PostCall(*context, s.status());
                     return s;
                   });
             },
             current, request, func)
      .then([this, instance_name, request, operation_context, current, params,
             func](future<StatusOr<google::bigtable::v2::PrepareQueryResponse>>
                       result_future) mutable {
        google::cloud::internal::OptionsSpan span(current);
        StatusOr<google::bigtable::v2::PrepareQueryResponse> response =
            result_future.get();
        operation_context->OnDone(response.status());
        if (!response) {
          return StatusOr<bigtable::PreparedQuery>(
              std::move(response).status());
        }
        if (Status metadata_status =
                ValidateResultSetMetadata(response->metadata());
            !metadata_status.ok()) {
          return StatusOr<bigtable::PreparedQuery>(std::move(metadata_status));
        }
        auto refresh_fn = [this, instance_name = std::move(instance_name),
                           request = std::move(request), current, func]() {
          google::cloud::internal::OptionsSpan refresh_span(current);
          std::unique_ptr<bigtable::DataRetryPolicy> retry =
              query_plan_refresh_function_retry_policy(*current);
          std::unique_ptr<BackoffPolicy> backoff = backoff_policy(*current);
          std::shared_ptr<OperationContext> refresh_op_context =
              operation_context_factory_->PrepareQuery(
                  request.instance_name(), app_profile_id(*current));
          // Get a new stub here to take advantage of the pool.
          std::shared_ptr<BigtableStub> refresh_stub =
              stub_manager_->GetStub(instance_name);
          return google::cloud::internal::AsyncRetryLoop(
                     std::move(retry), std::move(backoff),
                     Idempotency::kIdempotent, background_->cq(),
                     [refresh_stub, refresh_op_context](
                         CompletionQueue& cq,
                         std::shared_ptr<grpc::ClientContext> context,
                         google::cloud::internal::ImmutableOptions options,
                         google::bigtable::v2::PrepareQueryRequest const&
                             request) {
                       refresh_op_context->PreCall(*context);
                       future<
                           StatusOr<google::bigtable::v2::PrepareQueryResponse>>
                           f = refresh_stub->AsyncPrepareQuery(
                               cq, context, std::move(options), request,
                               refresh_op_context);
                       return f.then(
                           [refresh_op_context, context = std::move(context)](
                               future<StatusOr<
                                   google::bigtable::v2::PrepareQueryResponse>>
                                   f) {
                             StatusOr<
                                 google::bigtable::v2::PrepareQueryResponse>
                                 s = f.get();
                             refresh_op_context->PostCall(*context, s.status());
                             return s;
                           });
                     },
                     current, request, func)
              .then(
                  [refresh_op_context](
                      future<
                          StatusOr<google::bigtable::v2::PrepareQueryResponse>>
                          refresh_future)
                      -> StatusOr<google::bigtable::v2::PrepareQueryResponse> {
                    StatusOr<google::bigtable::v2::PrepareQueryResponse>
                        refresh_response = refresh_future.get();
                    refresh_op_context->OnDone(refresh_response.status());
                    if (!refresh_response) return refresh_response;
                    if (Status metadata_status = ValidateResultSetMetadata(
                            refresh_response->metadata());
                        !metadata_status.ok()) {
                      return metadata_status;
                    }
                    return refresh_response;
                  });
        };

        std::shared_ptr<QueryPlan> query_plan = QueryPlan::Create(
            background_->cq(), *std::move(response), std::move(refresh_fn));
        return StatusOr<bigtable::PreparedQuery>(bigtable::PreparedQuery(
            std::move(params.instance), std::move(params.sql_statement),
            std::move(query_plan)));
      });
}

class QueryPlanRefreshingPartialResultSource
    : public bigtable::ResultSourceInterface {
 public:
  using SourceFactoryFn =
      std::function<StatusOr<std::unique_ptr<bigtable::ResultSourceInterface>>(
          google::bigtable::v2::ExecuteQueryRequest& request,
          google::bigtable::v2::ResultSetMetadata metadata,
          std::unique_ptr<bigtable::DataRetryPolicy> retry_policy_prototype,
          std::unique_ptr<BackoffPolicy> backoff_policy_prototype,
          std::shared_ptr<OperationContext> const& operation_context)>;
  static std::unique_ptr<QueryPlanRefreshingPartialResultSource> Create(
      google::bigtable::v2::ExecuteQueryRequest request,
      SourceFactoryFn source_factory, std::shared_ptr<QueryPlan> query_plan,
      std::shared_ptr<OperationContext> operation_context,
      std::unique_ptr<BackoffPolicy> backoff_policy,
      std::unique_ptr<bigtable::DataRetryPolicy> retry_policy,
      std::unique_ptr<bigtable::DataRetryPolicy>
          query_plan_refresh_retry_policy,
      internal::ImmutableOptions options) {
    return std::unique_ptr<QueryPlanRefreshingPartialResultSource>(
        new QueryPlanRefreshingPartialResultSource(
            std::move(request), std::move(source_factory),
            std::move(query_plan), std::move(operation_context),
            std::move(backoff_policy), std::move(retry_policy),
            std::move(query_plan_refresh_retry_policy), std::move(options)));
  }

  ~QueryPlanRefreshingPartialResultSource() override {
    source_.reset();
    if (operation_started_) {
      internal::OptionsSpan span(options_);
      operation_context_->OnDone(last_status_);
    }
  }

  StatusOr<bigtable::QueryRow> NextRow() override {
    StatusOr<bigtable::QueryRow> row;
    do {
      if (!query_plan_valid_) source_ = std::nullopt;
      if (!source_.has_value() || !source_->ok()) {
        UpdateSource();
      }
      if (!source_->ok()) {
        last_status_ = source_->status();
        return last_status_;
      }
      row = (**source_)->NextRow();
      last_status_ = row.status();
      if (ExecuteQueryPlanRefreshRetry::IsQueryPlanExpired(row.status())) {
        query_plan_valid_ = false;
        query_plan_->Invalidate(row.status(),
                                query_plan_data_->prepared_query());
      }
    } while (!query_plan_refresh_retry_policy_->IsExhausted() &&
             ExecuteQueryPlanRefreshRetry::IsQueryPlanExpired(row.status()));
    return row;
  }

  std::optional<google::bigtable::v2::ResultSetMetadata> Metadata() override {
    if (!source_.has_value() || !source_->ok()) return std::nullopt;
    return (**source_)->Metadata();
  }

 private:
  QueryPlanRefreshingPartialResultSource(
      google::bigtable::v2::ExecuteQueryRequest request,
      SourceFactoryFn source_factory, std::shared_ptr<QueryPlan> query_plan,
      std::shared_ptr<OperationContext> operation_context,
      std::unique_ptr<BackoffPolicy> backoff_policy,
      std::unique_ptr<bigtable::DataRetryPolicy> retry_policy,
      std::unique_ptr<bigtable::DataRetryPolicy>
          query_plan_refresh_retry_policy,
      internal::ImmutableOptions options)
      : request_(std::move(request)),
        source_factory_(std::move(source_factory)),
        query_plan_(std::move(query_plan)),
        operation_context_(std::move(operation_context)),
        backoff_policy_(std::move(backoff_policy)),
        retry_policy_(std::move(retry_policy)),
        query_plan_refresh_retry_policy_(
            std::move(query_plan_refresh_retry_policy)),
        query_plan_backoff_policy_(backoff_policy_->clone()),
        options_(std::move(options)) {}

  void UpdateSource() {
    internal::OptionsSpan options_span(options_);
    while (!query_plan_refresh_retry_policy_->IsExhausted()) {
      query_plan_data_ = query_plan_->response();
      if (query_plan_data_.ok()) {
        query_plan_valid_ = true;
        operation_started_ = true;
        request_.set_prepared_query(query_plan_data_->prepared_query());
        source_ = source_factory_(
            request_, query_plan_data_->metadata(),
            options_->get<bigtable::DataRetryPolicyOption>()->clone(),
            options_->get<bigtable::DataBackoffPolicyOption>()->clone(),
            operation_context_);
        if (source_->ok()) {
          last_status_ = Status{};
          return;
        }

        last_status_ = source_->status();
        if (ExecuteQueryPlanRefreshRetry::IsQueryPlanExpired(
                source_->status())) {
          query_plan_valid_ = false;
          query_plan_->Invalidate(source_->status(),
                                  query_plan_data_->prepared_query());
        }
        if (IsStatusMetadataIndicatingRetryPolicyExhausted(source_->status())) {
          source_ = std::make_unique<StatusOnlyResultSetSource>(last_status_);
          return;
        }
      } else {
        last_status_ = query_plan_data_.status();
      }

      auto delay = internal::Backoff(
          last_status_, __func__, *query_plan_refresh_retry_policy_,
          *query_plan_backoff_policy_, Idempotency::kIdempotent,
          false /* enable_server_retries */);
      if (!delay) break;
      std::this_thread::sleep_for(*delay);
    }
    auto retry_loop_error = internal::RetryLoopError(
        last_status_, __func__,
        query_plan_refresh_retry_policy_->IsExhausted());
    source_ = std::make_unique<StatusOnlyResultSetSource>(retry_loop_error);
    last_status_ = retry_loop_error;
  }

  google::bigtable::v2::ExecuteQueryRequest request_;
  SourceFactoryFn source_factory_;
  std::shared_ptr<QueryPlan> query_plan_;
  std::shared_ptr<OperationContext> operation_context_;
  std::unique_ptr<BackoffPolicy> backoff_policy_;
  std::unique_ptr<bigtable::DataRetryPolicy> retry_policy_;
  std::unique_ptr<bigtable::DataRetryPolicy> query_plan_refresh_retry_policy_;
  std::unique_ptr<BackoffPolicy> query_plan_backoff_policy_;
  internal::ImmutableOptions options_;

  std::optional<StatusOr<std::unique_ptr<bigtable::ResultSourceInterface>>>
      source_;
  StatusOr<google::bigtable::v2::PrepareQueryResponse> query_plan_data_;
  bool query_plan_valid_ = false;
  bool operation_started_ = false;
  Status last_status_;
};

bigtable::RowStream DataConnectionImpl::ExecuteQuery(
    bigtable::ExecuteQueryParams params) {
  auto current = google::cloud::internal::SaveCurrentOptions();
  google::bigtable::v2::ExecuteQueryRequest request =
      params.bound_query.ToRequestProto();
  request.set_app_profile_id(EffectiveAppProfileId(*current));

  auto const tracing_enabled = RpcStreamTracingEnabled();
  auto const& tracing_options = RpcTracingOptions();
  std::shared_ptr<BigtableStub> stub = ResolveStubForOperation(
      params.bound_query.instance().FullName(), app_profile_id(*current));
  auto source_fn =
      [stub, tracing_enabled, tracing_options](
          google::bigtable::v2::ExecuteQueryRequest& request,
          google::bigtable::v2::ResultSetMetadata metadata,
          std::unique_ptr<bigtable::DataRetryPolicy> retry_policy_prototype,
          std::unique_ptr<BackoffPolicy> backoff_policy_prototype,
          std::shared_ptr<OperationContext> const& operation_context) mutable
      -> StatusOr<std::unique_ptr<bigtable::ResultSourceInterface>> {
    auto factory =
        [stub, request, tracing_enabled, tracing_options,
         operation_context](std::string const& resume_token) mutable {
          if (!resume_token.empty()) request.set_resume_token(resume_token);
          auto context = std::make_shared<grpc::ClientContext>();
          auto const& options = internal::CurrentOptions();
          internal::ConfigureContext(*context, options);
          operation_context->PreCall(*context);
          auto stream =
              stub->ExecuteQuery(context, options, request, operation_context);
          std::unique_ptr<PartialResultSetReader> reader =
              std::make_unique<DefaultPartialResultSetReader>(
                  std::move(context), operation_context, std::move(stream));
          if (tracing_enabled) {
            reader = std::make_unique<LoggingResultSetReader>(std::move(reader),
                                                              tracing_options);
          }
          return reader;
        };

    auto resume = std::make_unique<PartialResultSetResume>(
        std::move(factory), Idempotency::kIdempotent,
        retry_policy_prototype->clone(), backoff_policy_prototype->clone());

    return PartialResultSetSource::Create(std::move(metadata),
                                          operation_context, std::move(resume),
                                          /*invoke_on_done=*/false);
  };

  auto operation_context = operation_context_factory_->ExecuteQuery(
      request.instance_name(), app_profile_id(*current));

  auto query_plan_refreshing_source =
      QueryPlanRefreshingPartialResultSource::Create(
          std::move(request), std::move(source_fn),
          std::move(params.bound_query.query_plan_),
          std::move(operation_context), backoff_policy(*current),
          retry_policy(*current),
          execute_query_plan_refresh_retry_policy(*current), current);

  return bigtable::RowStream(std::move(query_plan_refreshing_source));
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google
