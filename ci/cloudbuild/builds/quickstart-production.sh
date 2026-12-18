#!/bin/bash
#
# Copyright 2022 Google LLC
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
source module ci/cloudbuild/builds/lib/cmake.sh
source module ci/cloudbuild/builds/lib/ctest.sh
source module ci/cloudbuild/builds/lib/features.sh
source module ci/etc/integration-tests-config.sh
source module ci/lib/io.sh

export CC=gcc
export CXX=g++

mapfile -t cmake_args < <(cmake::common_args)
readonly INSTALL_PREFIX="/var/tmp/google-cloud-cpp"
read -r ENABLED_FEATURES < <(features::list_full_cmake)
# TODO(#13495): Determine how best to include universe_domain in cmake builds.
ENABLED_FEATURES="${ENABLED_FEATURES},universe_domain"
readonly ENABLED_FEATURES

io::run cmake "${cmake_args[@]}" \
  -DCMAKE_INSTALL_PREFIX="${INSTALL_PREFIX}" \
  -DCMAKE_CXX_STANDARD=17 \
  -DCMAKE_INSTALL_MESSAGE=NEVER \
  -DBUILD_SHARED_LIBS=ON \
  -DGOOGLE_CLOUD_CPP_ENABLE="${ENABLED_FEATURES}"
io::run cmake --build cmake-out
mapfile -t ctest_args < <(ctest::common_args)
io::run env -C cmake-out ctest "${ctest_args[@]}" -LE "integration-test"

# Verify a curated subset of quickstart programs run against production:
# - Representative GAPICs: compute (REST/Discovery), kms, secretmanager
# - Veneers: bigtable, pubsub, spanner, storage (all variants)
# - Handwritten non-GAPICs: oauth2, opentelemetry, universe_domain demos
#
# Most GAPIC quickstarts are intentionally excluded from live CI execution to
# reduce flakiness from unrelated backend/service issues. All quickstarts are
# still compiled above (and in install builds), and remain runnable locally via
# `ctest -R <library>_quickstart`.
readonly QUICKSTART_ALLOWLIST=(
  # Representative GAPICs
  "^compute_quickstart$"
  "^kms_quickstart$"
  "^secretmanager_quickstart$"
  # Veneers (all quickstarts)
  "^bigtable_quickstart"
  "^pubsub_quickstart"
  "^spanner_quickstart"
  "^storage_quickstart"
  # Handwritten non-GAPICs
  "^oauth2_quickstart$"
  "^opentelemetry_quickstart$"
  "^universe_domain_.*_demo$"
)
quickstart_regex="$(printf "|%s" "${QUICKSTART_ALLOWLIST[@]}")"
quickstart_regex="${quickstart_regex:1}"

io::log_h2 "Running quickstart programs"
io::run env -C cmake-out ctest "${ctest_args[@]}" \
  --no-tests=error --repeat until-pass:3 \
  -L "quickstart" -R "${quickstart_regex}"
