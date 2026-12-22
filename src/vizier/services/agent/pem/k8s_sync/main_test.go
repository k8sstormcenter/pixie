/*
 * Copyright 2018- The Pixie Authors.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

package main

import (
	"bufio"
	"bytes"
	"context"
	"encoding/binary"
	"io"
	"os"
	"path/filepath"
	"testing"

	"github.com/gogo/protobuf/proto"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	"k8s.io/apimachinery/pkg/watch"

	"px.dev/pixie/src/shared/k8s/metadatapb"
	"px.dev/pixie/src/vizier/services/metadata/controllers/k8smeta"
	"px.dev/pixie/src/vizier/services/metadata/storepb"
)

func readFrames(t *testing.T, r io.Reader) []*metadatapb.ResourceUpdate {
	t.Helper()
	var out []*metadatapb.ResourceUpdate
	for {
		var hdr [4]byte
		_, err := io.ReadFull(r, hdr[:])
		if err == io.EOF {
			break
		}
		require.NoError(t, err)
		n := binary.BigEndian.Uint32(hdr[:])
		payload := make([]byte, n)
		_, err = io.ReadFull(r, payload)
		require.NoError(t, err)
		var ru metadatapb.ResourceUpdate
		require.NoError(t, proto.Unmarshal(payload, &ru))
		out = append(out, &ru)
	}
	return out
}

func TestSyncJWKSOnceAtomic(t *testing.T) {
	outPath := filepath.Join(t.TempDir(), "nested", "jwks.json")
	want := []byte(`{"keys":[{"kty":"RSA","kid":"k1"}]}`)
	err := syncJWKSOnce(context.Background(), func(context.Context) ([]byte, error) {
		return want, nil
	}, outPath)
	require.NoError(t, err)

	got, err := os.ReadFile(outPath)
	require.NoError(t, err)
	assert.Equal(t, want, got)

	fi, err := os.Stat(outPath)
	require.NoError(t, err)
	assert.Equal(t, os.FileMode(0o600), fi.Mode().Perm())
}

func TestConverterFiltersByNodeAndFramesContainerBeforePod(t *testing.T) {
	var buf bytes.Buffer
	bw := bufio.NewWriter(&buf)
	conv := newK8sUpdateConverter("node-a")

	makePodMsg := func(uid, name, node, cid string) *k8smeta.K8sResourceMessage {
		return &k8smeta.K8sResourceMessage{
			ObjectType: "pods",
			EventType:  watch.Added,
			Object: &storepb.K8SResource{
				Resource: &storepb.K8SResource_Pod{
					Pod: &metadatapb.Pod{
						Metadata: &metadatapb.ObjectMetadata{
							UID:       uid,
							Name:      name,
							Namespace: "default",
						},
						Spec: &metadatapb.PodSpec{NodeName: node},
						Status: &metadatapb.PodStatus{
							Phase:  metadatapb.RUNNING,
							PodIP:  "10.244.0.5",
							HostIP: "192.168.1.10",
							ContainerStatuses: []*metadatapb.ContainerStatus{
								{
									Name:           "app",
									ContainerID:    "containerd://" + cid,
									ContainerState: metadatapb.CONTAINER_STATE_RUNNING,
								},
							},
						},
					},
				},
			},
		}
	}

	cidA := "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
	cidB := "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210"

	require.NoError(t, conv.handleMessage(makePodMsg("uid-b", "pod-b", "node-b", cidB), bw))
	require.NoError(t, conv.handleMessage(makePodMsg("uid-a", "pod-a", "node-a", cidA), bw))

	updates := readFrames(t, &buf)
	require.Len(t, updates, 2)
	require.NotNil(t, updates[0].GetContainerUpdate())
	assert.Equal(t, cidA, updates[0].GetContainerUpdate().CID)
	require.NotNil(t, updates[1].GetPodUpdate())
	assert.Equal(t, "pod-a", updates[1].GetPodUpdate().Name)
	assert.Equal(t, "node-a", updates[1].GetPodUpdate().NodeName)
}
