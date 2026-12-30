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
#
# This script manages Google Cloud Build triggers. The triggers are defined by
# yaml files that live in the `triggers/` directory. The `--generate=<name>`
# argument creates files named `triggers/name-pr.yaml` and
# `triggers/name-pr.yaml`. These files can then be uploaded to GCB to start
# running with the `--import` flag.
#
# Usage: trigger.sh [options]
#
#   Options:
#     --generate=name     Outputs CI and PR YAML configs for the named build
#     -l|--list           List all triggers for this repo on the server
#     -d|--describe=name  Describe the named trigger
#     -i|--import=file    Uploads the local yaml file to create/update a trigger
#     --diff=file         Shows how the local yaml file differs from the server
#     -h|--help           Print this help message

set -euo pipefail

source "$(dirname "$0")/../lib/init.sh"
source module ci/lib/io.sh

function print_usage() {
  # Extracts the usage from the file comment starting at line 17.
  sed -n '17,/^$/s/^# \?//p' "${PROGRAM_PATH}"
}

readonly CLOUD_PROJECT="cloud-cpp-testing-resources"
readonly GITHUB_NAME="google-cloud-cpp"

function generate_ci() {
  local name="$1"
  cat >"${PROGRAM_DIR}/triggers/${name}-ci.yaml" <<EOF
filename: ci/cloudbuild/cloudbuild.yaml
github:
  name: google-cloud-cpp
  owner: googleapis
  push:
    branch: ^main$
name: ${name}-ci
substitutions:
  _BUILD_NAME: ${name}
  _DISTRO: fedora
  _POOL_REGION: us-east1
  _TRIGGER_TYPE: ci
includeBuildLogs: INCLUDE_BUILD_LOGS_WITH_STATUS
tags:
- ci
EOF
}

function generate_pr() {
  local name="$1"
  cat >"${PROGRAM_DIR}/triggers/${name}-pr.yaml" <<EOF
filename: ci/cloudbuild/cloudbuild.yaml
github:
  name: google-cloud-cpp
  owner: googleapis
  pullRequest:
    branch: ^main$
    commentControl: COMMENTS_ENABLED_FOR_EXTERNAL_CONTRIBUTORS_ONLY
name: ${name}-pr
substitutions:
  _BUILD_NAME: ${name}
  _DISTRO: fedora
  _POOL_REGION: us-east1
  _TRIGGER_TYPE: pr
includeBuildLogs: INCLUDE_BUILD_LOGS_WITH_STATUS
tags:
- pr
EOF
}

function list_triggers() {
  gcloud beta builds triggers list \
    --project "${CLOUD_PROJECT}" \
    --filter "github.name = ${GITHUB_NAME}"
}

function describe_trigger() {
  local name="$1"
  gcloud beta builds triggers describe "${name}" \
    --project "${CLOUD_PROJECT}"
}

function import_trigger() {
  local file="$1"
  gcloud beta builds triggers import \
    --project "${CLOUD_PROJECT}" --source "${file}"
}

function diff_trigger() {
  local file="$1"
  local name
  name="$(sed -n 's/^name: //p' "${file}")"
  if [[ -z "${name}" ]]; then
    io::log_red "Cannot find the trigger name in ${file}"
    return 1
  fi
  if ! python3 -c 'import yaml' 2>/dev/null; then
    io::log_red "--diff requires python3 with the PyYAML module"
    return 1
  fi
  local live
  live="$(mktemp)"
  local output
  if ! output="$(gcloud beta builds triggers export "${name}" \
    --project "${CLOUD_PROJECT}" --destination "${live}" 2>&1)"; then
    rm -f "${live}"
    if grep -q NOT_FOUND <<<"${output}"; then
      io::log_yellow "Trigger ${name} is not on the server, --import would create it."
      return 0
    fi
    io::log_red "Cannot export trigger ${name}: ${output}"
    return 1
  fi
  python3 - "${live}" "${file}" <<'_EOF_'
import difflib
import sys

import yaml

# The server sets these fields, they never appear in the local files.
IGNORED = {"createTime", "id", "resourceName"}


def load(path):
    with open(path) as f:
        data = yaml.safe_load(f) or {}
    data = {k: v for k, v in data.items() if k not in IGNORED}
    return yaml.safe_dump(data, sort_keys=True).splitlines(keepends=True)


server, local = sys.argv[1], sys.argv[2]
sys.stdout.writelines(difflib.unified_diff(load(server), load(local), "server", local))
_EOF_
  rm -f "${live}"
}

# Use getopt to parse and normalize all the args.
PARSED="$(getopt -a \
  --options="d:i:lh" \
  --longoptions="generate:,describe:,import:,diff:,list,help" \
  --name="${PROGRAM_NAME}" \
  -- "$@")"
eval set -- "${PARSED}"

case "$1" in
  --generate)
    generate_ci "$2"
    generate_pr "$2"
    ;;
  -d | --describe)
    describe_trigger "$2"
    ;;
  -i | --import)
    import_trigger "$2"
    ;;
  --diff)
    diff_trigger "$2"
    ;;
  -l | --list)
    list_triggers
    ;;
  -h | --help)
    print_usage
    ;;
  *)
    print_usage
    ;;
esac
