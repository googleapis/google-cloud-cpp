// Copyright 2019 Google LLC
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

#include "google/cloud/internal/disable_deprecation_warnings.inc"
#include "google/cloud/storage/parallel_upload.h"
#include "google/cloud/internal/make_status.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {

class ParallelObjectWriteStreambuf : public ObjectWriteStreambuf {
 public:
  ParallelObjectWriteStreambuf(std::shared_ptr<ParallelUploadStateImpl> state,
                               std::size_t stream_idx,
                               std::shared_ptr<StorageConnection> connection,
                               ResumableUploadRequest const& request,
                               std::string upload_id,
                               std::uint64_t committed_size,
                               std::optional<ObjectMetadata> metadata,
                               std::size_t max_buffer_size)
      : ObjectWriteStreambuf(
            std::move(connection), request, std::move(upload_id),
            committed_size, std::move(metadata), max_buffer_size,
            CreateHashFunction(request),
            [&request]() {
              auto const& current = google::cloud::internal::CurrentOptions();
              auto crc = request.GetOption<Crc32cChecksumValue>().value_or("");
              auto md5 = request.GetOption<MD5HashValue>().value_or("");
              if ((crc.empty() || md5.empty()) &&
                  current.has<PrecomputedChecksumsOption>()) {
                auto const& checksums =
                    current.get<PrecomputedChecksumsOption>();
                if (crc.empty()) crc = checksums.crc32c;
                if (md5.empty()) md5 = checksums.md5;
              }
              return internal::HashValues{std::move(crc), std::move(md5)};
            }(),
            CreateHashValidator(request), AutoFinalizeConfig::kEnabled),
        state_(std::move(state)),
        stream_idx_(stream_idx) {}

  ~ParallelObjectWriteStreambuf() override {
    state_->StreamDestroyed(stream_idx_);
  }

  StatusOr<QueryResumableUploadResponse> Close() override {
    auto res = this->ObjectWriteStreambuf::Close();
    state_->StreamFinished(stream_idx_, res);
    return res;
  }

 private:
  std::shared_ptr<ParallelUploadStateImpl> state_;
  std::size_t stream_idx_;
};

ParallelUploadStateImpl::ParallelUploadStateImpl(
    bool cleanup_on_failures, std::string destination_object_name,
    std::int64_t expected_generation, std::shared_ptr<ScopedDeleter> deleter,
    Composer composer)
    : deleter_(std::move(deleter)),
      composer_(std::move(composer)),
      destination_object_name_(std::move(destination_object_name)),
      expected_generation_(expected_generation) {
  if (!cleanup_on_failures) {
    deleter_->Enable(false);
  }
}

ParallelUploadStateImpl::~ParallelUploadStateImpl() {
  WaitForCompletion().wait();
}

StatusOr<ObjectWriteStream> ParallelUploadStateImpl::CreateStream(
    std::shared_ptr<StorageConnection> connection,
    ResumableUploadRequest const& request) {
  // Normally this is done by `storage::Client`, but here we are bypassing it:
  google::cloud::internal::OptionsSpan const span(connection->options());
  auto create = internal::CreateOrResume(*connection, request);

  std::unique_lock<std::mutex> lk(mu_);
  if (!create) {
    // Preserve the first error.
    res_ = create.status();
    return std::move(create).status();
  }

  auto idx = streams_.size();
  ++num_unfinished_streams_;
  streams_.emplace_back(
      // NOLINTNEXTLINE(modernize-use-emplace) - brace initialization
      StreamInfo{request.object_name(), create->upload_id, {}, false});
  assert(idx < streams_.size());
  lk.unlock();
  auto const buffer_size = connection->options().get<UploadBufferSizeOption>();
  return ObjectWriteStream(std::make_unique<ParallelObjectWriteStreambuf>(
      shared_from_this(), idx, std::move(connection), request,
      std::move(create->upload_id), create->committed_size,
      std::move(create->metadata), buffer_size));
}

std::string ParallelUploadPersistentState::ToString() const {
  auto json_streams = nlohmann::json::array();
  for (auto const& stream : streams) {
    json_streams.emplace_back(
        nlohmann::json{{"name", stream.object_name},
                       {"resumable_session_id", stream.resumable_session_id}});
  }
  auto res = nlohmann::json{{"streams", json_streams},
                            {"expected_generation", expected_generation},
                            {"destination", destination_object_name}};
  if (!custom_data.empty()) {
    res["custom_data"] = custom_data;
  }
  return std::move(res).dump();
}

StatusOr<ParallelUploadPersistentState>
ParallelUploadPersistentState::FromString(std::string const& json_rep) {
  ParallelUploadPersistentState res;

  auto json = nlohmann::json::parse(json_rep, nullptr, false);
  if (json.is_discarded()) {
    return google::cloud::internal::InternalError(
        "Parallel upload state is not a valid JSON.", GCP_ERROR_INFO());
  }
  if (!json.is_object()) {
    return google::cloud::internal::InternalError(
        "Parallel upload state is not a JSON object.", GCP_ERROR_INFO());
  }
  // `nlohmann::json` doesn't allow for multiple keys with the same name, so
  // there are either 0 or 1 elements with the same key.
  if (json.count("destination") != 1) {
    return google::cloud::internal::InternalError(
        "Parallel upload state doesn't contain a 'destination'.",
        GCP_ERROR_INFO());
  }
  auto& destination_json = json["destination"];
  if (!destination_json.is_string()) {
    return google::cloud::internal::InternalError(
        "Parallel upload state's 'destination' is not a string.",
        GCP_ERROR_INFO());
  }
  res.destination_object_name = destination_json.get<std::string>();
  if (json.count("expected_generation") != 1) {
    return google::cloud::internal::InternalError(
        "Parallel upload state doesn't contain a 'expected_generation'.",
        GCP_ERROR_INFO());
  }
  auto& expected_generation_json = json["expected_generation"];
  if (!expected_generation_json.is_number()) {
    return google::cloud::internal::InternalError(
        "Parallel upload state's 'expected_generation' is not a number.",
        GCP_ERROR_INFO());
  }
  res.expected_generation = expected_generation_json;
  if (json.count("custom_data") > 0) {
    auto& custom_data_json = json["custom_data"];
    if (!custom_data_json.is_string()) {
      return google::cloud::internal::InternalError(
          "Parallel upload state's 'custom_data' is not a string.",
          GCP_ERROR_INFO());
    }
    res.custom_data = custom_data_json.get<std::string>();
  }
  if (json.count("streams") != 1) {
    return google::cloud::internal::InternalError(
        "Parallel upload state doesn't contain 'streams'.", GCP_ERROR_INFO());
  }
  auto& streams_json = json["streams"];
  if (!streams_json.is_array()) {
    return google::cloud::internal::InternalError(
        "Parallel upload state's 'streams' is not an array.", GCP_ERROR_INFO());
  }
  for (auto& stream_json : streams_json) {
    if (!stream_json.is_object()) {
      return google::cloud::internal::InternalError(
          "Parallel upload state's 'stream' is not an object.",
          GCP_ERROR_INFO());
    }
    if (stream_json.count("name") != 1) {
      return google::cloud::internal::InternalError(
          "Parallel upload state's stream doesn't contain a 'name'.",
          GCP_ERROR_INFO());
    }
    auto object_name_json = stream_json["name"];
    if (!object_name_json.is_string()) {
      return google::cloud::internal::InternalError(
          "Parallel upload state's stream 'name' is not a string.",
          GCP_ERROR_INFO());
    }
    if (stream_json.count("resumable_session_id") != 1) {
      return google::cloud::internal::InternalError(
          "Parallel upload state's stream doesn't contain a "
          "'resumable_session_id'.",
          GCP_ERROR_INFO());
    }
    auto resumable_session_id_json = stream_json["resumable_session_id"];
    if (!resumable_session_id_json.is_string()) {
      return google::cloud::internal::InternalError(
          "Parallel upload state's stream 'resumable_session_id' is "
          "not a string.",
          GCP_ERROR_INFO());
    }
    res.streams.emplace_back(ParallelUploadPersistentState::Stream{
        object_name_json, resumable_session_id_json});
  }
  if (res.streams.empty()) {
    return google::cloud::internal::InternalError(
        "Parallel upload state's stream doesn't contain any streams",
        GCP_ERROR_INFO());
  }
  return res;
}

Status ParallelUploadStateImpl::EagerCleanup() {
  std::unique_lock<std::mutex> lk(mu_);
  if (!finished_) {
    return google::cloud::internal::FailedPreconditionError(
        "Attempted to cleanup parallel upload state while it is "
        "still in progress",
        GCP_ERROR_INFO());
  }
  // Make sure that only one thread actually interacts with the deleter.
  if (deleter_) {
    cleanup_status_ = deleter_->ExecuteDelete();
    deleter_.reset();
  }
  return cleanup_status_;
}

void ParallelUploadStateImpl::Fail(Status status) {
  std::unique_lock<std::mutex> lk(mu_);
  assert(!status.ok());
  if (!res_) {
    // Preserve the first error.
    res_ = std::move(status);
  }
  if (num_unfinished_streams_ == 0) {
    AllStreamsFinished(lk);
  }
}

ParallelUploadPersistentState ParallelUploadStateImpl::ToPersistentState()
    const {
  std::unique_lock<std::mutex> lk(mu_);

  std::vector<ParallelUploadPersistentState::Stream> streams;
  streams.reserve(streams_.size());
  std::transform(streams_.begin(), streams_.end(), std::back_inserter(streams),
                 [](auto const& s) {
                   return ParallelUploadPersistentState::Stream{
                       s.object_name, s.resumable_session_id};
                 });

  return ParallelUploadPersistentState{
      destination_object_name_,
      expected_generation_,
      custom_data_,
      std::move(streams),
  };
}

void ParallelUploadStateImpl::AllStreamsFinished(
    std::unique_lock<std::mutex>& lk) {
  if (!res_) {
    std::vector<ComposeSourceObject> to_compose(streams_.size());
    std::transform(
        streams_.begin(), streams_.end(), to_compose.begin(),
        [](StreamInfo const& stream) { return *stream.composition_arg; });
    // only execute ComposeMany if all the streams succeeded.
    lk.unlock();
    auto res = composer_(std::move(to_compose));
    lk.lock();
    if (res) {
      deleter_->Enable(true);
    }
    res_ = std::move(res);
  }
  // All done, wake up whomever is waiting.
  finished_ = true;
  auto promises_to_satisfy = std::move(res_promises_);
  lk.unlock();
  for (auto& promise : promises_to_satisfy) {
    promise.set_value(*res_);
  }
}

void ParallelUploadStateImpl::StreamFinished(
    std::size_t stream_idx,
    StatusOr<QueryResumableUploadResponse> const& response) {
  std::unique_lock<std::mutex> lk(mu_);
  assert(stream_idx < streams_.size());
  if (streams_[stream_idx].finished) {
    return;
  }

  --num_unfinished_streams_;
  streams_[stream_idx].finished = true;
  if (!response) {
    // The upload failed, we don't event need to clean this up.
    if (!res_) {
      // Preserve the first error.
      res_ = response.status();
    }
  } else {
    ObjectMetadata const& metadata = *response->payload;
    deleter_->Add(metadata);
    streams_[stream_idx].composition_arg =
        ComposeSourceObject{metadata.name(), metadata.generation(), {}};
  }
  if (num_unfinished_streams_ > 0) {
    return;
  }
  AllStreamsFinished(lk);
}

void ParallelUploadStateImpl::StreamDestroyed(std::size_t stream_idx) {
  std::unique_lock<std::mutex> lk(mu_);
  if (!streams_[stream_idx].finished) {
    --num_unfinished_streams_;
    streams_[stream_idx].finished = true;
    // A stream which was not `Close`d is being destroyed. This means that
    // it had been `Suspend`ed, hence this parallel upload will never finish.
    if (!res_) {
      // Preserve the first error.
      res_ = google::cloud::internal::CancelledError(
          "A stream has been suspended.", GCP_ERROR_INFO());
    }
    if (num_unfinished_streams_ == 0) {
      AllStreamsFinished(lk);
    }
  }
}

future<StatusOr<ObjectMetadata>> ParallelUploadStateImpl::WaitForCompletion()
    const {
  std::unique_lock<std::mutex> lk(mu_);

  if (finished_) {
    return make_ready_future(*res_);
  }
  res_promises_.emplace_back();
  auto res = res_promises_.back().get_future();
  return res;
}

std::string ParallelFileUploadSplitPointsToString(
    std::vector<std::uintmax_t> const& split_points) {
  auto json_rep = nlohmann::json::array();
  std::copy(split_points.begin(), split_points.end(),
            std::back_inserter(json_rep));
  return json_rep.dump();
}

StatusOr<std::vector<std::uintmax_t>> ParallelFileUploadSplitPointsFromString(
    std::string const& s) {
  auto json = nlohmann::json::parse(s, nullptr, false);
  if (json.is_discarded()) {
    return google::cloud::internal::InternalError(
        "Parallel upload file state is not a valid JSON.", GCP_ERROR_INFO());
  }
  if (!json.is_array()) {
    return google::cloud::internal::InternalError(
        "Parallel upload file state is not an array.", GCP_ERROR_INFO());
  }
  std::vector<std::uintmax_t> res;
  for (auto const& split_point : json) {
    if (!split_point.is_number()) {
      return google::cloud::internal::InternalError(
          "Parallel upload file state's item is not a number.",
          GCP_ERROR_INFO());
    }
    if (!split_point.is_number_unsigned()) {
      return google::cloud::internal::InternalError(
          "Parallel upload file state's item is not a non-negative integer.",
          GCP_ERROR_INFO());
    }
    res.emplace_back(split_point.get<std::uint64_t>());
  }
  return res;
}

Status ValidateParallelFileUploadFileSize(std::uintmax_t file_size) {
  // ParallelUploadFileShard stores offsets and lengths as std::int64_t.
  if (file_size >
      static_cast<std::uintmax_t>((std::numeric_limits<std::int64_t>::max)())) {
    return google::cloud::internal::InternalError(
        "File size exceeds the maximum supported size (" +
            std::to_string(file_size) + ").",
        GCP_ERROR_INFO());
  }
  return Status{};
}

StatusOr<std::vector<std::uintmax_t>> ParseParallelFileUploadSplitPoints(
    std::string const& custom_data, std::uintmax_t file_size,
    std::size_t num_shards) {
  if (num_shards == 0) {
    return google::cloud::internal::InternalError(
        "Parallel upload file state has no shards.", GCP_ERROR_INFO());
  }
  StatusOr<std::vector<std::uintmax_t>> split_points =
      ParallelFileUploadSplitPointsFromString(custom_data);
  if (!split_points) return std::move(split_points).status();
  if (split_points->size() != num_shards - 1) {
    return google::cloud::internal::InternalError(
        "Parallel upload file state expected " +
            std::to_string(num_shards - 1) + " split points for " +
            std::to_string(num_shards) + " shards, got " +
            std::to_string(split_points->size()) + ".",
        GCP_ERROR_INFO());
  }
  // Require strictly increasing split points in (0, file_size) so shard
  // lengths cannot underflow when computing shard_end - offset.
  std::uintmax_t prev = 0;
  for (std::uintmax_t split_point : *split_points) {
    if (split_point <= prev || split_point >= file_size) {
      return google::cloud::internal::InternalError(
          "Parallel upload file state has invalid split point (" +
              std::to_string(split_point) + ") for file size " +
              std::to_string(file_size) + ".",
          GCP_ERROR_INFO());
    }
    prev = split_point;
  }
  return split_points;
}

ParallelUploadFileShard::~ParallelUploadFileShard() {
  // If the object wasn't moved-from (i.e. `state != nullptr`) and
  // `left_to_upload_ > 0` it means that the object is being destroyed without
  // actually uploading the file. We should make sure we don't create the
  // destination object and instead fail the whole operation.
  if (state_ != nullptr && left_to_upload_ > 0) {
    state_->Fail(google::cloud::internal::CancelledError(
        "Shard destroyed before calling "
        "ParallelUploadFileShard::Upload().",
        GCP_ERROR_INFO()));
    std::move(ostream_).Suspend();
  }
}

Status ParallelUploadFileShard::Upload() {
  std::vector<char> buf(upload_buffer_size_);

  auto fail = [this](Status status) {
    state_->Fail(status);
    std::move(ostream_).Suspend();
    left_to_upload_ = 0;
    return status;
  };
  auto const already_uploaded =
      static_cast<std::int64_t>(ostream_.next_expected_byte());
  if (already_uploaded > left_to_upload_) {
    return fail(google::cloud::internal::InternalError(
        "Corrupted upload state, uploaded " + std::to_string(already_uploaded) +
            " out of " + std::to_string(left_to_upload_),
        GCP_ERROR_INFO().WithMetadata("gl-cpp.parallel-upload.filename",
                                      file_name_)));
  }
  left_to_upload_ -= already_uploaded;
  offset_in_file_ += already_uploaded;
  std::ifstream istream(file_name_, std::ios::binary);
  if (!istream.good()) {
    return fail(google::cloud::internal::NotFoundError(
        "cannot open upload file source",
        GCP_ERROR_INFO().WithMetadata("gl-cpp.parallel-upload.filename",
                                      file_name_)));
  }

  istream.seekg(offset_in_file_);
  if (!istream.good()) {
    return fail(google::cloud::internal::InternalError(
        "file changed size during upload?",
        GCP_ERROR_INFO().WithMetadata("gl-cpp.parallel-upload.filename",
                                      file_name_)));
  }
  while (left_to_upload_ > 0) {
    auto const to_copy = static_cast<std::streamsize>(
        std::min<std::int64_t>(left_to_upload_, upload_buffer_size_));
    istream.read(buf.data(), to_copy);
    if (!istream.good()) {
      return fail(google::cloud::internal::InternalError(
          "cannot read from file source",
          GCP_ERROR_INFO().WithMetadata("gl-cpp.parallel-upload.filename",
                                        file_name_)));
    }
    ostream_.write(buf.data(), to_copy);
    if (!ostream_.good()) {
      return google::cloud::internal::InternalError(
          "Writing to output stream failed, look into whole parallel "
          "upload status for more information",
          GCP_ERROR_INFO().WithMetadata("gl-cpp.parallel-upload.filename",
                                        file_name_));
    }
    left_to_upload_ -= to_copy;
  }
  ostream_.Close();
  if (ostream_.metadata()) {
    return Status();
  }
  return ostream_.metadata().status();
}

StatusOr<std::pair<std::string, std::int64_t>> ParseResumableSessionId(
    std::string const& session_id) {
  auto starts_with = [](std::string const& s, std::string const& prefix) {
    return s.substr(0, prefix.size()) == prefix;
  };
  auto invalid = google::cloud::internal::InternalError(
      "Not a valid parallel upload session ID", GCP_ERROR_INFO());

  auto const prefix = ResumableParallelUploadState::session_id_prefix();
  if (!starts_with(session_id, prefix)) {
    return invalid;
  }
  std::string const object_and_gen = session_id.substr(prefix.size());
  auto sep_pos = object_and_gen.find(':');
  if (sep_pos == std::string::npos) {
    return invalid;
  }
  std::string const object = object_and_gen.substr(0, sep_pos);
  std::string const generation_str = object_and_gen.substr(sep_pos + 1);

  char* endptr;
  std::int64_t const generation =
      std::strtoll(generation_str.c_str(), &endptr, 10);
  if (generation_str.c_str() == endptr || *endptr != '\0') {
    return invalid;
  }
  return std::make_pair(object, generation);
}

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google
