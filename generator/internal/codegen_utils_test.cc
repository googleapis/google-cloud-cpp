// Copyright 2020 Google LLC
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

#include "generator/internal/codegen_utils.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>

namespace google {
namespace cloud {
namespace generator_internal {
namespace {

using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::StatusIs;
using ::testing::AllOf;
using ::testing::Contains;
using ::testing::ContainsRegex;
using ::testing::HasSubstr;
using ::testing::Pair;

TEST(LocalInclude, Success) {
  EXPECT_EQ("#include \"google/cloud/status.h\"\n",
            LocalInclude("google/cloud/status.h"));
}

TEST(LocalInclude, Empty) {
  std::string const empty;
  EXPECT_EQ(empty, LocalInclude(""));
}

TEST(SystemInclude, Success) {
  EXPECT_EQ("#include <vector>\n", SystemInclude("vector"));
}

TEST(SystemInclude, Empty) {
  std::string const empty;
  EXPECT_EQ(empty, SystemInclude(""));
}

TEST(CamelCaseToSnakeCase, Success) {
  EXPECT_EQ("foo_bar_b", CamelCaseToSnakeCase("FooBarB"));
  EXPECT_EQ("foo_bar_baz", CamelCaseToSnakeCase("FooBarBaz"));
  EXPECT_EQ("foo_bar_baz", CamelCaseToSnakeCase("fooBarBaz"));
  EXPECT_EQ("foo_bar_ab", CamelCaseToSnakeCase("fooBarAb"));
  EXPECT_EQ("foo_bar_baaaaa", CamelCaseToSnakeCase("fooBarBAAAAA"));
  EXPECT_EQ("foo_bar_b", CamelCaseToSnakeCase("foo_BarB"));
  EXPECT_EQ("v1", CamelCaseToSnakeCase("v1"));
  EXPECT_EQ("", CamelCaseToSnakeCase(""));
  EXPECT_EQ(" ", CamelCaseToSnakeCase(" "));
  EXPECT_EQ("a", CamelCaseToSnakeCase("A"));
  EXPECT_EQ("a_b", CamelCaseToSnakeCase("aB"));
  EXPECT_EQ("foo123", CamelCaseToSnakeCase("Foo123"));
}

TEST(CamelCaseToSnakeCase, Exceptions) {
  EXPECT_EQ("bigquery_read", CamelCaseToSnakeCase("BigQueryRead"));
}

TEST(ServiceNameToFilePath, TrailingServiceInLastComponent) {
  EXPECT_EQ("google/spanner/admin/database/v1/database_admin",
            ServiceNameToFilePath(
                "google.spanner.admin.database.v1.DatabaseAdminService"));
}

TEST(ServiceNameToFilePath, NoTrailingServiceInLastComponent) {
  EXPECT_EQ(
      "google/spanner/admin/database/v1/database_admin",
      ServiceNameToFilePath("google.spanner.admin.database.v1.DatabaseAdmin"));
}

TEST(ServiceNameToFilePath, TrailingServiceInIntermediateComponent) {
  EXPECT_EQ(
      "google/spanner/admin/database_service/v1/database_admin",
      ServiceNameToFilePath(
          "google.spanner.admin.databaseService.v1.DatabaseAdminService"));
}

TEST(ProtoNameToCppName, MessageType) {
  EXPECT_EQ("google::spanner::admin::database::v1::Request",
            ProtoNameToCppName("google.spanner.admin.database.v1.Request"));
}

TEST(Namespace, Normal) {
  EXPECT_EQ("test", Namespace("google/cloud/test"));
  EXPECT_EQ("test", Namespace("google/cloud/test/"));
  EXPECT_EQ("test_v1", Namespace("google/cloud/test/v1"));
  EXPECT_EQ("test_v1", Namespace("google/cloud/test/v1/"));
  EXPECT_EQ("test_foo_v1", Namespace("google/cloud/test/foo/v1"));
  EXPECT_EQ("golden", Namespace("blah/golden"));
  EXPECT_EQ("golden_v1", Namespace("blah/golden/v1"));
  EXPECT_EQ("service", Namespace("foo/bar/service"));
}

TEST(Namespace, Internal) {
  EXPECT_EQ("test_internal",
            Namespace("google/cloud/test", NamespaceType::kInternal));
  EXPECT_EQ("test_internal",
            Namespace("google/cloud/test/", NamespaceType::kInternal));
  EXPECT_EQ("test_v1_internal",
            Namespace("google/cloud/test/v1", NamespaceType::kInternal));
  EXPECT_EQ("test_v1_internal",
            Namespace("google/cloud/test/v1/", NamespaceType::kInternal));
  EXPECT_EQ("test_foo_v1_internal",
            Namespace("google/cloud/test/foo/v1", NamespaceType::kInternal));
  EXPECT_EQ("golden_internal",
            Namespace("blah/golden", NamespaceType::kInternal));
  EXPECT_EQ("golden_v1_internal",
            Namespace("blah/golden/v1", NamespaceType::kInternal));
  EXPECT_EQ("service_internal",
            Namespace("foo/bar/service", NamespaceType::kInternal));
}

TEST(Namespace, Mocks) {
  EXPECT_EQ("test_mocks",
            Namespace("google/cloud/test", NamespaceType::kMocks));
  EXPECT_EQ("test_mocks",
            Namespace("google/cloud/test/", NamespaceType::kMocks));
  EXPECT_EQ("test_v1_mocks",
            Namespace("google/cloud/test/v1", NamespaceType::kMocks));
  EXPECT_EQ("test_v1_mocks",
            Namespace("google/cloud/test/v1/", NamespaceType::kMocks));
  EXPECT_EQ("test_foo_v1_mocks",
            Namespace("google/cloud/test/foo/v1", NamespaceType::kMocks));
  EXPECT_EQ("golden_mocks", Namespace("blah/golden", NamespaceType::kMocks));
  EXPECT_EQ("golden_v1_mocks",
            Namespace("blah/golden/v1", NamespaceType::kMocks));
  EXPECT_EQ("service_mocks",
            Namespace("foo/bar/service", NamespaceType::kMocks));
}

TEST(ProcessCommandLineArgs, NoProductPath) {
  auto result = ProcessCommandLineArgs("");
  EXPECT_THAT(
      result,
      StatusIs(StatusCode::kInvalidArgument,
               "--cpp_codegen_opt=product_path=<path> must be specified."));
}

TEST(ProcessCommandLineArgs, EmptyProductPath) {
  auto result = ProcessCommandLineArgs("product_path=");
  EXPECT_THAT(
      result,
      StatusIs(StatusCode::kInvalidArgument,
               "--cpp_codegen_opt=product_path=<path> must be specified."));
}

TEST(ProcessCommandLineArgs, ProductPathNeedsFormatting) {
  auto result = ProcessCommandLineArgs("product_path=/google/cloud/pubsub");
  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, Contains(Pair("product_path", "google/cloud/pubsub/")));
}

TEST(ProcessCommandLineArgs, ProductPathAlreadyFormatted) {
  auto result = ProcessCommandLineArgs("product_path=google/cloud/pubsub/");
  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, Contains(Pair("product_path", "google/cloud/pubsub/")));
}

TEST(ProcessCommandLineArgs, NoCopyrightYearParameterOrValue) {
  auto result = ProcessCommandLineArgs("product_path=google/cloud/pubsub/");
  auto expected_year = CurrentCopyrightYear();
  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, Contains(Pair("copyright_year", expected_year)));
}

TEST(ProcessCommandLineArgs, NoCopyrightYearValue) {
  auto result = ProcessCommandLineArgs(
      "product_path=google/cloud/pubsub/"
      ",copyright_year=");
  auto expected_year = CurrentCopyrightYear();
  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, Contains(Pair("copyright_year", expected_year)));
}

TEST(ProcessCommandLineArgs, CopyrightYearWithValue) {
  auto result = ProcessCommandLineArgs(
      "product_path=google/cloud/pubsub/"
      ",copyright_year=1995");
  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, Contains(Pair("copyright_year", "1995")));
}

TEST(ProcessCommandLineArgs, ServiceEndpointEnvVar) {
  auto result = ProcessCommandLineArgs(
      "product_path=google/cloud/spanner/"
      ",service_endpoint_env_var=GOOGLE_CLOUD_CPP_SPANNER_DEFAULT_ENDPOINT");
  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result,
              Contains(Pair("service_endpoint_env_var",
                            "GOOGLE_CLOUD_CPP_SPANNER_DEFAULT_ENDPOINT")));
  EXPECT_THAT(*result, Contains(Pair("emulator_endpoint_env_var", "")));
}

TEST(ProcessCommandLineArgs, EmulatorEndpointEnvVar) {
  auto result = ProcessCommandLineArgs(
      "product_path=google/cloud/spanner/"
      ",emulator_endpoint_env_var=SPANNER_EMULATOR_HOST");
  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, Contains(Pair("emulator_endpoint_env_var",
                                     "SPANNER_EMULATOR_HOST")));
  EXPECT_THAT(*result, Contains(Pair("service_endpoint_env_var", "")));
}

TEST(ProcessCommandLineArgs, ProcessArgOmitService) {
  auto result = ProcessCommandLineArgs(
      "product_path=google/cloud/spanner/"
      ",omit_service=Omitted1"
      ",omit_service=Omitted2");
  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result,
              Contains(Pair("omitted_services", AllOf(HasSubstr("Omitted1"),
                                                      HasSubstr("Omitted2")))));
}

TEST(ProcessCommandLineArgs, ProcessArgOmitRpc) {
  auto result = ProcessCommandLineArgs(
      "product_path=google/cloud/spanner/"
      ",emulator_endpoint_env_var=SPANNER_EMULATOR_HOST"
      ",omit_rpc=Omitted1"
      ",omit_rpc=Omitted2");
  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result,
              Contains(Pair("omitted_rpcs", AllOf(HasSubstr("Omitted1"),
                                                  HasSubstr("Omitted2")))));
}

TEST(ProcessCommandLineArgs, ProcessArgGenAsyncRpc) {
  auto result = ProcessCommandLineArgs(
      "gen_async_rpc=Async1"
      ",product_path=google/cloud/spanner/"
      ",emulator_endpoint_env_var=SPANNER_EMULATOR_HOST"
      ",gen_async_rpc=Async2");
  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result,
              Contains(Pair("gen_async_rpcs",
                            AllOf(HasSubstr("Async1"), HasSubstr("Async2")))));
}

TEST(ProcessCommandLineArgs, ProcessArgAsyncOnlyRpc) {
  auto result = ProcessCommandLineArgs(
      ",product_path=google/cloud/spanner/"
      ",emulator_endpoint_env_var=SPANNER_EMULATOR_HOST"
      ",omit_rpc=AsyncOnly"
      ",gen_async_rpc=AsyncOnly");
  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, Contains(Pair("omitted_rpcs", HasSubstr("AsyncOnly"))));
  EXPECT_THAT(*result,
              Contains(Pair("gen_async_rpcs", HasSubstr("AsyncOnly"))));
}

TEST(ProcessCommandLineArgs, ProcessOmitClient) {
  auto result = ProcessCommandLineArgs(
      "product_path=google/cloud/spanner/"
      ",omit_client=true");
  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, Contains(Pair("omit_client", "true")));
}

TEST(ProcessCommandLineArgs, ProcessOmitConnection) {
  auto result = ProcessCommandLineArgs(
      "product_path=google/cloud/spanner/"
      ",omit_connection=true");
  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, Contains(Pair("omit_connection", "true")));
}

TEST(ProcessCommandLineArgs, ProcessOmitStubFactory) {
  auto result = ProcessCommandLineArgs(
      "product_path=google/cloud/spanner/"
      ",omit_stub_factory=true");
  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, Contains(Pair("omit_stub_factory", "true")));
}

TEST(ProcessCommandLineArgs, ProcessOmitStreamingUpdater) {
  auto result = ProcessCommandLineArgs(
      "product_path=google/cloud/bigquery/storage/v1/"
      ",omit_streaming_updater=true");
  ASSERT_THAT(result,
              IsOkAndHolds(Contains(Pair("omit_streaming_updater", "true"))));
}

TEST(ProcessCommandLineArgs, ProcessGenerateRoundRobinGenerator) {
  auto result = ProcessCommandLineArgs(
      "product_path=google/cloud/spanner/"
      ",generate_round_robin_decorator=true");
  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result,
              Contains(Pair("generate_round_robin_decorator", "true")));
}

TEST(ProcessCommandLineArgs, ProcessEndpointLocationStyle) {
  auto result = ProcessCommandLineArgs(
      "product_path=google/cloud/spanner/"
      ",endpoint_location_style=LOCATION_DEPENDENT_COMPAT");
  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, Contains(Pair("endpoint_location_style",
                                     "LOCATION_DEPENDENT_COMPAT")));
}

TEST(ProcessCommandLineArgs, ProcessExperimental) {
  auto result = ProcessCommandLineArgs(
      "product_path=google/cloud/spanner/"
      ",experimental=true");
  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, Contains(Pair("experimental", "true")));
}

TEST(ProcessCommandLineArgs, ProcessExperimentalOperationContext) {
  auto result = ProcessCommandLineArgs(
      "product_path=google/cloud/bigtable/"
      ",experimental_operation_context=true");
  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result,
              Contains(Pair("experimental_operation_context", "true")));
}

TEST(ProcessCommandLineArgs, ProcessServiceNameMapping) {
  auto result = ProcessCommandLineArgs(
      "product_path=google/cloud/pubsub/"
      ",service_name_mapping=old_name1=new_name1"
      ",service_name_mapping=old_name2=new_name2");
  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, Contains(Pair("service_name_mappings",
                                     AllOf(HasSubstr("old_name1=new_name1"),
                                           HasSubstr("old_name2=new_name2")))));
}

TEST(ProcessCommandLineArgs, ProcessServiceNameToComment) {
  auto result = ProcessCommandLineArgs(
      "product_path=google/cloud/pubsub/"
      ",service_name_to_comment=name1=comment1"
      ",service_name_to_comment=name2=comment2");
  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, Contains(Pair("service_name_to_comments",
                                     AllOf(HasSubstr("name1=comment1"),
                                           HasSubstr("name2=comment2")))));
}

TEST(SafeReplaceAll, Success) {
  EXPECT_EQ("one@two", SafeReplaceAll("one,two", ",", "@"));
}

TEST(SafeReplaceAll, Death) {
  EXPECT_DEATH_IF_SUPPORTED(SafeReplaceAll("one@two", ",", "@"),
                            ContainsRegex(R"(found "@" in "one@two")"));
}

}  // namespace
}  // namespace generator_internal
}  // namespace cloud
}  // namespace google

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
