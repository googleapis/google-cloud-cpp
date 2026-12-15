// Copyright 2018 Google LLC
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

#include "google/cloud/storage/client.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/client_unit_test.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/universe_domain_options.h"
#include <gmock/gmock.h>
#include <ostream>
#include <string>
#include <vector>

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::internal::CurrentOptions;
using ::google::cloud::storage::testing::canonical_errors::TransientError;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::StatusIs;
using ::testing::HasSubstr;
using ::testing::Return;
using ::testing::StartsWith;

constexpr char kJsonKeyfileContents[] = R"""({
      "type": "service_account",
      "project_id": "foo-project",
      "private_key_id": "a1a111aa1111a11a11a11aa111a111a1a1111111",
      "private_key": "-----BEGIN PRIVATE KEY-----\nMIIEvQIBADANBgkqhkiG9w0BAQEFAASCBKcwggSjAgEAAoIBAQCltiF2oP3KJJ+S\ntTc1McylY+TuAi3AdohX7mmqIjd8a3eBYDHs7FlnUrFC4CRijCr0rUqYfg2pmk4a\n6TaKbQRAhWDJ7XD931g7EBvCtd8+JQBNWVKnP9ByJUaO0hWVniM50KTsWtyX3up/\nfS0W2R8Cyx4yvasE8QHH8gnNGtr94iiORDC7De2BwHi/iU8FxMVJAIyDLNfyk0hN\neheYKfIDBgJV2v6VaCOGWaZyEuD0FJ6wFeLybFBwibrLIBE5Y/StCrZoVZ5LocFP\nT4o8kT7bU6yonudSCyNMedYmqHj/iF8B2UN1WrYx8zvoDqZk0nxIglmEYKn/6U7U\ngyETGcW9AgMBAAECggEAC231vmkpwA7JG9UYbviVmSW79UecsLzsOAZnbtbn1VLT\nPg7sup7tprD/LXHoyIxK7S/jqINvPU65iuUhgCg3Rhz8+UiBhd0pCH/arlIdiPuD\n2xHpX8RIxAq6pGCsoPJ0kwkHSw8UTnxPV8ZCPSRyHV71oQHQgSl/WjNhRi6PQroB\nSqc/pS1m09cTwyKQIopBBVayRzmI2BtBxyhQp9I8t5b7PYkEZDQlbdq0j5Xipoov\n9EW0+Zvkh1FGNig8IJ9Wp+SZi3rd7KLpkyKPY7BK/g0nXBkDxn019cET0SdJOHQG\nDiHiv4yTRsDCHZhtEbAMKZEpku4WxtQ+JjR31l8ueQKBgQDkO2oC8gi6vQDcx/CX\nZ23x2ZUyar6i0BQ8eJFAEN+IiUapEeCVazuxJSt4RjYfwSa/p117jdZGEWD0GxMC\n+iAXlc5LlrrWs4MWUc0AHTgXna28/vii3ltcsI0AjWMqaybhBTTNbMFa2/fV2OX2\nUimuFyBWbzVc3Zb9KAG4Y7OmJQKBgQC5324IjXPq5oH8UWZTdJPuO2cgRsvKmR/r\n9zl4loRjkS7FiOMfzAgUiXfH9XCnvwXMqJpuMw2PEUjUT+OyWjJONEK4qGFJkbN5\n3ykc7p5V7iPPc7Zxj4mFvJ1xjkcj+i5LY8Me+gL5mGIrJ2j8hbuv7f+PWIauyjnp\nNx/0GVFRuQKBgGNT4D1L7LSokPmFIpYh811wHliE0Fa3TDdNGZnSPhaD9/aYyy78\nLkxYKuT7WY7UVvLN+gdNoVV5NsLGDa4cAV+CWPfYr5PFKGXMT/Wewcy1WOmJ5des\nAgMC6zq0TdYmMBN6WpKUpEnQtbmh3eMnuvADLJWxbH3wCkg+4xDGg2bpAoGAYRNk\nMGtQQzqoYNNSkfus1xuHPMA8508Z8O9pwKU795R3zQs1NAInpjI1sOVrNPD7Ymwc\nW7mmNzZbxycCUL/yzg1VW4P1a6sBBYGbw1SMtWxun4ZbnuvMc2CTCh+43/1l+FHe\nMmt46kq/2rH2jwx5feTbOE6P6PINVNRJh/9BDWECgYEAsCWcH9D3cI/QDeLG1ao7\nrE2NcknP8N783edM07Z/zxWsIsXhBPY3gjHVz2LDl+QHgPWhGML62M0ja/6SsJW3\nYvLLIc82V7eqcVJTZtaFkuht68qu/Jn1ezbzJMJ4YXDYo1+KFi+2CAGR06QILb+I\nlUtj+/nH3HDQjM4ltYfTPUg=\n-----END PRIVATE KEY-----\n",
      "client_email": "foo-email@foo-project.iam.gserviceaccount.com",
      "client_id": "100000000000000000001",
      "auth_uri": "https://accounts.google.com/o/oauth2/auth",
      "token_uri": "https://oauth2.googleapis.com/token",
      "auth_provider_x509_cert_url": "https://www.googleapis.com/oauth2/v1/certs",
      "client_x509_cert_url": "https://www.googleapis.com/robot/v1/metadata/x509/foo-email%40foo-project.iam.gserviceaccount.com"
})""";

/**
 * Test the CreateV*SignUrl functions in storage::Client.
 */
class CreateSignedUrlTest
    : public ::google::cloud::storage::testing::ClientUnitTest {};

TEST_F(CreateSignedUrlTest, V2Sign) {
  Client client(Options{}.set<UnifiedCredentialsOption>(
      MakeServiceAccountCredentials(kJsonKeyfileContents)));

  auto actual = client.CreateV2SignedUrl("GET", "test-bucket", "test-object");
  ASSERT_STATUS_OK(actual);

  EXPECT_THAT(*actual, HasSubstr("test-bucket"));
  EXPECT_THAT(*actual, HasSubstr("test-object"));
}

TEST_F(CreateSignedUrlTest, V2SignBucketOnly) {
  Client client(Options{}.set<UnifiedCredentialsOption>(
      MakeServiceAccountCredentials(kJsonKeyfileContents)));

  auto actual = client.CreateV2SignedUrl("GET", "test-bucket", "", WithAcl());
  ASSERT_STATUS_OK(actual);

  EXPECT_THAT(*actual, HasSubstr("test-bucket?GoogleAccessId="));
}

TEST_F(CreateSignedUrlTest, V2SignEscape) {
  Client client(Options{}.set<UnifiedCredentialsOption>(
      MakeServiceAccountCredentials(kJsonKeyfileContents)));

  auto actual = client.CreateV2SignedUrl("GET", "test-bucket", "test+object");
  ASSERT_STATUS_OK(actual);

  EXPECT_THAT(*actual, HasSubstr("test-bucket"));
  EXPECT_THAT(*actual, HasSubstr("test%2Bobject"));
}

/// @test Verify that CreateV2SignedUrl() uses the SignBlob API when needed.
TEST_F(CreateSignedUrlTest, V2SignRemote) {
  // Use `echo -n test-signed-blob | openssl base64 -e` to create the magic
  // string.
  std::string expected_signed_blob = "dGVzdC1zaWduZWQtYmxvYg==";
  std::string expected_signed_blob_safe = "dGVzdC1zaWduZWQtYmxvYg%3D%3D";

  EXPECT_CALL(*mock_, SignBlob)
      .WillOnce(Return(StatusOr<internal::SignBlobResponse>(TransientError())))
      .WillOnce([&expected_signed_blob](internal::SignBlobRequest const&) {
        EXPECT_EQ(CurrentOptions().get<AuthorityOption>(), "a-default");
        EXPECT_EQ(CurrentOptions().get<UserProjectOption>(), "u-p-test");
        return make_status_or(
            internal::SignBlobResponse{"test-key-id", expected_signed_blob});
      });
  auto client = ClientForMock();
  StatusOr<std::string> actual =
      client.CreateV2SignedUrl("GET", "test-bucket", "test-object",
                               SigningAccount("test-only-invalid@example.com"),
                               Options{}.set<UserProjectOption>("u-p-test"));
  ASSERT_STATUS_OK(actual);
  EXPECT_THAT(*actual, HasSubstr(expected_signed_blob_safe));
}

/// @test Verify CreateV2SignedUrl() signs remotely when the connection has no
/// `UnifiedCredentialsOption`, as in a gRPC client using
/// `GrpcCredentialOption`.
TEST_F(CreateSignedUrlTest, V2SignRemoteWithoutUnifiedCredentials) {
  // Use `echo -n test-signed-blob | openssl base64 -e` to create the magic
  // string.
  std::string const expected_signed_blob = "dGVzdC1zaWduZWQtYmxvYg==";
  std::string const expected_signed_blob_safe = "dGVzdC1zaWduZWQtYmxvYg%3D%3D";

  EXPECT_CALL(*mock_, options)
      .WillRepeatedly(Return(storage::internal::DefaultOptions(
          Options{}.set<AuthorityOption>("a-default"))));
  EXPECT_CALL(*mock_, SignBlob)
      .WillOnce([&expected_signed_blob](internal::SignBlobRequest const& r) {
        EXPECT_EQ(r.service_account(), "test-only-invalid@example.com");
        return make_status_or(
            internal::SignBlobResponse{"test-key-id", expected_signed_blob});
      });
  Client client = ClientForMock();
  StatusOr<std::string> actual =
      client.CreateV2SignedUrl("GET", "test-bucket", "test-object",
                               SigningAccount("test-only-invalid@example.com"));
  ASSERT_STATUS_OK(actual);
  EXPECT_THAT(*actual,
              HasSubstr("GoogleAccessId=test-only-invalid@example.com"));
  EXPECT_THAT(*actual, HasSubstr(expected_signed_blob_safe));
}

/// @test Verify CreateV2SignedUrl() reports a missing signing account when the
/// connection has no `UnifiedCredentialsOption`.
TEST_F(CreateSignedUrlTest, V2SignWithoutUnifiedCredentialsOrSigningAccount) {
  EXPECT_CALL(*mock_, options)
      .WillRepeatedly(Return(storage::internal::DefaultOptions(
          Options{}.set<AuthorityOption>("a-default"))));
  EXPECT_CALL(*mock_, SignBlob).Times(0);
  Client client = ClientForMock();
  StatusOr<std::string> actual =
      client.CreateV2SignedUrl("GET", "test-bucket", "test-object");
  EXPECT_THAT(actual, StatusIs(StatusCode::kInvalidArgument,
                               HasSubstr("signing account cannot be empty")));
}

/// @test Verify that CreateV2SignedUrl() respects the custom endpoint.
TEST_F(CreateSignedUrlTest, V2SignCustomEndpoint) {
  auto const custom_endpoint = std::string{"https://storage.mydomain.com"};

  Options options = Options{}
                        .set<UnifiedCredentialsOption>(
                            MakeServiceAccountCredentials(kJsonKeyfileContents))
                        .set<RestEndpointOption>(custom_endpoint);
  Client client(options);
  StatusOr<std::string> actual =
      client.CreateV2SignedUrl("GET", "test-bucket", "test-object");
  EXPECT_THAT(actual, IsOkAndHolds(StartsWith(custom_endpoint)));
}

/// @test Verify that CreateV2SignedUrl() respects the custom universe domain.
TEST_F(CreateSignedUrlTest, V2SignCustomUniverseDomain) {
  auto const custom_ud = std::string{"mydomain.com"};

  Options options =
      Options{}
          .set<UnifiedCredentialsOption>(
              MakeServiceAccountCredentials(kJsonKeyfileContents))
          .set<google::cloud::internal::UniverseDomainOption>(custom_ud);
  Client client(options);

  StatusOr<std::string> actual =
      client.CreateV2SignedUrl("GET", "test-bucket", "test-object");
  EXPECT_THAT(actual, IsOkAndHolds(HasSubstr(custom_ud)));
}

// This is a placeholder service account JSON file that is inactive. It's fine
// for it to be public.
constexpr char kJsonKeyfileContentsForV4[] = R"""({
  "type": "service_account",
  "project_id": "placeholder-project-id",
  "private_key_id": "ffffffffffffffffffffffffffffffffffffffff",
  "private_key": "-----BEGIN PRIVATE KEY-----\nMIIEvAIBADANBgkqhkiG9w0BAQEFAASCBKYwggSiAgEAAoIBAQCsPzMirIottfQ2\nryjQmPWocSEeGo7f7Q4/tMQXHlXFzo93AGgU2t+clEj9L5loNhLVq+vk+qmnyDz5\nQ04y8jVWyMYzzGNNrGRW/yaYqnqlKZCy1O3bmnNjV7EDbC/jE1ZLBY0U3HaSHfn6\nS9ND8MXdgD0/ulRTWwq6vU8/w6i5tYsU7n2LLlQTl1fQ7/emO9nYcCFJezHZVa0H\nmeWsdHwWsok0skwQYQNIzP3JF9BpR5gJT2gNge6KopDesJeLoLzaX7cUnDn+CAnn\nLuLDwwSsIVKyVxhBFsFXPplgpaQRwmGzwEbf/Xpt9qo26w2UMgn30jsOaKlSeAX8\ncS6ViF+tAgMBAAECggEACKRuJCP8leEOhQziUx8Nmls8wmYqO4WJJLyk5xUMUC22\nSI4CauN1e0V8aQmxnIc0CDkFT7qc9xBmsMoF+yvobbeKrFApvlyzNyM7tEa/exh8\nDGD/IzjbZ8VfWhDcUTwn5QE9DCoon9m1sG+MBNlokB3OVOt8LieAAREdEBG43kJu\nyQTOkY9BGR2AY1FnAl2VZ/jhNDyrme3tp1sW1BJrawzR7Ujo8DzlVcS2geKA9at7\n55ua5GbHz3hfzFgjVXDfnkWzId6aHypUyqHrSn1SqGEbyXTaleKTc6Pgv0PgkJjG\nhZazWWdSuf1T5Xbs0OhAK9qraoAzT6cXXvMEvvPt6QKBgQDXcZKqJAOnGEU4b9+v\nOdoh+nssdrIOBNMu1m8mYbUVYS1aakc1iDGIIWNM3qAwbG+yNEIi2xi80a2RMw2T\n9RyCNB7yqCXXVKLBiwg9FbKMai6Vpk2bWIrzahM9on7AhCax/X2AeOp+UyYhFEy6\nUFG4aHb8THscL7b515ukSuKb5QKBgQDMq+9PuaB0eHsrmL6q4vHNi3MLgijGg/zu\nAXaPygSYAwYW8KglcuLZPvWrL6OG0+CrfmaWTLsyIZO4Uhdj7MLvX6yK7IMnagvk\nL3xjgxSklEHJAwi5wFeJ8ai/1MIuCn8p2re3CbwISKpvf7Sgs/W4196P4vKvTiAz\njcTiSYFIKQKBgCjMpkS4O0TakMlGTmsFnqyOneLmu4NyIHgfPb9cA4n/9DHKLKAT\noaWxBPgatOVWs7RgtyGYsk+XubHkpC6f3X0+15mGhFwJ+CSE6tN+l2iF9zp52vqP\nQwkjzm7+pdhZbmaIpcq9m1K+9lqPWJRz/3XXuqi+5xWIZ7NaxGvRjqaNAoGAdK2b\nutZ2y48XoI3uPFsuP+A8kJX+CtWZrlE1NtmS7tnicdd19AtfmTuUL6fz0FwfW4Su\nlQZfPT/5B339CaEiq/Xd1kDor+J7rvUHM2+5p+1A54gMRGCLRv92FQ4EON0RC1o9\nm2I4SHysdO3XmjmdXmfp4BsgAKJIJzutvtbqlakCgYB+Cb10z37NJJ+WgjDt+yT2\nyUNH17EAYgWXryfRgTyi2POHuJitd64Xzuy6oBVs3wVveYFM6PIKXlj8/DahYX5I\nR2WIzoCNLL3bEZ+nC6Jofpb4kspoAeRporj29SgesK6QBYWHWX2H645RkRGYGpDo\n51gjy9m/hSNqBbH2zmh04A==\n-----END PRIVATE KEY-----\n",
  "client_email": "test-iam-credentials@placeholder-project-id.iam.gserviceaccount.com",
  "client_id": "000000000000000000000",
  "auth_uri": "https://accounts.google.com/o/oauth2/auth",
  "token_uri": "https://oauth2.googleapis.com/token",
  "auth_provider_x509_cert_url": "https://www.googleapis.com/oauth2/v1/certs",
  "client_x509_cert_url": "https://www.googleapis.com/robot/v1/metadata/x509/test-iam-credentials%40placeholder-project-id.iam.gserviceaccount.com"
})""";

TEST_F(CreateSignedUrlTest, V4SignGet) {
  // This test uses a disabled key to create a V4 Signed URL for a GET
  // operation. The bucket name was generated at random too.
  Client client(Options{}.set<UnifiedCredentialsOption>(
      MakeServiceAccountCredentials(kJsonKeyfileContentsForV4)));

  std::string const bucket_name = "test-bucket";
  std::string const object_name = "test-object";
  std::string const date = "2019-02-01T09:00:00Z";
  auto const valid_for = std::chrono::seconds(10);

  auto actual = client.CreateV4SignedUrl(
      "GET", bucket_name, object_name,
      SignedUrlTimestamp(google::cloud::internal::ParseRfc3339(date).value()),
      SignedUrlDuration(valid_for),
      AddExtensionHeader("host", "storage.googleapis.com"));
  ASSERT_STATUS_OK(actual);

  EXPECT_THAT(*actual, HasSubstr(bucket_name));
  EXPECT_THAT(*actual, HasSubstr(object_name));

  std::string expected =
      "https://storage.googleapis.com/test-bucket/test-object"
      "?X-Goog-Algorithm=GOOG4-RSA-SHA256"
      "&X-Goog-Credential=test-iam-credentials%40placeholder-project-id.iam."
      "gserviceaccount.com%2F20190201%2Fauto%2Fstorage%2Fgoog4_request"
      "&X-Goog-Date=20190201T090000Z"
      "&X-Goog-Expires=10"
      "&X-Goog-SignedHeaders=host"
      "&X-Goog-Signature="
      "3e1b3613c4f8ba2a4b00719341aed05fce44e9de3a8caf113f68e68cb02c0d3f14cc0133"
      "01eeb42f11657ee5a4011a992fef1f442b46af1d357d746c9effd315430751853a9fee7a"
      "4454fdcf37cfc37c468efb484ed69cf021795d30a5aa01c30968083f770fb506e64f9b3e"
      "ddc809249ae7eb4bdb3b398d249cf1149689860d4a650095e1670e582f123b3f66f404f0"
      "903435df1ea8baa10ce5fb7fbf571088be4c9c33f9439333c9d51c3d29b7e8e280bd859d"
      "a53339fa7d0457a968d2930fb6909c3c8be315edeaf6e2a09dbea6421ada2e8e2a9cdd50"
      "e6270fdbd2785e9dd32efebde9332081f6cc3c8143a152f55f6af06c4b798a516c61500e"
      "17853581";
  EXPECT_EQ(expected, *actual);
}

TEST_F(CreateSignedUrlTest, V4SignPut) {
  // This test uses a disabled key to create a V4 Signed URL for a PUT
  // operation. The bucket name was generated at random too.
  Client client(Options{}.set<UnifiedCredentialsOption>(
      MakeServiceAccountCredentials(kJsonKeyfileContentsForV4)));

  std::string const bucket_name = "test-bucket";
  std::string const object_name = "test-object";
  std::string const date = "2019-02-01T09:00:00Z";
  auto const valid_for = std::chrono::seconds(10);

  auto actual = client.CreateV4SignedUrl(
      "POST", bucket_name, object_name,
      SignedUrlTimestamp(google::cloud::internal::ParseRfc3339(date).value()),
      SignedUrlDuration(valid_for),
      AddExtensionHeader("host", "storage.googleapis.com"),
      AddExtensionHeader("x-goog-resumable", "start"));
  ASSERT_STATUS_OK(actual);

  EXPECT_THAT(*actual, HasSubstr(bucket_name));
  EXPECT_THAT(*actual, HasSubstr(object_name));

  std::string expected =
      "https://storage.googleapis.com/test-bucket/test-object"
      "?X-Goog-Algorithm=GOOG4-RSA-SHA256"
      "&X-Goog-Credential=test-iam-credentials%40placeholder-project-id.iam."
      "gserviceaccount.com%2F20190201%2Fauto%2Fstorage%2Fgoog4_request"
      "&X-Goog-Date=20190201T090000Z"
      "&X-Goog-Expires=10"
      "&X-Goog-SignedHeaders=host%3Bx-goog-resumable"
      "&X-Goog-Signature="
      "7c98aa13a6b324fc91be68581708f268a03c4eb276e4d5fc4720fe66cb312a456c914fea"
      "4f2c8b3f80836f0eba1c90d9997fb5f18baf17df59ab7c76a9e8c873cfe9af393b08fccb"
      "c21c55265ba04b34f48950cc3ded5e37554d61cd76b77ed272b72367fead842d0819387d"
      "3c96abc36b174546b6f797dd72525b2975153ae7e4a5d2f3a92fd2ad764678a80e6104ea"
      "d5872d607456dbe966d341238713e543fd661524dc4c9c085e157452c1e980bf364ad2d8"
      "ab8f217fd1ee0b95144f781c6392e8f88cbf1723ce4c048e9caf0c06a65d2db379620441"
      "36e406a8d6ae717b3b28367f75b8a8fe20cba7b4a5f419f0cf0c8acff235c96e265f1be7"
      "25e97c28";

  EXPECT_EQ(expected, *actual);
}

/// @test Verify that CreateV4SignedUrl() uses the SignBlob API when needed.
TEST_F(CreateSignedUrlTest, V4SignRemote) {
  // Use `echo -n test-signed-blob | openssl base64 -e` to create the magic
  // string.
  std::string expected_signed_blob = "dGVzdC1zaWduZWQtYmxvYg==";
  // Use `echo -n test-signed-blob | od -x` to create the magic string.
  std::string expected_signed_blob_hex = "746573742d7369676e65642d626c6f62";

  EXPECT_CALL(*mock_, SignBlob)
      .WillOnce(Return(StatusOr<internal::SignBlobResponse>(TransientError())))
      .WillOnce([&expected_signed_blob](internal::SignBlobRequest const&) {
        EXPECT_EQ(CurrentOptions().get<AuthorityOption>(), "a-default");
        EXPECT_EQ(CurrentOptions().get<UserProjectOption>(), "u-p-test");
        return make_status_or(
            internal::SignBlobResponse{"test-key-id", expected_signed_blob});
      });
  auto client = ClientForMock();
  StatusOr<std::string> actual =
      client.CreateV4SignedUrl("GET", "test-bucket", "test-object",
                               SigningAccount("test-only-invalid@example.com"),
                               Options{}.set<UserProjectOption>("u-p-test"));
  ASSERT_STATUS_OK(actual);
  EXPECT_THAT(*actual, HasSubstr(expected_signed_blob_hex));
}

/// @test Verify CreateV4SignedUrl() signs remotely when the connection has no
/// `UnifiedCredentialsOption`, as in a gRPC client using
/// `GrpcCredentialOption`.
TEST_F(CreateSignedUrlTest, V4SignRemoteWithoutUnifiedCredentials) {
  // Use `echo -n test-signed-blob | openssl base64 -e` to create the magic
  // string.
  std::string const expected_signed_blob = "dGVzdC1zaWduZWQtYmxvYg==";
  // Use `echo -n test-signed-blob | od -x` to create the magic string.
  std::string const expected_signed_blob_hex =
      "746573742d7369676e65642d626c6f62";

  EXPECT_CALL(*mock_, options)
      .WillRepeatedly(Return(storage::internal::DefaultOptions(
          Options{}.set<AuthorityOption>("a-default"))));
  EXPECT_CALL(*mock_, SignBlob)
      .WillOnce([&expected_signed_blob](internal::SignBlobRequest const& r) {
        EXPECT_EQ(r.service_account(), "test-only-invalid@example.com");
        return make_status_or(
            internal::SignBlobResponse{"test-key-id", expected_signed_blob});
      });
  Client client = ClientForMock();
  StatusOr<std::string> actual =
      client.CreateV4SignedUrl("GET", "test-bucket", "test-object",
                               SigningAccount("test-only-invalid@example.com"));
  ASSERT_STATUS_OK(actual);
  EXPECT_THAT(*actual, HasSubstr(expected_signed_blob_hex));
}

/// @test Verify CreateV4SignedUrl() reports a missing signing account when the
/// connection has no `UnifiedCredentialsOption`.
TEST_F(CreateSignedUrlTest, V4SignWithoutUnifiedCredentialsOrSigningAccount) {
  EXPECT_CALL(*mock_, options)
      .WillRepeatedly(Return(storage::internal::DefaultOptions(
          Options{}.set<AuthorityOption>("a-default"))));
  EXPECT_CALL(*mock_, SignBlob).Times(0);
  Client client = ClientForMock();
  StatusOr<std::string> actual =
      client.CreateV4SignedUrl("GET", "test-bucket", "test-object");
  EXPECT_THAT(actual, StatusIs(StatusCode::kInvalidArgument,
                               HasSubstr("signing account cannot be empty")));
}

/// @test Verify that CreateV4SignedUrl() respects the custom endpoint.
TEST_F(CreateSignedUrlTest, V4SignCustomEndpoint) {
  auto const custom_endpoint = std::string{"https://storage.mydomain.com"};
  std::string const bucket_name = "test-bucket";
  std::string const object_name = "test-object";
  std::string const date = "2019-02-01T09:00:00Z";
  auto const valid_for = std::chrono::seconds(10);

  Options options =
      Options{}
          .set<UnifiedCredentialsOption>(
              MakeServiceAccountCredentials(kJsonKeyfileContentsForV4))
          .set<RestEndpointOption>(custom_endpoint);
  Client client(options);

  auto actual = client.CreateV4SignedUrl(
      "GET", bucket_name, object_name,
      SignedUrlTimestamp(google::cloud::internal::ParseRfc3339(date).value()),
      SignedUrlDuration(valid_for));
  EXPECT_THAT(actual, IsOkAndHolds(StartsWith(custom_endpoint)));
}

/// @test Verify that CreateV4SignUrl() respects the custom universe domain.
TEST_F(CreateSignedUrlTest, V4SignCustomUniverseDomain) {
  auto const custom_ud = std::string{"mydomain.com"};
  std::string const bucket_name = "test-bucket";
  std::string const object_name = "test-object";
  std::string const date = "2019-02-01T09:00:00Z";
  auto const valid_for = std::chrono::seconds(10);

  Options options =
      Options{}
          .set<UnifiedCredentialsOption>(
              MakeServiceAccountCredentials(kJsonKeyfileContentsForV4))
          .set<google::cloud::internal::UniverseDomainOption>(custom_ud);
  Client client(options);
  auto actual = client.CreateV4SignedUrl(
      "GET", bucket_name, object_name,
      SignedUrlTimestamp(google::cloud::internal::ParseRfc3339(date).value()),
      SignedUrlDuration(valid_for));
  EXPECT_THAT(actual, IsOkAndHolds(HasSubstr(custom_ud)));
}

TEST_F(CreateSignedUrlTest, V4SignRemoteNoSigningEmail) {
  EXPECT_CALL(*mock_, SignBlob).Times(0);
  auto client = ClientForMock();
  auto const actual = client.CreateV4SignedUrl(
      "GET", "test-bucket", "test-object", SigningAccount(""));
  EXPECT_THAT(actual, StatusIs(StatusCode::kInvalidArgument,
                               HasSubstr("signing account cannot be empty")));
}

struct SignedUrlNameCase {
  std::string label;
  std::string value;
};

void PrintTo(SignedUrlNameCase const& test_case, std::ostream* os) {
  *os << test_case.label;
}

std::string SignedUrlNameCaseLabel(
    ::testing::TestParamInfo<SignedUrlNameCase> const& info) {
  return info.param.label;
}

std::vector<SignedUrlNameCase> InvalidSignedUrlBucketNames() {
  return {
      {"Empty", ""},
      {"SingleDot", "."},
      {"DoubleDot", ".."},
      {"EmbeddedSlash", "b/c"},
      {"LeadingSlash", "/b"},
      {"TrailingSlash", "b/"},
      {"QuestionMark", "b?c"},
      {"HashSign", "b#c"},
      {"AtSign", "b@c"},
      {"Colon", "b:c"},
      {"Backslash", "b\\c"},
      {"Space", "b c"},
      {"CrLf", "b\r\n"},
      {"NonAscii", "b\x80"},
      {"EmbeddedNul", std::string("b\0c", 3)},
      {"Percent", "b%20"},
      {"Plus", "b+c"},
  };
}

class CreateSignedUrlInvalidBucketTest
    : public CreateSignedUrlTest,
      public ::testing::WithParamInterface<SignedUrlNameCase> {};

/// @test Verify `CreateV2SignedUrl` rejects invalid bucket names before calling
/// `SignBlob`.
TEST_P(CreateSignedUrlInvalidBucketTest,
       CreateV2SignedUrlRejectsInvalidBucket) {
  EXPECT_CALL(*mock_, SignBlob).Times(0);
  Client client = ClientForMock();
  StatusOr<std::string> actual =
      client.CreateV2SignedUrl("GET", GetParam().value, "test-object",
                               SigningAccount("test-only-invalid@example.com"));
  EXPECT_THAT(actual, StatusIs(StatusCode::kInvalidArgument));
}

/// @test Verify `CreateV4SignedUrl` rejects invalid bucket names in path-style
/// and virtual-hosted modes before calling `SignBlob`.
TEST_P(CreateSignedUrlInvalidBucketTest,
       CreateV4SignedUrlRejectsInvalidBucket) {
  EXPECT_CALL(*mock_, SignBlob).Times(0);
  Client client = ClientForMock();
  std::string const& bucket = GetParam().value;

  StatusOr<std::string> path_style =
      client.CreateV4SignedUrl("GET", bucket, "test-object",
                               SigningAccount("test-only-invalid@example.com"));
  EXPECT_THAT(path_style, StatusIs(StatusCode::kInvalidArgument));

  StatusOr<std::string> virtual_host = client.CreateV4SignedUrl(
      "GET", bucket, "test-object", VirtualHostname(true),
      SigningAccount("test-only-invalid@example.com"));
  EXPECT_THAT(virtual_host, StatusIs(StatusCode::kInvalidArgument));
}

INSTANTIATE_TEST_SUITE_P(InvalidBuckets, CreateSignedUrlInvalidBucketTest,
                         ::testing::ValuesIn(InvalidSignedUrlBucketNames()),
                         SignedUrlNameCaseLabel);

class CreateSignedUrlDotObjectTest
    : public CreateSignedUrlTest,
      public ::testing::WithParamInterface<SignedUrlNameCase> {};

/// @test Verify `CreateV2SignedUrl` and `CreateV4SignedUrl` reject `.` and `..`
/// object names before calling `SignBlob`, including with
/// `BucketBoundHostname`.
TEST_P(CreateSignedUrlDotObjectTest, CreateSignedUrlsRejectDotObjectNames) {
  EXPECT_CALL(*mock_, SignBlob).Times(0);
  Client client = ClientForMock();
  std::string const& object = GetParam().value;

  StatusOr<std::string> v2 =
      client.CreateV2SignedUrl("GET", "test-bucket", object,
                               SigningAccount("test-only-invalid@example.com"));
  EXPECT_THAT(v2, StatusIs(StatusCode::kInvalidArgument));

  StatusOr<std::string> v4 =
      client.CreateV4SignedUrl("GET", "test-bucket", object,
                               SigningAccount("test-only-invalid@example.com"));
  EXPECT_THAT(v4, StatusIs(StatusCode::kInvalidArgument));

  StatusOr<std::string> v4_bucket_bound = client.CreateV4SignedUrl(
      "GET", "", object, BucketBoundHostname("mydomain.tld"),
      SigningAccount("test-only-invalid@example.com"));
  EXPECT_THAT(v4_bucket_bound, StatusIs(StatusCode::kInvalidArgument));
}

INSTANTIATE_TEST_SUITE_P(DotObjectNames, CreateSignedUrlDotObjectTest,
                         ::testing::Values(SignedUrlNameCase{"SingleDot", "."},
                                           SignedUrlNameCase{"DoubleDot",
                                                             ".."}),
                         SignedUrlNameCaseLabel);

/// @test Verify `CreateV4SignedUrl` skips bucket validation when a non-empty
/// `BucketBoundHostname` is set, and enforces it when `BucketBoundHostname` is
/// empty.
TEST_F(CreateSignedUrlTest, V4SignWithBucketBoundHostnameIgnoresBucketName) {
  Client client(Options{}.set<UnifiedCredentialsOption>(
      MakeServiceAccountCredentials(kJsonKeyfileContentsForV4)));

  StatusOr<std::string> empty_bucket = client.CreateV4SignedUrl(
      "GET", "", "test-object", BucketBoundHostname("mydomain.tld"));
  EXPECT_THAT(empty_bucket,
              IsOkAndHolds(StartsWith("https://mydomain.tld/test-object?")));

  StatusOr<std::string> ignored_bucket = client.CreateV4SignedUrl(
      "GET", "b/c", "test-object", BucketBoundHostname("mydomain.tld"));
  EXPECT_THAT(ignored_bucket,
              IsOkAndHolds(StartsWith("https://mydomain.tld/test-object?")));

  StatusOr<std::string> with_empty_host = client.CreateV4SignedUrl(
      "GET", "", "test-object", BucketBoundHostname(""));
  EXPECT_THAT(with_empty_host, StatusIs(StatusCode::kInvalidArgument));
}

/// @test Verify `CreateV2SignedUrl` and `CreateV4SignedUrl` accept valid bucket
/// names containing dots and underscores and non-dot multi-segment object
/// names.
TEST_F(CreateSignedUrlTest, SignedUrlsAcceptValidNames) {
  Client client(Options{}.set<UnifiedCredentialsOption>(
      MakeServiceAccountCredentials(kJsonKeyfileContentsForV4)));

  StatusOr<std::string> v2 =
      client.CreateV2SignedUrl("GET", "my.bucket_123", "a/../b");
  EXPECT_THAT(v2, IsOkAndHolds(HasSubstr("/my.bucket_123/")));

  StatusOr<std::string> v4 =
      client.CreateV4SignedUrl("GET", "my.bucket_123", "a/../b");
  EXPECT_THAT(v4, IsOkAndHolds(HasSubstr("/my.bucket_123/a/../b")));

  StatusOr<std::string> v4_virtual = client.CreateV4SignedUrl(
      "GET", "my.bucket_123", "dir/file.txt", VirtualHostname(true));
  EXPECT_THAT(
      v4_virtual,
      IsOkAndHolds(StartsWith(
          "https://my.bucket_123.storage.googleapis.com/dir/file.txt")));

  StatusOr<std::string> v4_bucket_only =
      client.CreateV4SignedUrl("GET", "my.bucket_123", "");
  EXPECT_THAT(v4_bucket_only, IsOkAndHolds(HasSubstr("/my.bucket_123")));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google
