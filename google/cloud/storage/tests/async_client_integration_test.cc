// Copyright 2022 Google LLC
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

#if GOOGLE_CLOUD_CPP_STORAGE_HAVE_GRPC

#include "google/cloud/storage/async/bucket_name.h"
#include "google/cloud/storage/async/client.h"
#include "google/cloud/storage/async/idempotency_policy.h"
#include "google/cloud/storage/async/options.h"
#include "google/cloud/storage/async/read_all.h"
#include "google/cloud/storage/grpc_plugin.h"
#include "google/cloud/storage/testing/storage_integration_test.h"
#include "google/cloud/future.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/getenv.h"
#include "google/cloud/testing_util/is_proto_equal.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "absl/strings/cord.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include <gmock/gmock.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::internal::GetEnv;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::IsProtoEqual;
using ::google::cloud::testing_util::StatusIs;
using ::testing::AnyOf;
using ::testing::Eq;
using ::testing::Gt;
using ::testing::IsEmpty;
using ::testing::Le;
using ::testing::Not;
using ::testing::Optional;
using ::testing::Pointwise;
using ::testing::SizeIs;
using ::testing::VariantWith;

// Matches a (string_view, string_view) tuple if both refer to the same buffer,
// i.e., they have the same data pointer and size.
MATCHER(SameBuffer, "refers to the same buffer") {
  std::string_view const lhs = std::get<0>(arg);
  std::string_view const rhs = std::get<1>(arg);
  if (lhs.data() == rhs.data() && lhs.size() == rhs.size()) return true;
  *result_listener << "lhs={data=" << static_cast<void const*>(lhs.data())
                   << ", size=" << lhs.size()
                   << "}, rhs={data=" << static_cast<void const*>(rhs.data())
                   << ", size=" << rhs.size() << "}";
  return false;
}

class AsyncClientIntegrationTest
    : public google::cloud::storage::testing::StorageIntegrationTest {
 protected:
  void SetUp() override {
    bucket_name_ =
        GetEnv("GOOGLE_CLOUD_CPP_STORAGE_TEST_BUCKET_NAME").value_or("");
    ASSERT_THAT(bucket_name_, Not(IsEmpty()))
        << "GOOGLE_CLOUD_CPP_STORAGE_TEST_BUCKET_NAME is not set";
  }

  std::string const& bucket_name() const { return bucket_name_; }

  using google::cloud::storage::testing::StorageIntegrationTest::
      ScheduleForDelete;
  void ScheduleForDelete(google::storage::v2::Object const& object) {
    ScheduleForDelete(storage::ObjectMetadata{}
                          .set_bucket(MakeBucketName(object.bucket())->name())
                          .set_name(object.name())
                          .set_generation(object.generation()));
  }

  /// Returns ~5MiB of random data, enough to require multiple `Read()` calls.
  std::vector<std::string> MakeCordTestData() {
    std::size_t constexpr kBlockSize = 1024 * 1024;
    std::size_t constexpr kBlockCount = 5;
    std::vector<std::string> blocks(kBlockCount);
    std::generate(blocks.begin(), blocks.end(),
                  [&] { return MakeRandomData(kBlockSize); });
    return blocks;
  }

  /// Creates an appendable object, supported in zonal buckets and the emulator.
  StatusOr<google::storage::v2::Object> CreateAppendableObject(
      AsyncClient& async, std::string const& object_name,
      std::vector<std::string> const& blocks) {
    StatusOr<std::pair<AsyncWriter, AsyncToken>> w =
        async
            .StartAppendableObjectUpload(BucketName(bucket_name()), object_name)
            .get();
    if (!w) return std::move(w).status();
    AsyncWriter writer;
    AsyncToken token;
    std::tie(writer, token) = *std::move(w);
    for (std::string const& block : blocks) {
      StatusOr<AsyncToken> p =
          writer.Write(std::move(token), WritePayload(block)).get();
      if (!p) return std::move(p).status();
      token = *std::move(p);
    }
    return writer.Finalize(std::move(token)).get();
  }

 private:
  std::string bucket_name_;
};

std::int64_t PersistedOffset(
    std::variant<std::int64_t, google::storage::v2::Object> const& state) {
  if (std::holds_alternative<google::storage::v2::Object>(state)) {
    return std::get<google::storage::v2::Object>(state).size();
  }
  return std::get<std::int64_t>(state);
}

auto TestOptions() {
  // Disable metrics in the test, they just make the logs harder to grok.
  return Options{}
      .set<storage_experimental::EnableGrpcMetricsOption>(false)
      .set<GrpcNumChannelsOption>(1)
      .set<GrpcTracingOptionsOption>(TracingOptions().SetOptions(
          "truncate_string_field_longer_than=2048"));
}

class AsyncClientAppendableIntegrationTest : public AsyncClientIntegrationTest {
 protected:
  void SetUp() override {
    if (!UsingEmulator()) {
      appendable_bucket_name_ =
          GetEnv("GOOGLE_CLOUD_CPP_STORAGE_TEST_ZONAL_BUCKET_NAME")
              .value_or("");
      if (appendable_bucket_name_.empty()) {
        GTEST_SKIP()
            << "GOOGLE_CLOUD_CPP_STORAGE_TEST_ZONAL_BUCKET_NAME is not set";
      }
      return;
    }
    AsyncClientIntegrationTest::SetUp();
    if (HasFatalFailure()) return;
    storage::Client client = MakeIntegrationTestClient(true, TestOptions());
    StatusOr<storage::BucketMetadata> create =
        client.CreateBucket(bucket_name(), storage::BucketMetadata{}
                                               .set_location("us-west4")
                                               .set_storage_class("RAPID"));
    if (!create && create.status().code() != StatusCode::kAlreadyExists) {
      ASSERT_STATUS_OK(create);
    }
    appendable_bucket_name_ = bucket_name();
  }

  std::optional<std::int64_t> ScheduleAppendableForDelete(
      AsyncWriter const& writer, std::string const& object_name) {
    std::variant<std::int64_t, google::storage::v2::Object> const persisted =
        writer.PersistedState();
    if (std::holds_alternative<google::storage::v2::Object>(persisted) &&
        std::get<google::storage::v2::Object>(persisted).generation() != 0) {
      std::int64_t const generation =
          std::get<google::storage::v2::Object>(persisted).generation();
      ScheduleForDelete(storage::ObjectMetadata{}
                            .set_bucket(appendable_bucket_name_)
                            .set_name(object_name)
                            .set_generation(generation));
      return generation;
    }
    storage::Client client = MakeIntegrationTestClient(true, TestOptions());
    StatusOr<storage::ObjectMetadata> obj =
        client.GetObjectMetadata(appendable_bucket_name_, object_name);
    if (!obj) return std::nullopt;
    ScheduleForDelete(*obj);
    return obj->generation();
  }

  std::string const& appendable_bucket_name() const {
    return appendable_bucket_name_;
  }
  BucketName appendable_bucket() const {
    return BucketName(appendable_bucket_name_);
  }

 private:
  std::string appendable_bucket_name_;
};

auto AlwaysRetry() {
  return TestOptions().set<AsyncIdempotencyPolicyOption>(
      MakeAlwaysRetryAsyncIdempotencyPolicy);
}

// Reads all the data from @p reader. For each payload, verifies that
// `cord_contents()` refers to the same buffers as `contents()`, and that
// copying the Cord does not copy the data. Retains each Cord in @p retained.
void ReadAndRetainCords(AsyncReader reader, AsyncToken token,
                        std::vector<absl::Cord>& retained) {
  while (token.valid()) {
    StatusOr<std::pair<ReadPayload, AsyncToken>> p =
        reader.Read(std::move(token)).get();
    ASSERT_STATUS_OK(p);
    ReadPayload payload;
    std::tie(payload, token) = *std::move(p);

    absl::Cord const& cord = payload.cord_contents();
    EXPECT_EQ(cord.size(), payload.size());
    std::vector<std::string_view> const chunks(cord.chunk_begin(),
                                               cord.chunk_end());
    EXPECT_THAT(chunks, Pointwise(SameBuffer(), payload.contents()));

    // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
    absl::Cord const copy = payload.cord_contents();
    std::vector<std::string_view> const copy_chunks(copy.chunk_begin(),
                                                    copy.chunk_end());
    EXPECT_THAT(copy_chunks, Pointwise(SameBuffer(), chunks));

    if (payload.size() == 0) continue;
    retained.push_back(std::move(payload).cord_contents());
  }
}

// Verifies the Cords retained by `ReadAndRetainCords()` contain @p expected.
// Called after the payloads, reader, and client have been destroyed.
void VerifyRetainedCords(std::vector<absl::Cord> retained,
                         std::string const& expected) {
  EXPECT_THAT(retained, SizeIs(Gt(1)));
  absl::Cord actual;
  for (absl::Cord& c : retained) actual.Append(std::move(c));
  EXPECT_EQ(actual.size(), expected.size());
  EXPECT_THAT(actual, Eq(expected));
}

TEST_F(AsyncClientIntegrationTest, ObjectCRUD) {
  auto async = AsyncClient(TestOptions());
  auto object_name = MakeRandomObjectName();

  auto insert = async
                    .InsertObject(BucketName(bucket_name()), object_name,
                                  LoremIpsum(), AlwaysRetry())
                    .get();
  ASSERT_STATUS_OK(insert);
  ScheduleForDelete(*insert);

  auto full0 = async.ReadObjectRange(BucketName(bucket_name()), object_name, 0,
                                     LoremIpsum().size());
  auto full1 = async.ReadObjectRange(BucketName(bucket_name()), object_name, 0,
                                     LoremIpsum().size());
  auto partial0 = async.ReadObjectRange(BucketName(bucket_name()), object_name,
                                        2, LoremIpsum().size());
  auto partial1 = async.ReadObjectRange(BucketName(bucket_name()), object_name,
                                        2, LoremIpsum().size());

  for (auto* p : {&full1, &full0}) {
    auto response = p->get();
    ASSERT_STATUS_OK(response);
    auto contents = response->contents();
    auto const full = std::accumulate(contents.begin(), contents.end(),
                                      std::string{}, [](auto a, auto b) {
                                        a += std::string(b);
                                        return a;
                                      });
    EXPECT_EQ(full, LoremIpsum());
  }
  for (auto* p : {&partial1, &partial0}) {
    auto response = p->get();
    ASSERT_STATUS_OK(response);
    auto contents = response->contents();
    auto const partial = std::accumulate(contents.begin(), contents.end(),
                                         std::string{}, [](auto a, auto b) {
                                           a += std::string(b);
                                           return a;
                                         });
    EXPECT_EQ(partial, LoremIpsum().substr(2));
  }

  auto status = async
                    .DeleteObject(BucketName(bucket_name()), object_name,
                                  insert->generation())
                    .get();
  EXPECT_STATUS_OK(status);

  auto request = google::storage::v2::ReadObjectRequest{};
  request.set_bucket(insert->bucket());
  request.set_object(insert->name());
  request.set_generation(insert->generation());
  auto head = async.ReadObjectRange(request, /*offset=*/0, /*limit=*/1).get();
  EXPECT_THAT(head, StatusIs(StatusCode::kNotFound));
}

TEST_F(AsyncClientIntegrationTest, GetBucket) {
  auto async = AsyncClient(TestOptions());

  auto bucket = async.GetBucket(BucketName(bucket_name()), AlwaysRetry()).get();
  ASSERT_STATUS_OK(bucket);
  EXPECT_EQ(bucket->name(), BucketName(bucket_name()).FullName());
}

TEST_F(AsyncClientIntegrationTest, ComposeObject) {
  auto async = AsyncClient(TestOptions());
  auto o1 = MakeRandomObjectName();
  auto o2 = MakeRandomObjectName();
  auto destination = MakeRandomObjectName();

  auto insert1 = async.InsertObject(BucketName(bucket_name()), o1, LoremIpsum(),
                                    AlwaysRetry());
  auto insert2 = async.InsertObject(BucketName(bucket_name()), o2, LoremIpsum(),
                                    AlwaysRetry());
  std::vector<StatusOr<google::storage::v2::Object>> inserted{insert1.get(),
                                                              insert2.get()};
  for (auto const& insert : inserted) {
    ASSERT_STATUS_OK(insert);
    ScheduleForDelete(*insert);
  }
  std::vector<google::storage::v2::ComposeObjectRequest::SourceObject> sources;
  std::transform(inserted.begin(), inserted.end(), std::back_inserter(sources),
                 [](auto const& o) {
                   google::storage::v2::ComposeObjectRequest::SourceObject r;
                   r.set_name(o->name());
                   r.set_generation(o->generation());
                   return r;
                 });
  auto pending = async.ComposeObject(BucketName(bucket_name()), destination,
                                     std::move(sources));
  auto const composed = pending.get();
  EXPECT_STATUS_OK(composed);
  ScheduleForDelete(*composed);

  auto read = async
                  .ReadObjectRange(BucketName(bucket_name()), destination, 0,
                                   2 * LoremIpsum().size())
                  .get();
  ASSERT_STATUS_OK(read);
  auto contents = read->contents();
  auto const full_contents = std::accumulate(contents.begin(), contents.end(),
                                             std::string{}, [](auto a, auto b) {
                                               a += std::string(b);
                                               return a;
                                             });
  EXPECT_EQ(full_contents, LoremIpsum() + LoremIpsum());
  EXPECT_THAT(read->metadata(), Optional(IsProtoEqual(*composed)));
}

TEST_F(AsyncClientIntegrationTest, StreamingRead) {
  auto async = AsyncClient(TestOptions());
  auto object_name = MakeRandomObjectName();
  // Create a relatively large object so the streaming read makes sense. We
  // aim for something around 5MiB, enough for 3 `Read()` calls.
  auto constexpr kLineSize = 64;
  auto constexpr kLineCount = 5 * 1024 * 1024 / kLineSize;
  auto const block = MakeRandomData(kLineSize);
  std::vector<std::string> insert_data(kLineCount);
  std::generate(insert_data.begin(), insert_data.end(), [&, n = 0]() mutable {
    return std::to_string(++n) + ": " + block;
  });
  auto const expected_size = std::accumulate(
      insert_data.begin(), insert_data.end(), static_cast<std::size_t>(0),
      [](auto a, auto const& b) { return a + b.size(); });

  auto insert = async
                    .InsertObject(BucketName(bucket_name()), object_name,
                                  insert_data, AlwaysRetry())
                    .get();
  ASSERT_STATUS_OK(insert);
  ScheduleForDelete(*insert);

  ASSERT_EQ(insert->size(), expected_size);

  auto r = async.ReadObject(BucketName(bucket_name()), object_name).get();
  ASSERT_STATUS_OK(r);
  AsyncReader reader;
  AsyncToken token;
  std::tie(reader, token) = *std::move(r);

  std::string actual;
  while (token.valid()) {
    auto p = reader.Read(std::move(token)).get();
    ASSERT_STATUS_OK(p);
    ReadPayload payload;
    std::tie(payload, token) = *std::move(p);
    for (auto v : payload.contents()) actual += std::string(v);
  }
  EXPECT_EQ(actual.size(), expected_size);
  auto view = std::string_view(actual);
  for (auto const& expected : insert_data) {
    ASSERT_GE(view.size(), expected.size());
    ASSERT_EQ(expected, view.substr(0, expected.size()));
    view.remove_prefix(expected.size());
  }
  EXPECT_EQ(view, std::string_view{});
}

TEST_F(AsyncClientIntegrationTest, StreamingReadRange) {
  auto async = AsyncClient(TestOptions());
  auto object_name = MakeRandomObjectName();
  // Create a relatively large object so the streaming read makes sense. We
  // aim for something around 5MiB, enough for 3 `Read()` calls.
  auto constexpr kLineSize = 64;
  auto constexpr kLineCount = 5 * 1024 * 1024 / kLineSize;
  auto constexpr kReadOffset = kLineCount * kLineSize / 2;
  auto const block = MakeRandomData(kLineSize - 1) + "\n";
  std::string contents;
  for (int i = 0; i != kLineCount; ++i) contents += block;
  auto const expected_insert_size = contents.size();

  auto insert = async
                    .InsertObject(BucketName(bucket_name()), object_name,
                                  contents, AlwaysRetry())
                    .get();
  ASSERT_STATUS_OK(insert);
  ScheduleForDelete(*insert);

  ASSERT_EQ(insert->size(), expected_insert_size);

  auto request = google::storage::v2::ReadObjectRequest{};
  request.set_bucket(insert->bucket());
  request.set_object(insert->name());
  request.set_generation(insert->generation());
  request.set_read_offset(kReadOffset);
  auto r = async.ReadObject(request).get();
  ASSERT_STATUS_OK(r);
  AsyncReader reader;
  AsyncToken token;
  std::tie(reader, token) = *std::move(r);

  std::string actual;
  while (token.valid()) {
    auto p = reader.Read(std::move(token)).get();
    ASSERT_STATUS_OK(p);
    ReadPayload payload;
    std::tie(payload, token) = *std::move(p);
    for (auto v : payload.contents()) actual += std::string(v);
  }

  EXPECT_EQ(std::string_view(actual),
            std::string_view(contents).substr(kReadOffset));
}

TEST_F(AsyncClientIntegrationTest, StreamingReadCordContents) {
  auto async = AsyncClient(TestOptions());
  std::string const object_name = MakeRandomObjectName();
  std::vector<std::string> const blocks = MakeCordTestData();
  std::string const expected = absl::StrJoin(blocks, "");
  StatusOr<google::storage::v2::Object> metadata =
      async
          .InsertObject(BucketName(bucket_name()), object_name, blocks,
                        AlwaysRetry())
          .get();
  ASSERT_STATUS_OK(metadata);
  ScheduleForDelete(*metadata);

  std::vector<absl::Cord> retained;
  {
    // Use a separate client, so we can verify the retained Cords outlive it.
    auto reader_client = AsyncClient(TestOptions());
    StatusOr<std::pair<AsyncReader, AsyncToken>> r =
        reader_client.ReadObject(BucketName(bucket_name()), object_name).get();
    ASSERT_STATUS_OK(r);
    AsyncReader reader;
    AsyncToken token;
    std::tie(reader, token) = *std::move(r);
    ReadAndRetainCords(std::move(reader), std::move(token), retained);
    if (HasFatalFailure()) return;
  }
  VerifyRetainedCords(std::move(retained), expected);
}

TEST_F(AsyncClientIntegrationTest, OpenReadCordContents) {
  if (!UsingEmulator()) GTEST_SKIP();
  auto async = AsyncClient(TestOptions());
  auto client = MakeIntegrationTestClient(true, TestOptions());
  std::string const object_name = MakeRandomObjectName();

  StatusOr<storage::BucketMetadata> create = client.CreateBucket(
      bucket_name(), storage::BucketMetadata{}.set_location("us-west4"));
  if (!create && create.status().code() != StatusCode::kAlreadyExists) {
    GTEST_FAIL() << "cannot create bucket: " << create.status();
  }

  std::vector<std::string> const blocks = MakeCordTestData();
  std::string const expected = absl::StrJoin(blocks, "");
  StatusOr<google::storage::v2::Object> metadata =
      CreateAppendableObject(async, object_name, blocks);
  ASSERT_STATUS_OK(metadata);
  ScheduleForDelete(*metadata);

  std::vector<absl::Cord> retained;
  {
    // Use a separate client, so we can verify the retained Cords outlive it.
    auto reader_client = AsyncClient(TestOptions());
    auto spec = google::storage::v2::BidiReadObjectSpec{};
    spec.set_bucket(BucketName(bucket_name()).FullName());
    spec.set_object(object_name);
    StatusOr<ObjectDescriptor> descriptor = reader_client.Open(spec).get();
    ASSERT_STATUS_OK(descriptor);
    AsyncReader reader;
    AsyncToken token;
    std::tie(reader, token) = descriptor->Read(0, expected.size());
    ReadAndRetainCords(std::move(reader), std::move(token), retained);
    if (HasFatalFailure()) return;
  }
  VerifyRetainedCords(std::move(retained), expected);
}

TEST_F(AsyncClientIntegrationTest, StartUnbufferedUploadEmpty) {
  auto client = AsyncClient(TestOptions());
  auto object_name = MakeRandomObjectName();

  auto w = client.StartUnbufferedUpload(BucketName(bucket_name()), object_name)
               .get();
  ASSERT_STATUS_OK(w);
  AsyncWriter writer;
  AsyncToken token;
  std::tie(writer, token) = *std::move(w);

  auto metadata = writer.Finalize(std::move(token)).get();
  ASSERT_STATUS_OK(metadata);
  ScheduleForDelete(*metadata);

  EXPECT_EQ(metadata->bucket(), BucketName(bucket_name()).FullName());
  EXPECT_EQ(metadata->name(), object_name);
  EXPECT_EQ(metadata->size(), 0);
}

TEST_F(AsyncClientIntegrationTest, StartUnbufferedUploadMultiple) {
  auto client = AsyncClient(TestOptions());
  auto object_name = MakeRandomObjectName();
  // Create a small block to send over and over.
  auto constexpr kBlockSize = 256 * 1024;
  auto constexpr kBlockCount = 16;
  auto const block = MakeRandomData(kBlockSize);

  auto w = client.StartUnbufferedUpload(BucketName(bucket_name()), object_name)
               .get();
  ASSERT_STATUS_OK(w);
  AsyncWriter writer;
  AsyncToken token;
  std::tie(writer, token) = *std::move(w);
  for (int i = 0; i != kBlockCount; ++i) {
    auto p = writer.Write(std::move(token), WritePayload(block)).get();
    ASSERT_STATUS_OK(p);
    token = *std::move(p);
  }

  auto metadata = writer.Finalize(std::move(token)).get();
  ASSERT_STATUS_OK(metadata);
  ScheduleForDelete(*metadata);

  EXPECT_EQ(metadata->bucket(), BucketName(bucket_name()).FullName());
  EXPECT_EQ(metadata->name(), object_name);
  EXPECT_EQ(metadata->size(), kBlockCount * kBlockSize);
}

TEST_F(AsyncClientIntegrationTest, StartUnbufferedUploadFinalizeMultiChunk) {
  AsyncClient client(TestOptions());
  std::string object_name = MakeRandomObjectName();
  auto constexpr kChunk = static_cast<std::size_t>(
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES);
  std::string const payload = MakeRandomData(2 * kChunk + 1024);

  StatusOr<std::pair<AsyncWriter, AsyncToken>> w =
      client.StartUnbufferedUpload(BucketName(bucket_name()), object_name)
          .get();
  ASSERT_STATUS_OK(w);
  AsyncWriter writer;
  AsyncToken token;
  std::tie(writer, token) = *std::move(w);

  StatusOr<google::storage::v2::Object> metadata =
      writer.Finalize(std::move(token), WritePayload(payload)).get();
  ASSERT_STATUS_OK(metadata);
  ScheduleForDelete(*metadata);

  EXPECT_EQ(metadata->bucket(), BucketName(bucket_name()).FullName());
  EXPECT_EQ(metadata->name(), object_name);
  EXPECT_EQ(metadata->size(), static_cast<std::int64_t>(payload.size()));

  StatusOr<ReadPayload> read =
      client
          .ReadObjectRange(BucketName(bucket_name()), object_name, 0,
                           static_cast<std::int64_t>(payload.size()))
          .get();
  ASSERT_STATUS_OK(read);
  EXPECT_THAT(read->cord_contents(), Eq(payload));
}

TEST_F(AsyncClientIntegrationTest, ResumeUnbufferedUploadFinalizeMultiChunk) {
  AsyncClient client(TestOptions());
  std::string object_name = MakeRandomObjectName();
  auto constexpr kChunk = static_cast<std::size_t>(
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES);
  std::size_t constexpr kInitialSize = 256 * 1024;
  std::string const full_payload =
      MakeRandomData(kInitialSize + 2 * kChunk + 1024);

  StatusOr<std::pair<AsyncWriter, AsyncToken>> w =
      client.StartUnbufferedUpload(BucketName(bucket_name()), object_name)
          .get();
  ASSERT_STATUS_OK(w);
  AsyncWriter writer;
  AsyncToken token;
  std::tie(writer, token) = *std::move(w);

  std::string const upload_id = writer.UploadId();
  StatusOr<AsyncToken> p =
      writer
          .Write(std::move(token),
                 WritePayload(full_payload.substr(0, kInitialSize)))
          .get();
  ASSERT_STATUS_OK(p);
  ASSERT_STATUS_OK(writer.Flush().get());

  // Reset the writer and resume the upload from the persisted offset.
  writer = AsyncWriter();
  w = client.ResumeUnbufferedUpload(upload_id).get();
  ASSERT_STATUS_OK(w);
  std::tie(writer, token) = *std::move(w);
  ASSERT_EQ(writer.UploadId(), upload_id);

  std::variant<std::int64_t, google::storage::v2::Object> const persisted =
      writer.PersistedState();
  ASSERT_THAT(persisted, VariantWith<std::int64_t>(
                             Le(static_cast<std::int64_t>(kInitialSize))));
  auto const offset =
      static_cast<std::size_t>(std::get<std::int64_t>(persisted));
  EXPECT_GT(offset, 0);

  StatusOr<google::storage::v2::Object> metadata =
      writer
          .Finalize(std::move(token), WritePayload(full_payload.substr(offset)))
          .get();
  ASSERT_STATUS_OK(metadata);
  ScheduleForDelete(*metadata);

  EXPECT_EQ(metadata->bucket(), BucketName(bucket_name()).FullName());
  EXPECT_EQ(metadata->name(), object_name);
  EXPECT_EQ(metadata->size(), static_cast<std::int64_t>(full_payload.size()));

  StatusOr<ReadPayload> read =
      client
          .ReadObjectRange(BucketName(bucket_name()), object_name, 0,
                           static_cast<std::int64_t>(full_payload.size()))
          .get();
  ASSERT_STATUS_OK(read);
  EXPECT_THAT(read->cord_contents(), Eq(full_payload));
}

TEST_F(AsyncClientIntegrationTest, StartUnbufferedUploadResume) {
  auto client = AsyncClient(TestOptions());
  auto object_name = MakeRandomObjectName();
  // Create a small block to send over and over.
  auto constexpr kBlockSize = 256 * 1024;
  auto constexpr kInitialBlockCount = 4;
  auto constexpr kTotalBlockCount = 4 + kInitialBlockCount;
  auto constexpr kDesiredSize = kBlockSize * kTotalBlockCount;
  auto const block = MakeRandomData(kBlockSize);

  auto w = client.StartUnbufferedUpload(BucketName(bucket_name()), object_name)
               .get();
  ASSERT_STATUS_OK(w);
  AsyncWriter writer;
  AsyncToken token;
  std::tie(writer, token) = *std::move(w);

  auto const upload_id = writer.UploadId();
  for (int i = 0; i != kInitialBlockCount - 1; ++i) {
    auto p = writer.Write(std::move(token), WritePayload(block)).get();
    ASSERT_STATUS_OK(p);
    token = *std::move(p);
  }

  // Reset the existing writer and resume the upload.
  writer = AsyncWriter();
  w = client.ResumeUnbufferedUpload(upload_id).get();
  ASSERT_STATUS_OK(w);
  std::tie(writer, token) = *std::move(w);
  ASSERT_EQ(writer.UploadId(), upload_id);
  auto const persisted = writer.PersistedState();
  // We don't expect this to be larger that the total size of the object.
  // Incidentally, this shows the value fits into an `int`.
  ASSERT_THAT(persisted, VariantWith<std::int64_t>(Le(kDesiredSize)));
  // Cast to `int` because otherwise we need to write multiple casts below.
  auto offset = static_cast<int>(std::get<std::int64_t>(persisted));
  if (offset % kBlockSize != 0) {
    auto s = block.substr(offset % kBlockSize);
    auto const size = s.size();
    auto p = writer.Write(std::move(token), WritePayload(std::move(s))).get();
    ASSERT_STATUS_OK(p);
    offset += static_cast<int>(size);
    token = *std::move(p);
  }
  while (offset < kDesiredSize) {
    auto const n = std::min(kBlockSize, kDesiredSize - offset);
    auto p =
        writer.Write(std::move(token), WritePayload(block.substr(0, n))).get();
    ASSERT_STATUS_OK(p);
    offset += n;
    token = *std::move(p);
  }

  auto metadata = writer.Finalize(std::move(token)).get();
  ASSERT_STATUS_OK(metadata);
  ScheduleForDelete(*metadata);

  EXPECT_EQ(metadata->bucket(), BucketName(bucket_name()).FullName());
  EXPECT_EQ(metadata->name(), object_name);
  EXPECT_EQ(metadata->size(), kDesiredSize);
}

TEST_F(AsyncClientIntegrationTest, StartUnbufferedUploadResumeFinalized) {
  auto client = AsyncClient(TestOptions());
  auto object_name = MakeRandomObjectName();
  // Create a small block to send over and over.
  auto constexpr kBlockSize = static_cast<std::int64_t>(256 * 1024);
  auto const block = MakeRandomData(kBlockSize);

  auto w = client.StartUnbufferedUpload(BucketName(bucket_name()), object_name)
               .get();
  ASSERT_STATUS_OK(w);
  AsyncWriter writer;
  AsyncToken token;
  std::tie(writer, token) = *std::move(w);

  auto const upload_id = writer.UploadId();
  auto metadata = writer.Finalize(std::move(token), WritePayload(block)).get();
  ASSERT_STATUS_OK(metadata);
  ScheduleForDelete(*metadata);

  EXPECT_EQ(metadata->bucket(), BucketName(bucket_name()).FullName());
  EXPECT_EQ(metadata->name(), object_name);
  EXPECT_EQ(metadata->size(), kBlockSize);

  w = client.ResumeUnbufferedUpload(upload_id).get();
  ASSERT_STATUS_OK(w);
  std::tie(writer, token) = *std::move(w);
  EXPECT_FALSE(token.valid());
  EXPECT_THAT(writer.PersistedState(), VariantWith<google::storage::v2::Object>(
                                           IsProtoEqual(*metadata)));
}

TEST_F(AsyncClientIntegrationTest, StartBufferedUploadEmpty) {
  auto client = AsyncClient(TestOptions());
  auto object_name = MakeRandomObjectName();

  auto w =
      client.StartBufferedUpload(BucketName(bucket_name()), object_name).get();
  ASSERT_STATUS_OK(w);
  AsyncWriter writer;
  AsyncToken token;
  std::tie(writer, token) = *std::move(w);

  auto metadata = writer.Finalize(std::move(token)).get();
  ASSERT_STATUS_OK(metadata);
  ScheduleForDelete(*metadata);

  EXPECT_EQ(metadata->bucket(), BucketName(bucket_name()).FullName());
  EXPECT_EQ(metadata->name(), object_name);
  EXPECT_EQ(metadata->size(), 0);
}

TEST_F(AsyncClientIntegrationTest, StartBufferedUploadMultiple) {
  auto client = AsyncClient(TestOptions());
  auto object_name = MakeRandomObjectName();
  // Create a small block to send over and over.
  auto constexpr kBlockSize = 256 * 1024;
  auto constexpr kBlockCount = 16;
  auto const block = MakeRandomData(kBlockSize);

  auto w =
      client.StartBufferedUpload(BucketName(bucket_name()), object_name).get();
  ASSERT_STATUS_OK(w);
  AsyncWriter writer;
  AsyncToken token;
  std::tie(writer, token) = *std::move(w);
  for (int i = 0; i != kBlockCount; ++i) {
    auto p = writer.Write(std::move(token), WritePayload(block)).get();
    ASSERT_STATUS_OK(p);
    token = *std::move(p);
  }

  auto metadata = writer.Finalize(std::move(token)).get();
  ASSERT_STATUS_OK(metadata);
  ScheduleForDelete(*metadata);

  EXPECT_EQ(metadata->bucket(), BucketName(bucket_name()).FullName());
  EXPECT_EQ(metadata->name(), object_name);
  EXPECT_EQ(metadata->size(), kBlockCount * kBlockSize);
}

/// @test Verify that the documented `StartBufferedUpload` sample finalizes when
/// the total size (15,890 bytes) is not a multiple of 256 KiB, and that an
/// explicit `Flush()` at such an offset completes while the upload continues on
/// the same stream. Regular buckets only persist 256 KiB multiples before the
/// upload is finalized.
TEST_F(AsyncClientIntegrationTest, StartBufferedUploadUnaligned) {
  // A writer waiting for a response that never arrives fails with
  // `kCancelled` after this timeout, instead of the default 2 minutes.
  auto client = AsyncClient(
      TestOptions().set<TransferStallTimeoutOption>(std::chrono::seconds(5)));
  std::string const object_name = MakeRandomObjectName();

  StatusOr<std::pair<AsyncWriter, AsyncToken>> w =
      client.StartBufferedUpload(BucketName(bucket_name()), object_name).get();
  ASSERT_STATUS_OK(w);
  auto [writer, token] = *std::move(w);
  std::int64_t expected_size = 0;
  for (int i = 0; i != 1000; ++i) {
    std::string line = "line number " + std::to_string(i) + "\n";
    expected_size += static_cast<std::int64_t>(line.size());
    StatusOr<AsyncToken> p =
        writer.Write(std::move(token), WritePayload(std::move(line))).get();
    ASSERT_STATUS_OK(p);
    token = *std::move(p);
    // Without this, the writer only flushes if a `Write()` is still in flight
    // when `Finalize()` runs, so whether an unaligned flush happens at all
    // would depend on scheduling.
    if (i == 499) {
      ASSERT_STATUS_OK(writer.Flush().get());
    }
  }

  StatusOr<google::storage::v2::Object> metadata =
      writer.Finalize(std::move(token)).get();
  ASSERT_STATUS_OK(metadata);
  ScheduleForDelete(*metadata);

  EXPECT_EQ(metadata->bucket(), BucketName(bucket_name()).FullName());
  EXPECT_EQ(metadata->name(), object_name);
  EXPECT_EQ(metadata->size(), expected_size);
}

TEST_F(AsyncClientIntegrationTest, RewriteObject) {
  auto async = AsyncClient(TestOptions());
  auto o1 = MakeRandomObjectName();
  auto o2 = MakeRandomObjectName();

  auto constexpr kBlockSize = 4 * 1024 * 1024;
  auto insert = async
                    .InsertObject(BucketName(bucket_name()), o1,
                                  MakeRandomData(kBlockSize), AlwaysRetry())
                    .get();
  ASSERT_STATUS_OK(insert);
  ScheduleForDelete(*insert);

  // Start a rewrite, but limit each iteration to a small number of bytes, to
  // force multiple calls.
  google::storage::v2::Object metadata;
  AsyncRewriter rewriter;
  AsyncToken token;
  google::storage::v2::RewriteObjectRequest request;
  request.set_destination_name(o2);
  request.set_destination_bucket(BucketName(bucket_name()).FullName());
  request.set_source_object(o1);
  request.set_source_bucket(BucketName(bucket_name()).FullName());
  request.set_max_bytes_rewritten_per_call(1024 * 1024);
  std::tie(rewriter, token) = async.StartRewrite(std::move(request));
  while (token.valid()) {
    auto rt = rewriter.Iterate(std::move(token)).get();
    ASSERT_STATUS_OK(rt);
    google::storage::v2::RewriteResponse response;
    AsyncToken t;
    std::tie(response, t) = *std::move(rt);
    token = std::move(t);
    if (!response.has_resource()) continue;
    metadata = response.resource();
    ScheduleForDelete(metadata);
    EXPECT_FALSE(token.valid());
  }
  EXPECT_EQ(metadata.name(), o2);
  EXPECT_EQ(metadata.size(), insert->size());
}

TEST_F(AsyncClientIntegrationTest, RewriteObjectResume) {
  auto async = AsyncClient(TestOptions());
  auto destination =
      GetEnv("GOOGLE_CLOUD_CPP_STORAGE_TEST_DESTINATION_BUCKET_NAME");
  if (!destination || destination->empty()) GTEST_SKIP();

  auto constexpr kBlockSize = 4 * 1024 * 1024;
  auto source =
      async
          .InsertObject(BucketName(bucket_name()), MakeRandomObjectName(),
                        MakeRandomData(kBlockSize), AlwaysRetry())
          .get();
  ASSERT_STATUS_OK(source);
  ScheduleForDelete(*source);

  // Start a rewrite, but limit each iteration to a small number of bytes, to
  // force multiple calls.
  AsyncRewriter rewriter;
  AsyncToken token;
  auto const expected_name = MakeRandomObjectName();
  google::storage::v2::RewriteObjectRequest start_request;
  start_request.set_destination_name(expected_name);
  start_request.set_destination_bucket(BucketName(*destination).FullName());
  start_request.set_source_object(source->name());
  start_request.set_source_bucket(source->bucket());
  start_request.set_max_bytes_rewritten_per_call(1024 * 1024);
  std::tie(rewriter, token) = async.StartRewrite(start_request);

  auto rt = rewriter.Iterate(std::move(token)).get();
  ASSERT_STATUS_OK(rt);
  google::storage::v2::RewriteResponse response;
  AsyncToken t;
  std::tie(response, t) = *std::move(rt);

  // We want to resume a partially completed resume. Verify the first rewrite
  // did not complete things.
  ASSERT_THAT(response.rewrite_token(), Not(IsEmpty()));

  google::storage::v2::RewriteObjectRequest resume_request;
  resume_request.set_source_bucket(source->bucket());
  resume_request.set_source_object(source->name());
  resume_request.set_destination_bucket(BucketName(*destination).FullName());
  resume_request.set_destination_name(expected_name);
  resume_request.set_max_bytes_rewritten_per_call(1024 * 1024);
  std::tie(rewriter, token) = async.ResumeRewrite(std::move(resume_request));

  google::storage::v2::Object metadata;
  while (token.valid()) {
    auto rt = rewriter.Iterate(std::move(token)).get();
    ASSERT_STATUS_OK(rt);
    AsyncToken t;
    std::tie(response, t) = *std::move(rt);
    token = std::move(t);
    if (!response.has_resource()) continue;
    metadata = response.resource();
    ScheduleForDelete(metadata);
    EXPECT_EQ(metadata.bucket(), BucketName(*destination).FullName());
    EXPECT_EQ(metadata.name(), expected_name);
    EXPECT_EQ(metadata.size(), source->size());
    EXPECT_FALSE(token.valid());
  }
}

TEST_F(AsyncClientIntegrationTest, InsertFailure) {
  auto async = AsyncClient(TestOptions());

  auto insert = async
                    .InsertObject(BucketName(MakeRandomBucketName()),
                                  MakeRandomObjectName(), LoremIpsum())
                    .get();
  ASSERT_THAT(insert, Not(IsOk()));
}

TEST_F(AsyncClientIntegrationTest, ReadFailure) {
  auto async = AsyncClient(TestOptions());

  auto read = async
                  .ReadObject(BucketName(MakeRandomBucketName()),
                              MakeRandomObjectName())
                  .get();
  // At the moment, only connectivity errors are detected before the first
  // `Read()` call. Accept such failures too:
  if (!read) return;
  AsyncReader reader;
  AsyncToken token;
  std::tie(reader, token) = *std::move(read);
  auto payload = ReadAll(std::move(reader), std::move(token)).get();
  ASSERT_THAT(payload, Not(IsOk()));
}

TEST_F(AsyncClientIntegrationTest, ReadRangeFailure) {
  auto async = AsyncClient(TestOptions());

  auto payload =
      async
          .ReadObjectRange(BucketName(MakeRandomBucketName()),
                           MakeRandomObjectName(), /*offset=*/0, /*limit=*/1)
          .get();
  ASSERT_THAT(payload, Not(IsOk()));
}

TEST_F(AsyncClientIntegrationTest, StartBufferedUploadFailure) {
  auto async = AsyncClient(TestOptions());

  auto writer = async
                    .StartBufferedUpload(BucketName(MakeRandomBucketName()),
                                         MakeRandomObjectName())
                    .get();
  ASSERT_THAT(writer, Not(IsOk()));
}

TEST_F(AsyncClientIntegrationTest, ResumeBufferedUploadFailure) {
  auto async = AsyncClient(TestOptions());

  auto writer = async.ResumeBufferedUpload("test-only-invalid-upload-id").get();
  ASSERT_THAT(writer, Not(IsOk()));
}

TEST_F(AsyncClientIntegrationTest, StartUnbufferedUploadFailure) {
  auto async = AsyncClient(TestOptions());

  auto writer = async
                    .StartUnbufferedUpload(BucketName(MakeRandomBucketName()),
                                           MakeRandomObjectName())
                    .get();
  ASSERT_THAT(writer, Not(IsOk()));
}

TEST_F(AsyncClientIntegrationTest, ResumeUnbufferedUploadFailure) {
  auto async = AsyncClient(TestOptions());

  auto writer =
      async.ResumeUnbufferedUpload("test-only-invalid-upload-id").get();
  ASSERT_THAT(writer, Not(IsOk()));
}

TEST_F(AsyncClientIntegrationTest, ComposeObjectFailure) {
  auto async = AsyncClient(TestOptions());

  auto make_source = [](std::string name) {
    auto source = google::storage::v2::ComposeObjectRequest::SourceObject{};
    source.set_name(std::move(name));
    return source;
  };
  auto composed =
      async
          .ComposeObject(BucketName(bucket_name()), MakeRandomObjectName(),
                         {make_source(MakeRandomObjectName()),
                          make_source(MakeRandomObjectName())})
          .get();
  ASSERT_THAT(composed, Not(IsOk()));
}

TEST_F(AsyncClientIntegrationTest, DeleteObjectFailure) {
  auto async = AsyncClient(TestOptions());

  auto deleted =
      async.DeleteObject(BucketName(bucket_name()), MakeRandomObjectName())
          .get();
  ASSERT_THAT(deleted, Not(IsOk()));
}

TEST_F(AsyncClientIntegrationTest, GetBucketFailure) {
  auto async = AsyncClient(TestOptions());

  auto bucket = async.GetBucket(BucketName(MakeRandomObjectName())).get();
  ASSERT_THAT(bucket, Not(IsOk()));
}

TEST_F(AsyncClientIntegrationTest, StartRewriteFailure) {
  auto async = AsyncClient(TestOptions());

  AsyncRewriter rewriter;
  AsyncToken token;
  std::tie(rewriter, token) =
      async.StartRewrite(BucketName(bucket_name()), MakeRandomObjectName(),
                         BucketName(bucket_name()), MakeRandomObjectName());
  ASSERT_TRUE(token.valid());
  auto iteration = rewriter.Iterate(std::move(token)).get();
  ASSERT_THAT(iteration, Not(IsOk()));
}

TEST_F(AsyncClientIntegrationTest, ResumeRewriteFailure) {
  auto async = AsyncClient(TestOptions());

  AsyncRewriter rewriter;
  AsyncToken token;
  std::tie(rewriter, token) =
      async.ResumeRewrite(BucketName(bucket_name()), MakeRandomObjectName(),
                          BucketName(bucket_name()), MakeRandomObjectName(),
                          "test-only-invalid-rewrite-token");
  ASSERT_TRUE(token.valid());
  auto iteration = rewriter.Iterate(std::move(token)).get();
  ASSERT_THAT(iteration, Not(IsOk()));
}

TEST_F(AsyncClientAppendableIntegrationTest, StartAppendableObjectUploadEmpty) {
  auto async = AsyncClient(TestOptions());
  std::string const object_name = MakeRandomObjectName();

  auto w =
      async.StartAppendableObjectUpload(appendable_bucket(), object_name).get();
  ASSERT_STATUS_OK(w);
  AsyncWriter writer;
  AsyncToken token;
  std::tie(writer, token) = *std::move(w);
  bool const cleanup_registered =
      ScheduleAppendableForDelete(writer, object_name).has_value();

  auto metadata = writer.Finalize(std::move(token)).get();
  ASSERT_STATUS_OK(metadata);
  if (!cleanup_registered) ScheduleForDelete(*metadata);

  EXPECT_EQ(metadata->bucket(), appendable_bucket().FullName());
  EXPECT_EQ(metadata->name(), object_name);
  EXPECT_EQ(metadata->size(), 0);
}

TEST_F(AsyncClientAppendableIntegrationTest,
       StartAppendableObjectUploadMultiple) {
  auto async = AsyncClient(TestOptions());
  std::string const object_name = MakeRandomObjectName();
  // Create a small block to send over and over.
  auto constexpr kBlockSize = 256 * 1024;
  auto constexpr kBlockCount = 16;
  auto const block = MakeRandomData(kBlockSize);

  auto w =
      async.StartAppendableObjectUpload(appendable_bucket(), object_name).get();
  ASSERT_STATUS_OK(w);
  AsyncWriter writer;
  AsyncToken token;
  std::tie(writer, token) = *std::move(w);
  bool const cleanup_registered =
      ScheduleAppendableForDelete(writer, object_name).has_value();
  for (int i = 0; i != kBlockCount; ++i) {
    auto p = writer.Write(std::move(token), WritePayload(block)).get();
    ASSERT_STATUS_OK(p);
    token = *std::move(p);
  }

  auto metadata = writer.Finalize(std::move(token)).get();
  ASSERT_STATUS_OK(metadata);
  if (!cleanup_registered) ScheduleForDelete(*metadata);

  EXPECT_EQ(metadata->bucket(), appendable_bucket().FullName());
  EXPECT_EQ(metadata->name(), object_name);
  EXPECT_EQ(metadata->size(), kBlockCount * kBlockSize);
}

TEST_F(AsyncClientAppendableIntegrationTest, ResumeAppendableObjectUpload) {
  if (UsingEmulator()) {
    GTEST_SKIP() << "Takeover requires live Rapid bucket or testbench takeover "
                    "support";
  }
  auto async = AsyncClient(TestOptions());
  auto client = MakeIntegrationTestClient(true, TestOptions());
  std::string const object_name = MakeRandomObjectName();
  // Create a small block to send over and over.
  auto constexpr kBlockSize = 256 * 1024;
  auto constexpr kInitialBlockCount = 4;
  auto constexpr kTotalBlockCount = 4 + kInitialBlockCount;
  auto constexpr kDesiredSize = kBlockSize * kTotalBlockCount;
  auto const block = MakeRandomData(kBlockSize);

  auto w =
      async.StartAppendableObjectUpload(appendable_bucket(), object_name).get();
  ASSERT_STATUS_OK(w);
  AsyncWriter writer;
  AsyncToken token;
  std::tie(writer, token) = *std::move(w);
  std::optional<std::int64_t> scheduled_generation =
      ScheduleAppendableForDelete(writer, object_name);

  for (int i = 0; i != kInitialBlockCount - 1; ++i) {
    auto p = writer.Write(std::move(token), WritePayload(block)).get();
    ASSERT_STATUS_OK(p);
    token = *std::move(p);
  }

  ASSERT_STATUS_OK(writer.Close().get());

  // Reset the existing writer and resume the upload.
  writer = AsyncWriter();

  std::int64_t generation = 0;
  if (scheduled_generation.has_value()) {
    generation = *scheduled_generation;
  } else {
    auto object_metadata =
        client.GetObjectMetadata(appendable_bucket_name(), object_name);
    ASSERT_STATUS_OK(object_metadata);
    ScheduleForDelete(*object_metadata);
    generation = object_metadata->generation();
  }

  w = async
          .ResumeAppendableObjectUpload(appendable_bucket(), object_name,
                                        generation)
          .get();
  ASSERT_STATUS_OK(w);
  std::tie(writer, token) = *std::move(w);
  std::int64_t const persisted_offset =
      PersistedOffset(writer.PersistedState());
  ASSERT_EQ(persisted_offset,
            std::int64_t{kInitialBlockCount - 1} * kBlockSize);
  // Cast to `int` because otherwise we need to write multiple casts below.
  auto offset = static_cast<int>(persisted_offset);
  if (offset % kBlockSize != 0) {
    auto s = block.substr(offset % kBlockSize);
    auto const size = s.size();
    auto p = writer.Write(std::move(token), WritePayload(std::move(s))).get();
    ASSERT_STATUS_OK(p);
    offset += static_cast<int>(size);
    token = *std::move(p);
  }
  while (offset < kDesiredSize) {
    auto const n = std::min(kBlockSize, kDesiredSize - offset);
    auto p =
        writer.Write(std::move(token), WritePayload(block.substr(0, n))).get();
    ASSERT_STATUS_OK(p);
    offset += n;
    token = *std::move(p);
  }

  auto metadata = writer.Finalize(std::move(token)).get();
  ASSERT_STATUS_OK(metadata);

  EXPECT_EQ(metadata->bucket(), appendable_bucket().FullName());
  EXPECT_EQ(metadata->name(), object_name);
  EXPECT_EQ(metadata->size(), kDesiredSize);
}

TEST_F(AsyncClientAppendableIntegrationTest,
       ResumeFinalizedAppendableObjectUpload) {
  if (UsingEmulator()) {
    GTEST_SKIP() << "Takeover requires live Rapid bucket or testbench takeover "
                    "support";
  }
  auto async = AsyncClient(TestOptions());
  auto client = MakeIntegrationTestClient(true, TestOptions());
  std::string const object_name = MakeRandomObjectName();
  // Create a small block to send over and over.
  auto constexpr kBlockSize = static_cast<std::int64_t>(256 * 1024);
  auto const block = MakeRandomData(kBlockSize);

  auto w =
      async.StartAppendableObjectUpload(appendable_bucket(), object_name).get();
  ASSERT_STATUS_OK(w);
  AsyncWriter writer;
  AsyncToken token;
  std::tie(writer, token) = *std::move(w);
  bool const cleanup_registered =
      ScheduleAppendableForDelete(writer, object_name).has_value();

  auto metadata = writer.Finalize(std::move(token), WritePayload(block)).get();
  ASSERT_STATUS_OK(metadata);
  if (!cleanup_registered) ScheduleForDelete(*metadata);

  EXPECT_EQ(metadata->bucket(), appendable_bucket().FullName());
  EXPECT_EQ(metadata->name(), object_name);
  EXPECT_EQ(metadata->size(), kBlockSize);

  auto object_metadata =
      client.GetObjectMetadata(appendable_bucket_name(), object_name);
  ASSERT_STATUS_OK(object_metadata);
  auto m = *object_metadata;
  auto generation = m.generation();

  w = async
          .ResumeAppendableObjectUpload(appendable_bucket(), object_name,
                                        generation)
          .get();
  ASSERT_STATUS_OK(w);
  std::tie(writer, token) = *std::move(w);
  EXPECT_FALSE(token.valid());
  EXPECT_THAT(writer.PersistedState(), VariantWith<google::storage::v2::Object>(
                                           IsProtoEqual(*metadata)));
}

TEST_F(AsyncClientAppendableIntegrationTest,
       ExplicitFlushAppendableObjectUpload) {
  auto async = AsyncClient(TestOptions());
  std::string const object_name = MakeRandomObjectName();
  // Create a small block to send over and over.
  auto constexpr kBlockSize = static_cast<std::int64_t>(256 * 1024);
  auto const block = MakeRandomData(kBlockSize);

  auto w =
      async.StartAppendableObjectUpload(appendable_bucket(), object_name).get();
  ASSERT_STATUS_OK(w);
  AsyncWriter writer;
  AsyncToken token;
  std::tie(writer, token) = *std::move(w);
  bool const cleanup_registered =
      ScheduleAppendableForDelete(writer, object_name).has_value();

  auto p = writer.Write(std::move(token), WritePayload(block)).get();
  ASSERT_STATUS_OK(p);
  token = *std::move(p);

  // Explicitly flush the data.
  auto flush_status = writer.Flush().get();
  EXPECT_STATUS_OK(flush_status);

  auto metadata = writer.Finalize(std::move(token)).get();
  ASSERT_STATUS_OK(metadata);
  if (!cleanup_registered) ScheduleForDelete(*metadata);

  EXPECT_EQ(metadata->bucket(), appendable_bucket().FullName());
  EXPECT_EQ(metadata->name(), object_name);
  EXPECT_EQ(metadata->size(), kBlockSize);
}

// Tests sequential write-then-flush cycles against an appendable object upload.
// Verifies that multiple distinct Flush() calls properly track incremental
// byte watermarks.
TEST_F(AsyncClientAppendableIntegrationTest,
       SequentialWriteAndFlushAppendableObjectUpload) {
  auto async = AsyncClient(TestOptions());
  std::string const object_name = MakeRandomObjectName();
  auto constexpr kBlockSize = static_cast<std::int64_t>(64 * 1024);
  auto constexpr kIterations = 10;
  auto const block = MakeRandomData(kBlockSize);

  auto w =
      async.StartAppendableObjectUpload(appendable_bucket(), object_name).get();
  ASSERT_STATUS_OK(w);
  AsyncWriter writer;
  AsyncToken token;
  std::tie(writer, token) = *std::move(w);
  bool const cleanup_registered =
      ScheduleAppendableForDelete(writer, object_name).has_value();

  // Sequentially write blocks and issue an explicit Flush() after each write.
  std::int64_t total_written = 0;
  for (int i = 0; i < kIterations; ++i) {
    total_written += kBlockSize;
    auto p = writer.Write(std::move(token), WritePayload(block)).get();
    ASSERT_STATUS_OK(p);
    token = *std::move(p);

    // Verify each Flush() future resolves successfully and the persisted
    // watermark matches the cumulative bytes written so far.
    auto flush_status = writer.Flush().get();
    EXPECT_STATUS_OK(flush_status);

    EXPECT_EQ(PersistedOffset(writer.PersistedState()), total_written);
  }

  // Finalize the object upload and verify the total object size.
  auto metadata = writer.Finalize(std::move(token)).get();
  ASSERT_STATUS_OK(metadata);
  if (!cleanup_registered) ScheduleForDelete(*metadata);

  EXPECT_EQ(metadata->bucket(), appendable_bucket().FullName());
  EXPECT_EQ(metadata->name(), object_name);
  EXPECT_EQ(metadata->size(), total_written);
}

// Tests burst writes followed by a single Flush() against an appendable object.
TEST_F(AsyncClientAppendableIntegrationTest,
       BurstWritesWithSingleFlushAppendableObjectUpload) {
  auto async = AsyncClient(TestOptions());
  std::string const object_name = MakeRandomObjectName();
  auto constexpr kBlockSize = static_cast<std::int64_t>(32 * 1024);
  auto constexpr kBurstCount = 5;
  auto const block = MakeRandomData(kBlockSize);

  auto w =
      async.StartAppendableObjectUpload(appendable_bucket(), object_name).get();
  ASSERT_STATUS_OK(w);
  AsyncWriter writer;
  AsyncToken token;
  std::tie(writer, token) = *std::move(w);
  bool const cleanup_registered =
      ScheduleAppendableForDelete(writer, object_name).has_value();

  // Queue a burst of multiple writes without flushing between them.
  std::int64_t total_written = 0;
  for (int i = 0; i < kBurstCount; ++i) {
    total_written += kBlockSize;
    auto p = writer.Write(std::move(token), WritePayload(block)).get();
    ASSERT_STATUS_OK(p);
    token = *std::move(p);
  }

  // Issue a single Flush() and verify it confirms persistence of all burst
  // data.
  auto flush_status = writer.Flush().get();
  EXPECT_STATUS_OK(flush_status);

  EXPECT_EQ(PersistedOffset(writer.PersistedState()), total_written);

  // Finalize the object upload and verify the total object size.
  auto metadata = writer.Finalize(std::move(token)).get();
  ASSERT_STATUS_OK(metadata);
  if (!cleanup_registered) ScheduleForDelete(*metadata);

  EXPECT_EQ(metadata->size(), total_written);
}

TEST_F(AsyncClientAppendableIntegrationTest,
       AppendableObjectLifecycleEndToEnd) {
  if (UsingEmulator()) {
    GTEST_SKIP() << "Takeover requires live Rapid bucket or testbench takeover "
                    "support";
  }
  AsyncClient async(TestOptions());
  BucketName const bucket(appendable_bucket_name());
  std::string const object_name = MakeRandomObjectName();
  std::int64_t constexpr kInitialSize = 64 * 1024;
  std::int64_t constexpr kTailSize = 8 * 1024;
  std::int64_t constexpr kAppendSize = 32 * 1024;
  std::string const initial_data = MakeRandomData(kInitialSize);
  std::string const append_data = MakeRandomData(kAppendSize);

  // Create and append initial bytes, then flush so they are readable.
  StatusOr<std::pair<AsyncWriter, AsyncToken>> start =
      async.StartAppendableObjectUpload(bucket, object_name).get();
  ASSERT_STATUS_OK(start);
  AsyncWriter writer;
  AsyncToken token;
  std::tie(writer, token) = *std::move(start);
  std::optional<std::int64_t> scheduled_generation =
      ScheduleAppendableForDelete(writer, object_name);

  StatusOr<AsyncToken> write_token =
      writer.Write(std::move(token), WritePayload(initial_data)).get();
  ASSERT_STATUS_OK(write_token);
  token = *std::move(write_token);

  ASSERT_STATUS_OK(writer.Flush().get());
  EXPECT_EQ(PersistedOffset(writer.PersistedState()), kInitialSize);

  if (!scheduled_generation.has_value()) {
    scheduled_generation = ScheduleAppendableForDelete(writer, object_name);
  }
  ASSERT_TRUE(scheduled_generation.has_value());
  std::int64_t const generation = *scheduled_generation;

  // Read the flushed tail of the unfinalized object via ObjectDescriptor.
  StatusOr<ObjectDescriptor> descriptor = async.Open(bucket, object_name).get();
  ASSERT_STATUS_OK(descriptor);
  AsyncReader tail_reader;
  AsyncToken tail_token;
  std::tie(tail_reader, tail_token) = descriptor->ReadLast(kTailSize);
  StatusOr<ReadPayload> tail_payload =
      ReadAll(std::move(tail_reader), std::move(tail_token)).get();
  ASSERT_STATUS_OK(tail_payload);
  EXPECT_THAT(tail_payload->cord_contents(),
              Eq(initial_data.substr(kInitialSize - kTailSize)));

  // Take over from a second writer while the first writer is still open.
  StatusOr<std::pair<AsyncWriter, AsyncToken>> resumed =
      async.ResumeAppendableObjectUpload(bucket, object_name, generation).get();
  ASSERT_STATUS_OK(resumed);
  AsyncWriter writer2;
  AsyncToken token2;
  std::tie(writer2, token2) = *std::move(resumed);
  EXPECT_EQ(PersistedOffset(writer2.PersistedState()), kInitialSize);

  // The displaced writer must fail on subsequent finalization.
  EXPECT_THAT(
      writer.Finalize(std::move(token)).get(),
      StatusIs(AnyOf(StatusCode::kFailedPrecondition, StatusCode::kAborted)));
  writer = AsyncWriter();

  write_token =
      writer2.Write(std::move(token2), WritePayload(append_data)).get();
  ASSERT_STATUS_OK(write_token);
  token2 = *std::move(write_token);

  StatusOr<google::storage::v2::Object> metadata =
      writer2.Finalize(std::move(token2)).get();
  ASSERT_STATUS_OK(metadata);

  EXPECT_EQ(metadata->bucket(), bucket.FullName());
  EXPECT_EQ(metadata->name(), object_name);
  EXPECT_EQ(metadata->size(), kInitialSize + kAppendSize);

  // Verify the finalized object contains both the initial and appended bytes.
  StatusOr<ReadPayload> full_payload =
      ReadAll(async.ReadObject(bucket, object_name)).get();
  ASSERT_STATUS_OK(full_payload);
  EXPECT_THAT(full_payload->cord_contents(),
              Eq(absl::StrCat(initial_data, append_data)));
}

TEST_F(AsyncClientIntegrationTest, Open) {
  if (!UsingEmulator()) GTEST_SKIP();
  auto async = AsyncClient(TestOptions());
  auto client = MakeIntegrationTestClient(true, TestOptions());
  auto object_name = MakeRandomObjectName();

  auto create = client.CreateBucket(
      bucket_name(), storage::BucketMetadata{}.set_location("us-west4"));
  if (!create && create.status().code() != StatusCode::kAlreadyExists) {
    GTEST_FAIL() << "cannot create bucket: " << create.status();
  }

  auto constexpr kSize = 8 * 1024;
  auto constexpr kStride = 2 * kSize;
  auto constexpr kBlockCount = 4;
  auto const block = MakeRandomData(kSize);

  auto w =
      async.StartAppendableObjectUpload(BucketName(bucket_name()), object_name)
          .get();
  ASSERT_STATUS_OK(w);
  AsyncWriter writer;
  AsyncToken token;
  std::tie(writer, token) = *std::move(w);
  for (int i = 0; i != kBlockCount; ++i) {
    auto p = writer.Write(std::move(token), WritePayload(block)).get();
    ASSERT_STATUS_OK(p);
    token = *std::move(p);
  }

  auto metadata = writer.Finalize(std::move(token)).get();
  ASSERT_STATUS_OK(metadata);

  auto spec = google::storage::v2::BidiReadObjectSpec{};
  spec.set_bucket(BucketName(bucket_name()).FullName());
  spec.set_object(object_name);
  auto descriptor = async.Open(spec).get();
  ASSERT_STATUS_OK(descriptor);

  AsyncReader r0;
  AsyncToken t0;
  auto actual0 = std::string{};
  std::tie(r0, t0) = descriptor->Read(0 * kStride, kSize);
  while (t0.valid()) {
    auto read = r0.Read(std::move(t0)).get();
    ASSERT_STATUS_OK(read);
    ReadPayload p;
    AsyncToken t;
    std::tie(p, t) = *std::move(read);
    for (auto sv : p.contents()) actual0 += std::string(sv);
    t0 = std::move(t);
  }

  EXPECT_EQ(actual0.size(), kSize);
  client.DeleteObject(bucket_name(), object_name,
                      storage::Generation(metadata->generation()));
}

TEST_F(AsyncClientIntegrationTest, OpenExceedMaximumRange) {
  if (!UsingEmulator()) GTEST_SKIP();
  auto async = AsyncClient(TestOptions()
                               .set<storage::MaximumRangeSizeOption>(1024)
                               .set<storage::UploadChecksumValidationOption>(
                                   storage::ChecksumAlgorithm::kNone)
                               .set<storage::DownloadChecksumValidationOption>(
                                   storage::ChecksumAlgorithm::kNone));
  auto client = MakeIntegrationTestClient(true, TestOptions());
  auto object_name = MakeRandomObjectName();

  auto create = client.CreateBucket(
      bucket_name(), storage::BucketMetadata{}.set_location("us-west4"));
  if (!create && create.status().code() != StatusCode::kAlreadyExists) {
    GTEST_FAIL() << "cannot create bucket: " << create.status();
  }

  auto constexpr kSize = 2048;
  auto const block = MakeRandomData(kSize);

  auto w =
      async.StartAppendableObjectUpload(BucketName(bucket_name()), object_name)
          .get();
  ASSERT_STATUS_OK(w);
  AsyncWriter writer;
  AsyncToken token;
  std::tie(writer, token) = *std::move(w);
  auto p = writer.Write(std::move(token), WritePayload(block)).get();
  ASSERT_STATUS_OK(p);
  token = *std::move(p);

  auto metadata = writer.Finalize(std::move(token)).get();
  ASSERT_STATUS_OK(metadata);

  auto spec = google::storage::v2::BidiReadObjectSpec{};
  spec.set_bucket(BucketName(bucket_name()).FullName());
  spec.set_object(object_name);
  auto descriptor = async.Open(spec).get();
  ASSERT_STATUS_OK(descriptor);

  AsyncReader r0;
  AsyncToken t0;
  auto actual0 = std::string{};
  std::tie(r0, t0) = descriptor->Read(0, kSize);
  while (t0.valid()) {
    auto read = r0.Read(std::move(t0)).get();
    ASSERT_STATUS_OK(read);
    ReadPayload p;
    AsyncToken t;
    std::tie(p, t) = *std::move(read);
    for (auto sv : p.contents()) actual0 += std::string(sv);
    t0 = std::move(t);
  }

  EXPECT_EQ(actual0.size(), kSize);
  client.DeleteObject(bucket_name(), object_name,
                      storage::Generation(metadata->generation()));
}

TEST_F(AsyncClientIntegrationTest, OpenWithChecksumValidation) {
  if (!UsingEmulator()) GTEST_SKIP();
  auto async = AsyncClient(TestOptions()
                               .set<storage::UploadChecksumValidationOption>(
                                   storage::ChecksumAlgorithm::kCrc32c)
                               .set<storage::DownloadChecksumValidationOption>(
                                   storage::ChecksumAlgorithm::kCrc32c));
  auto client = MakeIntegrationTestClient(true, TestOptions());
  auto object_name = MakeRandomObjectName();

  auto create = client.CreateBucket(
      bucket_name(), storage::BucketMetadata{}.set_location("us-west4"));
  if (!create && create.status().code() != StatusCode::kAlreadyExists) {
    GTEST_FAIL() << "cannot create bucket: " << create.status();
  }

  auto constexpr kSize = 8 * 1024;
  auto const block = MakeRandomData(kSize);

  auto metadata =
      async.InsertObject(BucketName(bucket_name()), object_name, block).get();
  ASSERT_STATUS_OK(metadata);

  auto spec = google::storage::v2::BidiReadObjectSpec{};
  spec.set_bucket(BucketName(bucket_name()).FullName());
  spec.set_object(object_name);
  auto descriptor = async.Open(spec).get();
  ASSERT_STATUS_OK(descriptor);

  AsyncReader r0;
  AsyncToken t0;
  auto actual0 = std::string{};
  std::tie(r0, t0) = descriptor->Read(0, kSize);
  while (t0.valid()) {
    auto read = r0.Read(std::move(t0)).get();
    ASSERT_STATUS_OK(read);
    ReadPayload p;
    AsyncToken t;
    std::tie(p, t) = *std::move(read);
    for (auto sv : p.contents()) actual0 += std::string(sv);
    t0 = std::move(t);
  }

  EXPECT_EQ(actual0.size(), kSize);
  EXPECT_EQ(actual0, block);
  client.DeleteObject(bucket_name(), object_name,
                      storage::Generation(metadata->generation()));
}

// Verifies that opening an object with multiple initial disjoint read ranges
// properly pre-warms all ranges and that subsequent Read calls for those exact
// ranges return the expected byte contents.
TEST_F(AsyncClientIntegrationTest, MultiRangeOpenMultipleDisjointRanges) {
  if (!UsingEmulator()) GTEST_SKIP();
  auto async = AsyncClient(TestOptions());
  auto client = MakeIntegrationTestClient(true, TestOptions());
  auto object_name = MakeRandomObjectName();

  StatusOr<storage::BucketMetadata> create = client.CreateBucket(
      bucket_name(), storage::BucketMetadata{}.set_location("us-west4"));
  if (!create && create.status().code() != StatusCode::kAlreadyExists) {
    GTEST_FAIL() << "cannot create bucket: " << create.status();
  }

  // Populate object with random test data (32 KB total payload size).
  auto constexpr kSize = 32 * 1024;
  auto const block = MakeRandomData(kSize);

  StatusOr<std::pair<AsyncWriter, AsyncToken>> w =
      async.StartAppendableObjectUpload(BucketName(bucket_name()), object_name)
          .get();
  ASSERT_STATUS_OK(w);
  AsyncWriter writer;
  AsyncToken token;
  std::tie(writer, token) = *std::move(w);
  StatusOr<AsyncToken> p =
      writer.Write(std::move(token), WritePayload(block)).get();
  ASSERT_STATUS_OK(p);
  token = *std::move(p);

  auto metadata = writer.Finalize(std::move(token)).get();
  ASSERT_STATUS_OK(metadata);

  // Specify 3 non-overlapping, disjoint initial byte ranges with Open:
  //   Range 1: [0, 1024)
  //   Range 2: [4096, 5120)
  //   Range 3: [16384, 17408)
  AsyncClient::InitialReadRanges ranges;
  ranges.initial_ranges = {{0, 1024}, {4096, 1024}, {16384, 1024}};
  auto descriptor =
      async.Open(BucketName(bucket_name()), object_name, std::move(ranges))
          .get();
  ASSERT_STATUS_OK(descriptor);

  // Read Range 1 ([0, 1024)) and assert it hits pre-warmed cache with
  // correct content.
  std::string actual1;
  {
    AsyncReader r;
    AsyncToken t;
    std::tie(r, t) = descriptor->Read(0, 1024);
    while (t.valid()) {
      auto read = r.Read(std::move(t)).get();
      ASSERT_STATUS_OK(read);
      ReadPayload p;
      std::tie(p, t) = *std::move(read);
      for (std::string_view sv : p.contents()) absl::StrAppend(&actual1, sv);
    }
  }
  EXPECT_EQ(actual1.size(), 1024);
  EXPECT_EQ(actual1, block.substr(0, 1024));

  // Read Range 2 ([4096, 5120)) and assert exact match.
  std::string actual2;
  {
    AsyncReader r;
    AsyncToken t;
    std::tie(r, t) = descriptor->Read(4096, 1024);
    while (t.valid()) {
      auto read = r.Read(std::move(t)).get();
      ASSERT_STATUS_OK(read);
      ReadPayload p;
      std::tie(p, t) = *std::move(read);
      for (std::string_view sv : p.contents()) absl::StrAppend(&actual2, sv);
    }
  }
  EXPECT_EQ(actual2.size(), 1024);
  EXPECT_EQ(actual2, block.substr(4096, 1024));

  // Read Range 3 ([16384, 17408)) and assert exact match.
  std::string actual3;
  {
    AsyncReader r;
    AsyncToken t;
    std::tie(r, t) = descriptor->Read(16384, 1024);
    while (t.valid()) {
      auto read = r.Read(std::move(t)).get();
      ASSERT_STATUS_OK(read);
      ReadPayload p;
      std::tie(p, t) = *std::move(read);
      for (std::string_view sv : p.contents()) absl::StrAppend(&actual3, sv);
    }
  }
  EXPECT_EQ(actual3.size(), 1024);
  EXPECT_EQ(actual3, block.substr(16384, 1024));
  client.DeleteObject(bucket_name(), object_name,
                      storage::Generation(metadata->generation()));
}

// Verifies teardown safety: when an ObjectDescriptor with active pre-warming
// streams goes out of scope before data is consumed, the underlying gRPC
// streams are safely cancelled and torn down without leaks, or unhandled
// exceptions.
TEST_F(AsyncClientIntegrationTest, MultiRangeOpenDestructorTeardown) {
  if (!UsingEmulator()) GTEST_SKIP();
  auto async = AsyncClient(TestOptions());
  auto client = MakeIntegrationTestClient(true, TestOptions());
  auto object_name = MakeRandomObjectName();

  auto create = client.CreateBucket(
      bucket_name(), storage::BucketMetadata{}.set_location("us-west4"));
  if (!create && create.status().code() != StatusCode::kAlreadyExists) {
    GTEST_FAIL() << "cannot create bucket: " << create.status();
  }

  // Create 1 MB object payload.
  auto constexpr kSize = 1024 * 1024;
  auto const block = MakeRandomData(kSize);

  auto w =
      async.StartAppendableObjectUpload(BucketName(bucket_name()), object_name)
          .get();
  ASSERT_STATUS_OK(w);
  AsyncWriter writer;
  AsyncToken token;
  std::tie(writer, token) = *std::move(w);
  auto p = writer.Write(std::move(token), WritePayload(block)).get();
  ASSERT_STATUS_OK(p);
  token = *std::move(p);

  auto metadata = writer.Finalize(std::move(token)).get();
  ASSERT_STATUS_OK(metadata);

  {
    // Open descriptor with a 1 MB initial range.
    AsyncClient::InitialReadRanges ranges;
    ranges.initial_ranges = {{0, 1024 * 1024}};
    auto descriptor =
        async.Open(BucketName(bucket_name()), object_name, std::move(ranges))
            .get();
    ASSERT_STATUS_OK(descriptor);
    // Force immediate destructor invocation on descriptor while streams are
    // actively pre-warming. This tests proper stream cancellation/finish on
    // teardown.
  }

  // Ensure bucket cleanup proceeds without issues.
  client.DeleteObject(bucket_name(), object_name,
                      storage::Generation(metadata->generation()));
}

TEST_F(AsyncClientIntegrationTest, OpenInitialReadRangesFullObject) {
  if (!UsingEmulator()) GTEST_SKIP();
  auto async = AsyncClient(TestOptions());
  auto client = MakeIntegrationTestClient(true, TestOptions());
  std::string const object_name = MakeRandomObjectName();

  StatusOr<storage::BucketMetadata> create = client.CreateBucket(
      bucket_name(), storage::BucketMetadata{}.set_location("us-west4"));
  if (!create && create.status().code() != StatusCode::kAlreadyExists) {
    GTEST_FAIL() << "cannot create bucket: " << create.status();
  }

  // Use 3 MiB (> 2 MiB MAX_READ_CHUNK_BYTES, < 5 MiB default pre-warm buffer
  // limit) so both bounded and unbounded `{0, 0}` pre-warmed reads span
  // multiple chunks without triggering pacing eviction.
  std::int64_t constexpr kSize = 3 * 1024 * 1024;
  std::string const block = MakeRandomData(kSize);
  StatusOr<google::storage::v2::Object> metadata =
      async
          .InsertObject(BucketName(bucket_name()), object_name, block,
                        AlwaysRetry())
          .get();
  ASSERT_STATUS_OK(metadata);
  ScheduleForDelete(*metadata);
  EXPECT_TRUE(metadata->checksums().has_crc32c());
  EXPECT_THAT(metadata->checksums().md5_hash(), Not(IsEmpty()));

  for (ChecksumAlgorithm const algo :
       {ChecksumAlgorithm::kCrc32c, ChecksumAlgorithm::kMD5}) {
    SCOPED_TRACE(algo == ChecksumAlgorithm::kCrc32c ? "algorithm=kCrc32c"
                                                    : "algorithm=kMD5");
    Options const read_options =
        TestOptions().set<DownloadChecksumValidationOption>(algo);

    {
      AsyncClient::InitialReadRanges ranges;
      ranges.initial_ranges = {{0, kSize}};
      StatusOr<ObjectDescriptor> descriptor =
          async
              .Open(BucketName(bucket_name()), object_name, std::move(ranges),
                    read_options)
              .get();
      ASSERT_STATUS_OK(descriptor);

      std::string actual_bounded;
      actual_bounded.reserve(kSize);
      AsyncReader reader;
      AsyncToken token;
      std::tie(reader, token) = descriptor->Read(0, kSize);
      while (token.valid()) {
        StatusOr<std::pair<ReadPayload, AsyncToken>> read =
            reader.Read(std::move(token)).get();
        ASSERT_STATUS_OK(read);
        ReadPayload payload;
        std::tie(payload, token) = *std::move(read);
        for (std::string_view sv : payload.contents()) {
          absl::StrAppend(&actual_bounded, sv);
        }
      }
      EXPECT_EQ(actual_bounded, block);
    }

    {
      AsyncClient::InitialReadRanges ranges;
      ranges.initial_ranges = {{0, 0}};
      StatusOr<ObjectDescriptor> descriptor =
          async
              .Open(BucketName(bucket_name()), object_name, std::move(ranges),
                    read_options)
              .get();
      ASSERT_STATUS_OK(descriptor);

      std::string actual_unbounded;
      actual_unbounded.reserve(kSize);
      AsyncReader reader;
      AsyncToken token;
      std::tie(reader, token) = descriptor->ReadFromOffset(0);
      while (token.valid()) {
        StatusOr<std::pair<ReadPayload, AsyncToken>> read =
            reader.Read(std::move(token)).get();
        ASSERT_STATUS_OK(read);
        ReadPayload payload;
        std::tie(payload, token) = *std::move(read);
        for (std::string_view sv : payload.contents()) {
          absl::StrAppend(&actual_unbounded, sv);
        }
      }
      EXPECT_EQ(actual_unbounded, block);
    }
  }
}

TEST_F(AsyncClientIntegrationTest, DestroyReaderWithPendingRead) {
  auto async = AsyncClient(TestOptions());
  auto object_name = MakeRandomObjectName();
  auto constexpr kSize = 16 * 1024 * 1024;
  StatusOr<google::storage::v2::Object> insert =
      async
          .InsertObject(BucketName(bucket_name()), object_name,
                        std::string(kSize, 'x'), AlwaysRetry())
          .get();
  ASSERT_STATUS_OK(insert);
  ScheduleForDelete(*insert);

  StatusOr<std::pair<AsyncReader, AsyncToken>> r =
      async.ReadObject(BucketName(bucket_name()), object_name).get();
  ASSERT_STATUS_OK(r);
  auto reader = std::make_unique<AsyncReader>(std::move(r->first));
  StatusOr<std::pair<ReadPayload, AsyncToken>> p =
      reader->Read(std::move(r->second)).get();
  ASSERT_STATUS_OK(p);
  ASSERT_TRUE(p->second.valid());
  auto pending = reader->Read(std::move(p->second));
  // Destroy the reader while the second `Read()` may be pending.
  reader.reset();
  Status const status = pending.get().status();
  EXPECT_THAT(status.code(), AnyOf(StatusCode::kOk, StatusCode::kCancelled));
}

/// @test Verify destroying an `ObjectDescriptor` while a range `Read()` is in
/// progress completes the reader without hanging.
TEST_F(AsyncClientIntegrationTest, DestroyObjectDescriptorDuringRead) {
  if (!UsingEmulator()) GTEST_SKIP();
  AsyncClient async(TestOptions());
  Client client = MakeIntegrationTestClient(true, TestOptions());
  std::string const object_name = MakeRandomObjectName();

  StatusOr<BucketMetadata> create = client.CreateBucket(
      bucket_name(), BucketMetadata{}.set_location("us-west4"));
  if (!create && create.status().code() != StatusCode::kAlreadyExists) {
    GTEST_FAIL() << "cannot create bucket: " << create.status();
  }

  std::int64_t constexpr kSize = 16 * 1024 * 1024;
  StatusOr<google::storage::v2::Object> insert =
      async
          .InsertObject(BucketName(bucket_name()), object_name,
                        std::string(static_cast<std::size_t>(kSize), 'x'),
                        AlwaysRetry())
          .get();
  ASSERT_STATUS_OK(insert);
  ScheduleForDelete(*insert);

  google::storage::v2::BidiReadObjectSpec spec;
  spec.set_bucket(BucketName(bucket_name()).FullName());
  spec.set_object(object_name);
  StatusOr<ObjectDescriptor> opened = async.Open(spec).get();
  ASSERT_STATUS_OK(opened);
  auto descriptor = std::make_unique<ObjectDescriptor>(*std::move(opened));

  AsyncReader reader;
  AsyncToken token;
  std::tie(reader, token) = descriptor->Read(0, kSize);
  StatusOr<std::pair<ReadPayload, AsyncToken>> first =
      reader.Read(std::move(token)).get();
  ASSERT_STATUS_OK(first);
  ASSERT_TRUE(first->second.valid());

  future<StatusOr<std::pair<ReadPayload, AsyncToken>>> pending =
      reader.Read(std::move(first->second));
  // Destroy the descriptor while the second `Read()` may be pending.
  descriptor.reset();
  // Drain any chunks already buffered before cancellation until the reader
  // reaches its terminal status.
  StatusOr<std::pair<ReadPayload, AsyncToken>> next = pending.get();
  while (next && next->second.valid()) {
    next = reader.Read(std::move(next->second)).get();
  }
  EXPECT_THAT(next.status().code(),
              AnyOf(StatusCode::kOk, StatusCode::kCancelled));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_STORAGE_HAVE_GRPC
