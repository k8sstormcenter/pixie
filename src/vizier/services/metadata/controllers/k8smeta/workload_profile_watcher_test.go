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

package k8smeta_test

import (
	"context"
	"encoding/json"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"
	"unicode/utf8"

	"github.com/gogo/protobuf/proto"
	"github.com/gogo/protobuf/types"
	"github.com/nats-io/nats.go"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	v1 "k8s.io/api/core/v1"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/apis/meta/v1/unstructured"
	"k8s.io/apimachinery/pkg/runtime"
	"k8s.io/apimachinery/pkg/runtime/schema"
	dynamicfake "k8s.io/client-go/dynamic/fake"
	k8stesting "k8s.io/client-go/testing"

	"px.dev/pixie/src/utils/testingutils"
	"px.dev/pixie/src/vizier/services/metadata/controllers/k8smeta"
)

type testProfileEnvelope struct {
	Type       string `json:"type"`
	Epoch      string `json:"epoch"`
	Ns         string `json:"ns"`
	Name       string `json:"name"`
	RV         string `json:"rv"`
	ChunkIdx   int    `json:"chunk_idx"`
	ChunkCount int    `json:"chunk_count"`
	Data       string `json:"data"`
}

func makeWorkloadProfile(
	ns string,
	name string,
	rv string,
	subject string,
	labels map[string]string,
	annotations map[string]string,
	execPath string,
) *unstructured.Unstructured {
	return &unstructured.Unstructured{
		Object: map[string]interface{}{
			"apiVersion": "profiles.example.io/v1beta1",
			"kind":       "RuntimeProfile",
			"subject":    subject,
			"metadata": map[string]interface{}{
				"name":            name,
				"namespace":       ns,
				"resourceVersion": rv,
				"labels":          toInterfaceMap(labels),
				"annotations":     toInterfaceMap(annotations),
			},
			"spec": map[string]interface{}{
				"execs": []interface{}{
					map[string]interface{}{
						"path": execPath,
					},
				},
			},
		},
	}
}

func toInterfaceMap(m map[string]string) map[string]interface{} {
	out := make(map[string]interface{}, len(m))
	for k, v := range m {
		out[k] = v
	}
	return out
}

func TestWorkloadProfileWatcher_NoopWhenGroupUnset(t *testing.T) {
	nc, natsCleanup := testingutils.MustStartTestNATS(t)
	defer natsCleanup()

	var envMu sync.Mutex
	var envelopes []testProfileEnvelope
	sub, err := nc.Subscribe(k8smeta.WorkloadProfileUpdatesTopic, func(msg *nats.Msg) {
		pb := &types.StringValue{}
		if unmarshalErr := proto.Unmarshal(msg.Data, pb); unmarshalErr != nil {
			return
		}
		var env testProfileEnvelope
		if jsonErr := json.Unmarshal([]byte(pb.Value), &env); jsonErr != nil {
			return
		}
		envMu.Lock()
		envelopes = append(envelopes, env)
		envMu.Unlock()
	})
	require.NoError(t, err)
	defer func() { _ = sub.Unsubscribe() }()

	isLeader := true
	watcher, err := k8smeta.NewWorkloadProfileWatcherWithConfig(
		[]string{v1.NamespaceAll},
		nil,
		nc,
		&isLeader,
		k8smeta.WorkloadProfileWatcherConfig{Group: ""},
	)
	require.NoError(t, err)
	defer watcher.Stop()

	// Resync request still completes cleanly with an empty snapshot so Kelvin stops polling.
	resyncBytes, err := proto.Marshal(&types.StringValue{Value: `{"type":"resync"}`})
	require.NoError(t, err)
	require.NoError(t, nc.Publish(k8smeta.WorkloadProfileSyncRequestTopic, resyncBytes))

	require.Eventually(t, func() bool {
		envMu.Lock()
		defer envMu.Unlock()
		for _, e := range envelopes {
			if e.Type == "snapshot_end" {
				return true
			}
		}
		return false
	}, 5*time.Second, 25*time.Millisecond)
}

func TestWorkloadProfileWatcher_ListOmitsSpecRequiresIndividualGetAndStreamsUpdates(t *testing.T) {
	cfg := k8smeta.WorkloadProfileWatcherConfig{
		Group:          "profiles.example.io",
		Version:        "v1beta1",
		Resource:       "runtimeprofiles",
		RoleAnnotation: "profile-role",
		ExcludeRole:    "transient-recording",
		BindingKey:     "runtime-profile",
		ChunkSize:      120,
	}
	gvr := cfg.GVR()

	userProf := makeWorkloadProfile(
		"apps",
		"api-server-base",
		"10",
		"container",
		map[string]string{
			"profiles.example.io/workload-kind": "Deployment",
			"profiles.example.io/workload-name": "api-server",
			"profiles.example.io/subject-type":  "container",
		},
		map[string]string{
			"profiles.example.io/managed-by": "User",
		},
		"/usr/bin/api-server",
	)
	hostFrag := makeWorkloadProfile(
		"kube-system",
		"node-1-kernel",
		"4",
		"host",
		map[string]string{
			"profiles.example.io/host-fragment": "kernel",
			"profiles.example.io/subject-type":  "host",
		},
		map[string]string{},
		"/usr/sbin/modprobe",
	)
	excludedProf := makeWorkloadProfile(
		"apps",
		"transient-pod-xyz",
		"99",
		"container",
		map[string]string{
			"profiles.example.io/profile-role": "transient-recording",
			"profiles.example.io/subject-type": "container",
		},
		map[string]string{
			"profiles.example.io/status": "ready",
		},
		"/bin/sh",
	)

	scheme := runtime.NewScheme()
	gvrToListKind := map[schema.GroupVersionResource]string{
		gvr: "RuntimeProfileList",
	}
	dynClient := dynamicfake.NewSimpleDynamicClientWithCustomListKinds(
		scheme,
		gvrToListKind,
		userProf,
		hostFrag,
		excludedProf,
	)

	var getMu sync.Mutex
	gotNames := make(map[string]int)
	dynClient.PrependReactor("get", "runtimeprofiles", func(action k8stesting.Action) (bool, runtime.Object, error) {
		getAction := action.(k8stesting.GetAction)
		getMu.Lock()
		gotNames[getAction.GetNamespace()+"/"+getAction.GetName()]++
		getMu.Unlock()
		return false, nil, nil
	})

	// Simulate aggregated API server LIST omitting .spec on every returned list item.
	dynClient.PrependReactor("list", "runtimeprofiles", func(action k8stesting.Action) (bool, runtime.Object, error) {
		obj, err := dynClient.Tracker().List(gvr, schema.GroupVersionKind{
			Group:   cfg.Group,
			Version: cfg.Version,
			Kind:    "RuntimeProfile",
		}, action.GetNamespace())
		if err != nil {
			return true, nil, err
		}
		uList := obj.(*unstructured.UnstructuredList).DeepCopy()
		for i := range uList.Items {
			delete(uList.Items[i].Object, "spec")
		}
		return true, uList, nil
	})

	nc, natsCleanup := testingutils.MustStartTestNATS(t)
	defer natsCleanup()

	var envMu sync.Mutex
	var envelopes []testProfileEnvelope
	sub, err := nc.Subscribe(k8smeta.WorkloadProfileUpdatesTopic, func(msg *nats.Msg) {
		pb := &types.StringValue{}
		if unmarshalErr := proto.Unmarshal(msg.Data, pb); unmarshalErr != nil {
			return
		}
		var env testProfileEnvelope
		if jsonErr := json.Unmarshal([]byte(pb.Value), &env); jsonErr != nil {
			return
		}
		envMu.Lock()
		envelopes = append(envelopes, env)
		envMu.Unlock()
	})
	require.NoError(t, err)
	defer func() { _ = sub.Unsubscribe() }()

	var isLeader atomic.Bool
	isLeader.Store(true)
	watcher, err := k8smeta.NewWorkloadProfileWatcherWithConfig(
		[]string{v1.NamespaceAll},
		dynClient,
		nc,
		&isLeader,
		cfg,
	)
	require.NoError(t, err)
	defer watcher.Stop()

	require.Eventually(t, func() bool {
		envMu.Lock()
		defer envMu.Unlock()
		for _, e := range envelopes {
			if e.Type == "snapshot_end" {
				return true
			}
		}
		return false
	}, 5*time.Second, 25*time.Millisecond)

	// Verify individual GET was issued for User and host profiles, and NEVER for excluded role.
	getMu.Lock()
	assert.Equal(t, 1, gotNames["apps/api-server-base"])
	assert.Equal(t, 1, gotNames["kube-system/node-1-kernel"])
	assert.Zero(t, gotNames["apps/transient-pod-xyz"])
	getMu.Unlock()

	reassembled := make(map[string]string)
	envMu.Lock()
	for _, e := range envelopes {
		if e.Type == "upsert" {
			assert.Greater(t, e.ChunkCount, 1)
			reassembled[e.Ns+"/"+e.Name] += e.Data
		}
	}
	envelopes = nil
	envMu.Unlock()

	assert.Contains(t, reassembled["apps/api-server-base"], `"/usr/bin/api-server"`)
	assert.Contains(t, reassembled["kube-system/node-1-kernel"], `"/usr/sbin/modprobe"`)
	assert.NotContains(t, reassembled, "apps/transient-pod-xyz")

	// Trigger a resync request from Kelvin and verify snapshot replay.
	resyncBytes, err := proto.Marshal(&types.StringValue{Value: `{"type":"resync"}`})
	require.NoError(t, err)
	require.NoError(t, nc.Publish(k8smeta.WorkloadProfileSyncRequestTopic, resyncBytes))

	require.Eventually(t, func() bool {
		envMu.Lock()
		defer envMu.Unlock()
		for _, e := range envelopes {
			if e.Type == "snapshot_end" {
				return true
			}
		}
		return false
	}, 5*time.Second, 25*time.Millisecond)

	// Delete the host fragment via K8s dynamic client and verify a delete event is published.
	envMu.Lock()
	envelopes = nil
	envMu.Unlock()

	err = dynClient.Resource(gvr).Namespace("kube-system").Delete(
		context.Background(), "node-1-kernel", metav1.DeleteOptions{},
	)
	require.NoError(t, err)

	require.Eventually(t, func() bool {
		envMu.Lock()
		defer envMu.Unlock()
		for _, e := range envelopes {
			if e.Type == "delete" && e.Ns == "kube-system" && e.Name == "node-1-kernel" {
				return true
			}
		}
		return false
	}, 5*time.Second, 25*time.Millisecond)
}

func TestWorkloadProfileWatcher_MultibyteUTF8ChunkBoundary(t *testing.T) {
	cfg := k8smeta.WorkloadProfileWatcherConfig{
		Group:          "profiles.example.io",
		Version:        "v1beta1",
		Resource:       "runtimeprofiles",
		RoleAnnotation: "profile-role",
		BindingKey:     "runtime-profile",
		ChunkSize:      k8smeta.WorkloadProfileMaxChunkBytes,
	}
	gvr := cfg.GVR()

	// Build a profile whose JSON exceeds 384 KiB with 3-byte UTF-8 runes (U+22EF '⋯')
	// spanning across the exact WorkloadProfileMaxChunkBytes boundary.
	const ellipsis = "\u22ef"
	prof := makeWorkloadProfile(
		"apps",
		"utf8-boundary-prof",
		"1",
		"container",
		map[string]string{
			"profiles.example.io/workload-kind": "Deployment",
			"profiles.example.io/workload-name": "utf8-app",
			"profiles.example.io/subject-type":  "container",
		},
		map[string]string{
			"profiles.example.io/managed-by": "User",
		},
		"/usr/bin/"+strings.Repeat(ellipsis, 160*1024),
	)
	origJSON, err := prof.MarshalJSON()
	require.NoError(t, err)
	require.Greater(t, len(origJSON), k8smeta.WorkloadProfileMaxChunkBytes)

	// Shift by 1-2 ASCII bytes if needed so byte WorkloadProfileMaxChunkBytes lands mid-rune.
	for pad := 0; pad < 3 && utf8.RuneStart(origJSON[k8smeta.WorkloadProfileMaxChunkBytes]); pad++ {
		prof.Object["spec"] = map[string]interface{}{
			"execs": []interface{}{
				map[string]interface{}{
					"path": "/usr/bin/" + strings.Repeat("a", pad) + strings.Repeat(ellipsis, 160*1024),
				},
			},
		}
		origJSON, err = prof.MarshalJSON()
		require.NoError(t, err)
	}
	require.False(t, utf8.RuneStart(origJSON[k8smeta.WorkloadProfileMaxChunkBytes]),
		"expected test payload to place a multibyte UTF-8 rune across the 384 KiB chunk boundary")

	scheme := runtime.NewScheme()
	gvrToListKind := map[schema.GroupVersionResource]string{
		gvr: "RuntimeProfileList",
	}
	dynClient := dynamicfake.NewSimpleDynamicClientWithCustomListKinds(
		scheme,
		gvrToListKind,
		prof,
	)

	nc, natsCleanup := testingutils.MustStartTestNATS(t)
	defer natsCleanup()

	var envMu sync.Mutex
	var envelopes []testProfileEnvelope
	sub, err := nc.Subscribe(k8smeta.WorkloadProfileUpdatesTopic, func(msg *nats.Msg) {
		pb := &types.StringValue{}
		if unmarshalErr := proto.Unmarshal(msg.Data, pb); unmarshalErr != nil {
			return
		}
		var env testProfileEnvelope
		if jsonErr := json.Unmarshal([]byte(pb.Value), &env); jsonErr != nil {
			return
		}
		envMu.Lock()
		envelopes = append(envelopes, env)
		envMu.Unlock()
	})
	require.NoError(t, err)
	defer func() { _ = sub.Unsubscribe() }()

	var isLeader atomic.Bool
	isLeader.Store(true)
	watcher, err := k8smeta.NewWorkloadProfileWatcherWithConfig(
		[]string{v1.NamespaceAll},
		dynClient,
		nc,
		&isLeader,
		cfg,
	)
	require.NoError(t, err)
	defer watcher.Stop()

	require.Eventually(t, func() bool {
		envMu.Lock()
		defer envMu.Unlock()
		for _, e := range envelopes {
			if e.Type == "snapshot_end" {
				return true
			}
		}
		return false
	}, 5*time.Second, 25*time.Millisecond)

	envMu.Lock()
	var chunks []testProfileEnvelope
	for _, e := range envelopes {
		if e.Type == "upsert" && e.Ns == "apps" && e.Name == "utf8-boundary-prof" {
			chunks = append(chunks, e)
		}
	}
	envMu.Unlock()

	require.Greater(t, len(chunks), 1)
	var b strings.Builder
	for i, ch := range chunks {
		assert.Equal(t, i, ch.ChunkIdx)
		assert.Equal(t, len(chunks), ch.ChunkCount)
		assert.True(t, utf8.ValidString(ch.Data), "chunk %d contains invalid UTF-8", i)
		b.WriteString(ch.Data)
	}
	assert.Equal(t, string(origJSON), b.String())
}
