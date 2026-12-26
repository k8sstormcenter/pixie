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

set -e

repo_path=$(git rev-parse --show-toplevel)

# shellcheck source=ci/artifact_utils.sh
. "${repo_path}/ci/artifact_utils.sh"
# shellcheck source=ci/image_utils.sh
. "${repo_path}/ci/image_utils.sh"

repo_path=$(pwd)

release_tag=${TAG_NAME##*/v}
RELEASE_ARCHS="x86_64"
export RELEASE_ARCHS

release="true"
if [[ "${release_tag}" == *"-"* ]]; then
  release="false"
fi

echo "The image tag is: ${release_tag}"
image_repo="${IMAGE_REPO:-ghcr.io/pixie-io}"

echo "==> Building and pushing cloud images"
bazel run -c opt \
  --config=stamp \
  --config=x86_64_sysroot \
  --//k8s:image_repository="${image_repo}" \
  --//k8s:image_version="${release_tag}" \
  //k8s/cloud:cloud_images_push

echo "==> Signing cloud images (up to 4 concurrent jobs)"
sign_tmp_dir="$(mktemp -d)"
max_jobs=4
pids=()
idx=0

wait_for_sign_batch() {
  local rc=0
  local pid
  for pid in "${pids[@]}"; do
    if ! wait "${pid}"; then
      rc=1
    fi
  done
  pids=()
  return "${rc}"
}

while read -r image; do
  [[ -n "${image}" ]] || continue
  idx=$((idx + 1))
  out_file="${sign_tmp_dir}/${idx}.ref"
  (
    image_digest=$(crane digest "${image}")
    sign_image "${image}" "${image_digest}"
    echo "${image}@${image_digest}" > "${out_file}"
  ) &
  pids+=("$!")
  if (( ${#pids[@]} >= max_jobs )); then
    wait_for_sign_batch || {
      rm -rf "${sign_tmp_dir}"
      exit 1
    }
  fi
done < <(bazel run -c opt \
  --//k8s:image_repository="${image_repo}" \
  --//k8s:image_version="${release_tag}" \
  //k8s/cloud:list_image_bundle)

if (( ${#pids[@]} > 0 )); then
  wait_for_sign_batch || {
    rm -rf "${sign_tmp_dir}"
    exit 1
  }
fi

if [[ -n "${PUBLISHED_IMAGES_FILE:-}" ]]; then
  for ref_file in "${sign_tmp_dir}"/*.ref; do
    [[ -f "${ref_file}" ]] || continue
    cat "${ref_file}" >> "${PUBLISHED_IMAGES_FILE}"
  done
fi
rm -rf "${sign_tmp_dir}"

echo "==> Building and uploading cloud licenses"

all_licenses_opts=("//tools/licenses:all_licenses" "--remote_download_outputs=toplevel")
all_licenses_path="$(bazel cquery "${all_licenses_opts[@]}"  --output starlark --starlark:expr "target.files.to_list()[0].path" 2> /dev/null)"
bazel build "${all_licenses_opts[@]}"

upload_artifact_to_mirrors "cloud" "${release_tag}" "${all_licenses_path}" "licenses.json"
if [[ "${release}" == "true" ]]; then
  upload_artifact_to_mirrors "cloud" "latest" "${all_licenses_path}" "licenses.json"
fi

# Write YAMLs + image paths to a tar file to support easy deployment.
mkdir -p "${repo_path}/pixie_cloud/yamls"
image_list_file="${repo_path}/pixie_cloud/cloud_image_list.txt"

kustomize build "k8s/cloud_deps/public/" > "${repo_path}/pixie_cloud/yamls/cloud_deps.yaml"
kustomize build "k8s/cloud_deps/base/elastic/operator" > "${repo_path}/pixie_cloud/yamls/cloud_deps_elastic_operator.yaml"
kustomize build "k8s/cloud/public/" > "${repo_path}/pixie_cloud/yamls/cloud.yaml"

deploy_yamls=(
  "${repo_path}/pixie_cloud/yamls/cloud_deps.yaml"
  "${repo_path}/pixie_cloud/yamls/cloud_deps_elastic_operator.yaml"
  "${repo_path}/pixie_cloud/yamls/cloud.yaml"
)

bazel run @com_github_mikefarah_yq_v4//:v4 -- '..|.image?|select(.|type == "!!str")' -o=json "${deploy_yamls[@]}" | sort | uniq > "${image_list_file}"

echo "==> Packaging cloud deployment YAMLs"
cd "${repo_path}"
tar -czvf "${repo_path}/pixie_cloud.tar.gz" "pixie_cloud"

echo "==> Uploading pixie_cloud.tar.gz"
upload_artifact_to_mirrors "cloud" "${release_tag}" "${repo_path}/pixie_cloud.tar.gz" "pixie_cloud.tar.gz"

if [[ "${release}" == "true" ]]; then
  upload_artifact_to_mirrors "cloud" "latest" "${repo_path}/pixie_cloud.tar.gz" "pixie_cloud.tar.gz"
fi

artifacts_dir="${ARTIFACTS_DIR:?}"
sha256sum "${repo_path}/pixie_cloud.tar.gz" | awk '{print $1}' > sha
cp "${repo_path}/pixie_cloud.tar.gz" "${artifacts_dir}/pixie_cloud.tar.gz"
cp sha "${artifacts_dir}/pixie_cloud.tar.gz.sha256"
