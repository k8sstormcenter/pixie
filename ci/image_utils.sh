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

read -ra release_archs <<< "${RELEASE_ARCHS:-x86_64 aarch64}"

sign_image() {
  multiarch_image="$1"
  image_digest="$2"

  if cosign signing-config create --help >/dev/null 2>&1; then
    local sc
    sc="$(mktemp)"
    cosign signing-config create --out "${sc}"
    cosign sign --signing-config "${sc}" --key env://COSIGN_PRIVATE_KEY --yes -r "${multiarch_image}@${image_digest}"
    rm -f "${sc}"
  else
    cosign sign --tlog-upload=false --key env://COSIGN_PRIVATE_KEY --yes -r "${multiarch_image}@${image_digest}"
  fi
}

push_images_for_arch() {
  arch="$1"
  image_rule="$2"
  release_tag="$3"
  image_repo="$4"

  bazel run -c opt \
    --config=stamp \
    --config="${arch}_sysroot" \
    --//k8s:image_repository="${image_repo}" \
    --//k8s:image_version="${release_tag}-${arch}" \
    "${image_rule}" > /dev/null
}

push_multiarch_image() {
  multiarch_image="$1"
  echo "Building ${multiarch_image} manifest"

  manifests=()
  for arch in "${release_archs[@]}"; do
    manifests+=(--manifest "${multiarch_image}-${arch}")
  done

  crane index append \
    "${manifests[@]}" \
    --tag "${multiarch_image}"

  pushed_digest=$(crane digest "${multiarch_image}")
  sign_image "${multiarch_image}" "${pushed_digest}"
  if [[ -n "${PUBLISHED_IMAGES_FILE:-}" ]]; then
    echo "${multiarch_image}@${pushed_digest}" >> "${PUBLISHED_IMAGES_FILE}"
  fi
}

push_all_multiarch_images() {
  image_rule="$1"
  image_list_rule="$2"
  release_tag="$3"
  image_repo="$4"

  for arch in "${release_archs[@]}"; do
    push_images_for_arch "${arch}" "${image_rule}" "${release_tag}" "${image_repo}"
  done

  while read -r image;
  do
    push_multiarch_image "${image}"
  done < <(bazel run -c opt \
    --config=stamp \
    --//k8s:image_repository="${image_repo}" \
    --//k8s:image_version="${release_tag}" \
    "${image_list_rule}")
}
