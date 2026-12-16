#!/usr/bin/env bash

# Copyright 2018- The Pixie Authors.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
# SPDX-License-Identifier: Apache-2.0

set -uo pipefail

git_committer_name='k8sstormcenter-buildbot'
git_committer_email='info@fusioncore.ai'

sky_file_path="${1:-}"
if [[ -z "${sky_file_path}" ]]; then
  echo "Error: Missing argument."
  echo "Usage: $0 <sky_file> [copybara_args...]"
  exit 1
fi
shift

git config --global --add safe.directory '*'
git config --global user.name "${git_committer_name}"
git config --global user.email "${git_committer_email}"

if [[ -n "${COPYBARA_GPG_KEY:-}" && -n "${COPYBARA_GPG_KEY_ID:-}" ]]; then
  echo "${COPYBARA_GPG_KEY}" | base64 -d | gpg --no-tty --batch --import
  git config --global user.signingkey "${COPYBARA_GPG_KEY_ID}"
  git config --global commit.gpgsign true
fi

copybara_args=(
  "--ignore-noop"
  "$@"
)

sky_file_dir="$(dirname "${sky_file_path}")"
sky_file_name="$(basename "${sky_file_path}")"
pushd "${sky_file_dir}" >/dev/null || exit 1

copybara validate "${sky_file_name}"
val_rc=$?
if [[ "${val_rc}" -ne 0 ]]; then
  popd >/dev/null || true
  exit "${val_rc}"
fi

copybara migrate "${sky_file_name}" "${copybara_args[@]}"
retval=$?
popd >/dev/null || exit 1

if [[ "${retval}" -ne 0 && "${retval}" -ne 4 ]]; then
  exit "${retval}"
fi
