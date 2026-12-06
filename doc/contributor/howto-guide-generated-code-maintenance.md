# How-To Guide: Generated Code Maintenance

This guide is intended for contributors to the `google-cloud-cpp` SDK. It walks
you through the steps necessary to generate a new library, update libraries
with new changes in the proto specifications, and refresh the generated code
when the generator changes.

## Prerequisites

Make sure your workstation has up-to-date versions of Go, `clang-format`, Bazel
(`bazelisk`), CMake, and `sponge`. Follow the instructions in
[Set Up Development Environment] to configure your C++ toolchain and build
dependencies.

Use `librarian install` to verify `clang-format` and install the pinned
`protoc` binary declared in [librarian.yaml]:

```bash
V=$(go run github.com/googleapis/librarian/cmd/librarian@latest config get version)
V="${V:-latest}"
go run "github.com/googleapis/librarian/cmd/librarian@${V}" install
```

You can also install `librarian` into `$GOPATH/bin` so you can invoke
`librarian` directly:

```bash
go install "github.com/googleapis/librarian/cmd/librarian@${V}"
```

## Generate new library

### Generate

Define the API path in `googleapis` (for example,
`google/cloud/modelarmor/v1`) and the corresponding C++ library name (typically
`publishing.api_short_name` from the service config YAML, such as `modelarmor`):

```bash
api=google/cloud/modelarmor/v1
library=modelarmor
```

Create a new branch in your fork:

```bash
git checkout -b "feat-${library}-generate-library"
```

Register the API in [librarian.yaml] with `librarian add` and generate the
library, build files, and documentation with `librarian generate`:

```bash
V=$(go run github.com/googleapis/librarian/cmd/librarian@latest config get version)
V="${V:-latest}"
# Add library to librarian.yaml (sets cpp.generate_scaffold: true for new libraries)
go run "github.com/googleapis/librarian/cmd/librarian@${V}" add "${api}"
# Generate library code, BUILD.bazel, CMakeLists.txt, README.md, doc/main.dox,
# doc/*.dox, .repo-metadata.json, and feature list entries
go run "github.com/googleapis/librarian/cmd/librarian@${V}" generate "${library}"
```

New libraries generated with `cpp.generate_scaffold: true` automatically receive
`BUILD.bazel`, `CMakeLists.txt`, `README.md`, and `doc/main.dox` without a
`quickstart/` sample directory and without requiring manual edits to the
generated scaffold files. `librarian generate` also inserts the library into
`cmake/GoogleCloudCppFeatures.cmake`, `libraries.bzl`, and
`ci/etc/expected_install_directories`.

Update the Bazel proto lists and dependencies, Doxygen landing pages, and
top-level `README.md`:

```bash
external/googleapis/update_libraries.sh "${library}"
git add "google/cloud/${library}"
ci/generate-markdown/update-library-landing-dox.sh "${library}"
ci/generate-markdown/generate-readme.sh
```

Verify formatting, compile with Bazel, and run the offline sample tests:

```bash
ci/cloudbuild/build.sh -t checkers-pr
bazelisk build "//google/cloud/${library}/..." "//:${library}" "//:${library}_mocks"
bazelisk test --test_arg=set-client-endpoint "//google/cloud/${library}/..."
```

For GA libraries, generate and verify the API/ABI baseline:

```bash
env "GOOGLE_CLOUD_CPP_CHECK_API=${library}" ci/cloudbuild/build.sh -t check-api-pr
git add ci/abi-dumps
env "GOOGLE_CLOUD_CPP_CHECK_API=${library}" ci/cloudbuild/build.sh -t check-api-pr
```

Commit all these changes and send a PR to merge them:

```bash
git add librarian.yaml "google/cloud/${library}" \
  cmake/GoogleCloudCppFeatures.cmake libraries.bzl \
  ci/etc/expected_install_directories \
  "external/googleapis/protolists/${library}.list" \
  "external/googleapis/protodeps/${library}.deps" \
  README.md
git commit -m "feat(${library}): generate library"
```

### Troubleshooting

- **API is missing from the pinned `googleapis` commit:** Look in the cached or
  upstream `googleapis` repository. If the service directory does not exist at
  the commit recorded in `sources.googleapis` in [librarian.yaml], first follow
  [Update the code generation sources] (and
  [Updating googleapis SHA](/doc/contributor/howto-guide-update-googleapis-sha.md))
  before running `librarian add`.
- **Bazel target auto-discovery fails (`cannot find Bazel proto/gRPC target`):**
  By default `librarian generate` inspects `<proto_dir>/BUILD.bazel` in
  `googleapis` for `cc_grpc_library` or `cc_proto_library` rules. If a service
  uses non-standard target names or you need to override the auto-discovered
  `googleapis_deps` list, set `cpp.bazel_deps` on the library entry in
  [librarian.yaml].
- **Additional Bazel or cross-library dependencies needed:** If the library
  depends on non-`googleapis` Bazel targets, set `cpp.additional_bazel_deps`.
  If the library references protos or client types from another
  `google/cloud/<dep>` C++ library, set `cpp.cross_lib_deps` (for example,
  `common` or `longrunning`) so `CMakeLists.txt` emits `CROSS_LIB_DEPS`.
- **Multi-service libraries:** Run `librarian add <second_api_path>` for each
  additional version or sub-service API belonging to the same library. The order
  of `cpp.services` determines which service's YAML supplies the scaffold
  metadata.
- **Compute Discovery libraries (`compute`):** The `compute` library is
  generated in two phases from Discovery documents. Phase 1 synthesizes
  `protos/google/cloud/compute/v1/...` from `sources.discovery` using
  `UPDATED_DISCOVERY_DOCUMENT=1 ci/cloudbuild/builds/generate-libraries.sh`.
  Phase 2 runs `librarian generate compute` to generate the C++ library from
  those protos.

## Update the code generation sources

To update the upstream proto, conformance, or Discovery definitions in
[librarian.yaml] and regenerate all libraries:

```bash
git checkout -b "chore-update-shas-circa-$(date +%Y-%m-%d)"
V=$(go run github.com/googleapis/librarian/cmd/librarian@latest config get version)
V="${V:-latest}"
go run "github.com/googleapis/librarian/cmd/librarian@${V}" update sources.googleapis
go run "github.com/googleapis/librarian/cmd/librarian@${V}" update sources.protobuf
go run "github.com/googleapis/librarian/cmd/librarian@${V}" generate --all
```

Because `google-cloud-cpp` also compiles generated libraries against the Bazel
and CMake `googleapis` pins, keep `bazel/workspace0.bzl`, `MODULE.bazel`,
`cmake/GoogleapisConfig.cmake`, and [librarian.yaml] synchronized using
`external/googleapis/renovate.sh` (see
[Updating googleapis SHA](/doc/contributor/howto-guide-update-googleapis-sha.md)).
After regenerating libraries, refresh the Bazel proto lists and Doxygen landing
pages if needed:

```bash
external/googleapis/update_libraries.sh
ci/cloudbuild/builds/generate-libraries.sh
git commit -m "chore: update googleapis and protobuf SHAs circa $(date +%Y-%m-%d)" .
```

### Troubleshooting

From time to time existing libraries gain new proto dependencies in `googleapis`
that require updated Bazel proto lists or cross-library configuration:

1. Run `external/googleapis/update_libraries.sh <library>` (or without arguments
   to refresh all libraries) so `external/googleapis/protolists/*.list` and
   `external/googleapis/protodeps/*.deps` stay in sync with Bazel.
1. If a library newly depends on protos from another generated C++ library, add
   that library name to `cpp.cross_lib_deps` (and any extra Bazel dependencies
   to `cpp.additional_bazel_deps` or `cpp.bazel_deps`), then re-run
   `librarian generate <library>`.

## Refreshing the code

### All libraries

Run:

```bash
V=$(go run github.com/googleapis/librarian/cmd/librarian@latest config get version)
V="${V:-latest}"
go run "github.com/googleapis/librarian/cmd/librarian@${V}" generate --all
```

Or run the repository generator wrapper script to regenerate all libraries and
update Doxygen landing pages:

```bash
TRIGGER_TYPE=manual ci/cloudbuild/builds/generate-libraries.sh
```

Then build and run unit tests and send a PR with whatever changed.

### Single library

When iterating, it can be useful to regenerate the code of a single library. Get
the library `name` from [librarian.yaml].

Run:

```bash
V=$(go run github.com/googleapis/librarian/cmd/librarian@latest config get version)
V="${V:-latest}"
go run "github.com/googleapis/librarian/cmd/librarian@${V}" generate modelarmor
```

### Golden files

To regenerate only the generator integration test golden files:

```bash
V=$(go run github.com/googleapis/librarian/cmd/librarian@latest config get version)
V="${V:-latest}"
go run "github.com/googleapis/librarian/cmd/librarian@${V}" generate golden
```

## Formatting `librarian.yaml`

If you make manual changes to [librarian.yaml], run `librarian tidy` to
automatically validate, normalize, and format the configuration:

```bash
V=$(go run github.com/googleapis/librarian/cmd/librarian@latest config get version)
V="${V:-latest}"
go run "github.com/googleapis/librarian/cmd/librarian@${V}" tidy
```

## Special cases

### Making changes to `librarian`

Clone the `librarian` repository alongside `google-cloud-cpp`:

```bash
git -C .. clone git@github.com:googleapis/librarian
git -C ../librarian checkout -b fancy-cpp-feature
```

Make your changes in `../librarian` and test them against `google-cloud-cpp` by
building the local binary and passing `LIBRARIAN` to `generate-libraries.sh`:

```bash
go -C ../librarian build -o /tmp/librarian ./cmd/librarian
LIBRARIAN=/tmp/librarian TRIGGER_TYPE=manual \
  ci/cloudbuild/builds/generate-libraries.sh
```

Once the changes work, open and merge the PR in the `librarian` repository.
Then update `google-cloud-cpp`:

1. Update the `librarian` version in [librarian.yaml] to the `latest` published
   tag on GitHub:

   ```bash
   go run github.com/googleapis/librarian/cmd/librarian@latest update version
   ```

   If you want to use a commit at `HEAD` instead of a tagged release, run:

   ```bash
   V=$(GOPROXY=direct go list -m -f '{{.Version}}' github.com/googleapis/librarian@main)
   go run "github.com/googleapis/librarian/cmd/librarian@${V}" config set version "${V}"
   ```

1. Regenerate all libraries and verify no unexpected diffs remain:

   ```bash
   V=$(go run github.com/googleapis/librarian/cmd/librarian@latest config get version)
   V="${V:-latest}"
   go run "github.com/googleapis/librarian/cmd/librarian@${V}" generate --all
   ```

Use a single PR to update the `librarian` version and any regenerated code.

### Expanding an existing library

When adding a new API version or sub-service to an existing library, run
`librarian add <api_path>` followed by `librarian generate <library>`:

```bash
library=secretmanager
new_api=google/cloud/secretmanager/v2
librarian add "${new_api}"
librarian generate "${library}"
external/googleapis/update_libraries.sh "${library}"
```

For existing libraries where `cpp.generate_scaffold` is not `true`, `librarian`
adds the new service to [librarian.yaml] and generates its C++ sources without
overwriting hand-maintained `BUILD.bazel`, `CMakeLists.txt`, `README.md`, or
`doc/main.dox` files (update those scaffold files as needed, following
[Adding generated libraries]). For libraries with `cpp.generate_scaffold: true`,
all scaffold files are regenerated automatically.

### Generating a library with customized directories or scaffold options

You may need to customize the output directory, C++ namespace root, Bazel
dependencies, or scaffold generation behavior in [librarian.yaml]. Common
options under `libraries[].cpp` include:

- `output`: custom output directory relative to the repository root (defaults to
  `google/cloud/<name>`).
- `cpp.generate_scaffold`: set `true` to generate quickstart-free `README.md`,
  `BUILD.bazel`, `CMakeLists.txt`, and `doc/main.dox`; leave unset or `false` to
  preserve hand-maintained scaffold files.
- `cpp.bazel_deps`: explicit `googleapis_deps` targets used in generated
  `BUILD.bazel` instead of auto-discovering targets from
  `<proto_dir>/BUILD.bazel`.
- `cpp.additional_bazel_deps`: extra non-`googleapis` Bazel targets added to
  `additional_deps` in `cc_gapic_library`.
- `cpp.cross_lib_deps`: cross-library `google/cloud/*` dependencies passed via
  `CROSS_LIB_DEPS` in generated `CMakeLists.txt`.

Example:

```yaml
  - name: customlib
    output: google/cloud/customlib
    cpp:
      generate_scaffold: true
      cross_lib_deps:
        - common
      additional_bazel_deps:
        - //google/cloud/common:common_cc_proto
      services:
        - service_proto_path: google/cloud/customlib/v1/service.proto
          product_path: google/cloud/customlib/v1
          copyright_year: "2026"
          retryable_status_codes:
            - kUnavailable
```

After editing [librarian.yaml], tidy and regenerate:

```bash
librarian tidy
librarian generate customlib
external/googleapis/update_libraries.sh customlib
```

### Testing library generation for an existing library

To test regeneration for an existing library (or practice regenerating a
library cleanly):

```bash
librarian generate modelarmor
git diff
```

If you want to verify scaffold generation cleanly on a test branch, remove the
generated library directory, regenerate it, and inspect the diff against your
branch base:

```bash
rm -rf google/cloud/modelarmor
librarian generate modelarmor
git diff
```

[adding generated libraries]: /doc/contributor/howto-guide-adding-generated-libraries.md
[librarian.yaml]: /librarian.yaml
[set up development environment]: /doc/contributor/howto-guide-setup-development-workstation.md
[update the code generation sources]: #update-the-code-generation-sources
