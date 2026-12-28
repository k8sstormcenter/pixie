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

  local orig_home="${HOME}"
  export DOCKER_CONFIG="${DOCKER_CONFIG:-${orig_home}/.docker}"
  local worker_home
  worker_home="$(mktemp -d)"
  cp -a "${orig_home}/.sigstore" "${worker_home}/.sigstore" 2>/dev/null || true

  local rc=0
  if cosign signing-config create --help >/dev/null 2>&1; then
    local sc
    sc="$(mktemp)"
    HOME="${worker_home}" cosign signing-config create --out "${sc}" || rc=$?
    if (( rc == 0 )); then
      HOME="${worker_home}" cosign sign --signing-config "${sc}" \
        --key env://COSIGN_PRIVATE_KEY --yes -r "${multiarch_image}@${image_digest}" || rc=$?
    fi
    rm -f "${sc}"
  else
    HOME="${worker_home}" cosign sign --tlog-upload=false \
      --key env://COSIGN_PRIVATE_KEY --yes -r "${multiarch_image}@${image_digest}" || rc=$?
  fi
  rm -rf "${worker_home}"
  return "${rc}"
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
  local multiarch_image="$1"
  local out_file="${2:-}"
  echo "==> Building and signing ${multiarch_image} manifest"

  local archs=("x86_64" "aarch64")
  if (( ${#release_archs[@]} > 0 )); then
    archs=("${release_archs[@]}")
  fi
  local manifests=()
  local arch
  for arch in "${archs[@]}"; do
    manifests+=(--manifest "${multiarch_image}-${arch}")
  done

  crane index append \
    "${manifests[@]}" \
    --tag "${multiarch_image}"

  local pushed_digest
  pushed_digest=$(crane digest "${multiarch_image}")
  sign_image "${multiarch_image}" "${pushed_digest}"
  if [[ -n "${out_file}" ]]; then
    echo "${multiarch_image}@${pushed_digest}" > "${out_file}"
  elif [[ -n "${PUBLISHED_IMAGES_FILE:-}" ]]; then
    echo "${multiarch_image}@${pushed_digest}" >> "${PUBLISHED_IMAGES_FILE}"
  fi
}

push_all_multiarch_images() {
  local image_rule="$1"
  local image_list_rule="$2"
  local release_tag="$3"
  local image_repo="$4"

  local archs=("x86_64" "aarch64")
  if (( ${#release_archs[@]} > 0 )); then
    archs=("${release_archs[@]}")
  fi
  local arch
  for arch in "${archs[@]}"; do
    echo "==> Pushing images for arch ${arch} (${image_rule})"
    push_images_for_arch "${arch}" "${image_rule}" "${release_tag}" "${image_repo}"
  done

  local tmp_dir
  tmp_dir="$(mktemp -d)"
  local max_jobs=4
  local pids=()
  local idx=0

  wait_for_batch() {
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

  local image
  while read -r image; do
    [[ -n "${image}" ]] || continue
    idx=$((idx + 1))
    local out_file="${tmp_dir}/${idx}.ref"
    (
      push_multiarch_image "${image}" "${out_file}"
    ) &
    pids+=("$!")
    if (( ${#pids[@]} >= max_jobs )); then
      wait_for_batch || {
        rm -rf "${tmp_dir}"
        exit 1
      }
    fi
  done < <(bazel run -c opt \
    --config=stamp \
    --//k8s:image_repository="${image_repo}" \
    --//k8s:image_version="${release_tag}" \
    "${image_list_rule}")

  if (( ${#pids[@]} > 0 )); then
    wait_for_batch || {
      rm -rf "${tmp_dir}"
      exit 1
    }
  fi

  if [[ -n "${PUBLISHED_IMAGES_FILE:-}" ]]; then
    local ref_file
    for ref_file in "${tmp_dir}"/*.ref; do
      [[ -f "${ref_file}" ]] || continue
      cat "${ref_file}" >> "${PUBLISHED_IMAGES_FILE}"
    done
  fi
  rm -rf "${tmp_dir}"
}
