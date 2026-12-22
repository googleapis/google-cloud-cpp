#!/busybox/sh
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

# Builds the docker image for a GCB build, unless a previous step built it.
#
# Usage: kaniko-build.sh <delay> <distro> <destination>
#
# `cloudbuild.yaml` runs this script in several steps to retry failed builds.
# Each attempt must run in a new container. Kaniko does not clean up its
# filesystem when a build fails, and a retry in the same container treats the
# leftover files as part of the base image. Any layer that the retry builds
# again, and saves in the cache, is missing those files. For example, the layer
# that installs the Cloud SDK ends up without the SDK.
#
# The steps share `${HOME}`, which is where this script records a successful
# build.

set -eu

delay="$1"
distro="$2"
destination="$3"
done_file="${HOME}/kaniko-build.done"

if [ -f "${done_file}" ]; then
  echo "${destination} was built by a previous step."
  exit 0
fi

sleep "${delay}"
/kaniko/executor --log-format=text \
  --context=dir:///workspace/ci \
  --dockerfile="ci/cloudbuild/dockerfiles/${distro}.Dockerfile" \
  --cache=true \
  --destination="${destination}"
touch "${done_file}"
