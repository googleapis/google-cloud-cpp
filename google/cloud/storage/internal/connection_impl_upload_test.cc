// Copyright 2026 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "google/cloud/storage/internal/connection_impl.h"
#include "google/cloud/storage/internal/object_requests.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/mock_generic_stub.h"
#include "google/cloud/testing_util/scoped_log.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {
using ::google::cloud::storage::testing::MockGenericStub;
using ::google::cloud::storage::testing::canonical_errors::PermanentError;
using ::google::cloud::storage::testing::canonical_errors::TransientError;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::ScopedLog;
using ::google::cloud::testing_util::StatusIs;
using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Not;
using ::testing::Return;
using ::testing::SizeIs;

// Clones share the history, but each new backoff starts at step one.
struct BackoffTrace {
  std::vector<int> steps;
  std::shared_ptr<bool> expire_on_backoff;
};

class RecordingBackoffPolicy : public BackoffPolicy {
 public:
  explicit RecordingBackoffPolicy(std::shared_ptr<BackoffTrace> trace)
      : trace_(std::move(trace)) {}
  std::unique_ptr<BackoffPolicy> clone() const override {
    return std::make_unique<RecordingBackoffPolicy>(trace_);
  }
  std::chrono::milliseconds OnCompletion() override {
    trace_->steps.push_back(++step_);
    if (trace_->expire_on_backoff) *trace_->expire_on_backoff = true;
    return std::chrono::milliseconds(0);
  }

 private:
  std::shared_ptr<BackoffTrace> trace_;
  int step_ = 0;
};

class UploadRetryTest : public ::testing::Test {
 protected:
  void SetUp() override { EXPECT_CALL(*mock_, options); }

  StatusOr<QueryResumableUploadResponse> Upload(
      UploadChunkRequest const& request, int retries) {
    return Upload(request, LimitedErrorCountRetryPolicy(retries).clone());
  }
  StatusOr<QueryResumableUploadResponse> Upload(
      UploadChunkRequest const& request, std::unique_ptr<RetryPolicy> retry) {
    std::shared_ptr<StorageConnectionImpl> client =
        StorageConnectionImpl::Create(std::move(mock_));
    google::cloud::internal::OptionsSpan const span(
        Options{}
            .set<RetryPolicyOption>(std::move(retry))
            .set<BackoffPolicyOption>(RecordingBackoffPolicy(trace_).clone())
            .set<IdempotencyPolicyOption>(StrictIdempotencyPolicy().clone()));
    return client->UploadChunk(request);
  }

  std::unique_ptr<MockGenericStub> mock_ = std::make_unique<MockGenericStub>();
  std::shared_ptr<BackoffTrace> trace_ = std::make_shared<BackoffTrace>();
};

/// A successful response with neither a committed size nor object metadata.
QueryResumableUploadResponse NoCommittedSize() {
  return QueryResumableUploadResponse{/*.committed_size=*/std::nullopt,
                                      /*.payload=*/std::nullopt};
}

struct UploadRetryBudgetCase {
  std::string_view name;
  int maximum_failures;
};

class RetryClientUploadRetryBudgetTest
    : public UploadRetryTest,
      public ::testing::WithParamInterface<UploadRetryBudgetCase> {};

/// @test When neither the upload nor the status query reports committed bytes,
/// each round uses one retry and one backoff.
TEST_P(RetryClientUploadRetryBudgetTest, UploadWithoutProgressUsesRetryBudget) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  int const attempts = GetParam().maximum_failures + 1;
  EXPECT_CALL(*mock_, UploadChunk)
      .Times(attempts)
      .WillRepeatedly(Return(NoCommittedSize()));
  EXPECT_CALL(*mock_, QueryResumableUpload)
      .Times(attempts)
      .WillRepeatedly(Return(NoCommittedSize()));

  StatusOr<QueryResumableUploadResponse> response =
      Upload(UploadChunkRequest("test-only-upload-id", 0, {{payload}},
                                CreateNullHashFunction()),
             GetParam().maximum_failures);
  EXPECT_THAT(response, StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(trace_->steps, SizeIs(GetParam().maximum_failures));
}

INSTANTIATE_TEST_SUITE_P(
    RetryBudgets, RetryClientUploadRetryBudgetTest,
    ::testing::Values(UploadRetryBudgetCase{"NoRetries", 0},
                      UploadRetryBudgetCase{"OneRetry", 1},
                      UploadRetryBudgetCase{"ThreeRetries", 3}),
    [](::testing::TestParamInfo<UploadRetryBudgetCase> const& info) {
      return std::string(info.param.name);
    });

/// @test A round without progress and a transient error draw from the same
/// retry budget.
TEST_F(UploadRetryTest, UploadWithoutProgressSharesRetryBudget) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  ::testing::InSequence sequence;
  ScopedLog log;
  // The first failure is a transient error; its status query finds nothing
  // committed.
  EXPECT_CALL(*mock_, UploadChunk).WillOnce(Return(TransientError()));
  EXPECT_CALL(*mock_, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{0, std::nullopt}));
  // The second and third failures are rounds without progress.
  EXPECT_CALL(*mock_, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock_, QueryResumableUpload).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock_, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock_, QueryResumableUpload).WillOnce(Return(NoCommittedSize()));

  StatusOr<QueryResumableUploadResponse> response =
      Upload(UploadChunkRequest("test-only-upload-id", 0, {{payload}},
                                CreateNullHashFunction()),
             2);
  EXPECT_THAT(response, StatusIs(TransientError().code()));
  EXPECT_THAT(trace_->steps, ElementsAre(1, 2));
  EXPECT_THAT(log.ExtractLines(),
              ElementsAre(AllOf(HasSubstr("[gcs-retry] UploadChunk"),
                                HasSubstr("attempt 1"), HasSubstr("try-again"),
                                Not(HasSubstr("test-only-upload-id"))),
                          AllOf(HasSubstr("[gcs-retry] UploadChunk"),
                                HasSubstr("attempt 2"), HasSubstr("try-again"),
                                Not(HasSubstr("test-only-upload-id")))));
}

/// @test Stall retries log one warning per retried attempt, include the stall
/// reason without raw session identifiers, and stay silent when exhausted.
TEST_F(UploadRetryTest, UploadStallLogsRetriesOnly) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  {
    ScopedLog log;
    ::testing::InSequence sequence;
    EXPECT_CALL(*mock_, UploadChunk).WillOnce(Return(NoCommittedSize()));
    EXPECT_CALL(*mock_, QueryResumableUpload)
        .WillOnce(Return(NoCommittedSize()));
    EXPECT_CALL(*mock_, UploadChunk).WillOnce(Return(NoCommittedSize()));
    EXPECT_CALL(*mock_, QueryResumableUpload)
        .WillOnce(Return(NoCommittedSize()));

    StatusOr<QueryResumableUploadResponse> response =
        Upload(UploadChunkRequest("test-only-upload-id", 0, {{payload}},
                                  CreateNullHashFunction()),
               1);
    EXPECT_THAT(response, StatusIs(StatusCode::kDeadlineExceeded));
    EXPECT_THAT(log.ExtractLines(),
                ElementsAre(AllOf(HasSubstr("[gcs-retry] UploadChunk"),
                                  HasSubstr("attempt 1"),
                                  HasSubstr("performed 1 such queries"),
                                  Not(HasSubstr("test-only-upload-id")))));
  }

  mock_ = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock_, options);
  trace_ = std::make_shared<BackoffTrace>();
  {
    ScopedLog log;
    EXPECT_CALL(*mock_, UploadChunk)
        .Times(2)
        .WillRepeatedly(Return(QueryResumableUploadResponse{0, std::nullopt}));
    EXPECT_CALL(*mock_, QueryResumableUpload).Times(0);

    StatusOr<QueryResumableUploadResponse> response =
        Upload(UploadChunkRequest("test-only-upload-id", 0, {{payload}},
                                  CreateNullHashFunction()),
               1);
    EXPECT_THAT(response, StatusIs(StatusCode::kDeadlineExceeded));
    EXPECT_THAT(log.ExtractLines(),
                ElementsAre(AllOf(HasSubstr("[gcs-retry] UploadChunk"),
                                  HasSubstr("attempt 1"),
                                  HasSubstr("no forward progress"),
                                  Not(HasSubstr("test-only-upload-id")))));
  }

  mock_ = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock_, options);
  trace_ = std::make_shared<BackoffTrace>();
  {
    ScopedLog log;
    EXPECT_CALL(*mock_, UploadChunk).WillOnce(Return(PermanentError()));
    EXPECT_CALL(*mock_, QueryResumableUpload).Times(0);

    StatusOr<QueryResumableUploadResponse> response =
        Upload(UploadChunkRequest("test-only-upload-id", 0, {{payload}},
                                  CreateNullHashFunction()),
               1);
    EXPECT_THAT(response, StatusIs(PermanentError().code()));
    EXPECT_THAT(log.ExtractLines(), IsEmpty());
  }
}

/// @test A status query that reports fewer bytes than the offset of the last
/// upload request counts as a round without progress.
TEST_F(UploadRetryTest, UploadStatusBehindLastRequestUsesRetryBudget) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(2 * quantum, '0');

  ::testing::InSequence sequence;
  EXPECT_CALL(*mock_, UploadChunk)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));
  EXPECT_CALL(*mock_, UploadChunk)
      .WillOnce([&](auto&, auto const&, UploadChunkRequest const& r) {
        EXPECT_EQ(r.offset(), quantum);
        return NoCommittedSize();
      });
  EXPECT_CALL(*mock_, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{0, std::nullopt}));

  StatusOr<QueryResumableUploadResponse> response =
      Upload(UploadChunkRequest("test-only-upload-id", 0, {{payload}},
                                CreateNullHashFunction()),
             0);
  EXPECT_THAT(response, StatusIs(StatusCode::kDeadlineExceeded,
                                 HasSubstr("performed 1 such queries")));
  EXPECT_THAT(trace_->steps, SizeIs(0));
}

/// @test A status query that reports progress does not use the retry budget.
TEST_F(UploadRetryTest, UploadStatusWithProgressKeepsRetryBudget) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(2 * quantum, '0');

  ::testing::InSequence sequence;
  EXPECT_CALL(*mock_, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock_, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));
  EXPECT_CALL(*mock_, UploadChunk)
      .WillOnce([&](auto&, auto const&, UploadChunkRequest const& r) {
        EXPECT_EQ(r.offset(), quantum);
        return QueryResumableUploadResponse{2 * quantum, std::nullopt};
      });

  StatusOr<QueryResumableUploadResponse> response =
      Upload(UploadChunkRequest("test-only-upload-id", 0, {{payload}},
                                CreateNullHashFunction()),
             0);
  ASSERT_THAT(response, IsOk());
  EXPECT_EQ(response->committed_size.value_or(0), 2 * quantum);
  EXPECT_THAT(trace_->steps, SizeIs(0));
}

/// @test A status query after a size-less upload reply that returns completed
/// object metadata completes without charging the retry budget or backing off.
TEST_F(UploadRetryTest, UploadStatusWithMetadataKeepsRetryBudget) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  ::testing::InSequence sequence;
  EXPECT_CALL(*mock_, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock_, QueryResumableUpload)
      .WillOnce(
          Return(QueryResumableUploadResponse{std::nullopt, ObjectMetadata()}));

  StatusOr<QueryResumableUploadResponse> response =
      Upload(UploadChunkRequest("test-only-upload-id", 0, {{payload}},
                                CreateNullHashFunction()),
             0);
  ASSERT_THAT(response, IsOk());
  EXPECT_TRUE(response->payload.has_value());
  EXPECT_THAT(trace_->steps, SizeIs(0));
}

struct UploadStatusBoundsCase {
  std::string_view name;
  std::optional<std::uint64_t> reported_size;
  std::string_view expected_message;
};

class RetryClientUploadStatusBoundsTest
    : public UploadRetryTest,
      public ::testing::WithParamInterface<UploadStatusBoundsCase> {};

/// @test A status query that reports a size outside the request ends the
/// upload without a retry.
TEST_P(RetryClientUploadStatusBoundsTest, UploadStatusOutsideRequestFails) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  ::testing::InSequence sequence;
  EXPECT_CALL(*mock_, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock_, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{GetParam().reported_size,
                                                    std::nullopt}));

  // The request covers bytes [quantum, 2 * quantum).
  StatusOr<QueryResumableUploadResponse> response =
      Upload(UploadChunkRequest("test-only-upload-id", quantum, {{payload}},
                                CreateNullHashFunction()),
             3);
  EXPECT_THAT(response,
              StatusIs(StatusCode::kInternal,
                       HasSubstr(std::string(GetParam().expected_message))));
  EXPECT_THAT(trace_->steps, SizeIs(0));
}

INSTANTIATE_TEST_SUITE_P(
    ReportedSizes, RetryClientUploadStatusBoundsTest,
    ::testing::Values(UploadStatusBoundsCase{"NotReported", std::nullopt,
                                             "server previously confirmed"},
                      UploadStatusBoundsCase{"BeforeRequest", 1,
                                             "server previously confirmed"},
                      UploadStatusBoundsCase{
                          "PastRequest",
                          4 * UploadChunkRequest::kChunkSizeQuantum,
                          "no more than"}),
    [](::testing::TestParamInfo<UploadStatusBoundsCase> const& info) {
      return std::string(info.param.name);
    });

/// Records the failures reported through any clone of the policy.
class RecordingRetryPolicy : public RetryPolicy {
 public:
  RecordingRetryPolicy(std::shared_ptr<std::vector<StatusCode>> failures,
                       std::size_t maximum_failures)
      : failures_(std::move(failures)), maximum_failures_(maximum_failures) {}

  std::unique_ptr<RetryPolicy> clone() const override {
    return std::make_unique<RecordingRetryPolicy>(failures_, maximum_failures_);
  }
  bool OnFailure(Status const& status) override {
    failures_->push_back(status.code());
    return !IsExhausted();
  }
  bool IsExhausted() const override {
    return failures_->size() > maximum_failures_;
  }
  bool IsPermanentFailure(Status const& status) const override {
    return StatusTraits::IsPermanentFailure(status);
  }

 private:
  std::shared_ptr<std::vector<StatusCode>> failures_;
  std::size_t maximum_failures_;
};

/// @test Each round without progress is reported to the application's retry
/// policy as one transient failure, and the upload stops when the policy does.
TEST_F(UploadRetryTest, UploadWithoutProgressConsultsRetryPolicy) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  ::testing::InSequence sequence;
  EXPECT_CALL(*mock_, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock_, QueryResumableUpload).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock_, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock_, QueryResumableUpload).WillOnce(Return(NoCommittedSize()));

  auto failures = std::make_shared<std::vector<StatusCode>>();
  StatusOr<QueryResumableUploadResponse> response =
      Upload(UploadChunkRequest("test-only-upload-id", 0, {{payload}},
                                CreateNullHashFunction()),
             RecordingRetryPolicy(failures, 1).clone());
  EXPECT_THAT(response, StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(*failures, ElementsAre(StatusCode::kDeadlineExceeded,
                                     StatusCode::kDeadlineExceeded));
  EXPECT_THAT(trace_->steps, SizeIs(1));
}

std::string ExtractIdempotencyToken(rest_internal::RestContext const& context) {
  rest_internal::HttpHeader const header =
      context.GetHeader("x-goog-gcs-idempotency-token");
  EXPECT_THAT(header.values(), ElementsAre(Not(IsEmpty())));
  return header.values().empty() ? std::string{} : header.values().front();
}

/// @test A failed recovery status query uses the upload retry policy once; a
/// following zero-progress status response does not charge a second time for
/// the same upload attempt. Retries of that status query reuse one idempotency
/// token.
TEST_F(UploadRetryTest, UploadStatusTransientErrorDoesNotDoubleCharge) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  std::vector<std::string> query_tokens;
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock_, UploadChunk).WillOnce(Return(NoCommittedSize()));
  // One transient error consumes the upload loop's single retry slot. The
  // retried status query succeeds with zero bytes committed.
  EXPECT_CALL(*mock_, QueryResumableUpload)
      .WillOnce([&](rest_internal::RestContext& context, auto const&,
                    QueryResumableUploadRequest const&)
                    -> StatusOr<QueryResumableUploadResponse> {
        query_tokens.push_back(ExtractIdempotencyToken(context));
        return TransientError();
      })
      .WillOnce([&](rest_internal::RestContext& context, auto const&,
                    QueryResumableUploadRequest const&)
                    -> StatusOr<QueryResumableUploadResponse> {
        query_tokens.push_back(ExtractIdempotencyToken(context));
        return QueryResumableUploadResponse{0, std::nullopt};
      });
  EXPECT_CALL(*mock_, UploadChunk)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));

  StatusOr<QueryResumableUploadResponse> response =
      Upload(UploadChunkRequest("test-only-upload-id", 0, {{payload}},
                                CreateNullHashFunction()),
             1);
  ASSERT_THAT(response, IsOk());
  EXPECT_EQ(response->committed_size.value_or(0), quantum);
  EXPECT_THAT(trace_->steps, SizeIs(1));
  ASSERT_EQ(query_tokens.size(), 2);
  EXPECT_EQ(query_tokens[0], query_tokens[1]);
}

/// @test Repeated transient failures on the status query after a size-less
/// upload reply are bounded by the upload retry policy without nested retries,
/// and reuse the same idempotency token across attempts.
TEST_F(UploadRetryTest, UploadStatusRepeatedTransientErrorsRespectRetryBudget) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  std::vector<std::string> query_tokens;
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock_, UploadChunk).WillOnce(Return(NoCommittedSize()));
  // With 1 retry allowed, the status query runs once initially and once after
  // backoff, then exhausts the upload retry policy.
  EXPECT_CALL(*mock_, QueryResumableUpload)
      .Times(2)
      .WillRepeatedly([&](rest_internal::RestContext& context, auto const&,
                          QueryResumableUploadRequest const&)
                          -> StatusOr<QueryResumableUploadResponse> {
        query_tokens.push_back(ExtractIdempotencyToken(context));
        return TransientError();
      });

  StatusOr<QueryResumableUploadResponse> response =
      Upload(UploadChunkRequest("test-only-upload-id", 0, {{payload}},
                                CreateNullHashFunction()),
             1);
  EXPECT_THAT(response, StatusIs(TransientError().code()));
  EXPECT_THAT(trace_->steps, SizeIs(1));
  ASSERT_EQ(query_tokens.size(), 2);
  EXPECT_EQ(query_tokens[0], query_tokens[1]);
}

/// @test A status query reporting fewer bytes than the last upload offset does
/// not reset the backoff policy before subsequent stalled rounds.
TEST_F(UploadRetryTest, UploadStatusBehindLastRequestDoesNotResetBackoff) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(2 * quantum, '0');

  ::testing::InSequence sequence;
  EXPECT_CALL(*mock_, UploadChunk)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));
  // Round 1 stalls with an in-chunk rollback from `quantum` back to `0`.
  EXPECT_CALL(*mock_, UploadChunk)
      .WillOnce([&](auto&, auto const&, UploadChunkRequest const& r) {
        EXPECT_EQ(r.offset(), quantum);
        return NoCommittedSize();
      });
  EXPECT_CALL(*mock_, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{0, std::nullopt}));
  // Round 2 stalls at `0`; backoff must advance to step 2 instead of resetting.
  EXPECT_CALL(*mock_, UploadChunk)
      .WillOnce([&](auto&, auto const&, UploadChunkRequest const& r) {
        EXPECT_EQ(r.offset(), 0);
        return NoCommittedSize();
      });
  EXPECT_CALL(*mock_, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{0, std::nullopt}));
  // Round 3 exhausts the 2-retry budget.
  EXPECT_CALL(*mock_, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock_, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{0, std::nullopt}));

  StatusOr<QueryResumableUploadResponse> response =
      Upload(UploadChunkRequest("test-only-upload-id", 0, {{payload}},
                                CreateNullHashFunction()),
             2);
  EXPECT_THAT(response, StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(trace_->steps, ElementsAre(1, 2));
}

/// @test Progress after a round without progress resets the backoff policy,
/// keeps the remaining retry budget, and preserves request options on queries.
TEST_F(UploadRetryTest,
       UploadProgressAfterStallResetsBackoffAndForwardsOptions) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(2 * quantum, '0');

  std::vector<std::string> query_tokens;
  auto expect_query_options = [&](rest_internal::RestContext const& context,
                                  QueryResumableUploadRequest const& r) {
    query_tokens.push_back(ExtractIdempotencyToken(context));
    EXPECT_TRUE(r.HasOption<QuotaUser>());
    EXPECT_EQ(r.GetOption<QuotaUser>().value_or(""), "test-quota-user");
    EXPECT_TRUE(r.HasOption<UserIp>());
    EXPECT_EQ(r.GetOption<UserIp>().value_or(""), "127.0.0.1");
    EXPECT_TRUE(r.HasOption<UserProject>());
    EXPECT_EQ(r.GetOption<UserProject>().value_or(""), "test-user-project");
  };

  ::testing::InSequence sequence;
  // Round 1: stalled at 0 (failure 1, backoff step 1).
  EXPECT_CALL(*mock_, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock_, QueryResumableUpload)
      .WillOnce([&](rest_internal::RestContext& context, auto const&,
                    QueryResumableUploadRequest const& r) {
        expect_query_options(context, r);
        return QueryResumableUploadResponse{0, std::nullopt};
      });
  // Round 2: status query confirms partial progress (resets backoff, no
  // charge).
  EXPECT_CALL(*mock_, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock_, QueryResumableUpload)
      .WillOnce([&](rest_internal::RestContext& context, auto const&,
                    QueryResumableUploadRequest const& r) {
        expect_query_options(context, r);
        return QueryResumableUploadResponse{quantum, std::nullopt};
      });
  // Round 3: stalled at `quantum` (failure 2, backoff step resets to 1).
  EXPECT_CALL(*mock_, UploadChunk)
      .WillOnce([&](auto&, auto const&, UploadChunkRequest const& r) {
        EXPECT_EQ(r.offset(), quantum);
        return NoCommittedSize();
      });
  EXPECT_CALL(*mock_, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));
  // Round 4: stalled at `quantum` (failure 3 exhausts the 2-retry budget).
  EXPECT_CALL(*mock_, UploadChunk)
      .WillOnce([&](auto&, auto const&, UploadChunkRequest const& r) {
        EXPECT_EQ(r.offset(), quantum);
        return NoCommittedSize();
      });
  EXPECT_CALL(*mock_, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));

  UploadChunkRequest request("test-only-upload-id", 0, {{payload}},
                             CreateNullHashFunction());
  request.set_multiple_options(QuotaUser("test-quota-user"),
                               UserIp("127.0.0.1"),
                               UserProject("test-user-project"));
  StatusOr<QueryResumableUploadResponse> response = Upload(request, 2);
  EXPECT_THAT(response, StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(trace_->steps, ElementsAre(1, 1));
  ASSERT_EQ(query_tokens.size(), 2);
  EXPECT_NE(query_tokens[0], query_tokens[1]);
}

/// Retry policy whose exhaustion flag can be toggled externally, simulating a
/// time-based deadline expiring during backoff.
class ToggleableRetryPolicy : public RetryPolicy {
 public:
  explicit ToggleableRetryPolicy(std::shared_ptr<bool> exhausted)
      : exhausted_(std::move(exhausted)) {}

  std::unique_ptr<RetryPolicy> clone() const override {
    return std::make_unique<ToggleableRetryPolicy>(exhausted_);
  }
  bool OnFailure(Status const& status) override {
    return !IsPermanentFailure(status) && !IsExhausted();
  }
  bool IsExhausted() const override { return *exhausted_; }
  bool IsPermanentFailure(Status const& status) const override {
    return StatusTraits::IsPermanentFailure(status);
  }

 private:
  std::shared_ptr<bool> exhausted_;
};

/// @test If the retry policy becomes exhausted during an upload that returns no
/// committed size, the loop stops without sending a status query.
TEST_F(UploadRetryTest,
       UploadWithoutProgressStopsWhenPolicyExpiresBeforeQuery) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  auto exhausted = std::make_shared<bool>(false);
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock_, UploadChunk)
      .WillOnce([&](auto&, auto const&, UploadChunkRequest const&) {
        *exhausted = true;
        return NoCommittedSize();
      });
  EXPECT_CALL(*mock_, QueryResumableUpload).Times(0);

  StatusOr<QueryResumableUploadResponse> response =
      Upload(UploadChunkRequest("test-only-upload-id", 0, {{payload}},
                                CreateNullHashFunction()),
             ToggleableRetryPolicy(exhausted).clone());
  EXPECT_THAT(response,
              StatusIs(StatusCode::kDeadlineExceeded,
                       AllOf(HasSubstr("lacked a committed_size value"),
                             HasSubstr("performed 0 such queries"))));
  EXPECT_THAT(trace_->steps, SizeIs(0));
}

/// @test If the retry policy becomes exhausted during backoff after a round
/// without progress, the loop stops without sending another upload request.
TEST_F(UploadRetryTest,
       UploadWithoutProgressStopsWhenPolicyExpiresDuringBackoff) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  ::testing::InSequence sequence;
  EXPECT_CALL(*mock_, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock_, QueryResumableUpload).WillOnce(Return(NoCommittedSize()));

  auto exhausted = std::make_shared<bool>(false);
  trace_->expire_on_backoff = exhausted;
  StatusOr<QueryResumableUploadResponse> response =
      Upload(UploadChunkRequest("test-only-upload-id", 0, {{payload}},
                                CreateNullHashFunction()),
             ToggleableRetryPolicy(exhausted).clone());
  EXPECT_THAT(response,
              StatusIs(StatusCode::kDeadlineExceeded,
                       AllOf(HasSubstr("lacked a committed_size value"),
                             HasSubstr("performed 1 such queries"))));
  EXPECT_THAT(trace_->steps, SizeIs(1));
}

/// @test If the retry policy becomes exhausted after an upload that made
/// partial progress, the returned status reports the incomplete write.
TEST_F(UploadRetryTest, UploadPartialProgressStopsWhenPolicyExpires) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(2 * quantum, '0');

  auto exhausted = std::make_shared<bool>(false);
  EXPECT_CALL(*mock_, UploadChunk)
      .WillOnce([&](auto&, auto const&, UploadChunkRequest const&) {
        *exhausted = true;
        return QueryResumableUploadResponse{quantum, std::nullopt};
      });
  EXPECT_CALL(*mock_, QueryResumableUpload).Times(0);

  StatusOr<QueryResumableUploadResponse> response =
      Upload(UploadChunkRequest("test-only-upload-id", 0, {{payload}},
                                CreateNullHashFunction()),
             ToggleableRetryPolicy(exhausted).clone());
  EXPECT_THAT(response,
              StatusIs(StatusCode::kDeadlineExceeded,
                       AllOf(HasSubstr("have not completed the full write"),
                             HasSubstr("current committed size is " +
                                       std::to_string(quantum)))));
  EXPECT_THAT(trace_->steps, IsEmpty());
}

/// @test An empty final request still needs metadata, even if a status query
/// confirms that all data has been received.
TEST_P(RetryClientUploadRetryBudgetTest,
       UploadEmptyFinalChunkWithMissingCommittedSizeUsesRetryBudget) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  int const attempts = GetParam().maximum_failures + 1;
  EXPECT_CALL(*mock_, UploadChunk)
      .Times(attempts)
      .WillRepeatedly(Return(NoCommittedSize()));
  EXPECT_CALL(*mock_, QueryResumableUpload)
      .Times(attempts)
      .WillRepeatedly(
          Return(QueryResumableUploadResponse{quantum, std::nullopt}));
  StatusOr<QueryResumableUploadResponse> response =
      Upload(UploadChunkRequest("test-only-upload-id", quantum, {},
                                CreateNullHashFunction(), HashValues{}),
             GetParam().maximum_failures);
  EXPECT_THAT(response,
              StatusIs(StatusCode::kDeadlineExceeded,
                       HasSubstr("performed " + std::to_string(attempts) +
                                 " such queries")));
  EXPECT_THAT(trace_->steps, SizeIs(GetParam().maximum_failures));
}

/// @test The same confirmation completes an empty non-final chunk immediately.
TEST_P(RetryClientUploadRetryBudgetTest,
       UploadEmptyNonFinalChunkWithMissingCommittedSizeSucceeds) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock_, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock_, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));
  StatusOr<QueryResumableUploadResponse> response =
      Upload(UploadChunkRequest("test-only-upload-id", quantum, {},
                                CreateNullHashFunction()),
             GetParam().maximum_failures);
  ASSERT_THAT(response, IsOk());
  EXPECT_EQ(response->committed_size, quantum);
  EXPECT_THAT(trace_->steps, IsEmpty());
}

/// @test A direct reply at the request offset uses a retry before any resend.
TEST_P(RetryClientUploadRetryBudgetTest, UploadSameOffsetUsesRetryBudget) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, 'x');
  EXPECT_CALL(*mock_, QueryResumableUpload).Times(0);
  EXPECT_CALL(*mock_, UploadChunk)
      .Times(GetParam().maximum_failures + 1)
      .WillRepeatedly(Return(QueryResumableUploadResponse{0, std::nullopt}));
  EXPECT_THAT(Upload(UploadChunkRequest("test-only-upload-id", 0, {{payload}},
                                        CreateNullHashFunction()),
                     GetParam().maximum_failures),
              StatusIs(StatusCode::kDeadlineExceeded,
                       HasSubstr("no forward progress")));
  EXPECT_THAT(trace_->steps, SizeIs(GetParam().maximum_failures));
}

/// @test Once the final data advances to the end, only the subsequent empty
/// requests without metadata are stalled attempts.
TEST_P(RetryClientUploadRetryBudgetTest,
       UploadFinalAcknowledgmentsNeedMetadata) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, 'x');
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock_, UploadChunk)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));
  EXPECT_CALL(*mock_, UploadChunk)
      .Times(GetParam().maximum_failures + 1)
      .WillRepeatedly(
          [&](auto&, auto const&, UploadChunkRequest const& request) {
            EXPECT_TRUE(request.last_chunk());
            EXPECT_EQ(request.payload_size(), 0U);
            EXPECT_EQ(request.offset(), quantum);
            return QueryResumableUploadResponse{quantum, std::nullopt};
          });
  EXPECT_THAT(Upload(UploadChunkRequest("test-only-upload-id", 0, {{payload}},
                                        CreateNullHashFunction(), HashValues{}),
                     GetParam().maximum_failures),
              StatusIs(StatusCode::kDeadlineExceeded,
                       HasSubstr("no forward progress")));
  EXPECT_THAT(trace_->steps, SizeIs(GetParam().maximum_failures));
}

/// @test A direct stall after successful recovery is charged as a new upload,
/// not as a second confirmation of the earlier missing size.
TEST_F(UploadRetryTest, UploadDirectStallAfterProgress) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(2 * quantum, 'x');
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock_, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock_, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));
  EXPECT_CALL(*mock_, UploadChunk)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));
  EXPECT_THAT(Upload(UploadChunkRequest("test-only-upload-id", 0, {{payload}},
                                        CreateNullHashFunction()),
                     0),
              StatusIs(StatusCode::kDeadlineExceeded,
                       HasSubstr("no forward progress")));
  EXPECT_THAT(trace_->steps, IsEmpty());
}

/// @test Each backward step consumes a retry even when the next write restores
/// the previous offset. Only the backoff, not the retry limit, can reset.
TEST_F(UploadRetryTest, UploadAlternatingOffsets) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(2 * quantum, 'x');
  EXPECT_CALL(*mock_, UploadChunk)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}))
      .WillOnce(Return(QueryResumableUploadResponse{0, std::nullopt}))
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}))
      .WillOnce(Return(QueryResumableUploadResponse{0, std::nullopt}));
  EXPECT_THAT(Upload(UploadChunkRequest("test-only-upload-id", 0, {{payload}},
                                        CreateNullHashFunction()),
                     1),
              StatusIs(StatusCode::kDeadlineExceeded,
                       HasSubstr("no forward progress")));
  EXPECT_THAT(trace_->steps, ElementsAre(1));
}

/// @test A direct stall can be retried without a status query. The next
/// upload may complete when the retry policy permits one resend.
TEST_F(UploadRetryTest, UploadChunkReportingRequestOffsetIsSentAgain) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, 'x');
  EXPECT_CALL(*mock_, UploadChunk)
      .WillOnce(Return(QueryResumableUploadResponse{0, std::nullopt}))
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));
  EXPECT_CALL(*mock_, QueryResumableUpload).Times(0);
  StatusOr<QueryResumableUploadResponse> response =
      Upload(UploadChunkRequest("test-only-upload-id", 0, {{payload}},
                                CreateNullHashFunction()),
             1);
  ASSERT_THAT(response, IsOk());
  EXPECT_EQ(response->committed_size, quantum);
  EXPECT_THAT(trace_->steps, ElementsAre(1));
}
}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google
