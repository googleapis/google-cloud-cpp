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

#include "google/cloud/bigtable/internal/directpath_prober.h"
#include "google/cloud/bigtable/instance_resource.h"
#include "google/cloud/bigtable/internal/data_connection_impl.h"
#include "google/cloud/bigtable/internal/endpoint_options.h"
#include "google/cloud/bigtable/options.h"
#include "google/cloud/bigtable/testing/mock_bigtable_stub.h"
#include "google/cloud/common_options.h"
#include "google/cloud/project.h"
#include "google/cloud/testing_util/mock_grpc_authentication_strategy.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/testing_util/validate_metadata.h"
#include "google/cloud/universe_domain_options.h"
#include "google/bigtable/v2/bigtable.grpc.pb.h"
#include <gmock/gmock.h>
#include <grpcpp/grpcpp.h>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::MockAuthenticationStrategy;
using ::google::cloud::testing_util::ScopedEnvironment;
using ::google::cloud::testing_util::StatusIs;
using ::google::cloud::testing_util::ValidateMetadataFixture;
using ::testing::AllOf;
using ::testing::Eq;
using ::testing::ExplainMatchResult;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Not;
using ::testing::Optional;

MATCHER_P(ProbeSuccess, matcher, "") {
  return ExplainMatchResult(matcher, arg.success, result_listener);
}

MATCHER_P(ProbeIpPreference, matcher, "") {
  return ExplainMatchResult(matcher, arg.ip_preference, result_listener);
}

MATCHER_P(ProbePeerAddress, matcher, "") {
  return ExplainMatchResult(matcher, arg.peer_address, result_listener);
}

class FakeBigtableService final
    : public google::bigtable::v2::Bigtable::Service {
 public:
  grpc::Status PingAndWarm(
      grpc::ServerContext* /*context*/,
      google::bigtable::v2::PingAndWarmRequest const* request,
      google::bigtable::v2::PingAndWarmResponse* /*response*/) override {
    last_request = *request;
    return ping_status;
  }

  google::bigtable::v2::PingAndWarmRequest last_request;
  grpc::Status ping_status = grpc::Status::OK;
};

TEST(DirectPathProberTest, ToStringIpPreference) {
  EXPECT_THAT(ToString(IpPreference::kIpv4), Eq("ipv4"));
  EXPECT_THAT(ToString(IpPreference::kIpv6), Eq("ipv6"));
  EXPECT_THAT(ToString(IpPreference::kNone), IsEmpty());
  EXPECT_THAT(ToString(static_cast<IpPreference>(99)), IsEmpty());
}

TEST(DirectPathProberTest, ProbeNullAuthFails) {
  StatusOr<DirectPathProbeResult> const result = DirectPathProber::Probe(
      nullptr, bigtable::InstanceResource(Project("test-proj"), "test-inst"),
      Options{}, CompletionQueue{});
  EXPECT_THAT(result, StatusIs(StatusCode::kInternal));
}

TEST(DirectPathProberTest, ProbeHonorsTimeoutOption) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto mock_auth = std::make_shared<MockAuthenticationStrategy>();
  EXPECT_CALL(*mock_auth, RequiresConfigureContext())
      .WillRepeatedly(testing::Return(false));
  EXPECT_CALL(*mock_auth, CreateChannel(testing::_, testing::_))
      .WillRepeatedly([](std::string const&, grpc::ChannelArguments const&) {
        return grpc::CreateCustomChannel("localhost:1",
                                         grpc::InsecureChannelCredentials(),
                                         grpc::ChannelArguments());
      });

  Options const options =
      Options{}.set<bigtable::experimental::DirectPathProbeTimeoutOption>(
          std::chrono::milliseconds(100));

  StatusOr<DirectPathProbeResult> const result = DirectPathProber::Probe(
      mock_auth, bigtable::InstanceResource(Project("test-proj"), "test-inst"),
      options, CompletionQueue{});
  EXPECT_THAT(result, Not(IsOk()));
}

TEST(DirectPathProberTest, ProbeDefaultTimeoutWhenZeroOrNegative) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto mock_auth = std::make_shared<MockAuthenticationStrategy>();
  EXPECT_CALL(*mock_auth, RequiresConfigureContext())
      .WillRepeatedly(testing::Return(false));
  EXPECT_CALL(*mock_auth, CreateChannel(testing::_, testing::_))
      .WillRepeatedly([](std::string const&, grpc::ChannelArguments const&) {
        return grpc::CreateCustomChannel("localhost:1",
                                         grpc::InsecureChannelCredentials(),
                                         grpc::ChannelArguments());
      });

  Options const options =
      Options{}.set<bigtable::experimental::DirectPathProbeTimeoutOption>(
          std::chrono::milliseconds(-10));

  StatusOr<DirectPathProbeResult> const result = DirectPathProber::Probe(
      mock_auth, bigtable::InstanceResource(Project("test-proj"), "test-inst"),
      options, CompletionQueue{});
  EXPECT_THAT(result, Not(IsOk()));
}

TEST(DirectPathProberTest, ProbeSucceedsRpcOverInsecureChannel) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  FakeBigtableService service;
  grpc::ServerBuilder builder;
  int port = 0;
  builder.AddListeningPort("localhost:0", grpc::InsecureServerCredentials(),
                           &port);
  builder.RegisterService(&service);
  std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
  ASSERT_THAT(server, testing::NotNull());

  auto mock_auth = std::make_shared<MockAuthenticationStrategy>();
  EXPECT_CALL(*mock_auth, RequiresConfigureContext())
      .WillRepeatedly(testing::Return(false));
  EXPECT_CALL(*mock_auth, CreateChannel(testing::_, testing::_))
      .WillRepeatedly([port](std::string const&,
                             grpc::ChannelArguments const& args) {
        return grpc::CreateCustomChannel("localhost:" + std::to_string(port),
                                         grpc::InsecureChannelCredentials(),
                                         args);
      });

  StatusOr<DirectPathProbeResult> const result = DirectPathProber::Probe(
      mock_auth, bigtable::InstanceResource(Project("test-proj"), "test-inst"),
      Options{}, CompletionQueue{});

  server->Shutdown();

  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, AllOf(ProbeSuccess(Eq(false)),
                             ProbeIpPreference(Eq(IpPreference::kNone)),
                             ProbePeerAddress(Not(IsEmpty()))));
}

TEST(DirectPathProberTest, ProbePropagatesInstanceAndAppProfileOptions) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  FakeBigtableService service;
  grpc::ServerBuilder builder;
  int port = 0;
  builder.AddListeningPort("localhost:0", grpc::InsecureServerCredentials(),
                           &port);
  builder.RegisterService(&service);
  std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
  ASSERT_THAT(server, testing::NotNull());

  auto mock_auth = std::make_shared<MockAuthenticationStrategy>();
  EXPECT_CALL(*mock_auth, RequiresConfigureContext())
      .WillRepeatedly(testing::Return(false));
  EXPECT_CALL(*mock_auth, CreateChannel(testing::_, testing::_))
      .WillRepeatedly([port](std::string const&,
                             grpc::ChannelArguments const& args) {
        return grpc::CreateCustomChannel("localhost:" + std::to_string(port),
                                         grpc::InsecureChannelCredentials(),
                                         args);
      });

  Options const options =
      Options{}.set<bigtable::AppProfileIdOption>("test-app-profile");
  bigtable::InstanceResource const instance(Project("test-proj"), "test-inst");

  StatusOr<DirectPathProbeResult> const result =
      DirectPathProber::Probe(mock_auth, instance, options, CompletionQueue{});

  server->Shutdown();

  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(service.last_request.name(),
              Eq("projects/test-proj/instances/test-inst"));
  EXPECT_THAT(service.last_request.app_profile_id(), Eq("test-app-profile"));
}

TEST(DirectPathProberTest, ProbeReturnsErrorWhenRpcFails) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  FakeBigtableService service;
  service.ping_status =
      grpc::Status(grpc::StatusCode::UNAVAILABLE, "service unavailable");
  grpc::ServerBuilder builder;
  int port = 0;
  builder.AddListeningPort("localhost:0", grpc::InsecureServerCredentials(),
                           &port);
  builder.RegisterService(&service);
  std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
  ASSERT_THAT(server, testing::NotNull());

  auto mock_auth = std::make_shared<MockAuthenticationStrategy>();
  EXPECT_CALL(*mock_auth, RequiresConfigureContext())
      .WillRepeatedly(testing::Return(false));
  EXPECT_CALL(*mock_auth, CreateChannel(testing::_, testing::_))
      .WillRepeatedly([port](std::string const&,
                             grpc::ChannelArguments const& args) {
        return grpc::CreateCustomChannel("localhost:" + std::to_string(port),
                                         grpc::InsecureChannelCredentials(),
                                         args);
      });

  StatusOr<DirectPathProbeResult> const result = DirectPathProber::Probe(
      mock_auth, bigtable::InstanceResource(Project("test-proj"), "test-inst"),
      Options{}, CompletionQueue{});

  server->Shutdown();

  EXPECT_THAT(result, StatusIs(StatusCode::kUnavailable,
                               HasSubstr("service unavailable")));
}

class FakeAuthPropertyIterator : public grpc::AuthPropertyIterator {};

class FakeAuthContext : public grpc::AuthContext {
 public:
  explicit FakeAuthContext(
      bool is_peer_authenticated,
      std::vector<std::string> transport_security_types = {})
      : is_peer_authenticated_(is_peer_authenticated),
        transport_security_types_(std::move(transport_security_types)) {}

  bool IsPeerAuthenticated() const override { return is_peer_authenticated_; }
  std::vector<grpc::string_ref> GetPeerIdentity() const override { return {}; }
  std::string GetPeerIdentityPropertyName() const override { return ""; }
  std::vector<grpc::string_ref> FindPropertyValues(
      std::string const& name) const override {
    if (name == "transport_security_type") {
      std::vector<grpc::string_ref> res;
      res.reserve(transport_security_types_.size());
      for (std::string const& st : transport_security_types_) {
        res.emplace_back(st.data(), st.size());
      }
      return res;
    }
    return {};
  }
  grpc::AuthPropertyIterator begin() const override {
    return FakeAuthPropertyIterator();
  }
  grpc::AuthPropertyIterator end() const override {
    return FakeAuthPropertyIterator();
  }
  void AddProperty(std::string const&, grpc::string_ref const&) override {}
  bool SetPeerIdentityPropertyName(std::string const&) override {
    return false;
  }

 private:
  bool is_peer_authenticated_;
  std::vector<std::string> transport_security_types_;
};

TEST(DirectPathProberTest, ProbeWithAltsNegotiatedIpv4) {
  auto mock_stub = std::make_shared<bigtable::testing::MockBigtableStub>();
  EXPECT_CALL(*mock_stub, PingAndWarm)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   google::bigtable::v2::PingAndWarmRequest const&,
                   bigtable_internal::OperationContext&) {
        google::bigtable::v2::PingAndWarmResponse response;
        return response;
      });

  auto auth_ctx =
      std::make_shared<FakeAuthContext>(true, std::vector<std::string>{"alts"});
  bigtable::InstanceResource const instance(Project("test-proj"), "test-inst");

  StatusOr<DirectPathProbeResult> const result =
      DirectPathProber::Probe(nullptr, instance, Options{}, CompletionQueue{},
                              mock_stub, "ipv4:34.126.1.1:443", auth_ctx);

  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, AllOf(ProbeSuccess(Eq(true)),
                             ProbeIpPreference(Eq(IpPreference::kIpv4)),
                             ProbePeerAddress(Eq("ipv4:34.126.1.1:443"))));
}

TEST(DirectPathProberTest, ProbeWithAltsNegotiatedIpv6) {
  auto mock_stub = std::make_shared<bigtable::testing::MockBigtableStub>();
  EXPECT_CALL(*mock_stub, PingAndWarm)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   google::bigtable::v2::PingAndWarmRequest const&,
                   bigtable_internal::OperationContext&) {
        google::bigtable::v2::PingAndWarmResponse response;
        return response;
      });

  auto auth_ctx =
      std::make_shared<FakeAuthContext>(true, std::vector<std::string>{"alts"});
  bigtable::InstanceResource const instance(Project("test-proj"), "test-inst");

  StatusOr<DirectPathProbeResult> const result =
      DirectPathProber::Probe(nullptr, instance, Options{}, CompletionQueue{},
                              mock_stub, "ipv6:[2001:db8::1]:443", auth_ctx);

  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, AllOf(ProbeSuccess(Eq(true)),
                             ProbeIpPreference(Eq(IpPreference::kIpv6)),
                             ProbePeerAddress(Eq("ipv6:[2001:db8::1]:443"))));
}

TEST(DirectPathProberTest, ProbeWithAltsNegotiatedUnknownPeer) {
  auto mock_stub = std::make_shared<bigtable::testing::MockBigtableStub>();
  EXPECT_CALL(*mock_stub, PingAndWarm)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   google::bigtable::v2::PingAndWarmRequest const&,
                   bigtable_internal::OperationContext&) {
        google::bigtable::v2::PingAndWarmResponse response;
        return response;
      });

  auto auth_ctx =
      std::make_shared<FakeAuthContext>(true, std::vector<std::string>{"alts"});
  bigtable::InstanceResource const instance(Project("test-proj"), "test-inst");

  StatusOr<DirectPathProbeResult> const result = DirectPathProber::Probe(
      nullptr, instance, Options{}, CompletionQueue{}, mock_stub,
      "dns:///bigtable.googleapis.com", auth_ctx);

  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(
      *result,
      AllOf(ProbeSuccess(Eq(true)), ProbeIpPreference(Eq(IpPreference::kNone)),
            ProbePeerAddress(Eq("dns:///bigtable.googleapis.com"))));
}

TEST(DirectPathProberTest, ProbeWithPeerAuthenticatedDirectPathIpv4) {
  auto mock_stub = std::make_shared<bigtable::testing::MockBigtableStub>();
  EXPECT_CALL(*mock_stub, PingAndWarm)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   google::bigtable::v2::PingAndWarmRequest const&,
                   bigtable_internal::OperationContext&) {
        google::bigtable::v2::PingAndWarmResponse response;
        return response;
      });

  auto auth_ctx =
      std::make_shared<FakeAuthContext>(true, std::vector<std::string>{"ssl"});
  bigtable::InstanceResource const instance(Project("test-proj"), "test-inst");

  StatusOr<DirectPathProbeResult> const result =
      DirectPathProber::Probe(nullptr, instance, Options{}, CompletionQueue{},
                              mock_stub, "ipv4:34.126.0.1:443", auth_ctx);

  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, AllOf(ProbeSuccess(Eq(true)),
                             ProbeIpPreference(Eq(IpPreference::kIpv4)),
                             ProbePeerAddress(Eq("ipv4:34.126.0.1:443"))));
}

TEST(DirectPathProberTest, ProbeWithPeerAuthenticatedDirectPathIpv4MaxSubnet) {
  auto mock_stub = std::make_shared<bigtable::testing::MockBigtableStub>();
  EXPECT_CALL(*mock_stub, PingAndWarm)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   google::bigtable::v2::PingAndWarmRequest const&,
                   bigtable_internal::OperationContext&) {
        google::bigtable::v2::PingAndWarmResponse response;
        return response;
      });

  auto auth_ctx =
      std::make_shared<FakeAuthContext>(true, std::vector<std::string>{"ssl"});
  bigtable::InstanceResource const instance(Project("test-proj"), "test-inst");

  StatusOr<DirectPathProbeResult> const result =
      DirectPathProber::Probe(nullptr, instance, Options{}, CompletionQueue{},
                              mock_stub, "ipv4:34.126.63.255:443", auth_ctx);

  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, AllOf(ProbeSuccess(Eq(true)),
                             ProbeIpPreference(Eq(IpPreference::kIpv4)),
                             ProbePeerAddress(Eq("ipv4:34.126.63.255:443"))));
}

TEST(DirectPathProberTest, ProbeWithPeerAuthenticatedDirectPathIpv6) {
  auto mock_stub = std::make_shared<bigtable::testing::MockBigtableStub>();
  EXPECT_CALL(*mock_stub, PingAndWarm)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   google::bigtable::v2::PingAndWarmRequest const&,
                   bigtable_internal::OperationContext&) {
        google::bigtable::v2::PingAndWarmResponse response;
        return response;
      });

  auto auth_ctx =
      std::make_shared<FakeAuthContext>(true, std::vector<std::string>{"ssl"});
  bigtable::InstanceResource const instance(Project("test-proj"), "test-inst");

  StatusOr<DirectPathProbeResult> const result = DirectPathProber::Probe(
      nullptr, instance, Options{}, CompletionQueue{}, mock_stub,
      "ipv6:[2001:4860:8040::1]:443", auth_ctx);

  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(
      *result,
      AllOf(ProbeSuccess(Eq(true)), ProbeIpPreference(Eq(IpPreference::kIpv6)),
            ProbePeerAddress(Eq("ipv6:[2001:4860:8040::1]:443"))));
}

TEST(DirectPathProberTest, ProbeWithPeerAuthenticatedDirectPathIpv6MaxSubnet) {
  auto mock_stub = std::make_shared<bigtable::testing::MockBigtableStub>();
  EXPECT_CALL(*mock_stub, PingAndWarm)
      .WillRepeatedly([](grpc::ClientContext&, Options const&,
                         google::bigtable::v2::PingAndWarmRequest const&,
                         bigtable_internal::OperationContext&) {
        return google::bigtable::v2::PingAndWarmResponse{};
      });

  auto auth_ctx =
      std::make_shared<FakeAuthContext>(true, std::vector<std::string>{"ssl"});
  bigtable::InstanceResource const instance(Project("test-proj"), "test-inst");

  for (std::string const& peer : {
           std::string{"ipv6:[2001:4860:807f:ffff:ffff:ffff:ffff:ffff]:443"},
           std::string{"ipv6:2001:4860:8040::1"},
           std::string{"ipv6:[2001:4860:8040::1%eth0]:443"},
           std::string{"ipv6:[2001:4860:8040::1%251]:443"},
           std::string{"ipv6:2001:4860:8040::1%251"},
           std::string{"ipv6:[::ffff:34.126.1.1]:443"},
           // Percent-encoded IPv6 peer URIs as produced by gRPC's
           // ClientContext::peer() (case-insensitive %5B/%5D and %25 scope).
           std::string{"ipv6:%5B2001:4860:8040::1%5D:443"},
           std::string{"ipv6:%5b2001:4860:8040::1%5d:443"},
           std::string{"ipv6:%5B2001:4860:8040::1%5d:443"},
           std::string{"ipv6:%5B2001:4860:8040::1%5D"},
           std::string{"ipv6:%5B2001:4860:8040::1%251%5D:443"},
           std::string{"ipv6:%5b2001:4860:8040::1%25eth0%5d:443"},
           std::string{"ipv6:%5B::ffff:34.126.1.1%5D:443"},
       }) {
    StatusOr<DirectPathProbeResult> const result =
        DirectPathProber::Probe(nullptr, instance, Options{}, CompletionQueue{},
                                mock_stub, peer, auth_ctx);
    ASSERT_THAT(result, IsOk()) << peer;
    EXPECT_THAT(*result, AllOf(ProbeSuccess(Eq(true)),
                               ProbeIpPreference(Eq(IpPreference::kIpv6)),
                               ProbePeerAddress(Eq(peer))))
        << peer;
  }
}

TEST(DirectPathProberTest, ProbeWithPeerAuthenticatedNonDirectPathIpv6) {
  auto mock_stub = std::make_shared<bigtable::testing::MockBigtableStub>();
  EXPECT_CALL(*mock_stub, PingAndWarm)
      .WillRepeatedly([](grpc::ClientContext&, Options const&,
                         google::bigtable::v2::PingAndWarmRequest const&,
                         bigtable_internal::OperationContext&) {
        return google::bigtable::v2::PingAndWarmResponse{};
      });

  auto auth_ctx =
      std::make_shared<FakeAuthContext>(true, std::vector<std::string>{"ssl"});
  bigtable::InstanceResource const instance(Project("test-proj"), "test-inst");

  for (std::string const& peer : {
           // Public Google GFE IPv6 address (must NOT match DirectPath).
           std::string{"ipv6:[2607:f8b0:4000:800::200a]:443"},
           // Immediately below 2001:4860:8040::/42.
           std::string{"ipv6:[2001:4860:803f:ffff:ffff:ffff:ffff:ffff]:443"},
           // Immediately above 2001:4860:8040::/42.
           std::string{"ipv6:[2001:4860:8080::1]:443"},
           // IPv4-mapped IPv6 outside 34.126.0.0/18.
           std::string{"ipv6:[::ffff:34.126.64.1]:443"},
           // Malformed IPv6 peers.
           std::string{"ipv6:[invalid]:443"},
           std::string{"ipv6:[2001:4860:8040::1::2]:443"},
           std::string{"ipv6:[2001:4860:8040::1]:99999"},
           // Percent-encoded non-DirectPath and malformed IPv6 peers.
           std::string{"ipv6:%5B2607:f8b0:4000:800::200a%5D:443"},
           std::string{"ipv6:%5B2001:4860:8080::1%251%5D:443"},
           std::string{"ipv6:%5B::ffff:34.126.64.1%5D:443"},
           std::string{"ipv6:%5B2001:4860:8040::1%25%5D:443"},
           std::string{"ipv6:[2001:4860:8040::1%25]:443"},
           std::string{"ipv6:%5B2001:4860:8040::1%20%5D:443"},
           std::string{"ipv6:%5B2001:4860:8040::1"},
           std::string{"ipv6:%5B2001:4860:8040::1]:443"},
           std::string{"ipv6:%5B2001:4860:8040::1%5D:99999"},
           std::string{"ipv6:%5B2001:4860:8040::1%5Dfoo"},
       }) {
    StatusOr<DirectPathProbeResult> const result =
        DirectPathProber::Probe(nullptr, instance, Options{}, CompletionQueue{},
                                mock_stub, peer, auth_ctx);
    ASSERT_THAT(result, IsOk()) << peer;
    EXPECT_THAT(*result, AllOf(ProbeSuccess(Eq(false)),
                               ProbeIpPreference(Eq(IpPreference::kNone)),
                               ProbePeerAddress(Eq(peer))))
        << peer;
  }
}

TEST(DirectPathProberTest, ProbeWithPeerAuthenticatedNonDirectPathIpv4) {
  auto mock_stub = std::make_shared<bigtable::testing::MockBigtableStub>();
  EXPECT_CALL(*mock_stub, PingAndWarm)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   google::bigtable::v2::PingAndWarmRequest const&,
                   bigtable_internal::OperationContext&) {
        google::bigtable::v2::PingAndWarmResponse response;
        return response;
      });

  auto auth_ctx =
      std::make_shared<FakeAuthContext>(true, std::vector<std::string>{"ssl"});
  bigtable::InstanceResource const instance(Project("test-proj"), "test-inst");

  StatusOr<DirectPathProbeResult> const result =
      DirectPathProber::Probe(nullptr, instance, Options{}, CompletionQueue{},
                              mock_stub, "ipv4:34.126.64.1:443", auth_ctx);

  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, AllOf(ProbeSuccess(Eq(false)),
                             ProbeIpPreference(Eq(IpPreference::kNone)),
                             ProbePeerAddress(Eq("ipv4:34.126.64.1:443"))));
}

TEST(DirectPathProberTest, ProbeWithPeerAuthenticatedDifferentOctetIpv4) {
  auto mock_stub = std::make_shared<bigtable::testing::MockBigtableStub>();
  EXPECT_CALL(*mock_stub, PingAndWarm)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   google::bigtable::v2::PingAndWarmRequest const&,
                   bigtable_internal::OperationContext&) {
        google::bigtable::v2::PingAndWarmResponse response;
        return response;
      });

  auto auth_ctx =
      std::make_shared<FakeAuthContext>(true, std::vector<std::string>{"ssl"});
  bigtable::InstanceResource const instance(Project("test-proj"), "test-inst");

  StatusOr<DirectPathProbeResult> const result =
      DirectPathProber::Probe(nullptr, instance, Options{}, CompletionQueue{},
                              mock_stub, "ipv4:34.125.1.1:443", auth_ctx);

  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, AllOf(ProbeSuccess(Eq(false)),
                             ProbeIpPreference(Eq(IpPreference::kNone)),
                             ProbePeerAddress(Eq("ipv4:34.125.1.1:443"))));
}

TEST(DirectPathProberTest, ProbeWithPeerAuthenticatedDifferentFirstOctetIpv4) {
  auto mock_stub = std::make_shared<bigtable::testing::MockBigtableStub>();
  EXPECT_CALL(*mock_stub, PingAndWarm)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   google::bigtable::v2::PingAndWarmRequest const&,
                   bigtable_internal::OperationContext&) {
        google::bigtable::v2::PingAndWarmResponse response;
        return response;
      });

  auto auth_ctx =
      std::make_shared<FakeAuthContext>(true, std::vector<std::string>{"ssl"});
  bigtable::InstanceResource const instance(Project("test-proj"), "test-inst");

  StatusOr<DirectPathProbeResult> const result =
      DirectPathProber::Probe(nullptr, instance, Options{}, CompletionQueue{},
                              mock_stub, "ipv4:35.126.1.1:443", auth_ctx);

  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, AllOf(ProbeSuccess(Eq(false)),
                             ProbeIpPreference(Eq(IpPreference::kNone)),
                             ProbePeerAddress(Eq("ipv4:35.126.1.1:443"))));
}

TEST(DirectPathProberTest, ProbeWithPeerAuthenticatedInvalidIpv4) {
  auto mock_stub = std::make_shared<bigtable::testing::MockBigtableStub>();
  EXPECT_CALL(*mock_stub, PingAndWarm)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   google::bigtable::v2::PingAndWarmRequest const&,
                   bigtable_internal::OperationContext&) {
        google::bigtable::v2::PingAndWarmResponse response;
        return response;
      });

  auto auth_ctx =
      std::make_shared<FakeAuthContext>(true, std::vector<std::string>{"ssl"});
  bigtable::InstanceResource const instance(Project("test-proj"), "test-inst");

  StatusOr<DirectPathProbeResult> const result =
      DirectPathProber::Probe(nullptr, instance, Options{}, CompletionQueue{},
                              mock_stub, "ipv4:invalid:format", auth_ctx);

  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, AllOf(ProbeSuccess(Eq(false)),
                             ProbeIpPreference(Eq(IpPreference::kNone)),
                             ProbePeerAddress(Eq("ipv4:invalid:format"))));
}

TEST(DirectPathProberTest, ProbeWithPeerUnauthenticated) {
  auto mock_stub = std::make_shared<bigtable::testing::MockBigtableStub>();
  EXPECT_CALL(*mock_stub, PingAndWarm)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   google::bigtable::v2::PingAndWarmRequest const&,
                   bigtable_internal::OperationContext&) {
        google::bigtable::v2::PingAndWarmResponse response;
        return response;
      });

  auto auth_ctx = std::make_shared<FakeAuthContext>(
      false, std::vector<std::string>{"alts"});
  bigtable::InstanceResource const instance(Project("test-proj"), "test-inst");

  StatusOr<DirectPathProbeResult> const result =
      DirectPathProber::Probe(nullptr, instance, Options{}, CompletionQueue{},
                              mock_stub, "ipv4:34.126.1.1:443", auth_ctx);

  ASSERT_THAT(result, IsOk());
  EXPECT_THAT(*result, AllOf(ProbeSuccess(Eq(false)),
                             ProbeIpPreference(Eq(IpPreference::kNone)),
                             ProbePeerAddress(Eq("ipv4:34.126.1.1:443"))));
}

TEST(DirectPathProberTest, ProbeNullStubFails) {
  bigtable::InstanceResource const instance(Project("test-proj"), "test-inst");
  StatusOr<DirectPathProbeResult> const result = DirectPathProber::Probe(
      nullptr, instance, Options{}, CompletionQueue{}, nullptr, "", nullptr);
  EXPECT_THAT(result, StatusIs(StatusCode::kInternal));
}

TEST(DirectPathProberTest, ProbeUsesDefaultDirectPathEndpoint) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ValidateMetadataFixture metadata_fixture;
  std::optional<std::string> captured_authority;

  auto mock_auth = std::make_shared<MockAuthenticationStrategy>();
  EXPECT_CALL(*mock_auth, RequiresConfigureContext())
      .WillRepeatedly(testing::Return(true));
  EXPECT_CALL(
      *mock_auth,
      CreateChannel(Eq("google-c2p:///bigtable.googleapis.com"), testing::_))
      .WillOnce([](std::string const&, grpc::ChannelArguments const& args) {
        return grpc::CreateCustomChannel(
            "localhost:1", grpc::InsecureChannelCredentials(), args);
      });
  EXPECT_CALL(*mock_auth, ConfigureContext)
      .WillOnce([&](grpc::ClientContext& context) {
        captured_authority = metadata_fixture.GetAuthority(context);
        return Status(StatusCode::kCancelled, "inspected");
      });

  StatusOr<DirectPathProbeResult> const result = DirectPathProber::Probe(
      mock_auth, bigtable::InstanceResource(Project("test-proj"), "test-inst"),
      Options{}, CompletionQueue{});
  EXPECT_THAT(result, StatusIs(StatusCode::kCancelled));
  EXPECT_THAT(captured_authority, Optional(Eq("bigtable.googleapis.com")));
}

TEST(DirectPathProberTest, ProbeAllowsExplicitGoogleDefaultUniverse) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "googleapis.com");
  ValidateMetadataFixture metadata_fixture;
  std::optional<std::string> captured_authority;

  auto mock_auth = std::make_shared<MockAuthenticationStrategy>();
  EXPECT_CALL(*mock_auth, RequiresConfigureContext())
      .WillRepeatedly(testing::Return(true));
  EXPECT_CALL(
      *mock_auth,
      CreateChannel(Eq("google-c2p:///bigtable.googleapis.com"), testing::_))
      .WillOnce([](std::string const&, grpc::ChannelArguments const& args) {
        return grpc::CreateCustomChannel(
            "localhost:1", grpc::InsecureChannelCredentials(), args);
      });
  EXPECT_CALL(*mock_auth, ConfigureContext)
      .WillOnce([&](grpc::ClientContext& context) {
        captured_authority = metadata_fixture.GetAuthority(context);
        return Status(StatusCode::kCancelled, "inspected");
      });

  Options const options =
      Options{}.set<google::cloud::internal::UniverseDomainOption>(
          "ud-option.net");
  StatusOr<DirectPathProbeResult> const result = DirectPathProber::Probe(
      mock_auth, bigtable::InstanceResource(Project("test-proj"), "test-inst"),
      options, CompletionQueue{});
  EXPECT_THAT(result, StatusIs(StatusCode::kCancelled));
  EXPECT_THAT(captured_authority, Optional(Eq("bigtable.googleapis.com")));
}

TEST(DirectPathProberTest, ProbeFailsClosedForNonDefaultUniverseDomainOption) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  auto mock_auth = std::make_shared<MockAuthenticationStrategy>();
  EXPECT_CALL(*mock_auth, CreateChannel).Times(0);
  EXPECT_CALL(*mock_auth, ConfigureContext).Times(0);

  Options const options =
      Options{}.set<google::cloud::internal::UniverseDomainOption>("ud.net");
  StatusOr<DirectPathProbeResult> const result = DirectPathProber::Probe(
      mock_auth, bigtable::InstanceResource(Project("test-proj"), "test-inst"),
      options, CompletionQueue{});
  EXPECT_THAT(result, StatusIs(StatusCode::kFailedPrecondition));
}

TEST(DirectPathProberTest, ProbeFailsClosedForNonDefaultUniverseDomainEnvVar) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "ud-env-var.net");

  auto mock_auth = std::make_shared<MockAuthenticationStrategy>();
  EXPECT_CALL(*mock_auth, CreateChannel).Times(0);
  EXPECT_CALL(*mock_auth, ConfigureContext).Times(0);

  Options const options =
      Options{}.set<google::cloud::internal::UniverseDomainOption>(
          "googleapis.com");
  StatusOr<DirectPathProbeResult> const result = DirectPathProber::Probe(
      mock_auth, bigtable::InstanceResource(Project("test-proj"), "test-inst"),
      options, CompletionQueue{});
  EXPECT_THAT(result, StatusIs(StatusCode::kFailedPrecondition));
}

TEST(DirectPathProberTest, ProbeFailsClosedForCustomEndpointOption) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  auto mock_auth = std::make_shared<MockAuthenticationStrategy>();
  EXPECT_CALL(*mock_auth, CreateChannel).Times(0);
  EXPECT_CALL(*mock_auth, ConfigureContext).Times(0);

  Options const options =
      Options{}.set<EndpointOption>("custom.test-ud.invalid");
  StatusOr<DirectPathProbeResult> const result = DirectPathProber::Probe(
      mock_auth, bigtable::InstanceResource(Project("test-proj"), "test-inst"),
      options, CompletionQueue{});
  EXPECT_THAT(result, StatusIs(StatusCode::kFailedPrecondition));
}

TEST(DirectPathProberTest, ProbeFailsClosedForCustomDataEndpointOption) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  auto mock_auth = std::make_shared<MockAuthenticationStrategy>();
  EXPECT_CALL(*mock_auth, CreateChannel).Times(0);
  EXPECT_CALL(*mock_auth, ConfigureContext).Times(0);

  Options const options =
      Options{}.set<::google::cloud::bigtable_internal::DataEndpointOption>(
          "custom-data.test-ud.invalid");
  StatusOr<DirectPathProbeResult> const result = DirectPathProber::Probe(
      mock_auth, bigtable::InstanceResource(Project("test-proj"), "test-inst"),
      options, CompletionQueue{});
  EXPECT_THAT(result, StatusIs(StatusCode::kFailedPrecondition));
}

TEST(DirectPathProberTest, ProbeFailsClosedForEmulatorEnvVar) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", "localhost:8086");
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  auto mock_auth = std::make_shared<MockAuthenticationStrategy>();
  EXPECT_CALL(*mock_auth, CreateChannel).Times(0);
  EXPECT_CALL(*mock_auth, ConfigureContext).Times(0);

  StatusOr<DirectPathProbeResult> const result = DirectPathProber::Probe(
      mock_auth, bigtable::InstanceResource(Project("test-proj"), "test-inst"),
      Options{}, CompletionQueue{});
  EXPECT_THAT(result, StatusIs(StatusCode::kFailedPrecondition));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google
