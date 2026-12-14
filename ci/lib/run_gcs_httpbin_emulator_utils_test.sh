#!/usr/bin/env bash
#
# Copyright 2026 Google LLC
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

source "$(dirname "$0")/init.sh"
source module /ci/lib/run_gcs_httpbin_emulator_utils.sh

TMP_DIRS=()

cleanup_tmp_dirs() {
  if ((${#TMP_DIRS[@]} > 0)); then
    rm -rf "${TMP_DIRS[@]}"
  fi
}
trap cleanup_tmp_dirs EXIT

assert_eq() {
  local expected="$1"
  local actual="$2"
  local label="$3"
  if [[ "${actual}" != "${expected}" ]]; then
    echo "FAIL [${label}]: expected '${expected}', got '${actual}'" >&2
    return 1
  fi
}

test_start_emulator_uses_loopback_address() {
  local tmp_dir
  tmp_dir="$(mktemp -d)"
  TMP_DIRS+=("${tmp_dir}")

  local stub_bin="${tmp_dir}/bin"
  local stub_logs="${tmp_dir}/logs"
  local work_dir="${tmp_dir}/work"
  mkdir -p "${stub_bin}" "${stub_logs}" "${work_dir}"

  cat <<'EOF' >"${stub_bin}/gunicorn"
#!/usr/bin/env bash
set -euo pipefail

bind_addr=""
while (($# > 0)); do
  case "$1" in
    --bind)
      if (($# >= 2)); then
        bind_addr="$2"
      fi
      break
      ;;
  esac
  shift
done

sleep 60 &
sleep_pid=$!
trap 'kill "${sleep_pid}" 2>/dev/null || true; wait "${sleep_pid}" 2>/dev/null || true; exit 0' TERM INT

printf '%s\n' "${bind_addr}" >"${STUB_LOG_DIR}/gunicorn_bind.txt"
echo "[1] [INFO] Listening at: http://${bind_addr} (1)"
wait "${sleep_pid}"
EOF

  cat <<'EOF' >"${stub_bin}/curl"
#!/usr/bin/env bash
set -euo pipefail

url=""
for arg in "$@"; do
  url="${arg}"
done
printf '%s\n' "${url}" >>"${STUB_LOG_DIR}/curl_urls.txt"
if [[ "${url}" == *"/start_grpc?port="* ]]; then
  echo "${url##*port=}"
fi
EOF

  chmod +x "${stub_bin}/gunicorn" "${stub_bin}/curl"

  (
    cd "${work_dir}"
    export PATH="${stub_bin}:${PATH}"
    export STUB_LOG_DIR="${stub_logs}"
    unset HTTPBIN_ENDPOINT CLOUD_STORAGE_EMULATOR_ENDPOINT \
      CLOUD_STORAGE_EXPERIMENTAL_GRPC_TESTBENCH_ENDPOINT

    start_emulator 18585 18000

    local failures=0
    local gunicorn_bind
    gunicorn_bind="$(cat "${stub_logs}/gunicorn_bind.txt")"
    assert_eq "127.0.0.1:18585" "${gunicorn_bind}" \
      "gunicorn --bind" || failures=$((failures + 1))
    assert_eq "http://127.0.0.1:18585/httpbin" "${HTTPBIN_ENDPOINT}" \
      "HTTPBIN_ENDPOINT" || failures=$((failures + 1))
    assert_eq "http://127.0.0.1:18585" "${CLOUD_STORAGE_EMULATOR_ENDPOINT}" \
      "CLOUD_STORAGE_EMULATOR_ENDPOINT" || failures=$((failures + 1))
    assert_eq "127.0.0.1:18000" \
      "${CLOUD_STORAGE_EXPERIMENTAL_GRPC_TESTBENCH_ENDPOINT}" \
      "CLOUD_STORAGE_EXPERIMENTAL_GRPC_TESTBENCH_ENDPOINT" ||
      failures=$((failures + 1))

    local expected_urls
    expected_urls=$'http://127.0.0.1:18585/httpbin/get\nhttp://127.0.0.1:18585/start_grpc?port=18000'
    local actual_urls
    actual_urls="$(cat "${stub_logs}/curl_urls.txt")"
    assert_eq "${expected_urls}" "${actual_urls}" \
      "curl URLs" || failures=$((failures + 1))

    if ((failures > 0)); then
      exit 1
    fi
  )
}

test_start_emulator_uses_loopback_address
echo "PASS: test_start_emulator_uses_loopback_address"
