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

usage() {
    echo "Usage: $0 <version>"
    echo "Example: $0 0.1.2"
}

parse_args() {
  if [ $# -lt 1 ]; then
    usage
  fi

  VERSION=$1
}

parse_args "$@"
tmp_dir="$(mktemp -d)"
index_file="${INDEX_FILE:?}"
gh_repo="${GH_REPO:?}"

repo_path=$(pwd)
# shellcheck source=ci/artifact_utils.sh
. "${repo_path}/ci/artifact_utils.sh"
helm_path="${repo_path}/k8s/operator/chart"

cat > "${helm_path}/Chart.yaml" <<EOF
apiVersion: v2
name: pixie-operator-chart
description: Helm chart for the Pixie Vizier Operator without OLM
type: application
version: ${VERSION}
appVersion: "${VERSION}"
EOF

mkdir -p "${helm_path}/crds"
cp "${repo_path}/k8s/operator/crd/base/px.dev_viziers.yaml" "${helm_path}/crds/vizier_crd.yaml"

faq -f yaml -o yaml --slurp \
  '.[0].operator.image.tag = $version | .[0].deleter.image.tag = $version | .[0]' \
  "${helm_path}/values.yaml" \
  --kwargs version="${VERSION}" > "${tmp_dir}/values.yaml"
mv "${tmp_dir}/values.yaml" "${helm_path}/values.yaml"

echo "==> Packaging operator Helm chart ${VERSION}"
helm package "${helm_path}" -d "${tmp_dir}/helm_chart"

if [[ "${SKIP_UPLOAD:-0}" != "1" ]]; then
  upload_artifact_to_mirrors "operator" "${VERSION}" "${tmp_dir}/helm_chart/pixie-operator-chart-${VERSION}.tgz" "pixie-operator-chart-${VERSION}.tgz"
fi

if [[ -n "${OUT_DIR:-}" ]]; then
  mkdir -p "${OUT_DIR}"
  cp "${tmp_dir}/helm_chart/pixie-operator-chart-${VERSION}.tgz" "${OUT_DIR}/pixie-operator-chart-${VERSION}.tgz"
fi

mkdir -p "${tmp_dir}/gh_helm_chart"
cp "${tmp_dir}/helm_chart/pixie-operator-chart-${VERSION}.tgz" "${tmp_dir}/gh_helm_chart/pixie-operator-chart-${VERSION}.tgz"
curl -fsSL "https://raw.githubusercontent.com/${gh_repo}/gh-pages/helm_charts/operator/index.yaml" -o "${tmp_dir}/old_index.yaml"
helm repo index "${tmp_dir}/gh_helm_chart" --merge "${tmp_dir}/old_index.yaml" --url "https://github.com/${gh_repo}/releases/download/release/operator/v${VERSION}"
mv "${tmp_dir}/gh_helm_chart/index.yaml" "${index_file}"
