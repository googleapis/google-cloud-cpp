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

#include "google/cloud/storage/internal/bucket_metadata_parser.h"
#include "google/cloud/storage/internal/object_metadata_parser.h"
#include "google/cloud/storage/parallel_upload.h"
#include "google/cloud/storage/retry_policy.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/client_unit_test.h"
#include "google/cloud/storage/testing/mock_client.h"
#include "google/cloud/storage/testing/random_names.h"
#include "google/cloud/storage/testing/temp_file.h"
#include "google/cloud/testing_util/chrono_literals.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <cstdio>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <stack>
#include <string>
#include <utility>
#include <vector>
#ifdef __linux__
#include <sys/stat.h>
#include <unistd.h>
#endif  // __linux__

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {

using ::google::cloud::storage::testing::canonical_errors::PermanentError;
using ::google::cloud::testing_util::chrono_literals::operator""_ms;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::StatusIs;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::Not;
using ::testing::Property;
using ::testing::Return;

std::string const kBucketName = "test-bucket";
std::string const kDestObjectName = "final-object";
int const kDestGeneration = 123;
int const kUploadMarkerGeneration = 234;
int const kComposeMarkerGeneration = 345;
int const kPersistentStateGeneration = 456;
std::string const kPrefix = "some-prefix";
std::string const kPersistentStateName = kPrefix + ".upload_state";
std::string const kParallelResumableId =
    "ParUpl:" + kPersistentStateName + ":" +
    std::to_string(kPersistentStateGeneration);
std::string const kIndividualSessionId = "some_session_id";

std::string ObjectId(std::string const& bucket, std::string const& object,
                     int generation) {
  return bucket + "/" + object + "/" + std::to_string(generation);
}

ObjectMetadata MockObject(std::string const& object_name, int generation) {
  auto metadata = internal::ObjectMetadataParser::FromJson(nlohmann::json{
      {"contentDisposition", "a-disposition"},
      {"contentLanguage", "a-language"},
      {"contentType", "application/octet-stream"},
      {"crc32c", "d1e2f3"},
      {"etag", "XYZ="},
      {"kind", "storage#object"},
      {"md5Hash", "xa1b2c3=="},
      {"mediaLink", "https://storage.googleapis.com/download/storage/v1/b/" +
                        kBucketName + "/o/" + object_name + "?generation=" +
                        std::to_string(generation) + "&alt=media"},
      {"metageneration", 4},
      {"selfLink", "https://storage.googleapis.com/storage/v1/b/" +
                       kBucketName + "/o/" + object_name},
      {"size", 1024},
      {"storageClass", "STANDARD"},
      {"timeCreated", "2018-05-19T19:31:14Z"},
      {"timeDeleted", "2018-05-19T19:32:24Z"},
      {"timeStorageClassUpdated", "2018-05-19T19:31:34Z"},
      {"updated", "2018-05-19T19:31:24Z"},
      {"bucket", kBucketName},
      {"generation", generation},
      {"id", ObjectId(kBucketName, object_name, generation)},
      {"name", object_name}});
  EXPECT_STATUS_OK(metadata);
  return *metadata;
}

class ExpectedDeletions {
 public:
  explicit ExpectedDeletions(
      std::map<std::pair<std::string, std::int64_t>, Status> expectations)
      : deletions_(std::move(expectations)) {}

  ~ExpectedDeletions() {
    std::lock_guard<std::mutex> lk(mu_);
    std::stringstream unsatisfied_stream;
    for (auto const& kv : deletions_) {
      unsatisfied_stream << " object_name=" << kv.first.first
                         << " gen=" << kv.first.second;
    }
    EXPECT_TRUE(deletions_.empty())
        << "Some expected deletions were not performed:"
        << unsatisfied_stream.str();
  }

  StatusOr<internal::EmptyResponse> operator()(
      internal::DeleteObjectRequest const& r) {
    EXPECT_TRUE(r.HasOption<Generation>());
    auto generation = r.GetOption<Generation>().value_or(-1);
    auto status = RemoveExpectation(r.object_name(), generation);
    EXPECT_EQ(kBucketName, r.bucket_name());
    if (status.ok()) {
      return internal::EmptyResponse();
    }
    return status;
  };

 private:
  Status RemoveExpectation(std::string const& object_name,
                           std::int64_t generation) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = deletions_.find(std::make_pair(object_name, generation));
    EXPECT_TRUE(it != deletions_.end());
    if (it == deletions_.end()) {
      return Status(StatusCode::kFailedPrecondition,
                    "Unexpected deletion. object=" + object_name +
                        " generation=" + std::to_string(generation));
    }
    auto res = std::move(it->second);
    deletions_.erase(it);
    return res;
  }
  std::mutex mu_;
  std::map<std::pair<std::string, std::int64_t>, Status> deletions_;
};

class ParallelUploadTest
    : public ::google::cloud::storage::testing::ClientUnitTest {
 protected:
  std::string ExpectCreateSessionFailure(
      std::string const& object_name, Status status,
      std::optional<std::string> const& resumable_session_id =
          std::optional<std::string>()) {
    auto id = resumable_session_id.value_or(CreateSessionId());

    EXPECT_THAT(status, Not(IsOk()));
    EXPECT_CALL(*mock_, CreateResumableUpload(Property(
                            &ResumableUploadRequest::object_name, object_name)))
        .WillOnce(Return(std::move(status)))
        .RetiresOnSaturation();
    return id;
  }

  std::string ExpectCreateFailingSession(
      std::string const& object_name, Status status,
      std::optional<std::string> const& resumable_session_id =
          std::optional<std::string>()) {
    auto id = resumable_session_id.value_or(CreateSessionId());
    EXPECT_CALL(*mock_, CreateResumableUpload(Property(
                            &ResumableUploadRequest::object_name, object_name)))
        .WillOnce([=](internal::ResumableUploadRequest const& request) {
          EXPECT_EQ(kBucketName, request.bucket_name());

          return internal::CreateResumableUploadResponse{id};
        })
        .RetiresOnSaturation();
    EXPECT_CALL(*mock_, UploadChunk(Property(
                            &UploadChunkRequest::upload_session_url, id)))
        .WillRepeatedly(Return(std::move(status)));
    return id;
  }

  std::string ExpectCreateSession(
      std::string const& object_name, int generation,
      std::optional<std::string> const& expected_content = std::nullopt) {
    auto id = CreateSessionId();
    EXPECT_CALL(*mock_, CreateResumableUpload(Property(
                            &ResumableUploadRequest::object_name, object_name)))
        .WillOnce([=](internal::ResumableUploadRequest const& request) {
          EXPECT_EQ(kBucketName, request.bucket_name());

          return internal::CreateResumableUploadResponse{id};
        })
        .RetiresOnSaturation();
    EXPECT_CALL(*mock_, UploadChunk(Property(
                            &UploadChunkRequest::upload_session_url, id)))
        .WillOnce([=](UploadChunkRequest const& r) {
          if (expected_content) {
            EXPECT_THAT(r.payload(),
                        ElementsAre(ConstBuffer(*expected_content)));
          }
          return QueryResumableUploadResponse{
              r.offset() + r.payload_size(),
              MockObject(object_name, generation)};
        });
    return id;
  }

  std::string ExpectResumeSession(
      std::string const& object_name, int generation, std::string id,
      std::optional<std::uint64_t> const& committed_size = std::nullopt,
      std::optional<std::string> const& expected_content = std::nullopt) {
    EXPECT_CALL(*mock_,
                QueryResumableUpload(Property(
                    &QueryResumableUploadRequest::upload_session_url, id)))
        .WillOnce([=](internal::QueryResumableUploadRequest const&) {
          return internal::QueryResumableUploadResponse{committed_size,
                                                        std::nullopt};
        })
        .RetiresOnSaturation();

    EXPECT_CALL(*mock_, UploadChunk(Property(
                            &UploadChunkRequest::upload_session_url, id)))
        .WillOnce([=](UploadChunkRequest const& r) {
          if (expected_content) {
            EXPECT_THAT(r.payload(),
                        ElementsAre(ConstBuffer(*expected_content)));
          }
          return QueryResumableUploadResponse{
              r.offset() + r.payload_size(),
              MockObject(object_name, generation)};
        });

    return id;
  }

  std::string ExpectResumeSessionFailure(std::string const&, Status status,
                                         std::string id) {
    EXPECT_THAT(status, Not(IsOk()));
    EXPECT_CALL(*mock_,
                QueryResumableUpload(Property(
                    &QueryResumableUploadRequest::upload_session_url, id)))
        .WillOnce(Return(std::move(status)))
        .RetiresOnSaturation();
    return id;
  }

  std::string ExpectCreateSessionToSuspend(std::string const& object_name) {
    auto id = CreateSessionId();
    EXPECT_CALL(*mock_, CreateResumableUpload(Property(
                            &ResumableUploadRequest::object_name, object_name)))
        .WillOnce([=](internal::ResumableUploadRequest const& request) {
          EXPECT_EQ(kBucketName, request.bucket_name());

          return internal::CreateResumableUploadResponse{id};
        })
        .RetiresOnSaturation();
    return id;
  }

  std::string ExpectResumeSessionToSuspend(
      std::string const&, std::string id,
      std::optional<std::uint64_t> committed_size) {
    EXPECT_CALL(*mock_,
                QueryResumableUpload(Property(
                    &QueryResumableUploadRequest::upload_session_url, id)))
        .WillOnce([=](internal::QueryResumableUploadRequest const&) {
          return internal::QueryResumableUploadResponse{committed_size,
                                                        std::nullopt};
        })
        .RetiresOnSaturation();

    return id;
  }

 private:
  static std::string CreateSessionId() {
    static int id = 0;
    return "fake-session-id-" + std::to_string(id++);
  }
};

auto create_composition_check =
    [](std::vector<std::pair<std::string, int>> source_objects,
       std::string const& dest_obj, StatusOr<ObjectMetadata> const& res,
       std::optional<std::int64_t> const& expected_if_gen_match =
           std::optional<std::int64_t>()) {
      nlohmann::json json_source_objects;
      for (auto& obj : source_objects) {
        json_source_objects.emplace_back(nlohmann::json{
            {"name", std::move(obj.first)}, {"generation", obj.second}});
      }

      nlohmann::json expected_payload = {
          {"kind", "storage#composeRequest"},
          {"sourceObjects", json_source_objects}};
      return [dest_obj, res, expected_payload,
              expected_if_gen_match](internal::ComposeObjectRequest const& r) {
        EXPECT_EQ(kBucketName, r.bucket_name());
        EXPECT_EQ(dest_obj, r.object_name());
        auto actual_payload = nlohmann::json::parse(r.JsonPayload());
        EXPECT_EQ(expected_payload, actual_payload);
        if (expected_if_gen_match) {
          EXPECT_TRUE(r.HasOption<IfGenerationMatch>());
          auto if_gen_match = r.GetOption<IfGenerationMatch>();
          EXPECT_EQ(*expected_if_gen_match, if_gen_match.value());
        }
        return res;
      };
    };

template <typename T>
bool Unsatisfied(future<T> const& fut) {
  return std::future_status::timeout == fut.wait_for(1_ms);
}

auto expect_deletion = [](std::string const& name, int generation) {
  return [name, generation](internal::DeleteObjectRequest const& r) {
    EXPECT_EQ(kBucketName, r.bucket_name());
    EXPECT_EQ(name, r.object_name());
    EXPECT_EQ(generation, r.GetOption<Generation>().value_or(-1));
    return make_status_or(internal::EmptyResponse{});
  };
};

auto expect_new_object = [](std::string const& object_name, int generation) {
  return [object_name,
          generation](internal::InsertObjectMediaRequest const& request) {
    EXPECT_EQ(kBucketName, request.bucket_name());
    EXPECT_EQ(object_name, request.object_name());
    EXPECT_EQ("", request.payload());
    return make_status_or(MockObject(object_name, generation));
  };
};

auto expect_persistent_state = [](std::string const& state_name, int generation,
                                  nlohmann::json const& state) {
  return [state_name, generation,
          state](internal::InsertObjectMediaRequest const& request) {
    EXPECT_EQ(kBucketName, request.bucket_name());
    EXPECT_EQ(state_name, request.object_name());
    EXPECT_EQ(state.dump(), request.payload());
    return make_status_or(MockObject(state_name, generation));
  };
};

auto create_state_read_expectation = [](std::string const& state_object,
                                        std::int64_t generation,
                                        nlohmann::json const& state) {
  return [state_object, generation, state](ReadObjectRangeRequest const& req) {
    EXPECT_EQ(state_object, req.object_name());
    EXPECT_TRUE(req.HasOption<IfGenerationMatch>());
    auto if_gen_match = req.GetOption<IfGenerationMatch>();
    EXPECT_EQ(generation, if_gen_match.value());
    auto res = std::make_unique<testing::MockObjectReadSource>();
    EXPECT_CALL(*res, Read)
        .WillOnce([state](char* buf, std::size_t n) {
          auto state_str = state.dump();
          EXPECT_GE(n, state_str.size());
          memcpy(buf, state_str.c_str(), state_str.size());
          return ReadSourceResult{static_cast<std::size_t>(state_str.size()),
                                  HttpResponse{200, "", {}}};
        })
        .WillOnce(Return(ReadSourceResult{0, HttpResponse{200, "", {}}}));
    EXPECT_CALL(*res, IsOpen()).WillRepeatedly(Return(true));
    EXPECT_CALL(*res, Close())
        .WillRepeatedly(Return(HttpResponse{200, "", {}}));
    return StatusOr<std::unique_ptr<ObjectReadSource>>(std::move(res));
  };
};

TEST_F(ParallelUploadTest, Success) {
  int const num_shards = 3;
  // The expectations need to be reversed.
  ExpectCreateSession(kPrefix + ".upload_shard_2", 333);
  ExpectCreateSession(kPrefix + ".upload_shard_1", 222);
  ExpectCreateSession(kPrefix + ".upload_shard_0", 111);

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_new_object(kPrefix, kUploadMarkerGeneration))
      .WillOnce(expect_new_object(kPrefix + ".compose_many",
                                  kComposeMarkerGeneration));
  EXPECT_CALL(*mock_, ComposeObject)
      .WillOnce(create_composition_check(
          {{kPrefix + ".upload_shard_0", 111},
           {kPrefix + ".upload_shard_1", 222},
           {kPrefix + ".upload_shard_2", 333}},
          kDestObjectName, MockObject(kDestObjectName, kDestGeneration)));

  ExpectedDeletions deletions({{{kPrefix + ".upload_shard_0", 111}, Status()},
                               {{kPrefix + ".upload_shard_1", 222}, Status()},
                               {{kPrefix + ".upload_shard_2", 333}, Status()}});
  EXPECT_CALL(*mock_, DeleteObject)
      .WillOnce(
          expect_deletion(kPrefix + ".compose_many", kComposeMarkerGeneration))
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce(expect_deletion(kPrefix, kUploadMarkerGeneration));

  auto client = ClientForMock();
  auto state = PrepareParallelUpload(client, kBucketName, kDestObjectName,
                                     num_shards, kPrefix);
  ASSERT_STATUS_OK(state);
  auto res_future = state->WaitForCompletion();
  EXPECT_TRUE(Unsatisfied(res_future));

  auto cleanup_too_early = state->EagerCleanup();
  EXPECT_THAT(cleanup_too_early, StatusIs(StatusCode::kFailedPrecondition,
                                          HasSubstr("still in progress")));

  state->shards().clear();
  auto res = res_future.get();
  ASSERT_STATUS_OK(res);

  ASSERT_STATUS_OK(state->EagerCleanup());
  ASSERT_STATUS_OK(state->EagerCleanup());
}

TEST_F(ParallelUploadTest, OneStreamFailsUponCreation) {
  int const num_shards = 3;
  // The expectations need to be reversed.
  ExpectCreateSessionFailure(kPrefix + ".upload_shard_1", PermanentError());
  ExpectCreateSession(kPrefix + ".upload_shard_0", 111);

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_new_object(kPrefix, kUploadMarkerGeneration));

  ExpectedDeletions deletions({{{kPrefix + ".upload_shard_0", 111}, Status()}});
  EXPECT_CALL(*mock_, DeleteObject)
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce(expect_deletion(kPrefix, kUploadMarkerGeneration));

  auto client = ClientForMock();
  auto state = PrepareParallelUpload(client, kBucketName, kDestObjectName,
                                     num_shards, kPrefix);
  EXPECT_THAT(state, StatusIs(PermanentError().code()));
}

TEST_F(ParallelUploadTest, CleanupFailsEager) {
  int const num_shards = 1;
  ExpectCreateSession(kPrefix + ".upload_shard_0", 111);

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_new_object(kPrefix, kUploadMarkerGeneration))
      .WillOnce(expect_new_object(kPrefix + ".compose_many",
                                  kComposeMarkerGeneration));

  EXPECT_CALL(*mock_, ComposeObject)
      .WillOnce(create_composition_check(
          {{kPrefix + ".upload_shard_0", 111}}, kDestObjectName,
          MockObject(kDestObjectName, kDestGeneration)));

  ExpectedDeletions deletions(
      {{{kPrefix + ".upload_shard_0", 111}, PermanentError()}});
  EXPECT_CALL(*mock_, DeleteObject)
      .WillOnce(
          expect_deletion(kPrefix + ".compose_many", kComposeMarkerGeneration))
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      });

  auto client = ClientForMock();
  auto state = PrepareParallelUpload(client, kBucketName, kDestObjectName,
                                     num_shards, kPrefix);
  ASSERT_STATUS_OK(state);

  auto cleanup_too_early = state->EagerCleanup();
  EXPECT_THAT(cleanup_too_early, StatusIs(StatusCode::kFailedPrecondition,
                                          HasSubstr("still in progress")));

  state->shards().clear();
  auto res = state->WaitForCompletion().get();
  ASSERT_STATUS_OK(res);

  auto cleanup_status = state->EagerCleanup();
  EXPECT_THAT(cleanup_status, StatusIs(PermanentError().code()));
  EXPECT_EQ(cleanup_status, state->EagerCleanup());
  EXPECT_EQ(cleanup_status, state->EagerCleanup());
}

TEST_F(ParallelUploadTest, CleanupFailsInDtor) {
  int const num_shards = 1;
  ExpectCreateSession(kPrefix + ".upload_shard_0", 111);

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_new_object(kPrefix, kUploadMarkerGeneration))
      .WillOnce(expect_new_object(kPrefix + ".compose_many",
                                  kComposeMarkerGeneration));

  EXPECT_CALL(*mock_, ComposeObject)
      .WillOnce(create_composition_check(
          {{kPrefix + ".upload_shard_0", 111}}, kDestObjectName,
          MockObject(kDestObjectName, kDestGeneration)));

  ExpectedDeletions deletions(
      {{{kPrefix + ".upload_shard_0", 111}, PermanentError()}});
  EXPECT_CALL(*mock_, DeleteObject)
      .WillOnce(
          expect_deletion(kPrefix + ".compose_many", kComposeMarkerGeneration))
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      });

  auto client = ClientForMock();
  auto state = PrepareParallelUpload(client, kBucketName, kDestObjectName,
                                     num_shards, kPrefix);
  ASSERT_STATUS_OK(state);
}

TEST_F(ParallelUploadTest, BrokenStream) {
  int const num_shards = 3;
  // The expectations need to be reversed.
  ExpectCreateSession(kPrefix + ".upload_shard_2", 333);
  ExpectCreateFailingSession(kPrefix + ".upload_shard_1", PermanentError());
  ExpectCreateSession(kPrefix + ".upload_shard_0", 111);

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_new_object(kPrefix, kUploadMarkerGeneration));

  ExpectedDeletions deletions({{{kPrefix + ".upload_shard_0", 111}, Status()},
                               {{kPrefix + ".upload_shard_2", 333}, Status()}});
  EXPECT_CALL(*mock_, DeleteObject)
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce(expect_deletion(kPrefix, kUploadMarkerGeneration));

  auto client = ClientForMock();
  auto state = PrepareParallelUpload(client, kBucketName, kDestObjectName,
                                     num_shards, kPrefix);
  ASSERT_STATUS_OK(state);

  state->shards().clear();
  auto res = state->WaitForCompletion().get();
  EXPECT_THAT(res, StatusIs(PermanentError().code()));
}

TEST(FirstOccurrenceTest, Basic) {
  EXPECT_EQ(std::optional<std::string>(),
            ExtractFirstOccurrenceOfType<std::string>(std::tuple<>()));
  EXPECT_EQ(std::optional<std::string>(),
            ExtractFirstOccurrenceOfType<std::string>(std::make_tuple(5, 5.5)));
  EXPECT_EQ(std::optional<std::string>("foo"),
            ExtractFirstOccurrenceOfType<std::string>(
                std::make_tuple(std::string("foo"), std::string("bar"))));
  EXPECT_EQ(std::optional<std::string>("foo"),
            ExtractFirstOccurrenceOfType<std::string>(
                std::make_tuple(5, 6, std::string("foo"), std::string("bar"))));
}

TEST_F(ParallelUploadTest, FileSuccessWithMaxStreamsNotReached) {
  // The expectations need to be reversed.
  ExpectCreateSession(kPrefix + ".upload_shard_2", 333, "c");
  ExpectCreateSession(kPrefix + ".upload_shard_1", 222, "b");
  ExpectCreateSession(kPrefix + ".upload_shard_0", 111, "a");

  testing::TempFile temp_file("abc");

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_new_object(kPrefix, kUploadMarkerGeneration))
      .WillOnce(expect_new_object(kPrefix + ".compose_many",
                                  kComposeMarkerGeneration));
  EXPECT_CALL(*mock_, ComposeObject)
      .WillOnce(create_composition_check(
          {{kPrefix + ".upload_shard_0", 111},
           {kPrefix + ".upload_shard_1", 222},
           {kPrefix + ".upload_shard_2", 333}},
          kDestObjectName, MockObject(kDestObjectName, kDestGeneration)));

  ExpectedDeletions deletions({{{kPrefix + ".upload_shard_0", 111}, Status()},
                               {{kPrefix + ".upload_shard_1", 222}, Status()},
                               {{kPrefix + ".upload_shard_2", 333}, Status()}});
  EXPECT_CALL(*mock_, DeleteObject)
      .WillOnce(
          expect_deletion(kPrefix + ".compose_many", kComposeMarkerGeneration))
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce(expect_deletion(kPrefix, kUploadMarkerGeneration));

  auto client = ClientForMock();
  auto uploaders = CreateParallelUploadShards::Create(
      client, temp_file.name(), kBucketName, kDestObjectName, kPrefix,
      MinStreamSize(1));
  ASSERT_STATUS_OK(uploaders);

  ASSERT_EQ(3U, uploaders->size());

  auto res_future = (*uploaders)[0].WaitForCompletion();
  EXPECT_TRUE(Unsatisfied(res_future));

  for (auto& shard : *uploaders) {
    EXPECT_STATUS_OK(shard.Upload());
  }
  auto res = res_future.get();
  ASSERT_STATUS_OK(res);
  EXPECT_EQ(kDestObjectName, res->name());
  EXPECT_EQ(kBucketName, res->bucket());
}

TEST_F(ParallelUploadTest, FileSuccessWithMaxStreamsReached) {
  // The expectations need to be reversed.
  ExpectCreateSession(kPrefix + ".upload_shard_1", 222, "c");
  ExpectCreateSession(kPrefix + ".upload_shard_0", 111, "ab");

  testing::TempFile temp_file("abc");

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_new_object(kPrefix, kUploadMarkerGeneration))
      .WillOnce(expect_new_object(kPrefix + ".compose_many",
                                  kComposeMarkerGeneration));

  EXPECT_CALL(*mock_, ComposeObject)
      .WillOnce(create_composition_check(
          {{kPrefix + ".upload_shard_0", 111},
           {kPrefix + ".upload_shard_1", 222}},
          kDestObjectName, MockObject(kDestObjectName, kDestGeneration)));

  ExpectedDeletions deletions({{{kPrefix + ".upload_shard_0", 111}, Status()},
                               {{kPrefix + ".upload_shard_1", 222}, Status()}});
  EXPECT_CALL(*mock_, DeleteObject)
      .WillOnce(
          expect_deletion(kPrefix + ".compose_many", kComposeMarkerGeneration))
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce(expect_deletion(kPrefix, kUploadMarkerGeneration));

  auto client = ClientForMock();
  auto uploaders = CreateParallelUploadShards::Create(
      client, temp_file.name(), kBucketName, kDestObjectName, kPrefix,
      MinStreamSize(1), MaxStreams(2));
  ASSERT_STATUS_OK(uploaders);

  ASSERT_EQ(2U, uploaders->size());

  auto res_future = (*uploaders)[0].WaitForCompletion();
  EXPECT_TRUE(Unsatisfied(res_future));

  for (auto& shard : *uploaders) {
    EXPECT_STATUS_OK(shard.Upload());
  }
  auto res = res_future.get();
  ASSERT_STATUS_OK(res);
  EXPECT_EQ(kDestObjectName, res->name());
  EXPECT_EQ(kBucketName, res->bucket());
}

TEST_F(ParallelUploadTest, FileSuccessWithEmptyFile) {
  // The expectations need to be reversed.
  ExpectCreateSession(kPrefix + ".upload_shard_0", 111);

  testing::TempFile temp_file("");

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_new_object(kPrefix, kUploadMarkerGeneration))
      .WillOnce(expect_new_object(kPrefix + ".compose_many",
                                  kComposeMarkerGeneration));

  EXPECT_CALL(*mock_, ComposeObject)
      .WillOnce(create_composition_check(
          {{kPrefix + ".upload_shard_0", 111}}, kDestObjectName,
          MockObject(kDestObjectName, kDestGeneration)));

  ExpectedDeletions deletions({{{kPrefix + ".upload_shard_0", 111}, Status()}});
  EXPECT_CALL(*mock_, DeleteObject)
      .WillOnce(
          expect_deletion(kPrefix + ".compose_many", kComposeMarkerGeneration))
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce(expect_deletion(kPrefix, kUploadMarkerGeneration));

  auto client = ClientForMock();
  auto uploaders = CreateParallelUploadShards::Create(
      client, temp_file.name(), kBucketName, kDestObjectName, kPrefix,
      MinStreamSize(100), MaxStreams(200));
  ASSERT_STATUS_OK(uploaders);

  ASSERT_EQ(1U, uploaders->size());

  auto res_future = (*uploaders)[0].WaitForCompletion();
  EXPECT_TRUE(Unsatisfied(res_future));

  for (auto& shard : *uploaders) {
    EXPECT_STATUS_OK(shard.Upload());
  }
  auto res = res_future.get();
  ASSERT_STATUS_OK(res);
  EXPECT_EQ(kDestObjectName, res->name());
  EXPECT_EQ(kBucketName, res->bucket());
}

TEST_F(ParallelUploadTest, NonExistentFile) {
  // The expectations need to be reversed.
  auto client = ClientForMock();
  auto uploaders = CreateParallelUploadShards::Create(
      client, "nonexistent", kBucketName, kDestObjectName, kPrefix,
      MinStreamSize(100), MaxStreams(200));
  EXPECT_THAT(uploaders, StatusIs(StatusCode::kNotFound));
}

TEST_F(ParallelUploadTest, UnreadableFile) {
#ifdef __linux__
  // The expectations need to be reversed.
  testing::TempFile temp_file("whatever");
  ASSERT_EQ(0, ::chmod(temp_file.name().c_str(), 0));
  if (std::ifstream(temp_file.name()).good()) {
    // On some versions of the standard library it succeeds. We're trying to
    // test the scenario when it fails, so ignore this test otherwise.
    return;
  }
  ExpectCreateSessionToSuspend(kPrefix + ".upload_shard_0");
  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_new_object(kPrefix, kUploadMarkerGeneration));
  EXPECT_CALL(*mock_, DeleteObject)
      .WillOnce(expect_deletion(kPrefix, kUploadMarkerGeneration));
  auto client = ClientForMock();
  auto uploaders = CreateParallelUploadShards::Create(
      client, temp_file.name(), kBucketName, kDestObjectName, kPrefix,
      MinStreamSize(100), MaxStreams(200));
  ASSERT_STATUS_OK(uploaders);
  ASSERT_EQ(1U, uploaders->size());

  EXPECT_THAT((*uploaders)[0].Upload(), StatusIs(StatusCode::kNotFound));
  auto res = (*uploaders)[0].WaitForCompletion().get();
  EXPECT_THAT(res, StatusIs(StatusCode::kNotFound));
#endif  // __linux__
}

TEST_F(ParallelUploadTest, FileOneStreamFailsUponCreation) {
  // The expectations need to be reversed.
  ExpectCreateSessionFailure(kPrefix + ".upload_shard_1", PermanentError());
  ExpectCreateSession(kPrefix + ".upload_shard_0", 111);

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_new_object(kPrefix, kUploadMarkerGeneration));

  ExpectedDeletions deletions({{{kPrefix + ".upload_shard_0", 111}, Status()}});
  EXPECT_CALL(*mock_, DeleteObject)
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce(expect_deletion(kPrefix, kUploadMarkerGeneration));

  testing::TempFile temp_file("whatever");
  auto client = ClientForMock();
  auto uploaders = CreateParallelUploadShards::Create(
      client, temp_file.name(), kBucketName, kDestObjectName, kPrefix,
      MinStreamSize(1), MaxStreams(2));
  EXPECT_THAT(uploaders, StatusIs(PermanentError().code()));
}

TEST_F(ParallelUploadTest, FileBrokenStream) {
  // The expectations need to be reversed.
  ExpectCreateSession(kPrefix + ".upload_shard_2", 333);
  ExpectCreateFailingSession(kPrefix + ".upload_shard_1", PermanentError());
  ExpectCreateSession(kPrefix + ".upload_shard_0", 111);

  testing::TempFile temp_file("abc");

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_new_object(kPrefix, kUploadMarkerGeneration));

  ExpectedDeletions deletions({{{kPrefix + ".upload_shard_0", 111}, Status()},
                               {{kPrefix + ".upload_shard_2", 333}, Status()}});
  EXPECT_CALL(*mock_, DeleteObject)
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce(expect_deletion(kPrefix, kUploadMarkerGeneration));

  auto client = ClientForMock();
  auto uploaders = CreateParallelUploadShards::Create(
      client, temp_file.name(), kBucketName, kDestObjectName, kPrefix,
      MinStreamSize(1));
  ASSERT_STATUS_OK(uploaders);

  ASSERT_STATUS_OK((*uploaders)[0].Upload());
  EXPECT_THAT((*uploaders)[1].Upload(), StatusIs(PermanentError().code()));
  ASSERT_STATUS_OK((*uploaders)[2].Upload());

  auto res = (*uploaders)[0].WaitForCompletion().get();
  EXPECT_THAT(res, StatusIs(PermanentError().code()));
}

TEST_F(ParallelUploadTest, FileFailsToReadAfterCreation) {
#ifdef __linux__
  // The expectations need to be reversed.
  ExpectCreateSession(kPrefix + ".upload_shard_2", 333);
  ExpectCreateSessionToSuspend(kPrefix + ".upload_shard_1");
  ExpectCreateSession(kPrefix + ".upload_shard_0", 111);

  testing::TempFile temp_file("abc");

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_new_object(kPrefix, kUploadMarkerGeneration));

  ExpectedDeletions deletions({{{kPrefix + ".upload_shard_0", 111}, Status()},
                               {{kPrefix + ".upload_shard_2", 333}, Status()}});
  EXPECT_CALL(*mock_, DeleteObject)
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce(expect_deletion(kPrefix, kUploadMarkerGeneration));

  auto client = ClientForMock();
  auto uploaders = CreateParallelUploadShards::Create(
      client, temp_file.name(), kBucketName, kDestObjectName, kPrefix,
      MinStreamSize(1));
  ASSERT_STATUS_OK(uploaders);

  ASSERT_STATUS_OK((*uploaders)[0].Upload());

  ASSERT_EQ(0, ::truncate(temp_file.name().c_str(), 0));
  EXPECT_THAT((*uploaders)[1].Upload(), StatusIs(StatusCode::kInternal));
  std::ofstream f(temp_file.name(), std::ios::binary | std::ios::trunc);
  f.write("abc", 3);
  f.close();
  ASSERT_TRUE(f.good());

  ASSERT_STATUS_OK((*uploaders)[2].Upload());

  auto res = (*uploaders)[0].WaitForCompletion().get();
  EXPECT_THAT(res, StatusIs(StatusCode::kInternal));
#endif  // __linux__
}

TEST_F(ParallelUploadTest, ShardDestroyedTooEarly) {
  // The expectations need to be reversed.
  ExpectCreateSession(kPrefix + ".upload_shard_2", 333);
  ExpectCreateSessionToSuspend(kPrefix + ".upload_shard_1");
  ExpectCreateSession(kPrefix + ".upload_shard_0", 111);

  testing::TempFile temp_file("abc");

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_new_object(kPrefix, kUploadMarkerGeneration));

  ExpectedDeletions deletions({{{kPrefix + ".upload_shard_0", 111}, Status()},
                               {{kPrefix + ".upload_shard_2", 333}, Status()}});
  EXPECT_CALL(*mock_, DeleteObject)
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce(expect_deletion(kPrefix, kUploadMarkerGeneration));

  auto client = ClientForMock();
  auto uploaders = CreateParallelUploadShards::Create(
      client, temp_file.name(), kBucketName, kDestObjectName, kPrefix,
      MinStreamSize(1));
  ASSERT_STATUS_OK(uploaders);

  ASSERT_STATUS_OK((*uploaders)[0].Upload());
  ASSERT_STATUS_OK((*uploaders)[2].Upload());
  { auto to_destroy = std::move((*uploaders)[1]); }

  auto res = (*uploaders)[0].WaitForCompletion().get();
  EXPECT_THAT(res, StatusIs(StatusCode::kCancelled));
}

TEST_F(ParallelUploadTest, FileSuccessBasic) {
  // The expectations need to be reversed.
  ExpectCreateSession(kPrefix + ".upload_shard_2", 333, "c");
  ExpectCreateSession(kPrefix + ".upload_shard_1", 222, "b");
  ExpectCreateSession(kPrefix + ".upload_shard_0", 111, "a");

  testing::TempFile temp_file("abc");

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_new_object(kPrefix, kUploadMarkerGeneration))
      .WillOnce(expect_new_object(kPrefix + ".compose_many",
                                  kComposeMarkerGeneration));
  EXPECT_CALL(*mock_, ComposeObject)
      .WillOnce(create_composition_check(
          {{kPrefix + ".upload_shard_0", 111},
           {kPrefix + ".upload_shard_1", 222},
           {kPrefix + ".upload_shard_2", 333}},
          kDestObjectName, MockObject(kDestObjectName, kDestGeneration)));

  ExpectedDeletions deletions({{{kPrefix + ".upload_shard_0", 111}, Status()},
                               {{kPrefix + ".upload_shard_1", 222}, Status()},
                               {{kPrefix + ".upload_shard_2", 333}, Status()}});
  EXPECT_CALL(*mock_, DeleteObject)
      .WillOnce(
          expect_deletion(kPrefix + ".compose_many", kComposeMarkerGeneration))
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce(expect_deletion(kPrefix, kUploadMarkerGeneration));

  auto client = ClientForMock();
  auto res =
      ParallelUploadFile(client, temp_file.name(), kBucketName, kDestObjectName,
                         kPrefix, false, MinStreamSize(1));
  ASSERT_STATUS_OK(res);
  EXPECT_EQ(kDestObjectName, res->name());
  EXPECT_EQ(kBucketName, res->bucket());
}

TEST_F(ParallelUploadTest, UploadNonExistentFile) {
  auto client = ClientForMock();
  auto res =
      ParallelUploadFile(client, "nonexistent", kBucketName, kDestObjectName,
                         kPrefix, false, MinStreamSize(1));
  EXPECT_THAT(res, StatusIs(StatusCode::kNotFound));
}

TEST_F(ParallelUploadTest, CleanupFailureIsIgnored) {
  ExpectCreateSession(kPrefix + ".upload_shard_0", 111);

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_new_object(kPrefix, kUploadMarkerGeneration))
      .WillOnce(expect_new_object(kPrefix + ".compose_many",
                                  kComposeMarkerGeneration));

  EXPECT_CALL(*mock_, ComposeObject)
      .WillOnce(create_composition_check(
          {{kPrefix + ".upload_shard_0", 111}}, kDestObjectName,
          MockObject(kDestObjectName, kDestGeneration)));

  ExpectedDeletions deletions(
      {{{kPrefix + ".upload_shard_0", 111}, PermanentError()}});
  EXPECT_CALL(*mock_, DeleteObject)
      .WillOnce(
          expect_deletion(kPrefix + ".compose_many", kComposeMarkerGeneration))
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      });

  testing::TempFile temp_file("abc");

  auto client = ClientForMock();
  auto object_metadata = ParallelUploadFile(
      client, temp_file.name(), kBucketName, kDestObjectName, kPrefix, true);
  ASSERT_STATUS_OK(object_metadata);
}

TEST_F(ParallelUploadTest, CleanupFailureIsNotIgnored) {
  ExpectCreateSession(kPrefix + ".upload_shard_0", 111);

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_new_object(kPrefix, kUploadMarkerGeneration))
      .WillOnce(expect_new_object(kPrefix + ".compose_many",
                                  kComposeMarkerGeneration));

  EXPECT_CALL(*mock_, ComposeObject)
      .WillOnce(create_composition_check(
          {{kPrefix + ".upload_shard_0", 111}}, kDestObjectName,
          MockObject(kDestObjectName, kDestGeneration)));

  ExpectedDeletions deletions(
      {{{kPrefix + ".upload_shard_0", 111}, PermanentError()}});
  EXPECT_CALL(*mock_, DeleteObject)
      .WillOnce(
          expect_deletion(kPrefix + ".compose_many", kComposeMarkerGeneration))
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      });

  testing::TempFile temp_file("abc");

  auto client = ClientForMock();
  auto object_metadata = ParallelUploadFile(
      client, temp_file.name(), kBucketName, kDestObjectName, kPrefix, false);
  ASSERT_FALSE(object_metadata);
}

TEST(ParallelUploadPersistentState, NotJson) {
  auto res = ParallelUploadPersistentState::FromString("blah");
  EXPECT_THAT(res,
              StatusIs(StatusCode::kInternal, HasSubstr("not a valid JSON")));
}

TEST(ParallelUploadPersistentState, RootNotObject) {
  auto res = ParallelUploadPersistentState::FromString("\"blah\"");
  EXPECT_THAT(res,
              StatusIs(StatusCode::kInternal, HasSubstr("not a JSON object")));
}

TEST(ParallelUploadPersistentState, NoDestination) {
  auto res = ParallelUploadPersistentState::FromString(
      nlohmann::json{{"a", "b"}}.dump());
  EXPECT_THAT(res, StatusIs(StatusCode::kInternal,
                            HasSubstr("doesn't contain a 'destination'")));
}

TEST(ParallelUploadPersistentState, DestinationNotAString) {
  auto res = ParallelUploadPersistentState::FromString(
      nlohmann::json{{"destination", 2}}.dump());
  EXPECT_THAT(res, StatusIs(StatusCode::kInternal,
                            HasSubstr("'destination' is not a string")));
}

TEST(ParallelUploadPersistentState, NoGeneration) {
  auto res = ParallelUploadPersistentState::FromString(
      nlohmann::json{{"destination", "b"}}.dump());
  EXPECT_THAT(res,
              StatusIs(StatusCode::kInternal,
                       HasSubstr("doesn't contain a 'expected_generation'")));
}

TEST(ParallelUploadPersistentState, GenerationNotAString) {
  auto res = ParallelUploadPersistentState::FromString(nlohmann::json{
      {"destination", "dest"},
      {"expected_generation", "blah"}}.dump());
  EXPECT_THAT(res,
              StatusIs(StatusCode::kInternal,
                       HasSubstr("'expected_generation' is not a number")));
}

TEST(ParallelUploadPersistentState, CustomDataNotAString) {
  auto res = ParallelUploadPersistentState::FromString(nlohmann::json{
      {"destination", "dest"},
      {"expected_generation", 1},
      {"custom_data", 123}}.dump());
  EXPECT_THAT(res, StatusIs(StatusCode::kInternal,
                            HasSubstr("'custom_data' is not a string")));
}

TEST(ParallelUploadPersistentState, NoStreams) {
  auto res = ParallelUploadPersistentState::FromString(nlohmann::json{
      {"destination", "dest"}, {"expected_generation", 1}}.dump());
  EXPECT_THAT(res, StatusIs(StatusCode::kInternal,
                            HasSubstr("doesn't contain 'streams'")));
}

TEST(ParallelUploadPersistentState, StreamsNotArray) {
  auto res = ParallelUploadPersistentState::FromString(nlohmann::json{
      {"destination", "dest"},
      {"expected_generation", 1},
      {"streams", 5}}.dump());
  EXPECT_THAT(res,
              StatusIs(StatusCode::kInternal, HasSubstr("is not an array")));
}

TEST(ParallelUploadPersistentState, StreamNotObject) {
  auto res = ParallelUploadPersistentState::FromString(nlohmann::json{
      {"destination", "dest"},
      {"expected_generation", 1},
      {"streams", {5}}}.dump());
  EXPECT_THAT(res, StatusIs(StatusCode::kInternal,
                            HasSubstr("'stream' is not an object")));
}

TEST(ParallelUploadPersistentState, StreamHasNoName) {
  auto res = ParallelUploadPersistentState::FromString(nlohmann::json{
      {"destination", "dest"},
      {"expected_generation", 1},
      {"streams", {nlohmann::json::object()}}}.dump());
  EXPECT_THAT(res, StatusIs(StatusCode::kInternal,
                            HasSubstr("stream doesn't contain a 'name'")));
}

TEST(ParallelUploadPersistentState, StreamNameNotString) {
  auto res = ParallelUploadPersistentState::FromString(nlohmann::json{
      {"destination", "dest"},
      {"expected_generation", 1},
      {"streams", {{{"name", 1}}}}}.dump());
  EXPECT_THAT(res, StatusIs(StatusCode::kInternal,
                            HasSubstr("stream 'name' is not a string")));
}

TEST(ParallelUploadPersistentState, StreamHasNoSessionId) {
  auto res = ParallelUploadPersistentState::FromString(nlohmann::json{
      {"destination", "dest"},
      {"expected_generation", 1},
      {"streams", {{{"name", "abc"}}}}}.dump());
  EXPECT_THAT(
      res,
      StatusIs(StatusCode::kInternal,
               HasSubstr("stream doesn't contain a 'resumable_session_id'")));
}

TEST(ParallelUploadPersistentState, StreamSessionIdNotString) {
  auto res = ParallelUploadPersistentState::FromString(nlohmann::json{
      {"destination", "dest"},
      {"expected_generation", 1},
      {"streams",
       {{{"name", "abc"}, {"resumable_session_id", 123}}}}}.dump());
  EXPECT_THAT(res,
              StatusIs(StatusCode::kInternal,
                       HasSubstr("'resumable_session_id' is not a string")));
}

TEST(ParallelUploadPersistentState, StreamsEmpty) {
  auto res = ParallelUploadPersistentState::FromString(nlohmann::json{
      {"destination", "dest"},
      {"expected_generation", 1},
      {"streams", nlohmann::json::array()}}.dump());
  EXPECT_THAT(res, StatusIs(StatusCode::kInternal,
                            HasSubstr("doesn't contain any streams")));
}

TEST(ParseResumableSessionId, InvalidPrefix) {
  EXPECT_THAT(ParseResumableSessionId("blahblah"),
              StatusIs(StatusCode::kInternal));
  EXPECT_THAT(ParseResumableSessionId("b"), StatusIs(StatusCode::kInternal));
}

TEST(ParseResumableSessionId, NoSecondColon) {
  EXPECT_THAT(ParseResumableSessionId("ParUpl:"),
              StatusIs(StatusCode::kInternal));
  EXPECT_THAT(ParseResumableSessionId("ParUpl:blahblah"),
              StatusIs(StatusCode::kInternal));
}

TEST(ParseResumableSessionId, GenerationNotANumber) {
  EXPECT_THAT(ParseResumableSessionId("ParUpl:"),
              StatusIs(StatusCode::kInternal));
  EXPECT_THAT(ParseResumableSessionId("ParUpl:some_name:some_gen"),
              StatusIs(StatusCode::kInternal));
}

TEST(ParallelFileUploadSplitPointsToStringTest, Simple) {
  std::vector<std::uintmax_t> test_vec{1, 2};
  EXPECT_EQ("[1,2]", ParallelFileUploadSplitPointsToString(test_vec));
}

TEST(ParallelFileUploadSplitPointsFromStringTest, NotJson) {
  auto res = ParallelFileUploadSplitPointsFromString("blah");
  EXPECT_THAT(res,
              StatusIs(StatusCode::kInternal, HasSubstr("not a valid JSON")));
}

TEST(ParallelFileUploadSplitPointsFromStringTest, NotArray) {
  auto res = ParallelFileUploadSplitPointsFromString(
      nlohmann::json{{"a", "b"}, {"b", "c"}}.dump());
  EXPECT_THAT(res, StatusIs(StatusCode::kInternal, HasSubstr("not an array")));
}

TEST(ParallelFileUploadSplitPointsFromStringTest, NotNumber) {
  auto res =
      ParallelFileUploadSplitPointsFromString(nlohmann::json{1, "a", 2}.dump());
  EXPECT_THAT(res, StatusIs(StatusCode::kInternal, HasSubstr("not a number")));
}

struct InvalidSplitPointsStringCase {
  std::string name;
  std::string input;
};

class ParallelFileUploadSplitPointsFromStringInvalidTest
    : public ::testing::TestWithParam<InvalidSplitPointsStringCase> {};

TEST_P(ParallelFileUploadSplitPointsFromStringInvalidTest, RejectsInvalidItem) {
  StatusOr<std::vector<std::uintmax_t>> res =
      ParallelFileUploadSplitPointsFromString(GetParam().input);
  EXPECT_THAT(res, StatusIs(StatusCode::kInternal,
                            HasSubstr("not a non-negative integer")));
}

INSTANTIATE_TEST_SUITE_P(
    ParallelFileUploadSplitPointsFromString,
    ParallelFileUploadSplitPointsFromStringInvalidTest,
    ::testing::Values(InvalidSplitPointsStringCase{"Negative", "[-1]"},
                      InvalidSplitPointsStringCase{"Int64Min",
                                                   "[-9223372036854775808]"},
                      InvalidSplitPointsStringCase{"Float", "[1.5]"},
                      InvalidSplitPointsStringCase{"IntegralFloat", "[1.0]"},
                      InvalidSplitPointsStringCase{"OverflowUint64",
                                                   "[18446744073709551616]"}),
    [](::testing::TestParamInfo<InvalidSplitPointsStringCase> const& info) {
      return info.param.name;
    });

TEST(ParallelFileUploadSplitPointsFromStringTest, AcceptsUnsignedBoundaries) {
  StatusOr<std::vector<std::uintmax_t>> res =
      ParallelFileUploadSplitPointsFromString("[0,1,18446744073709551615]");
  EXPECT_THAT(res, IsOkAndHolds(ElementsAre(
                       0, 1, (std::numeric_limits<std::uint64_t>::max)())));
}

TEST(ValidateParallelFileUploadFileSizeTest, ChecksInt64MaxBoundary) {
  auto const max_supported =
      static_cast<std::uintmax_t>((std::numeric_limits<std::int64_t>::max)());
  EXPECT_THAT(ValidateParallelFileUploadFileSize(max_supported), IsOk());
  EXPECT_THAT(
      ValidateParallelFileUploadFileSize(max_supported + 1),
      StatusIs(StatusCode::kInternal,
               HasSubstr("File size exceeds the maximum supported size")));
}

TEST(ParseParallelFileUploadSplitPointsTest, RejectsZeroShards) {
  StatusOr<std::vector<std::uintmax_t>> res =
      ParseParallelFileUploadSplitPoints("[]", 9, 0);
  EXPECT_THAT(res, StatusIs(StatusCode::kInternal, HasSubstr("has no shards")));
}

TEST_F(ParallelUploadTest, ResumableSuccess) {
  int const num_shards = 3;
  // The expectations need to be reversed.
  auto const id_2 = ExpectCreateSession(kPrefix + ".upload_shard_2", 333);
  auto const id_1 = ExpectCreateSession(kPrefix + ".upload_shard_1", 222);
  auto const id_0 = ExpectCreateSession(kPrefix + ".upload_shard_0", 111);
  nlohmann::json expected_state{{"destination", "final-object"},
                                {"expected_generation", 0},
                                {"streams",
                                 {{{"name", "some-prefix.upload_shard_0"},
                                   {"resumable_session_id", id_0}},
                                  {{"name", "some-prefix.upload_shard_1"},
                                   {"resumable_session_id", id_1}},
                                  {{"name", "some-prefix.upload_shard_2"},
                                   {"resumable_session_id", id_2}}}}};

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_persistent_state(
          kPersistentStateName, kPersistentStateGeneration, expected_state))
      .WillOnce(expect_new_object(kPrefix + ".compose_many",
                                  kComposeMarkerGeneration));
  EXPECT_CALL(*mock_, GetObjectMetadata)
      .WillOnce(Return(Status(StatusCode::kNotFound, "")));
  EXPECT_CALL(*mock_, ComposeObject)
      .WillOnce(create_composition_check(
          {{kPrefix + ".upload_shard_0", 111},
           {kPrefix + ".upload_shard_1", 222},
           {kPrefix + ".upload_shard_2", 333}},
          kDestObjectName, MockObject(kDestObjectName, kDestGeneration)));

  ExpectedDeletions deletions({{{kPrefix + ".upload_shard_0", 111}, Status()},
                               {{kPrefix + ".upload_shard_1", 222}, Status()},
                               {{kPrefix + ".upload_shard_2", 333}, Status()}});
  EXPECT_CALL(*mock_, DeleteObject)
      .WillOnce(
          expect_deletion(kPrefix + ".compose_many", kComposeMarkerGeneration))
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce(
          expect_deletion(kPersistentStateName, kPersistentStateGeneration));

  auto client = ClientForMock();
  auto state =
      PrepareParallelUpload(client, kBucketName, kDestObjectName, num_shards,
                            kPrefix, UseResumableUploadSession(""));
  ASSERT_STATUS_OK(state);
  auto res_future = state->WaitForCompletion();
  EXPECT_TRUE(Unsatisfied(res_future));

  auto cleanup_too_early = state->EagerCleanup();
  EXPECT_THAT(cleanup_too_early, StatusIs(StatusCode::kFailedPrecondition,
                                          HasSubstr("still in progress")));

  state->shards().clear();
  auto res = res_future.get();
  ASSERT_STATUS_OK(res);

  ASSERT_STATUS_OK(state->EagerCleanup());
  ASSERT_STATUS_OK(state->EagerCleanup());
}

TEST_F(ParallelUploadTest, Suspend) {
  int const num_shards = 3;
  // The expectations need to be reversed.
  auto const id_2 = ExpectCreateSessionToSuspend(kPrefix + ".upload_shard_2");
  auto const id_1 = ExpectCreateSession(kPrefix + ".upload_shard_1", 222);
  auto const id_0 = ExpectCreateSession(kPrefix + ".upload_shard_0", 111);
  nlohmann::json expected_state{{"destination", "final-object"},
                                {"expected_generation", 0},
                                {"streams",
                                 {
                                     {{"name", "some-prefix.upload_shard_0"},
                                      {"resumable_session_id", id_0}},
                                     {{"name", "some-prefix.upload_shard_1"},
                                      {"resumable_session_id", id_1}},
                                     {{"name", "some-prefix.upload_shard_2"},
                                      {"resumable_session_id", id_2}},
                                 }}};

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_persistent_state(
          kPersistentStateName, kPersistentStateGeneration, expected_state));
  EXPECT_CALL(*mock_, GetObjectMetadata)
      .WillOnce(Return(Status(StatusCode::kNotFound, "")));

  auto client = ClientForMock();
  auto state =
      PrepareParallelUpload(client, kBucketName, kDestObjectName, num_shards,
                            kPrefix, UseResumableUploadSession(""));
  ASSERT_STATUS_OK(state);
  EXPECT_EQ(kParallelResumableId, state->resumable_session_id());
  auto res_future = state->WaitForCompletion();
  EXPECT_TRUE(Unsatisfied(res_future));

  auto cleanup_too_early = state->EagerCleanup();
  EXPECT_THAT(cleanup_too_early, StatusIs(StatusCode::kFailedPrecondition,
                                          HasSubstr("still in progress")));

  std::move(state->shards()[2]).Suspend();
  state->shards().clear();
  auto res = res_future.get();
  EXPECT_THAT(res, StatusIs(StatusCode::kCancelled));
}

TEST_F(ParallelUploadTest, Resume) {
  int const num_shards = 3;
  // The expectations need to be reversed.
  auto const id_2 =
      ExpectResumeSession(kPrefix + ".upload_shard_2", 333, "session-id-2");
  auto const id_1 =
      ExpectResumeSession(kPrefix + ".upload_shard_1", 222, "session-id-1");
  auto const id_0 =
      ExpectResumeSession(kPrefix + ".upload_shard_0", 111, "session-id-0");
  nlohmann::json state_json{{"destination", "final-object"},
                            {"expected_generation", 0},
                            {"streams",
                             {
                                 {{"name", "some-prefix.upload_shard_0"},
                                  {"resumable_session_id", id_0}},
                                 {{"name", "some-prefix.upload_shard_1"},
                                  {"resumable_session_id", id_1}},
                                 {{"name", "some-prefix.upload_shard_2"},
                                  {"resumable_session_id", id_2}},
                             }}};

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_new_object(kPrefix + ".compose_many",
                                  kComposeMarkerGeneration));
  EXPECT_CALL(*mock_, ComposeObject)
      .WillOnce(create_composition_check(
          {{kPrefix + ".upload_shard_0", 111},
           {kPrefix + ".upload_shard_1", 222},
           {kPrefix + ".upload_shard_2", 333}},
          kDestObjectName, MockObject(kDestObjectName, kDestGeneration)));
  EXPECT_CALL(*mock_, ReadObject)
      .WillOnce(create_state_read_expectation(
          kPersistentStateName, kPersistentStateGeneration, state_json));

  ExpectedDeletions deletions({{{kPrefix + ".upload_shard_0", 111}, Status()},
                               {{kPrefix + ".upload_shard_1", 222}, Status()},
                               {{kPrefix + ".upload_shard_2", 333}, Status()}});
  EXPECT_CALL(*mock_, DeleteObject)
      .WillOnce(
          expect_deletion(kPrefix + ".compose_many", kComposeMarkerGeneration))
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce(
          expect_deletion(kPersistentStateName, kPersistentStateGeneration));

  auto client = ClientForMock();
  auto state = PrepareParallelUpload(
      client, kBucketName, kDestObjectName, num_shards, kPrefix,
      UseResumableUploadSession(kParallelResumableId));
  ASSERT_STATUS_OK(state);
  auto res_future = state->WaitForCompletion();
  EXPECT_TRUE(Unsatisfied(res_future));

  auto cleanup_too_early = state->EagerCleanup();
  EXPECT_THAT(cleanup_too_early, StatusIs(StatusCode::kFailedPrecondition,
                                          HasSubstr("still in progress")));

  state->shards().clear();
  auto res = res_future.get();
  ASSERT_STATUS_OK(res);

  ASSERT_STATUS_OK(state->EagerCleanup());
  ASSERT_STATUS_OK(state->EagerCleanup());
}

TEST_F(ParallelUploadTest, ResumableOneStreamFailsUponCreation) {
  int const num_shards = 3;
  // The expectations need to be reversed.
  ExpectCreateSessionFailure(kPrefix + ".upload_shard_1", PermanentError());
  ExpectCreateSession(kPrefix + ".upload_shard_0", 111);

  EXPECT_CALL(*mock_, GetObjectMetadata)
      .WillOnce(Return(Status(StatusCode::kNotFound, "")));

  auto client = ClientForMock();
  auto state =
      PrepareParallelUpload(client, kBucketName, kDestObjectName, num_shards,
                            kPrefix, UseResumableUploadSession(""));
  EXPECT_THAT(state, StatusIs(PermanentError().code()));
}

TEST_F(ParallelUploadTest, BrokenResumableStream) {
  int const num_shards = 3;
  // The expectations need to be reversed.
  auto const id_2 = ExpectCreateSession(kPrefix + ".upload_shard_2", 333);
  auto const id_1 =
      ExpectCreateFailingSession(kPrefix + ".upload_shard_1", PermanentError());
  auto const id_0 = ExpectCreateSession(kPrefix + ".upload_shard_0", 111);

  nlohmann::json expected_state{{"destination", "final-object"},
                                {"expected_generation", 0},
                                {"streams",
                                 {
                                     {{"name", "some-prefix.upload_shard_0"},
                                      {"resumable_session_id", id_0}},
                                     {{"name", "some-prefix.upload_shard_1"},
                                      {"resumable_session_id", id_1}},
                                     {{"name", "some-prefix.upload_shard_2"},
                                      {"resumable_session_id", id_2}},
                                 }}};

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_persistent_state(
          kPersistentStateName, kPersistentStateGeneration, expected_state));
  EXPECT_CALL(*mock_, GetObjectMetadata)
      .WillOnce(Return(Status(StatusCode::kNotFound, "")));

  auto client = ClientForMock();
  auto state =
      PrepareParallelUpload(client, kBucketName, kDestObjectName, num_shards,
                            kPrefix, UseResumableUploadSession(""));
  ASSERT_STATUS_OK(state);

  state->shards().clear();
  auto res = state->WaitForCompletion().get();
  EXPECT_THAT(res, StatusIs(PermanentError().code()));
}

TEST_F(ParallelUploadTest, ResumableSuccessDestinationExists) {
  int const num_shards = 1;
  // The expectations need to be reversed.
  auto const id_0 = ExpectCreateSession(kPrefix + ".upload_shard_0", 111);
  nlohmann::json expected_state{{"destination", "final-object"},
                                {"expected_generation", 42},
                                {"streams",
                                 {
                                     {{"name", "some-prefix.upload_shard_0"},
                                      {"resumable_session_id", id_0}},
                                 }}};

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_persistent_state(
          kPersistentStateName, kPersistentStateGeneration, expected_state))
      .WillOnce(expect_new_object(kPrefix + ".compose_many",
                                  kComposeMarkerGeneration));
  EXPECT_CALL(*mock_, GetObjectMetadata)
      .WillOnce(Return(MockObject(kDestObjectName, 42)));
  EXPECT_CALL(*mock_, ComposeObject)
      .WillOnce(create_composition_check(
          {{kPrefix + ".upload_shard_0", 111}}, kDestObjectName,
          MockObject(kDestObjectName, kDestGeneration), 42));

  ExpectedDeletions deletions({{{kPrefix + ".upload_shard_0", 111}, Status()}});
  EXPECT_CALL(*mock_, DeleteObject)
      .WillOnce(
          expect_deletion(kPrefix + ".compose_many", kComposeMarkerGeneration))
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce(
          expect_deletion(kPersistentStateName, kPersistentStateGeneration));

  auto client = ClientForMock();
  auto state =
      PrepareParallelUpload(client, kBucketName, kDestObjectName, num_shards,
                            kPrefix, UseResumableUploadSession(""));
  ASSERT_STATUS_OK(state);
  auto res_future = state->WaitForCompletion();
  EXPECT_TRUE(Unsatisfied(res_future));

  auto cleanup_too_early = state->EagerCleanup();
  EXPECT_THAT(cleanup_too_early, StatusIs(StatusCode::kFailedPrecondition,
                                          HasSubstr("still in progress")));

  state->shards().clear();
  auto res = res_future.get();
  ASSERT_STATUS_OK(res);

  ASSERT_STATUS_OK(state->EagerCleanup());
  ASSERT_STATUS_OK(state->EagerCleanup());
}

TEST_F(ParallelUploadTest, ResumableSuccessDestinationChangedUnderhandedly) {
  int const num_shards = 1;
  // The expectations need to be reversed.
  auto const id_0 = ExpectCreateSession(kPrefix + ".upload_shard_0", 111);
  nlohmann::json expected_state{{"destination", "final-object"},
                                {"expected_generation", 42},
                                {"streams",
                                 {
                                     {{"name", "some-prefix.upload_shard_0"},
                                      {"resumable_session_id", id_0}},
                                 }}};

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_persistent_state(
          kPersistentStateName, kPersistentStateGeneration, expected_state))
      .WillOnce(expect_new_object(kPrefix + ".compose_many",
                                  kComposeMarkerGeneration));
  EXPECT_CALL(*mock_, GetObjectMetadata)
      .WillOnce(Return(MockObject(kDestObjectName, 42)))
      .WillOnce(Return(MockObject(kDestObjectName, kDestGeneration)));
  EXPECT_CALL(*mock_, ComposeObject)
      .WillOnce(Return(Status(StatusCode::kFailedPrecondition, "")));

  ExpectedDeletions deletions({{{kPrefix + ".upload_shard_0", 111}, Status()}});
  EXPECT_CALL(*mock_, DeleteObject)
      .WillOnce(
          expect_deletion(kPrefix + ".compose_many", kComposeMarkerGeneration))
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce(
          expect_deletion(kPersistentStateName, kPersistentStateGeneration));

  auto client = ClientForMock();
  auto state =
      PrepareParallelUpload(client, kBucketName, kDestObjectName, num_shards,
                            kPrefix, UseResumableUploadSession(""));
  ASSERT_STATUS_OK(state);
  auto res_future = state->WaitForCompletion();
  EXPECT_TRUE(Unsatisfied(res_future));

  auto cleanup_too_early = state->EagerCleanup();
  EXPECT_THAT(cleanup_too_early, StatusIs(StatusCode::kFailedPrecondition,
                                          HasSubstr("still in progress")));

  state->shards().clear();
  auto res = res_future.get();
  ASSERT_STATUS_OK(res);

  ASSERT_STATUS_OK(state->EagerCleanup());
  ASSERT_STATUS_OK(state->EagerCleanup());
}

TEST_F(ParallelUploadTest, ResumableInitialGetMetadataFails) {
  int const num_shards = 1;
  // The expectations need to be reversed.
  EXPECT_CALL(*mock_, GetObjectMetadata)
      .WillOnce(Return(Status(StatusCode::kPermissionDenied, "")));

  auto client = ClientForMock();
  auto state =
      PrepareParallelUpload(client, kBucketName, kDestObjectName, num_shards,
                            kPrefix, UseResumableUploadSession(""));
  EXPECT_THAT(state, StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(ParallelUploadTest, StoringPersistentStateFails) {
  int const num_shards = 1;
  // The expectations need to be reversed.
  ExpectCreateSession(kPrefix + ".upload_shard_0", 111);

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(Return(Status(StatusCode::kPermissionDenied, "")));

  EXPECT_CALL(*mock_, GetObjectMetadata)
      .WillOnce(Return(MockObject(kDestObjectName, 42)));

  auto client = ClientForMock();
  auto state =
      PrepareParallelUpload(client, kBucketName, kDestObjectName, num_shards,
                            kPrefix, UseResumableUploadSession(""));
  EXPECT_THAT(state, StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(ParallelUploadTest, ResumeFailsOnBadState) {
  int const num_shards = 1;
  nlohmann::json state_json{
      {"destination", "final-object"},
      {"expected_generation", 0},
      {"streams",
       {{{"name", "some-prefix.upload_shard_0"},
         {"resumable_session_id", kIndividualSessionId}}}}};

  EXPECT_CALL(*mock_, ReadObject)
      .WillOnce(create_state_read_expectation(
          kPersistentStateName, kPersistentStateGeneration,
          nlohmann::json{{"not", "valid"}}));

  auto client = ClientForMock();
  auto state = PrepareParallelUpload(
      client, kBucketName, kDestObjectName, num_shards, kPrefix,
      UseResumableUploadSession(kParallelResumableId));
  EXPECT_THAT(state, StatusIs(StatusCode::kInternal));
}

TEST_F(ParallelUploadTest, ResumableOneStreamFailsUponCreationOnResume) {
  int const num_shards = 1;
  // The expectations need to be reversed.
  auto const id_0 = ExpectResumeSessionFailure(
      kPrefix + ".upload_shard_0", PermanentError(), "session-id-0");

  nlohmann::json state_json{{"destination", "final-object"},
                            {"expected_generation", 0},
                            {"streams",
                             {{{"name", "some-prefix.upload_shard_0"},
                               {"resumable_session_id", id_0}}}}};
  EXPECT_CALL(*mock_, ReadObject)
      .WillOnce(create_state_read_expectation(
          kPersistentStateName, kPersistentStateGeneration, state_json));

  auto client = ClientForMock();
  auto state = PrepareParallelUpload(
      client, kBucketName, kDestObjectName, num_shards, kPrefix,
      UseResumableUploadSession(kParallelResumableId));
  EXPECT_THAT(state, StatusIs(PermanentError().code()));
}

TEST_F(ParallelUploadTest, ResumableBadSessionId) {
  int const num_shards = 1;

  auto client = ClientForMock();
  auto state = PrepareParallelUpload(
      client, kBucketName, kDestObjectName, num_shards, kPrefix,
      UseResumableUploadSession("bad session id"));
  EXPECT_THAT(state, StatusIs(StatusCode::kInternal));
}

TEST_F(ParallelUploadTest, ResumeBadNumShards) {
  int const num_shards = 2;
  // The expectations need to be reversed.
  nlohmann::json expected_state{
      {"destination", "final-object"},
      {"expected_generation", 42},
      {"streams",
       {{{"name", "some-prefix.upload_shard_0"},
         {"resumable_session_id", kIndividualSessionId}}}}};

  EXPECT_CALL(*mock_, ReadObject)
      .WillOnce(create_state_read_expectation(
          kPersistentStateName, kPersistentStateGeneration, expected_state));

  auto client = ClientForMock();
  auto state = PrepareParallelUpload(
      client, kBucketName, kDestObjectName, num_shards, kPrefix,
      UseResumableUploadSession(kParallelResumableId));
  EXPECT_THAT(state,
              StatusIs(StatusCode::kInternal,
                       HasSubstr("previously specified number of shards")));
}

TEST_F(ParallelUploadTest, ResumeDifferentDest) {
  int const num_shards = 1;
  // The expectations need to be reversed.
  nlohmann::json expected_state{
      {"destination", "some-different-object"},
      {"expected_generation", 42},
      {"streams",
       {{{"name", "some-prefix.upload_shard_0"},
         {"resumable_session_id", kIndividualSessionId}}}}};

  EXPECT_CALL(*mock_, ReadObject)
      .WillOnce(create_state_read_expectation(
          kPersistentStateName, kPersistentStateGeneration, expected_state));

  auto client = ClientForMock();
  auto state = PrepareParallelUpload(
      client, kBucketName, kDestObjectName, num_shards, kPrefix,
      UseResumableUploadSession(kParallelResumableId));
  EXPECT_THAT(state,
              StatusIs(StatusCode::kInternal,
                       HasSubstr("resumable session ID is doesn't match")));
}

TEST_F(ParallelUploadTest, ResumableUploadFileShards) {
  // The expectations need to be reversed.
  auto const id_2 = ExpectCreateSession(kPrefix + ".upload_shard_2", 333, "c");
  auto const id_1 = ExpectCreateSession(kPrefix + ".upload_shard_1", 222, "b");
  auto const id_0 = ExpectCreateSession(kPrefix + ".upload_shard_0", 111, "a");
  nlohmann::json expected_state{{"destination", "final-object"},
                                {"expected_generation", 0},
                                {"custom_data", nlohmann::json{1, 2}.dump()},
                                {"streams",
                                 {
                                     {{"name", "some-prefix.upload_shard_0"},
                                      {"resumable_session_id", id_0}},
                                     {{"name", "some-prefix.upload_shard_1"},
                                      {"resumable_session_id", id_1}},
                                     {{"name", "some-prefix.upload_shard_2"},
                                      {"resumable_session_id", id_2}},
                                 }}};

  testing::TempFile temp_file("abc");

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_persistent_state(
          kPersistentStateName, kPersistentStateGeneration, expected_state))
      .WillOnce(expect_new_object(kPrefix + ".compose_many",
                                  kComposeMarkerGeneration));
  EXPECT_CALL(*mock_, GetObjectMetadata)
      .WillOnce(Return(Status(StatusCode::kNotFound, "")));
  EXPECT_CALL(*mock_, ComposeObject)
      .WillOnce(create_composition_check(
          {{kPrefix + ".upload_shard_0", 111},
           {kPrefix + ".upload_shard_1", 222},
           {kPrefix + ".upload_shard_2", 333}},
          kDestObjectName, MockObject(kDestObjectName, kDestGeneration)));

  ExpectedDeletions deletions({{{kPrefix + ".upload_shard_0", 111}, Status()},
                               {{kPrefix + ".upload_shard_1", 222}, Status()},
                               {{kPrefix + ".upload_shard_2", 333}, Status()}});
  EXPECT_CALL(*mock_, DeleteObject)
      .WillOnce(
          expect_deletion(kPrefix + ".compose_many", kComposeMarkerGeneration))
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce(
          expect_deletion(kPersistentStateName, kPersistentStateGeneration));

  auto client = ClientForMock();
  auto uploaders = CreateParallelUploadShards::Create(
      client, temp_file.name(), kBucketName, kDestObjectName, kPrefix,
      MinStreamSize(1), UseResumableUploadSession(""));
  ASSERT_STATUS_OK(uploaders);

  ASSERT_EQ(3U, uploaders->size());

  auto res_future = (*uploaders)[0].WaitForCompletion();
  EXPECT_TRUE(Unsatisfied(res_future));

  for (auto& shard : *uploaders) {
    EXPECT_STATUS_OK(shard.Upload());
  }
  auto res = res_future.get();
  ASSERT_STATUS_OK(res);
  EXPECT_EQ(kDestObjectName, res->name());
  EXPECT_EQ(kBucketName, res->bucket());
}

TEST_F(ParallelUploadTest, SuspendUploadFileShards) {
  // The expectations need to be reversed.
  auto const id_2 = ExpectCreateSessionToSuspend(kPrefix + ".upload_shard_2");
  auto const id_1 =
      ExpectCreateSession(kPrefix + ".upload_shard_1", 222, "def");
  auto const id_0 =
      ExpectCreateSession(kPrefix + ".upload_shard_0", 111, "abc");
  nlohmann::json expected_state{{"destination", "final-object"},
                                {"expected_generation", 0},
                                {"custom_data", nlohmann::json{3, 6}.dump()},
                                {"streams",
                                 {
                                     {{"name", "some-prefix.upload_shard_0"},
                                      {"resumable_session_id", id_0}},
                                     {{"name", "some-prefix.upload_shard_1"},
                                      {"resumable_session_id", id_1}},
                                     {{"name", "some-prefix.upload_shard_2"},
                                      {"resumable_session_id", id_2}},
                                 }}};

  testing::TempFile temp_file("abcdefghi");

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_persistent_state(
          kPersistentStateName, kPersistentStateGeneration, expected_state));
  EXPECT_CALL(*mock_, GetObjectMetadata)
      .WillOnce(Return(Status(StatusCode::kNotFound, "")));

  auto client = ClientForMock();
  auto uploaders = CreateParallelUploadShards::Create(
      client, temp_file.name(), kBucketName, kDestObjectName, kPrefix,
      MinStreamSize(3), UseResumableUploadSession(""));
  ASSERT_STATUS_OK(uploaders);

  ASSERT_EQ(3U, uploaders->size());

  auto res_future = (*uploaders)[0].WaitForCompletion();
  EXPECT_TRUE(Unsatisfied(res_future));

  // don't upload the last shard
  (*uploaders)[0].Upload();
  (*uploaders)[1].Upload();
  uploaders->clear();
  EXPECT_THAT(res_future.get(), StatusIs(StatusCode::kCancelled));
}

TEST_F(ParallelUploadTest, SuspendUploadFileResume) {
  // The expectations need to be reversed.
  auto const id_2 =
      ExpectResumeSession(kPrefix + ".upload_shard_2", 333, "session-id-2",
                          /*committed_size=*/1, "hi");
  auto const id_1 =
      ExpectResumeSession(kPrefix + ".upload_shard_1", 222, "session-id-1",
                          /*committed_size=*/std::nullopt, "def");
  auto const id_0 =
      ExpectResumeSession(kPrefix + ".upload_shard_0", 111, "session-id-3",
                          /*committed_size=*/3);
  nlohmann::json state_json{{"destination", "final-object"},
                            {"expected_generation", 0},
                            {"custom_data", nlohmann::json{3, 6}.dump()},
                            {"streams",
                             {
                                 {{"name", "some-prefix.upload_shard_0"},
                                  {"resumable_session_id", id_0}},
                                 {{"name", "some-prefix.upload_shard_1"},
                                  {"resumable_session_id", id_1}},
                                 {{"name", "some-prefix.upload_shard_2"},
                                  {"resumable_session_id", id_2}},
                             }}};

  EXPECT_CALL(*mock_, InsertObjectMedia)
      .WillOnce(expect_new_object(kPrefix + ".compose_many",
                                  kComposeMarkerGeneration));
  EXPECT_CALL(*mock_, ComposeObject)
      .WillOnce(create_composition_check(
          {{kPrefix + ".upload_shard_0", 111},
           {kPrefix + ".upload_shard_1", 222},
           {kPrefix + ".upload_shard_2", 333}},
          kDestObjectName, MockObject(kDestObjectName, kDestGeneration)));
  EXPECT_CALL(*mock_, ReadObject)
      .WillOnce(create_state_read_expectation(
          kPersistentStateName, kPersistentStateGeneration, state_json));

  ExpectedDeletions deletions({{{kPrefix + ".upload_shard_0", 111}, Status()},
                               {{kPrefix + ".upload_shard_1", 222}, Status()},
                               {{kPrefix + ".upload_shard_2", 333}, Status()}});
  EXPECT_CALL(*mock_, DeleteObject)
      .WillOnce(
          expect_deletion(kPrefix + ".compose_many", kComposeMarkerGeneration))
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce([&deletions](internal::DeleteObjectRequest const& r) {
        return deletions(r);
      })
      .WillOnce(
          expect_deletion(kPersistentStateName, kPersistentStateGeneration));

  testing::TempFile temp_file("abcdefghi");

  auto client = ClientForMock();
  auto uploaders = CreateParallelUploadShards::Create(
      client, temp_file.name(), kBucketName, kDestObjectName, kPrefix,
      MinStreamSize(3), UseResumableUploadSession(kParallelResumableId));

  ASSERT_STATUS_OK(uploaders);
  ASSERT_EQ(3U, uploaders->size());

  auto res_future = (*uploaders)[0].WaitForCompletion();
  EXPECT_TRUE(Unsatisfied(res_future));

  for (auto& uploader : *uploaders) {
    uploader.Upload();
  }

  auto res = res_future.get();
  ASSERT_STATUS_OK(res);
}

TEST_F(ParallelUploadTest, SuspendUploadFileResumeBadOffset) {
  // The number of bytes previously committed does not matter, just has to be
  // greater than the size of the shard.
  auto constexpr kCommittedSize = 7;
  auto constexpr kShardSize = 3;
  auto constexpr kShardCount = 3;
  auto const content = std::string{"abcdefghi"};
  EXPECT_EQ(content.size(), kShardSize * kShardCount);
  EXPECT_GT(kCommittedSize, kShardSize);

  // The expectations need to be reversed.
  auto const id_2 = ExpectResumeSessionToSuspend(kPrefix + ".upload_shard_2",
                                                 "session-id-2", std::nullopt);
  auto const id_1 = ExpectResumeSessionToSuspend(kPrefix + ".upload_shard_1",
                                                 "session-id-1", std::nullopt);
  auto const id_0 = ExpectResumeSessionToSuspend(
      kPrefix + ".upload_shard_0", "session-id-0", kCommittedSize);

  nlohmann::json state_json{{"destination", "final-object"},
                            {"expected_generation", 0},
                            {"custom_data", nlohmann::json{3, 6}.dump()},
                            {"streams",
                             {
                                 {{"name", "some-prefix.upload_shard_0"},
                                  {"resumable_session_id", id_0}},
                                 {{"name", "some-prefix.upload_shard_1"},
                                  {"resumable_session_id", id_1}},
                                 {{"name", "some-prefix.upload_shard_2"},
                                  {"resumable_session_id", id_2}},
                             }}};

  EXPECT_CALL(*mock_, ReadObject)
      .WillOnce(create_state_read_expectation(
          kPersistentStateName, kPersistentStateGeneration, state_json));

  testing::TempFile temp_file(content);

  auto client = ClientForMock();
  auto uploaders = CreateParallelUploadShards::Create(
      client, temp_file.name(), kBucketName, kDestObjectName, kPrefix,
      MinStreamSize(kShardSize),
      UseResumableUploadSession(kParallelResumableId));

  ASSERT_STATUS_OK(uploaders);
  ASSERT_EQ(kShardCount, uploaders->size());

  auto res_future = (*uploaders)[0].WaitForCompletion();
  EXPECT_TRUE(Unsatisfied(res_future));

  (*uploaders)[0].Upload();
  uploaders->clear();

  EXPECT_THAT(res_future.get(), StatusIs(StatusCode::kInternal,
                                         HasSubstr("Corrupted upload state")));
}

struct InvalidSplitPointsCase {
  std::string name;
  std::size_t num_streams;
  std::string file_contents;
  std::string custom_data;
  std::string expected_error_substr;
};

class ParallelUploadInvalidSplitPointsTest
    : public ParallelUploadTest,
      public ::testing::WithParamInterface<InvalidSplitPointsCase> {};

TEST_P(ParallelUploadInvalidSplitPointsTest, ResumeRejectsInvalidSplitPoints) {
  InvalidSplitPointsCase const& param = GetParam();
  nlohmann::json streams = nlohmann::json::array();
  for (std::size_t idx = 0; idx < param.num_streams; ++idx) {
    std::string const name = kPrefix + ".upload_shard_" + std::to_string(idx);
    std::string const id = "session-id-" + std::to_string(idx);
    streams.push_back({{"name", name}, {"resumable_session_id", id}});
  }
  nlohmann::json state_json{{"destination", "final-object"},
                            {"expected_generation", 0},
                            {"custom_data", param.custom_data},
                            {"streams", std::move(streams)}};

  EXPECT_CALL(*mock_, ReadObject)
      .WillOnce(create_state_read_expectation(
          kPersistentStateName, kPersistentStateGeneration, state_json));
  EXPECT_CALL(*mock_, QueryResumableUpload).Times(0);
  EXPECT_CALL(*mock_, UploadChunk).Times(0);
  EXPECT_CALL(*mock_, ComposeObject).Times(0);
  EXPECT_CALL(*mock_, DeleteObject).Times(0);

  testing::TempFile temp_file(param.file_contents);
  Client client = ClientForMock();
  StatusOr<std::vector<ParallelUploadFileShard>> uploaders =
      CreateParallelUploadShards::Create(
          client, temp_file.name(), kBucketName, kDestObjectName, kPrefix,
          MinStreamSize(3), UseResumableUploadSession(kParallelResumableId));
  EXPECT_THAT(uploaders, StatusIs(StatusCode::kInternal,
                                  HasSubstr(param.expected_error_substr)));
}

INSTANTIATE_TEST_SUITE_P(
    ParallelUploadResume, ParallelUploadInvalidSplitPointsTest,
    ::testing::Values(
        InvalidSplitPointsCase{"NotJson", 1, "abcdefghi", "not-json",
                               "not a valid JSON"},
        InvalidSplitPointsCase{"MoreSplitPointsThanShards", 1, "abcdefghi",
                               "[1,2,3]",
                               "expected 0 split points for 1 shards, got 3"},
        InvalidSplitPointsCase{"SameCountAsShards", 3, "abcdefghi", "[1,2,3]",
                               "expected 2 split points for 3 shards, got 3"},
        InvalidSplitPointsCase{"FewerSplitPointsThanShards", 3, "abcdefghi",
                               "[3]",
                               "expected 2 split points for 3 shards, got 1"},
        InvalidSplitPointsCase{"EmptySplitPointsMultipleShards", 2, "abcdefghi",
                               "[]",
                               "expected 1 split points for 2 shards, got 0"},
        InvalidSplitPointsCase{"Unsorted", 3, "abcdefghi", "[6,3]",
                               "invalid split point (3) for file size 9"},
        InvalidSplitPointsCase{"GreaterThanFileSize", 2, "abcdefghi", "[100]",
                               "invalid split point (100) for file size 9"},
        InvalidSplitPointsCase{"Zero", 3, "abcdefghi", "[0,3]",
                               "invalid split point (0) for file size 9"},
        InvalidSplitPointsCase{"Duplicate", 3, "abcdefghi", "[3,3]",
                               "invalid split point (3) for file size 9"},
        InvalidSplitPointsCase{"EqualToFileSize", 3, "abcdefghi", "[3,9]",
                               "invalid split point (9) for file size 9"},
        InvalidSplitPointsCase{"EmptyFileWithZero", 2, "", "[0]",
                               "invalid split point (0) for file size 0"}),
    [](::testing::TestParamInfo<InvalidSplitPointsCase> const& info) {
      return info.param.name;
    });

TEST_F(ParallelUploadTest, ResumeSecondSessionQueryFailureSuspendsFirst) {
  std::string const id_0 = ExpectResumeSessionToSuspend(
      kPrefix + ".upload_shard_0", "session-id-0", std::nullopt);
  std::string const id_1 = ExpectResumeSessionFailure(
      kPrefix + ".upload_shard_1", PermanentError(), "session-id-1");
  nlohmann::json state_json{
      {"destination", "final-object"},
      {"expected_generation", 0},
      {"custom_data", "[3]"},
      {"streams",
       {{{"name", kPrefix + ".upload_shard_0"}, {"resumable_session_id", id_0}},
        {{"name", kPrefix + ".upload_shard_1"},
         {"resumable_session_id", id_1}}}}};

  EXPECT_CALL(*mock_, ReadObject)
      .WillOnce(create_state_read_expectation(
          kPersistentStateName, kPersistentStateGeneration, state_json));
  EXPECT_CALL(*mock_, UploadChunk).Times(0);
  EXPECT_CALL(*mock_, ComposeObject).Times(0);
  EXPECT_CALL(*mock_, DeleteObject).Times(0);

  testing::TempFile temp_file("abcdefghi");
  Client client = ClientForMock();
  StatusOr<std::vector<ParallelUploadFileShard>> uploaders =
      CreateParallelUploadShards::Create(
          client, temp_file.name(), kBucketName, kDestObjectName, kPrefix,
          MinStreamSize(3), UseResumableUploadSession(kParallelResumableId));
  EXPECT_THAT(uploaders, StatusIs(PermanentError().code()));
}

}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google
