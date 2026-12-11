# Agent Registry Endpoint API C++ Client Library

This directory contains an idiomatic C++ client library for the
[Agent Registry Endpoint API][cloud-service-docs].

Agent Registry Endpoint is the localized dataplane API for Agent Registry.

While this library is **GA**, please note that the Google Cloud C++ client
libraries do **not** follow [Semantic Versioning](https://semver.org/).

## Quickstart

The [quickstart/](quickstart/README.md) directory contains a minimal environment
to get started using this client library in a larger project. The following
"Hello World" program is used in this quickstart, and should give you a taste of
this library.

<!-- inject-quickstart-start -->

```cc
#include "google/cloud/agentregistryendpoint/v1/agent_registry_endpoint_client.h"
#include "google/cloud/location.h"
#include <iostream>
#include <string>

int main(int argc, char* argv[]) try {
  if (argc != 4) {
    std::cerr << "Usage: " << argv[0]
              << " project-id location-id ai-application-id\n";
    return 1;
  }

  auto const location = google::cloud::Location(argv[1], argv[2]);
  auto const parent = location.FullName() + "/aiApplications/" + argv[3];

  namespace agentregistryendpoint = ::google::cloud::agentregistryendpoint_v1;
  auto client = agentregistryendpoint::AgentRegistryEndpointClient(
      agentregistryendpoint::MakeAgentRegistryEndpointConnection());

  for (auto r : client.ListAiApplicationAgents(parent)) {
    if (!r) throw std::move(r).status();
    std::cout << r->DebugString() << "\n";
  }

  return 0;
} catch (google::cloud::Status const& status) {
  std::cerr << "google::cloud::Status thrown: " << status << "\n";
  return 1;
}
```

<!-- inject-quickstart-end -->

## More Information

- Official documentation about the
  [Agent Registry Endpoint API][cloud-service-docs] service
- [Reference doxygen documentation][doxygen-link] for each release of this
  client library
- Detailed header comments in our [public `.h`][source-link] files

[cloud-service-docs]: https://docs.cloud.google.com/agent-registry/reference/agentregistryendpoint/rest
[doxygen-link]: https://cloud.google.com/cpp/docs/reference/agentregistryendpoint/latest/
[source-link]: https://github.com/googleapis/google-cloud-cpp/tree/main/google/cloud/agentregistryendpoint
