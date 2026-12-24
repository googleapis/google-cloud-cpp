// Copyright 2025 Google LLC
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

#include "google/cloud/bigtable/internal/partial_result_set_source.h"
#include "google/cloud/bigtable/internal/crc32c.h"
#include "google/cloud/bigtable/mocks/mock_query_row.h"
#include "google/cloud/bigtable/options.h"
#include "google/cloud/bigtable/query_row.h"
#include "google/cloud/bigtable/testing/mock_partial_result_set_reader.h"
#include "google/cloud/bigtable/value.h"
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
#include "google/cloud/bigtable/internal/metrics.h"
#include "google/cloud/bigtable/internal/table_schema_metrics.h"
#include "google/cloud/testing_util/fake_clock.h"
#if !defined(_WIN32) && !defined(__MACH__)
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#endif
#endif
#include "google/cloud/options.h"
#include "google/cloud/testing_util/is_proto_equal.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "absl/strings/substitute.h"
#include "google/bigtable/v2/data.pb.h"
#include <google/protobuf/text_format.h>
#include <gmock/gmock.h>
#include <grpcpp/grpcpp.h>
#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::StatusIs;
using ::google::protobuf::TextFormat;
using ::testing::_;
using ::testing::Return;
using ::testing::UnitTest;

std::string CurrentTestName() {
  return UnitTest::GetInstance()->current_test_info()->name();
}

struct StringOption {
  using Type = std::string;
};

// Create the `PartialResultSetSource` within an `OptionsSpan` that has its
// `StringOption` set to the current test name, so that we might check that
// all `PartialResultSetReader` calls happen within a matching span.
StatusOr<std::unique_ptr<bigtable::ResultSourceInterface>>
CreatePartialResultSetSource(
    std::optional<google::bigtable::v2::ResultSetMetadata> metadata,
    std::shared_ptr<OperationContext> operation_context,
    std::unique_ptr<PartialResultSetReader> reader, Options opts = {},
    bool invoke_on_done = true) {
  internal::OptionsSpan span(internal::MergeOptions(
      std::move(opts.set<StringOption>(CurrentTestName())),
      internal::CurrentOptions()));
  return PartialResultSetSource::Create(std::move(metadata),
                                        std::move(operation_context),
                                        std::move(reader), invoke_on_done);
}

// Returns a functor that will return the argument after expecting that the
// current `StringOption` matches the test name.
template <typename T>
std::function<T()> ResultMock(T const& result) {
  return [result]() {
    EXPECT_EQ(internal::CurrentOptions().get<StringOption>(),
              CurrentTestName());
    return result;
  };
}

MATCHER_P(IsValidAndEquals, expected,
          "Verifies that a StatusOr<QueryRow> contains the given QueryRow") {
  return arg && *arg == expected;
}

#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
class MockMetric : public TableSchemaMetric {
 public:
  MOCK_METHOD(void, PreCall,
              (opentelemetry::context::Context const&, PreCallParams const&),
              (override));
  MOCK_METHOD(void, PostCall,
              (opentelemetry::context::Context const&,
               grpc::ClientContext const&, PostCallParams const&),
              (override));
  MOCK_METHOD(void, OnDone,
              (opentelemetry::context::Context const&, OnDoneParams const&),
              (override));
  MOCK_METHOD(void, ElementRequest,
              (opentelemetry::context::Context const&,
               ElementRequestParams const&),
              (override));
  MOCK_METHOD(void, ElementDelivery,
              (opentelemetry::context::Context const&,
               ElementDeliveryParams const&),
              (override));
  MOCK_METHOD(std::unique_ptr<TableSchemaMetric>, clone,
              (TableResourceLabels const& resource_labels,
               TableDataLabels const& data_labels),
              (const, override));
};
#endif  // GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS

/// @test Verify the behavior when the initial `Read()` fails.
TEST(PartialResultSetSourceTest, InitialReadFailure) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_shared<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(0);
  EXPECT_CALL(*mock_metric, PostCall).Times(0);
  EXPECT_CALL(*mock_metric, OnDone)
      .WillOnce([](opentelemetry::context::Context const&,
                   OnDoneParams const& p) -> void {
        EXPECT_THAT(p.operation_status, StatusIs(StatusCode::kInvalidArgument));
      });
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  // Normally std::make_shared would be used here, but some weird type deduction
  // is preventing it.
  // NOLINTNEXTLINE(modernize-make-shared)
  auto operation_context = std::shared_ptr<OperationContext>(
      new OperationContext({mock_metric}, clock));
#else
  auto operation_context = std::make_shared<OperationContext>();
#endif

  auto grpc_reader =
      std::make_unique<bigtable_testing::MockPartialResultSetReader>();
  EXPECT_CALL(*grpc_reader, Read(_, _))
      .WillOnce([](std::optional<std::string> const&,
                   UnownedPartialResultSet&) { return false; });
  EXPECT_CALL(*grpc_reader, Finish())
      .WillOnce(ResultMock(Status(StatusCode::kInvalidArgument, "invalid")));
  EXPECT_CALL(*grpc_reader, TryCancel()).Times(0);

  internal::OptionsSpan overlay(Options{}.set<StringOption>("uh-oh"));
  auto reader = CreatePartialResultSetSource(
      std::nullopt, std::move(operation_context), std::move(grpc_reader));
  EXPECT_THAT(reader, StatusIs(StatusCode::kInvalidArgument, "invalid"));
}

/**
 * @test Verify the behavior when the response does not contain data.
 */
TEST(PartialResultSetSourceTest, MissingRowTypeNoData) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_shared<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(0);
  EXPECT_CALL(*mock_metric, PostCall).Times(0);
  EXPECT_CALL(*mock_metric, OnDone)
      .WillOnce([](opentelemetry::context::Context const&,
                   OnDoneParams const& p) -> void {
        EXPECT_THAT(p.operation_status, IsOk());
      });
  EXPECT_CALL(*mock_metric, ElementRequest).Times(1);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(1);
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  // Normally std::make_shared would be used here, but some weird type deduction
  // is preventing it.
  // NOLINTNEXTLINE(modernize-make-shared)
  auto operation_context = std::shared_ptr<OperationContext>(
      new OperationContext({mock_metric}, clock));
#else
  auto operation_context = std::make_shared<OperationContext>();
#endif

  auto constexpr kText = R"pb(
    proto_rows_batch: {}
  )pb";
  google::bigtable::v2::PartialResultSet response;
  ASSERT_TRUE(TextFormat::ParseFromString(kText, &response));

  auto grpc_reader =
      std::make_unique<bigtable_testing::MockPartialResultSetReader>();
  EXPECT_CALL(*grpc_reader, Read(_, _))
      .WillOnce([&response](std::optional<std::string> const&,
                            UnownedPartialResultSet& result) {
        result.result = response;
        return true;
      })
      .WillOnce(Return(false));
  EXPECT_CALL(*grpc_reader, Finish()).WillOnce(ResultMock(Status()));
  EXPECT_CALL(*grpc_reader, TryCancel()).Times(0);

  grpc::ClientContext context;
  EXPECT_CALL(*grpc_reader, context)
      .Times(2)
      .WillRepeatedly([&]() -> grpc::ClientContext const& { return context; });

  internal::OptionsSpan overlay(Options{}.set<StringOption>("uh-oh"));
  auto reader = CreatePartialResultSetSource(
      google::bigtable::v2::ResultSetMetadata{}, std::move(operation_context),
      std::move(grpc_reader));
  ASSERT_STATUS_OK(reader);
  EXPECT_THAT((*reader)->NextRow(), IsValidAndEquals(bigtable::QueryRow{}));
}

/// @test Verify a single response is handled correctly.
TEST(PartialResultSetSourceTest, SingleResponse) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_shared<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(0);
  EXPECT_CALL(*mock_metric, PostCall).Times(0);
  EXPECT_CALL(*mock_metric, OnDone)
      .WillOnce([](opentelemetry::context::Context const&,
                   OnDoneParams const& p) -> void {
        EXPECT_THAT(p.operation_status, IsOk());
      });
  EXPECT_CALL(*mock_metric, ElementRequest).Times(2);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(2);
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  // Normally std::make_shared would be used here, but some weird type deduction
  // is preventing it.
  // NOLINTNEXTLINE(modernize-make-shared)
  auto operation_context = std::shared_ptr<OperationContext>(
      new OperationContext({mock_metric}, clock));
#else
  auto operation_context = std::make_shared<OperationContext>();
#endif

  auto constexpr kResultMetadataText = R"pb(
    proto_schema {
      columns {
        name: "user_id"
        type { string_type {} }
      }
      columns {
        name: "email"
        type { string_type {} }
      }
      columns {
        name: "name"
        type { string_type {} }
      }
    }
  )pb";
  google::bigtable::v2::ResultSetMetadata metadata;
  ASSERT_TRUE(TextFormat::ParseFromString(kResultMetadataText, &metadata));
  auto constexpr kProtoRowsText = R"pb(
    values { string_value: "r1" }
    values { string_value: "f1" }
    values { string_value: "q1" }
  )pb";
  google::bigtable::v2::ProtoRows proto_rows;
  ASSERT_TRUE(TextFormat::ParseFromString(kProtoRowsText, &proto_rows));
  std::string binary_batch_data = proto_rows.SerializeAsString();
  auto correct_checksum =
      static_cast<uint32_t>(bigtable_internal::Crc32c(binary_batch_data));
  std::string partial_result_set_text =
      absl::Substitute(R"pb(
                         proto_rows_batch: {
                           batch_data: "$0",
                         },
                         resume_token: "AAAAAWVyZXN1bWVfdG9rZW4=",
                         reset: true,
                         estimated_batch_size: 31,
                         batch_checksum: $1
                       )pb",
                       binary_batch_data, correct_checksum);
  google::bigtable::v2::PartialResultSet response;
  ASSERT_TRUE(TextFormat::ParseFromString(partial_result_set_text, &response));

  auto grpc_reader =
      std::make_unique<bigtable_testing::MockPartialResultSetReader>();
  EXPECT_CALL(*grpc_reader, Read(_, _))
      .WillOnce([&response](std::optional<std::string> const&,
                            UnownedPartialResultSet& result) {
        result.result = response;
        return true;
      })
      .WillOnce(Return(false));
  EXPECT_CALL(*grpc_reader, Finish()).WillOnce(ResultMock(Status()));
  EXPECT_CALL(*grpc_reader, TryCancel()).Times(0);
  grpc::ClientContext context;
  EXPECT_CALL(*grpc_reader, context)
      .Times(4)
      .WillRepeatedly([&]() -> grpc::ClientContext const& { return context; });

  auto reader = CreatePartialResultSetSource(
      metadata, std::move(operation_context), std::move(grpc_reader));
  ASSERT_STATUS_OK(reader);
  auto row = (*reader)->NextRow();
  ASSERT_STATUS_OK(row);
  auto first_row = *row;
  ASSERT_EQ(first_row.values().size(), 3);
  EXPECT_EQ(*row->values().at(0).get<std::string>(), "r1");
  EXPECT_EQ(*row->values().at(1).get<std::string>(), "f1");
  EXPECT_EQ(*row->values().at(2).get<std::string>(), "q1");

  EXPECT_THAT((*reader)->NextRow(), IsValidAndEquals(bigtable::QueryRow{}));
}

TEST(PartialResultSetSourceTest, ChecksumMismatch) {
  auto operation_context = std::make_shared<OperationContext>();

  auto constexpr kResultMetadataText = R"pb(
    proto_schema {
      columns {
        name: "user_id"
        type { string_type {} }
      }
    }
  )pb";
  google::bigtable::v2::ResultSetMetadata metadata;
  ASSERT_TRUE(TextFormat::ParseFromString(kResultMetadataText, &metadata));
  auto constexpr kProtoRowsText = R"pb(
    values { string_value: "r1" }
  )pb";
  google::bigtable::v2::ProtoRows proto_rows;
  ASSERT_TRUE(TextFormat::ParseFromString(kProtoRowsText, &proto_rows));
  std::string binary_batch_data = proto_rows.SerializeAsString();
  std::string partial_result_set_text =
      absl::Substitute(R"pb(
                         proto_rows_batch: {
                           batch_data: "$0",
                         },
                         resume_token: "AAAAAWVyZXN1bWVfdG9rZW4=",
                         reset: true,
                         estimated_batch_size: 31,
                         batch_checksum: 12345
                       )pb",
                       binary_batch_data);
  google::bigtable::v2::PartialResultSet response;
  ASSERT_TRUE(TextFormat::ParseFromString(partial_result_set_text, &response));

  auto grpc_reader =
      std::make_unique<bigtable_testing::MockPartialResultSetReader>();
  EXPECT_CALL(*grpc_reader, Read(_, _))
      .WillOnce([&response](std::optional<std::string> const&,
                            UnownedPartialResultSet& result) {
        result.result = response;
        return true;
      });
  EXPECT_CALL(*grpc_reader, TryCancel()).Times(0);
  grpc::ClientContext context;
  EXPECT_CALL(*grpc_reader, context)
      .WillRepeatedly([&]() -> grpc::ClientContext const& { return context; });

  auto reader = CreatePartialResultSetSource(
      metadata, std::move(operation_context), std::move(grpc_reader));
  EXPECT_THAT(reader,
              StatusIs(StatusCode::kInternal, "Unexpected checksum mismatch"));
}

/**
 * @test Verify the behavior when we get an incomplete Row.
 */
TEST(PartialResultSetSourceTest, MultipleResponses) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_shared<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(0);
  EXPECT_CALL(*mock_metric, PostCall).Times(0);
  EXPECT_CALL(*mock_metric, OnDone)
      .WillOnce([](opentelemetry::context::Context const&,
                   OnDoneParams const& p) -> void {
        EXPECT_THAT(p.operation_status, IsOk());
      });
  EXPECT_CALL(*mock_metric, ElementRequest).Times(4);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(4);
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  // Normally std::make_shared would be used here, but some weird type deduction
  // is preventing it.
  // NOLINTNEXTLINE(modernize-make-shared)
  auto operation_context = std::shared_ptr<OperationContext>(
      new OperationContext({mock_metric}, clock));
#else
  auto operation_context = std::make_shared<OperationContext>();
#endif

  auto constexpr kResultMetadataText = R"pb(
    proto_schema {
      columns {
        name: "user_id"
        type { string_type {} }
      }
      columns {
        name: "email"
        type { string_type {} }
      }
      columns {
        name: "name"
        type { string_type {} }
      }
    }
  )pb";
  google::bigtable::v2::ResultSetMetadata metadata;
  ASSERT_TRUE(TextFormat::ParseFromString(kResultMetadataText, &metadata));

  std::array<char const*, 3> proto_rows_text{{
      R"pb(
        values { string_value: "a1" }
        values { string_value: "a2" }
        values { string_value: "a3" }
      )pb",
      R"pb(
        values { string_value: "b1" }
        values { string_value: "b2" }
        values { string_value: "b3" }
      )pb",
      R"pb(
        values { string_value: "c1" }
        values { string_value: "c2" }
        values { string_value: "c3" }
      )pb",
  }};

  std::vector<google::bigtable::v2::PartialResultSet> responses;
  for (auto const* text : proto_rows_text) {
    google::bigtable::v2::ProtoRows proto_rows;
    ASSERT_TRUE(TextFormat::ParseFromString(text, &proto_rows));
    std::string binary_batch_data = proto_rows.SerializeAsString();
    auto correct_checksum =
        static_cast<uint32_t>(bigtable_internal::Crc32c(binary_batch_data));
    std::string partial_result_set_text = absl::Substitute(
        R"pb(
          proto_rows_batch: {
            batch_data: "$0",
          },
          resume_token: "AAAAAWVyZXN1bWVfdG9rZW4=",
          reset: true,
          estimated_batch_size: 31,
          batch_checksum: $1
        )pb",
        binary_batch_data, correct_checksum);
    google::bigtable::v2::PartialResultSet response;
    ASSERT_TRUE(
        TextFormat::ParseFromString(partial_result_set_text, &response));
    responses.push_back(std::move(response));
  }

  auto grpc_reader =
      std::make_unique<bigtable_testing::MockPartialResultSetReader>();
  EXPECT_CALL(*grpc_reader, Read(_, _))
      .WillOnce([&responses](std::optional<std::string> const&,
                             UnownedPartialResultSet& result) {
        result.result = responses[0];
        return true;
      })
      .WillOnce([&responses](std::optional<std::string> const&,
                             UnownedPartialResultSet& result) {
        result.result = responses[1];
        return true;
      })
      .WillOnce([&responses](std::optional<std::string> const&,
                             UnownedPartialResultSet& result) {
        result.result = responses[2];
        return true;
      })
      .WillOnce(Return(false));
  EXPECT_CALL(*grpc_reader, Finish()).WillOnce(ResultMock(Status()));
  EXPECT_CALL(*grpc_reader, TryCancel()).Times(0);
  grpc::ClientContext context;
  EXPECT_CALL(*grpc_reader, context)
      .Times(8)
      .WillRepeatedly([&]() -> grpc::ClientContext const& { return context; });

  auto reader = CreatePartialResultSetSource(
      metadata, std::move(operation_context), std::move(grpc_reader));
  ASSERT_STATUS_OK(reader);

  auto row0 = (*reader)->NextRow();
  ASSERT_STATUS_OK(row0);
  ASSERT_EQ(row0->values().size(), 3);
  EXPECT_EQ(*row0->values().at(0).get<std::string>(), "a1");
  EXPECT_EQ(*row0->values().at(1).get<std::string>(), "a2");
  EXPECT_EQ(*row0->values().at(2).get<std::string>(), "a3");

  auto row1 = (*reader)->NextRow();
  ASSERT_STATUS_OK(row1);
  ASSERT_EQ(row1->values().size(), 3);
  EXPECT_EQ(*row1->values().at(0).get<std::string>(), "b1");
  EXPECT_EQ(*row1->values().at(1).get<std::string>(), "b2");
  EXPECT_EQ(*row1->values().at(2).get<std::string>(), "b3");

  auto row2 = (*reader)->NextRow();
  ASSERT_STATUS_OK(row2);
  ASSERT_EQ(row2->values().size(), 3);
  EXPECT_EQ(*row2->values().at(0).get<std::string>(), "c1");
  EXPECT_EQ(*row2->values().at(1).get<std::string>(), "c2");
  EXPECT_EQ(*row2->values().at(2).get<std::string>(), "c3");

  EXPECT_THAT((*reader)->NextRow(), IsValidAndEquals(bigtable::QueryRow{}));
}

TEST(PartialResultSetSourceTest, NestedMapsWithDuplicateKeys) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_shared<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(0);
  EXPECT_CALL(*mock_metric, PostCall).Times(0);
  EXPECT_CALL(*mock_metric, OnDone)
      .WillOnce([](opentelemetry::context::Context const&,
                   OnDoneParams const& p) -> void {
        EXPECT_THAT(p.operation_status, IsOk());
      });
  EXPECT_CALL(*mock_metric, ElementRequest).Times(2);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(2);
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  // NOLINTNEXTLINE(modernize-make-shared)
  std::shared_ptr<OperationContext> operation_context(
      new OperationContext({mock_metric}, clock));
#else
  auto operation_context = std::make_shared<OperationContext>();
#endif

  char constexpr kResultMetadataText[] = R"pb(
    proto_schema {
      columns {
        name: "arr_map"
        type {
          array_type {
            element_type {
              map_type {
                key_type { string_type {} }
                value_type { int64_type {} }
              }
            }
          }
        }
      }
      columns {
        name: "struct_map"
        type {
          struct_type {
            fields {
              field_name: "label"
              type { string_type {} }
            }
            fields {
              field_name: "attrs"
              type {
                map_type {
                  key_type { bytes_type {} }
                  value_type { string_type {} }
                }
              }
            }
          }
        }
      }
      columns {
        name: "nested_map"
        type {
          map_type {
            key_type { string_type {} }
            value_type {
              map_type {
                key_type { string_type {} }
                value_type { int64_type {} }
              }
            }
          }
        }
      }
    }
  )pb";
  google::bigtable::v2::ResultSetMetadata metadata;
  ASSERT_TRUE(TextFormat::ParseFromString(kResultMetadataText, &metadata));

  char constexpr kProtoRowsText[] = R"pb(
    values {
      array_value {
        values {
          array_value {
            values {
              array_value {
                values { string_value: "k" }
                values { int_value: 1 }
              }
            }
            values {
              array_value {
                values { string_value: "other" }
                values { int_value: 10 }
              }
            }
            values {
              array_value {
                values { string_value: "k" }
                values { int_value: 2 }
              }
            }
          }
        }
      }
    }
    values {
      array_value {
        values { string_value: "item" }
        values {
          array_value {
            values {
              array_value {
                values { bytes_value: "q" }
                values { string_value: "first" }
              }
            }
            values {
              array_value {
                values { bytes_value: "q" }
                values { string_value: "second" }
              }
            }
          }
        }
      }
    }
    values {
      array_value {
        values {
          array_value {
            values { string_value: "outer" }
            values {
              array_value {
                values {
                  array_value {
                    values { string_value: "inner" }
                    values { int_value: 10 }
                  }
                }
              }
            }
          }
        }
        values {
          array_value {
            values { string_value: "outer" }
            values {
              array_value {
                values {
                  array_value {
                    values { string_value: "inner" }
                    values { int_value: 30 }
                  }
                }
                values {
                  array_value {
                    values { string_value: "inner" }
                    values { int_value: 40 }
                  }
                }
              }
            }
          }
        }
      }
    }
  )pb";
  google::bigtable::v2::ProtoRows proto_rows;
  ASSERT_TRUE(TextFormat::ParseFromString(kProtoRowsText, &proto_rows));
  std::string binary_batch_data = proto_rows.SerializeAsString();
  std::uint32_t const correct_checksum =
      bigtable_internal::Crc32c(binary_batch_data);
  google::bigtable::v2::PartialResultSet response;
  response.mutable_proto_rows_batch()->set_batch_data(binary_batch_data);
  response.set_resume_token("AAAAAWVyZXN1bWVfdG9rZW4=");
  response.set_reset(true);
  response.set_estimated_batch_size(
      static_cast<std::int32_t>(binary_batch_data.size()));
  response.set_batch_checksum(correct_checksum);

  auto grpc_reader =
      std::make_unique<bigtable_testing::MockPartialResultSetReader>();
  EXPECT_CALL(*grpc_reader, Read(_, _))
      .WillOnce([&response](std::optional<std::string> const&,
                            UnownedPartialResultSet& result) {
        result.result = response;
        return true;
      })
      .WillOnce(Return(false));
  EXPECT_CALL(*grpc_reader, Finish()).WillOnce(ResultMock(Status()));
  EXPECT_CALL(*grpc_reader, TryCancel()).Times(0);
  grpc::ClientContext context;
  EXPECT_CALL(*grpc_reader, context)
      .Times(4)
      .WillRepeatedly([&]() -> grpc::ClientContext const& { return context; });

  StatusOr<std::unique_ptr<bigtable::ResultSourceInterface>> reader =
      CreatePartialResultSetSource(metadata, std::move(operation_context),
                                   std::move(grpc_reader));
  ASSERT_STATUS_OK(reader);

  StatusOr<bigtable::QueryRow> row = (*reader)->NextRow();
  ASSERT_STATUS_OK(row);
  ASSERT_EQ(row->values().size(), 3);

  using StringIntMap = std::unordered_map<std::string, std::int64_t>;
  using ArrMap = std::vector<StringIntMap>;
  ArrMap const expected_arr_map = {StringIntMap{{"other", 10}, {"k", 2}}};
  EXPECT_THAT(row->values().at(0).get<ArrMap>(),
              IsOkAndHolds(expected_arr_map));
  EXPECT_EQ(row->values().at(0), bigtable::Value(expected_arr_map));

  using InnerBytesMap = std::unordered_map<bigtable::Bytes, std::string>;
  using StructMap = std::tuple<std::pair<std::string, std::string>,
                               std::pair<std::string, InnerBytesMap>>;
  StructMap const expected_struct_map = std::make_tuple(
      std::make_pair(std::string("label"), std::string("item")),
      std::make_pair(std::string("attrs"),
                     InnerBytesMap{{bigtable::Bytes("q"), "second"}}));
  EXPECT_THAT(row->values().at(1).get<StructMap>(),
              IsOkAndHolds(expected_struct_map));
  EXPECT_EQ(row->values().at(1), bigtable::Value(expected_struct_map));

  using NestedMap = std::unordered_map<std::string, StringIntMap>;
  NestedMap const expected_nested_map = {
      {"outer", StringIntMap{{"inner", 40}}}};
  EXPECT_THAT(row->values().at(2).get<NestedMap>(),
              IsOkAndHolds(expected_nested_map));
  EXPECT_EQ(row->values().at(2), bigtable::Value(expected_nested_map));

  EXPECT_THAT((*reader)->NextRow(), IsValidAndEquals(bigtable::QueryRow{}));
}

/**
 * @test Verify the behavior when we get an incomplete Row.
 */
TEST(PartialResultSetSourceTest, ResponseWithNoValues) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_shared<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(0);
  EXPECT_CALL(*mock_metric, PostCall).Times(0);
  EXPECT_CALL(*mock_metric, OnDone)
      .WillOnce([](opentelemetry::context::Context const&,
                   OnDoneParams const& p) -> void {
        EXPECT_THAT(p.operation_status, IsOk());
      });
  EXPECT_CALL(*mock_metric, ElementRequest).Times(2);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(2);
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  // Normally std::make_shared would be used here, but some weird type deduction
  // is preventing it.
  // NOLINTNEXTLINE(modernize-make-shared)
  auto operation_context = std::shared_ptr<OperationContext>(
      new OperationContext({mock_metric}, clock));
#else
  auto operation_context = std::make_shared<OperationContext>();
#endif

  auto constexpr kResultMetadataText = R"pb(
    proto_schema {
      columns {
        name: "user_id"
        type { string_type {} }
      }
    }
  )pb";
  google::bigtable::v2::ResultSetMetadata metadata;
  ASSERT_TRUE(TextFormat::ParseFromString(kResultMetadataText, &metadata));

  std::array<char const*, 3> proto_rows_text{{
      R"pb(
        values { string_value: "a1" }
      )pb",
      R"pb(
      )pb",
      R"pb(
      )pb"}};

  std::vector<google::bigtable::v2::PartialResultSet> responses;
  for (auto const* text : proto_rows_text) {
    google::bigtable::v2::ProtoRows proto_rows;
    ASSERT_TRUE(TextFormat::ParseFromString(text, &proto_rows));
    std::string binary_batch_data = proto_rows.SerializeAsString();
    auto correct_checksum =
        static_cast<uint32_t>(bigtable_internal::Crc32c(binary_batch_data));
    std::string partial_result_set_text = absl::Substitute(
        R"pb(
          proto_rows_batch: {
            batch_data: "$0",
          },
          resume_token: "AAAAAWVyZXN1bWVfdG9rZW4=",
          reset: true,
          estimated_batch_size: 31,
          batch_checksum: $1
        )pb",
        binary_batch_data, correct_checksum);
    google::bigtable::v2::PartialResultSet response;
    ASSERT_TRUE(
        TextFormat::ParseFromString(partial_result_set_text, &response));
    responses.push_back(std::move(response));
  }

  auto grpc_reader =
      std::make_unique<bigtable_testing::MockPartialResultSetReader>();
  EXPECT_CALL(*grpc_reader, Read(_, _))
      .WillOnce([&responses](std::optional<std::string> const&,
                             UnownedPartialResultSet& result) {
        result.result = responses[0];
        return true;
      })
      .WillOnce([&responses](std::optional<std::string> const&,
                             UnownedPartialResultSet& result) {
        result.result = responses[1];
        return true;
      })
      .WillOnce([&responses](std::optional<std::string> const&,
                             UnownedPartialResultSet& result) {
        result.result = responses[2];
        return true;
      })
      .WillOnce(Return(false));
  EXPECT_CALL(*grpc_reader, Finish()).WillOnce(ResultMock(Status()));
  EXPECT_CALL(*grpc_reader, TryCancel()).Times(0);
  grpc::ClientContext context;
  EXPECT_CALL(*grpc_reader, context)
      .Times(4)
      .WillRepeatedly([&]() -> grpc::ClientContext const& { return context; });

  internal::OptionsSpan overlay(Options{}.set<StringOption>("uh-oh"));
  auto reader = CreatePartialResultSetSource(
      metadata, std::move(operation_context), std::move(grpc_reader));
  ASSERT_STATUS_OK(reader);

  // Verify the returned row is correct.
  EXPECT_THAT((*reader)->NextRow(),
              IsValidAndEquals(bigtable_mocks::MakeQueryRow(
                  {{"user_id", bigtable::Value("a1")}})));

  // At end of stream, we get an 'ok' response with an empty row.
  EXPECT_THAT((*reader)->NextRow(), IsValidAndEquals(bigtable::QueryRow{}));
}

TEST(PartialResultSetSourceTest, ResumptionDiscardsUncommittedBufferedRows) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_shared<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(0);
  EXPECT_CALL(*mock_metric, PostCall).Times(0);
  EXPECT_CALL(*mock_metric, OnDone)
      .WillOnce([](opentelemetry::context::Context const&,
                   OnDoneParams const& p) -> void {
        EXPECT_THAT(p.operation_status, IsOk());
      });
  EXPECT_CALL(*mock_metric, ElementRequest).Times(2);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(2);
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  // NOLINTNEXTLINE(modernize-make-shared)
  auto operation_context = std::shared_ptr<OperationContext>(
      new OperationContext({mock_metric}, clock));
#else
  auto operation_context = std::make_shared<OperationContext>();
#endif

  char constexpr kResultMetadataText[] = R"pb(
    proto_schema {
      columns {
        name: "user_id"
        type { string_type {} }
      }
    }
  )pb";
  google::bigtable::v2::ResultSetMetadata metadata;
  ASSERT_TRUE(TextFormat::ParseFromString(kResultMetadataText, &metadata));

  google::bigtable::v2::ProtoRows uncommitted_rows;
  uncommitted_rows.add_values()->set_string_value("stale-row");
  std::string uncommitted_bytes = uncommitted_rows.SerializeAsString();
  google::bigtable::v2::PartialResultSet uncommitted_response;
  uncommitted_response.mutable_proto_rows_batch()->set_batch_data(
      uncommitted_bytes);
  uncommitted_response.set_batch_checksum(
      bigtable_internal::Crc32c(uncommitted_bytes));
  uncommitted_response.set_reset(true);

  google::bigtable::v2::PartialResultSet progress_response;
  progress_response.set_resume_token("progress-token");
  progress_response.set_reset(false);

  google::bigtable::v2::ProtoRows committed_rows;
  committed_rows.add_values()->set_string_value("committed-row");
  std::string committed_bytes = committed_rows.SerializeAsString();
  google::bigtable::v2::PartialResultSet committed_response;
  committed_response.mutable_proto_rows_batch()->set_batch_data(
      committed_bytes);
  committed_response.set_batch_checksum(
      bigtable_internal::Crc32c(committed_bytes));
  committed_response.set_resume_token("sentinel-token");
  committed_response.set_reset(false);

  auto grpc_reader =
      std::make_unique<bigtable_testing::MockPartialResultSetReader>();
  EXPECT_CALL(*grpc_reader, Read(_, _))
      .WillOnce([&uncommitted_response](std::optional<std::string> const& token,
                                        UnownedPartialResultSet& result) {
        EXPECT_EQ(token, std::optional<std::string>(""));
        result.result = uncommitted_response;
        result.resumption = false;
        return true;
      })
      .WillOnce([&progress_response](std::optional<std::string> const& token,
                                     UnownedPartialResultSet& result) {
        EXPECT_EQ(token, std::optional<std::string>(""));
        result.result = progress_response;
        result.resumption = true;
        return true;
      })
      .WillOnce([&committed_response](std::optional<std::string> const& token,
                                      UnownedPartialResultSet& result) {
        EXPECT_EQ(token, std::optional<std::string>("progress-token"));
        result.result = committed_response;
        result.resumption = false;
        return true;
      })
      .WillOnce([](std::optional<std::string> const& token,
                   UnownedPartialResultSet&) {
        EXPECT_EQ(token, std::optional<std::string>("sentinel-token"));
        return false;
      });
  EXPECT_CALL(*grpc_reader, Finish()).WillOnce(ResultMock(Status()));
  EXPECT_CALL(*grpc_reader, TryCancel()).Times(0);
  grpc::ClientContext context;
  EXPECT_CALL(*grpc_reader, context)
      .WillRepeatedly([&]() -> grpc::ClientContext const& { return context; });

  internal::OptionsSpan overlay(Options{}.set<StringOption>("uh-oh"));
  StatusOr<std::unique_ptr<bigtable::ResultSourceInterface>> reader =
      CreatePartialResultSetSource(metadata, std::move(operation_context),
                                   std::move(grpc_reader));
  ASSERT_THAT(reader, IsOk());

  EXPECT_THAT((*reader)->NextRow(),
              IsValidAndEquals(bigtable_mocks::MakeQueryRow(
                  {{"user_id", bigtable::Value("committed-row")}})));
  EXPECT_THAT((*reader)->NextRow(), IsValidAndEquals(bigtable::QueryRow{}));
}

TEST(PartialResultSetSourceTest, ResumptionDiscardsPartialReadBuffer) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_shared<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(0);
  EXPECT_CALL(*mock_metric, PostCall).Times(0);
  EXPECT_CALL(*mock_metric, OnDone)
      .WillOnce([](opentelemetry::context::Context const&,
                   OnDoneParams const& p) -> void {
        EXPECT_THAT(p.operation_status, IsOk());
      });
  EXPECT_CALL(*mock_metric, ElementRequest).Times(2);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(2);
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  // NOLINTNEXTLINE(modernize-make-shared)
  auto operation_context = std::shared_ptr<OperationContext>(
      new OperationContext({mock_metric}, clock));
#else
  auto operation_context = std::make_shared<OperationContext>();
#endif

  char constexpr kResultMetadataText[] = R"pb(
    proto_schema {
      columns {
        name: "user_id"
        type { string_type {} }
      }
    }
  )pb";
  google::bigtable::v2::ResultSetMetadata metadata;
  ASSERT_TRUE(TextFormat::ParseFromString(kResultMetadataText, &metadata));

  google::bigtable::v2::ProtoRows stream1_rows;
  stream1_rows.add_values()->set_string_value("interrupted-row");
  std::string stream1_bytes = stream1_rows.SerializeAsString();
  ASSERT_GT(stream1_bytes.size(), 2U);
  google::bigtable::v2::PartialResultSet partial_response;
  partial_response.mutable_proto_rows_batch()->set_batch_data(
      stream1_bytes.substr(0, stream1_bytes.size() / 2));
  partial_response.set_reset(false);

  google::bigtable::v2::ProtoRows stream2_rows;
  stream2_rows.add_values()->set_string_value("resumed-row");
  std::string stream2_bytes = stream2_rows.SerializeAsString();
  google::bigtable::v2::PartialResultSet resumed_response;
  resumed_response.mutable_proto_rows_batch()->set_batch_data(stream2_bytes);
  resumed_response.set_batch_checksum(bigtable_internal::Crc32c(stream2_bytes));
  resumed_response.set_resume_token("sentinel-token");
  resumed_response.set_reset(false);

  auto grpc_reader =
      std::make_unique<bigtable_testing::MockPartialResultSetReader>();
  EXPECT_CALL(*grpc_reader, Read(_, _))
      .WillOnce([&partial_response](std::optional<std::string> const& token,
                                    UnownedPartialResultSet& result) {
        EXPECT_EQ(token, std::optional<std::string>(""));
        result.result = partial_response;
        result.resumption = false;
        return true;
      })
      .WillOnce([&resumed_response](std::optional<std::string> const& token,
                                    UnownedPartialResultSet& result) {
        EXPECT_EQ(token, std::optional<std::string>(""));
        result.result = resumed_response;
        result.resumption = true;
        return true;
      })
      .WillOnce([](std::optional<std::string> const& token,
                   UnownedPartialResultSet&) {
        EXPECT_EQ(token, std::optional<std::string>("sentinel-token"));
        return false;
      });
  EXPECT_CALL(*grpc_reader, Finish()).WillOnce(ResultMock(Status()));
  EXPECT_CALL(*grpc_reader, TryCancel()).Times(0);
  grpc::ClientContext context;
  EXPECT_CALL(*grpc_reader, context)
      .WillRepeatedly([&]() -> grpc::ClientContext const& { return context; });

  internal::OptionsSpan overlay(Options{}.set<StringOption>("uh-oh"));
  StatusOr<std::unique_ptr<bigtable::ResultSourceInterface>> reader =
      CreatePartialResultSetSource(metadata, std::move(operation_context),
                                   std::move(grpc_reader));
  ASSERT_THAT(reader, IsOk());

  EXPECT_THAT((*reader)->NextRow(),
              IsValidAndEquals(bigtable_mocks::MakeQueryRow(
                  {{"user_id", bigtable::Value("resumed-row")}})));
  EXPECT_THAT((*reader)->NextRow(), IsValidAndEquals(bigtable::QueryRow{}));
}

TEST(PartialResultSetSourceTest, ZeroColumnsWithEmptyProtoRows) {
  auto operation_context = std::make_shared<OperationContext>();
  google::bigtable::v2::ResultSetMetadata metadata;

  // Encode an unknown varint field (field 6 = 1) so read_buffer_ is non-empty,
  // ProtoRows::ParseFromString succeeds, and proto_rows_.values() is empty.
  std::string const binary_batch_data("\x30\x01", 2);
  std::uint32_t const correct_checksum =
      bigtable_internal::Crc32c(binary_batch_data);
  google::bigtable::v2::PartialResultSet response;
  response.mutable_proto_rows_batch()->set_batch_data(binary_batch_data);
  response.set_resume_token("AAAAAWVyZXN1bWVfdG9rZW4=");
  response.set_reset(true);
  response.set_estimated_batch_size(2);
  response.set_batch_checksum(correct_checksum);

  auto grpc_reader =
      std::make_unique<bigtable_testing::MockPartialResultSetReader>();
  EXPECT_CALL(*grpc_reader, Read(_, _))
      .WillOnce([&response](std::optional<std::string> const&,
                            UnownedPartialResultSet& result) {
        result.result = response;
        return true;
      })
      .WillOnce(Return(false));
  EXPECT_CALL(*grpc_reader, Finish()).WillOnce(ResultMock(Status()));
  EXPECT_CALL(*grpc_reader, TryCancel()).Times(0);
  grpc::ClientContext context;
  EXPECT_CALL(*grpc_reader, context)
      .Times(2)
      .WillRepeatedly([&]() -> grpc::ClientContext const& { return context; });

  StatusOr<std::unique_ptr<bigtable::ResultSourceInterface>> reader =
      CreatePartialResultSetSource(metadata, std::move(operation_context),
                                   std::move(grpc_reader));
  ASSERT_STATUS_OK(reader);
  EXPECT_THAT((*reader)->NextRow(), IsValidAndEquals(bigtable::QueryRow{}));
}

TEST(PartialResultSetSourceTest, ZeroColumnsWithNonEmptyProtoRows) {
  auto operation_context = std::make_shared<OperationContext>();
  google::bigtable::v2::ResultSetMetadata metadata;

  google::bigtable::v2::ProtoRows proto_rows;
  proto_rows.add_values()->set_string_value("r1");
  std::string const binary_batch_data = proto_rows.SerializeAsString();
  std::uint32_t const correct_checksum =
      bigtable_internal::Crc32c(binary_batch_data);
  google::bigtable::v2::PartialResultSet response;
  response.mutable_proto_rows_batch()->set_batch_data(binary_batch_data);
  response.set_resume_token("AAAAAWVyZXN1bWVfdG9rZW4=");
  response.set_reset(true);
  response.set_estimated_batch_size(
      static_cast<std::int32_t>(binary_batch_data.size()));
  response.set_batch_checksum(correct_checksum);

  auto grpc_reader =
      std::make_unique<bigtable_testing::MockPartialResultSetReader>();
  EXPECT_CALL(*grpc_reader, Read(_, _))
      .WillOnce([&response](std::optional<std::string> const&,
                            UnownedPartialResultSet& result) {
        result.result = response;
        return true;
      });
  EXPECT_CALL(*grpc_reader, TryCancel()).Times(0);
  grpc::ClientContext context;
  EXPECT_CALL(*grpc_reader, context)
      .WillRepeatedly([&]() -> grpc::ClientContext const& { return context; });

  StatusOr<std::unique_ptr<bigtable::ResultSourceInterface>> reader =
      CreatePartialResultSetSource(metadata, std::move(operation_context),
                                   std::move(grpc_reader));
  EXPECT_THAT(reader, StatusIs(StatusCode::kInternal,
                               "ResultSetMetadata has no columns, but "
                               "ProtoRows contains values"));
}

/// @test Verify that streaming RPC errors during execution are surfaced
/// rather than masked as uncommitted rows.
TEST(PartialResultSetSourceTest, StreamErrorWithUncommittedRows) {
  auto operation_context = std::make_shared<OperationContext>();

  constexpr char const* kResultMetadataText = R"pb(
    proto_schema {
      columns {
        name: "user_id"
        type { string_type {} }
      }
    }
  )pb";
  google::bigtable::v2::ResultSetMetadata metadata;
  ASSERT_TRUE(TextFormat::ParseFromString(kResultMetadataText, &metadata));
  constexpr char const* kProtoRowsText = R"pb(
    values { string_value: "r1" }
  )pb";
  google::bigtable::v2::ProtoRows proto_rows;
  ASSERT_TRUE(TextFormat::ParseFromString(kProtoRowsText, &proto_rows));
  std::string binary_batch_data = proto_rows.SerializeAsString();
  auto const correct_checksum =
      static_cast<std::uint32_t>(bigtable_internal::Crc32c(binary_batch_data));
  std::string partial_result_set_text =
      absl::Substitute(R"pb(
                         proto_rows_batch: {
                           batch_data: "$0",
                         },
                         reset: true,
                         estimated_batch_size: 31,
                         batch_checksum: $1
                       )pb",
                       binary_batch_data, correct_checksum);
  google::bigtable::v2::PartialResultSet response;
  ASSERT_TRUE(TextFormat::ParseFromString(partial_result_set_text, &response));

  auto grpc_reader =
      std::make_unique<bigtable_testing::MockPartialResultSetReader>();
  EXPECT_CALL(*grpc_reader, Read(_, _))
      .WillOnce([&response](std::optional<std::string> const&,
                            UnownedPartialResultSet& result) {
        result.result = response;
        return true;
      })
      .WillOnce(Return(false));
  EXPECT_CALL(*grpc_reader, Finish())
      .WillOnce(ResultMock(Status(StatusCode::kUnavailable, "try-again")));
  EXPECT_CALL(*grpc_reader, TryCancel()).Times(0);
  grpc::ClientContext context;
  EXPECT_CALL(*grpc_reader, context)
      .WillRepeatedly([&]() -> grpc::ClientContext const& { return context; });

  StatusOr<std::unique_ptr<bigtable::ResultSourceInterface>> reader =
      CreatePartialResultSetSource(metadata, std::move(operation_context),
                                   std::move(grpc_reader));
  ASSERT_THAT(reader, IsOk());
  EXPECT_THAT((*reader)->NextRow(),
              StatusIs(StatusCode::kUnavailable, "try-again"));
}

/// @test Verify that a stream cleanly ending with uncommitted rows produces an
/// INTERNAL error.
TEST(PartialResultSetSourceTest, UncommittedRowsAtCleanEndOfStream) {
  auto operation_context = std::make_shared<OperationContext>();

  constexpr char const* kResultMetadataText = R"pb(
    proto_schema {
      columns {
        name: "user_id"
        type { string_type {} }
      }
    }
  )pb";
  google::bigtable::v2::ResultSetMetadata metadata;
  ASSERT_TRUE(TextFormat::ParseFromString(kResultMetadataText, &metadata));
  constexpr char const* kProtoRowsText = R"pb(
    values { string_value: "r1" }
  )pb";
  google::bigtable::v2::ProtoRows proto_rows;
  ASSERT_TRUE(TextFormat::ParseFromString(kProtoRowsText, &proto_rows));
  std::string binary_batch_data = proto_rows.SerializeAsString();
  auto const correct_checksum =
      static_cast<std::uint32_t>(bigtable_internal::Crc32c(binary_batch_data));
  std::string partial_result_set_text =
      absl::Substitute(R"pb(
                         proto_rows_batch: {
                           batch_data: "$0",
                         },
                         reset: true,
                         estimated_batch_size: 31,
                         batch_checksum: $1
                       )pb",
                       binary_batch_data, correct_checksum);
  google::bigtable::v2::PartialResultSet response;
  ASSERT_TRUE(TextFormat::ParseFromString(partial_result_set_text, &response));

  auto grpc_reader =
      std::make_unique<bigtable_testing::MockPartialResultSetReader>();
  EXPECT_CALL(*grpc_reader, Read(_, _))
      .WillOnce([&response](std::optional<std::string> const&,
                            UnownedPartialResultSet& result) {
        result.result = response;
        return true;
      })
      .WillOnce(Return(false));
  EXPECT_CALL(*grpc_reader, Finish()).WillOnce(ResultMock(Status()));
  EXPECT_CALL(*grpc_reader, TryCancel()).Times(0);
  grpc::ClientContext context;
  EXPECT_CALL(*grpc_reader, context)
      .WillRepeatedly([&]() -> grpc::ClientContext const& { return context; });

  StatusOr<std::unique_ptr<bigtable::ResultSourceInterface>> reader =
      CreatePartialResultSetSource(metadata, std::move(operation_context),
                                   std::move(grpc_reader));
  ASSERT_THAT(reader, IsOk());
  EXPECT_THAT(
      (*reader)->NextRow(),
      StatusIs(StatusCode::kInternal, "Stream ended with uncommitted rows."));
}

TEST(PartialResultSetSourceTest, ChecksumMismatchReportsErrorToOnDone) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_shared<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(0);
  EXPECT_CALL(*mock_metric, PostCall).Times(0);
  EXPECT_CALL(*mock_metric, OnDone)
      .WillOnce([](opentelemetry::context::Context const&,
                   OnDoneParams const& p) -> void {
        EXPECT_THAT(
            p.operation_status,
            StatusIs(StatusCode::kInternal, "Unexpected checksum mismatch"));
      });
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  // NOLINTNEXTLINE(modernize-make-shared)
  auto operation_context = std::shared_ptr<OperationContext>(
      new OperationContext({mock_metric}, clock));
#else
  auto operation_context = std::make_shared<OperationContext>();
#endif

  auto constexpr kResultMetadataText = R"pb(
    proto_schema {
      columns {
        name: "user_id"
        type { string_type {} }
      }
    }
  )pb";
  google::bigtable::v2::ResultSetMetadata metadata;
  ASSERT_TRUE(TextFormat::ParseFromString(kResultMetadataText, &metadata));
  auto constexpr kProtoRowsText = R"pb(
    values { string_value: "r1" }
  )pb";
  google::bigtable::v2::ProtoRows proto_rows;
  ASSERT_TRUE(TextFormat::ParseFromString(kProtoRowsText, &proto_rows));
  std::string binary_batch_data = proto_rows.SerializeAsString();
  std::string partial_result_set_text =
      absl::Substitute(R"pb(
                         proto_rows_batch: {
                           batch_data: "$0",
                         },
                         resume_token: "AAAAAWVyZXN1bWVfdG9rZW4=",
                         reset: true,
                         estimated_batch_size: 31,
                         batch_checksum: 12345
                       )pb",
                       binary_batch_data);
  google::bigtable::v2::PartialResultSet response;
  ASSERT_TRUE(TextFormat::ParseFromString(partial_result_set_text, &response));

  auto grpc_reader =
      std::make_unique<bigtable_testing::MockPartialResultSetReader>();
  EXPECT_CALL(*grpc_reader, Read(_, _))
      .WillOnce([&response](std::optional<std::string> const&,
                            UnownedPartialResultSet& result) {
        result.result = response;
        return true;
      });
  EXPECT_CALL(*grpc_reader, TryCancel()).Times(0);
  grpc::ClientContext context;
  EXPECT_CALL(*grpc_reader, context)
      .WillRepeatedly([&]() -> grpc::ClientContext const& { return context; });

  auto reader = CreatePartialResultSetSource(
      metadata, std::move(operation_context), std::move(grpc_reader));
  EXPECT_THAT(reader,
              StatusIs(StatusCode::kInternal, "Unexpected checksum mismatch"));
}

TEST(PartialResultSetSourceTest, InvokeOnDoneFalseSkipsOnDone) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_shared<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(0);
  EXPECT_CALL(*mock_metric, PostCall).Times(0);
  EXPECT_CALL(*mock_metric, OnDone).Times(0);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(1);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(1);
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  // NOLINTNEXTLINE(modernize-make-shared)
  auto operation_context = std::shared_ptr<OperationContext>(
      new OperationContext({mock_metric}, clock));
#else
  auto operation_context = std::make_shared<OperationContext>();
#endif

  auto constexpr kText = R"pb(
    proto_rows_batch: {}
  )pb";
  google::bigtable::v2::PartialResultSet response;
  ASSERT_TRUE(TextFormat::ParseFromString(kText, &response));

  auto grpc_reader =
      std::make_unique<bigtable_testing::MockPartialResultSetReader>();
  EXPECT_CALL(*grpc_reader, Read(_, _))
      .WillOnce([&response](std::optional<std::string> const&,
                            UnownedPartialResultSet& result) {
        result.result = response;
        return true;
      })
      .WillOnce(Return(false));
  EXPECT_CALL(*grpc_reader, Finish()).WillOnce(ResultMock(Status()));
  EXPECT_CALL(*grpc_reader, TryCancel()).Times(0);
  grpc::ClientContext context;
  EXPECT_CALL(*grpc_reader, context)
      .Times(2)
      .WillRepeatedly([&]() -> grpc::ClientContext const& { return context; });

  auto reader = CreatePartialResultSetSource(
      google::bigtable::v2::ResultSetMetadata{}, std::move(operation_context),
      std::move(grpc_reader), Options{}, /*invoke_on_done=*/false);
  ASSERT_STATUS_OK(reader);
  EXPECT_THAT((*reader)->NextRow(), IsValidAndEquals(bigtable::QueryRow{}));
}

#if !defined(_WIN32) && !defined(__MACH__)
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
TEST(PartialResultSetSourceTest,
     ApplicationBlockingLatencySkipsInitialElementRequest) {
  auto mock_histogram = std::make_unique<testing_util::MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(::testing::A<double>(),
             ::testing::A<opentelemetry::common::KeyValueIterable const&>(),
             ::testing::A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value, opentelemetry::common::KeyValueIterable const&,
                   opentelemetry::context::Context const&) {
        EXPECT_DOUBLE_EQ(value, 12.0);
      })
      .WillOnce([](double value, opentelemetry::common::KeyValueIterable const&,
                   opentelemetry::context::Context const&) {
        EXPECT_DOUBLE_EQ(value, 8.0);
      });

  opentelemetry::nostd::shared_ptr<testing_util::MockMeter> mock_meter =
      std::make_shared<testing_util::MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, ::testing::Eq("application_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<testing_util::MockMeterProvider>
      mock_provider = std::make_shared<testing_util::MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
#endif
        return mock_meter;
      });

  ApplicationBlockingLatency metric("scope", mock_provider);
  auto cloned_metric = std::shared_ptr<Metric>(metric.clone(
      TableResourceLabels{"p", "i", "t", "", ""},
      TableDataLabels{"ExecuteQuery", "true", "c", "u", "ap", ""}));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  clock->SetTime(std::chrono::steady_clock::time_point{} +
                 std::chrono::hours(48));
  // NOLINTNEXTLINE(modernize-make-shared)
  auto operation_context = std::shared_ptr<OperationContext>(
      new OperationContext({std::move(cloned_metric)}, clock));

  auto constexpr kResultMetadataText = R"pb(
    proto_schema {
      columns {
        name: "user_id"
        type { string_type {} }
      }
    }
  )pb";
  google::bigtable::v2::ResultSetMetadata metadata;
  ASSERT_TRUE(TextFormat::ParseFromString(kResultMetadataText, &metadata));
  auto constexpr kProtoRowsText = R"pb(
    values { string_value: "r1" }
    values { string_value: "r2" }
  )pb";
  google::bigtable::v2::ProtoRows proto_rows;
  ASSERT_TRUE(TextFormat::ParseFromString(kProtoRowsText, &proto_rows));
  std::string binary_batch_data = proto_rows.SerializeAsString();
  auto const correct_checksum =
      static_cast<std::uint32_t>(bigtable_internal::Crc32c(binary_batch_data));
  std::string partial_result_set_text =
      absl::Substitute(R"pb(
                         proto_rows_batch: {
                           batch_data: "$0",
                         },
                         resume_token: "token-1",
                         reset: true,
                         estimated_batch_size: 31,
                         batch_checksum: $1
                       )pb",
                       binary_batch_data, correct_checksum);
  google::bigtable::v2::PartialResultSet response;
  ASSERT_TRUE(TextFormat::ParseFromString(partial_result_set_text, &response));

  auto grpc_reader =
      std::make_unique<bigtable_testing::MockPartialResultSetReader>();
  EXPECT_CALL(*grpc_reader, Read(_, _))
      .WillOnce([&response](std::optional<std::string> const&,
                            UnownedPartialResultSet& result) {
        result.result = response;
        return true;
      })
      .WillOnce(Return(false));
  EXPECT_CALL(*grpc_reader, Finish()).WillOnce(ResultMock(Status()));
  EXPECT_CALL(*grpc_reader, TryCancel()).Times(0);
  grpc::ClientContext context;
  EXPECT_CALL(*grpc_reader, context)
      .Times(6)
      .WillRepeatedly([&]() -> grpc::ClientContext const& { return context; });

  {
    auto reader = CreatePartialResultSetSource(
        metadata, std::move(operation_context), std::move(grpc_reader));
    ASSERT_STATUS_OK(reader);

    auto row1 = (*reader)->NextRow();
    ASSERT_STATUS_OK(row1);
    clock->AdvanceTime(std::chrono::milliseconds(12));

    auto row2 = (*reader)->NextRow();
    ASSERT_STATUS_OK(row2);
    clock->AdvanceTime(std::chrono::milliseconds(8));

    EXPECT_THAT((*reader)->NextRow(), IsValidAndEquals(bigtable::QueryRow{}));
  }
}
#endif  // GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
#endif  // !defined(_WIN32) && !defined(__MACH__)

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google
