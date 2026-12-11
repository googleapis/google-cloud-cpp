# Architecture: Compute Library Generation Pipeline

This document explains the architecture and process used to generate C++ client
libraries for Google Compute Engine in `google-cloud-cpp` using the Discovery
Document `compute_public_google_rest_v1.json`.

## Overview

Unlike most Google Cloud services that use gRPC and have official Protobuf
(`.proto`) service definitions, Google Compute Engine is a REST-only service
defined via a Google API Discovery Document.

Since the `google-cloud-cpp` generator (the C++ micro-generator) is built on top
of Protobuf definitions, generating C++ code directly from REST Discovery JSON
is not possible. To bridge this gap, the team implemented a **two-phase
generation pipeline**:

```mermaid
graph TD
    subgraph Phase 1: Discovery to Proto
        A[compute_public_google_rest_v1.json] -->|Parse & Analyze| B("librarian (proto codec)")
        P[protos/librarian.yaml] --> B
        B -->|Generate| D["protos/google/cloud/compute/**/*.proto"]
        B -->|Generate| E["google/cloud/compute/*_proto_export.h"]
    end
    subgraph Phase 2: Proto to C++
        D -->|Inputs| F(Codegen Tool as protoc plugin)
        C[generator_config.textproto] --> F
        F -->|Generate| G["C++ Client Library google/cloud/compute/.../*.{h,cc}"]
    end
```

______________________________________________________________________

## Phase 1: Discovery to Proto (REST to Proto Translation)

The first phase translates the REST Discovery JSON document into Protobuf
definitions (`.proto` files) and C++ IWYU export headers using `librarian`'s
`proto` sidekick codec.

### Key Components

- **Discovery Document**:
  [discovery/compute_public_google_rest_v1.json](discovery/compute_public_google_rest_v1.json)
  Contains all REST schema and resource definitions.
- **Librarian Configuration**:
  [../protos/librarian.yaml](../protos/librarian.yaml) Configures
  `language: proto`, the `googleapis` and local `discovery` sources, `protoc`,
  `skip_clean: true` (to preserve existing `.proto` field numbers),
  `discovery_document_url`, `export_output`, and `operation_services`.
- **Generation Tool**: `librarian` (`language: proto` sidekick codec), invoked
  as `librarian install && librarian generate --all` from `protos/`.

### Process

1. **Parse Discovery Document**: `librarian` parses
   `compute_public_google_rest_v1.json` through its Discovery parser into its
   unified API model.
1. **Preserve Existing Field Numbers**: With `skip_clean: true` enabled in
   `protos/librarian.yaml`, `librarian` compiles existing `.proto` files under
   `protos/google/cloud/compute/` with `protoc` to extract existing field
   numbers and `reserved` ranges before regeneration.
1. **Request/Response Synthesis**: In REST, method parameters are mapped to URI
   path segments and query parameters. Protobuf, however, expects a single
   request message. The `proto` sidekick codec synthesizes a request message for
   every REST method (e.g., `GetAddressRequest` grouping `project`, `region`,
   `address` path parameters and `fields` query parameters) along with
   `google.api.http`, `google.api.method_signature`, and
   `google.cloud.operation_service` annotations.
1. **Dependency Analysis & Partitioning**: Since Compute has thousands of types,
   dumping them in one file is impractical. The codec walks schema dependencies
   across resources, computes `.proto` `import` statements, and partitions
   schemas:
   - Service definitions and synthesized request messages are emitted into each
     resource's `.proto` file
     (`protos/google/cloud/compute/<service>/v1/<service>.proto`).
   - Top-level schema messages are grouped by the set of resources that depend
     on them into sequential common files (e.g.,
     `protos/google/cloud/compute/v1/internal/common_000.proto`,
     `common_001.proto`).
1. **Writing & Formatting Output**:
   - Writes `.proto` files under `protos/google/cloud/compute/` and removes any
     stale `common_*.proto` files under
     `protos/google/cloud/compute/v1/internal/`.
   - Writes C++ export headers (`*_proto_export.h`) in the public headers
     directory (e.g.,
     `google/cloud/compute/addresses/v1/addresses_proto_export.h`). These
     headers contain `IWYU pragma: export` directives targeting the C++ headers
     compiled from `common_xxx.proto`, offering a cleaner public API without
     leaking internal file layout.
   - Formats all generated `.proto` and `*_proto_export.h` files with
     `clang-format` and strips trailing whitespace.

______________________________________________________________________

## Phase 2: Proto to C++ (C++ Code Generation)

In this phase, the generated `.proto` files are processed just like regular
protobufs from `googleapis` to generate the C++ client libraries.

### Key Components

- **Generated Protos**: The outputs of Phase 1 under
  `protos/google/cloud/compute/`.
- **Generator Configuration**:
  [generator_config.textproto](generator_config.textproto) In this phase, the
  `rest_services` targets within `discovery_products` are processed.
- **Generation Tool**: `//generator:google-cloud-cpp-codegen` invoked with
  `--discovery_proto_path="${PWD}/protos"`. Under the hood, this runs the
  generator as an in-process `protoc` plugin.

### Process

1. The generator parses the `.proto` files using protobuf's
   CommandLineInterface.
1. For each configured service (e.g. `Addresses`), it generates:
   - Public client interface (`addresses_client.h`, `addresses_client.cc`).
   - Public connection interface (`addresses_connection.h`,
     `addresses_connection.cc`).
   - Internal stubs and decorators (`internal/addresses_rest_stub.h`,
     `internal/addresses_rest_stub.cc`,
     `internal/addresses_rest_metadata_decorator.cc`, etc.).
   - Mocks (`mocks/mock_addresses_connection.h`).
1. Because `generator_config.textproto` configures these services with
   `generate_rest_transport: true` and `generate_grpc_transport: false`, the
   generator emits REST-based stubs (`AddressesRestStub` using
   `google::cloud::rest_internal::RestClient`) instead of gRPC stubs.

______________________________________________________________________

## Orchestration: `update_discovery_doc.sh`

The transition between these phases is managed by the shell script
[discovery/update_discovery_doc.sh](discovery/update_discovery_doc.sh).

```mermaid
sequenceDiagram
    autonumber
    actor Dev as Developer
    participant Script as update_discovery_doc.sh
    participant Web as googleapis.com
    participant CB as cloudbuild/build.sh
    participant Config as generator_config.textproto
    participant Git as Git Repo

    Dev->>Script: Run script
    Script->>Web: Download latest compute Discovery JSON
    Web-->>Script: Write to compute_public_google_rest_v1.json
    Script->>Git: Commit updated Discovery JSON
    Script->>CB: Run Phase 1: generate-libraries-pr (UPDATED_DISCOVERY_DOCUMENT=compute)
    Note over CB: Runs librarian generate --all in protos/
    CB-->>Script: Write new .proto files under protos/

    rect rgb(240, 240, 240)
        Note over Script: If new resource protos are detected:
        Script->>Config: Add rest_services definition using print_service_textproto
        Script->>CB: Run Phase 2: generate-libraries-pr (without exit early)
        Note over CB: Runs Generator to emit C++ code from Protos
        CB-->>Script: Write C++ client library code under google/cloud/compute/
        Script->>Script: Update service_dirs.cmake and service_dirs.bzl with new resource directories
    end

    Script->>Git: Commit updated config & C++ generated code
```

When a developer runs this script:

1. It pulls the latest discovery document from the web.
1. It runs the build system in Cloud Build (`generate-libraries-pr`) with
   `UPDATED_DISCOVERY_DOCUMENT=compute`. This invokes
   `ci/cloudbuild/builds/generate-libraries.sh`, which performs **Phase 1** via
   `librarian` in `protos/` to write the updated `.proto` files and export
   headers, then exits early.
1. If new `.proto` files are detected:
   - It dynamically updates `generator/generator_config.textproto` to add a new
     `rest_services` entry for the new services.
   - It re-runs the generator build, this time executing **Phase 2** to generate
     the actual C++ client code.
   - It inserts the new directories into C++ CMake and Bazel lists
     (`google/cloud/compute/service_dirs.cmake` and
     `google/cloud/compute/service_dirs.bzl`).
1. It commits both the hand-crafted configuration updates and all generated code
   (protos, C++ code).
