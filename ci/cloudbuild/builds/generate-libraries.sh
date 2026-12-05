#!/bin/bash
#
# Copyright 2021 Google LLC
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     https://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

set -euo pipefail

source "$(dirname "$0")/../../lib/init.sh"
source module ci/cloudbuild/builds/lib/features.sh
source module ci/cloudbuild/builds/lib/git.sh
source module ci/lib/io.sh

if [[ -n "${UPDATED_DISCOVERY_DOCUMENT:-}" ]]; then
  cd "${PROJECT_ROOT}"
  source module ci/cloudbuild/builds/lib/bazel.sh

  bazel_output_base="$(bazel info output_base)"
  protobuf_proto_path="${bazel_output_base}/external/protobuf+/src"
  googleapis_proto_path="${bazel_output_base}/external/googleapis+"
  newer_tmp_file="$(mktemp)"

  io::log_h2 "Running the generator to emit protos from discovery docs"
  bazel run --action_env=GOOGLE_CLOUD_CPP_ENABLE_CLOG=yes \
    //generator:google-cloud-cpp-codegen -- \
    --protobuf_proto_path="${protobuf_proto_path}" \
    --googleapis_proto_path="${googleapis_proto_path}" \
    --discovery_proto_path="${PROJECT_ROOT}/protos" \
    --output_path="${PROJECT_ROOT}/protos" \
    --export_output_path="${PROJECT_ROOT}" \
    --check_comment_substitutions=true \
    --generate_discovery_protos=true \
    --config_file="${PROJECT_ROOT}/generator/generator_config.textproto"

  io::log_h2 "Removing obsolete google/cloud/compute/v1/internal/*.proto"
  find "${PROJECT_ROOT}/protos/google/cloud/compute/v1/internal/" -name '*.proto' -a ! -newer "${newer_tmp_file}" -exec git rm {} \;
  rm "${newer_tmp_file}"
  exit 0
fi

LIBRARIAN="${LIBRARIAN:-librarian}"
if ! librarian_bin="$(command -v "${LIBRARIAN}")"; then
  io::log_red "error: librarian executable not found: ${LIBRARIAN}"
  exit 1
fi
if [[ "${librarian_bin}" != /* ]]; then
  librarian_bin="${PWD}/${librarian_bin}"
fi

cd "${PROJECT_ROOT}"

if [[ -n "${GENERATE_GOLDEN_ONLY:-}" ]]; then
  io::log_h2 "Running librarian to update the golden files"
  "${librarian_bin}" generate golden
else
  io::log_h2 "Running librarian to update all generated libraries"
  "${librarian_bin}" generate --all

  if [[ "${TRIGGER_TYPE:-}" != "manual" ]]; then
    source module ci/cloudbuild/builds/lib/bazel.sh
    io::log_h2 "Updating protobuf lists/deps"
    external/googleapis/update_libraries.sh
  else
    io::log_yellow "Skipping update of protobuf lists/deps."
  fi

  io::log_h2 "Running doxygen landing-page updates:"
  time {
    features::libraries |
      LC_ALL=C xargs -P "$(nproc)" -n 1 ci/generate-markdown/update-library-landing-dox.sh
  }
fi

io::log_h2 "Highlight generated code differences"
# We use `--compact-summary` because in almost all cases the delta is at
# least hundreds of lines long, and often it is thousands of lines long. The
# summary is all we need in the script.  The developer can do specific diffs
# if needed.
#
# We only compare a subset of the directories because we expect changes in
# generator/... (but not in generator/integration_tests/golden) while making
# generator changes.
git diff --exit-code --compact-summary generator/integration_tests/golden/ google/ ci/

if [[ -n "$(git status --porcelain)" ]]; then
  io::log_red "New unmanaged files created by generator"
  git status
  exit 1
fi
