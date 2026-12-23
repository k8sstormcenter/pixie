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
	"fmt"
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
	apierrors "k8s.io/apimachinery/pkg/api/errors"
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

func TestWorkloadProfileWatcher_ConcurrentSnapshotsAndWatchDeltasSerialized(t *testing.T) {
	cfg := k8smeta.WorkloadProfileWatcherConfig{
		Group:          "profiles.example.io",
		Version:        "v1beta1",
		Resource:       "runtimeprofiles",
		RoleAnnotation: "profile-role",
		BindingKey:     "runtime-profile",
		ChunkSize:      80,
	}
	gvr := cfg.GVR()

	p1 := makeWorkloadProfile(
		"apps",
		"svc-a",
		"1",
		"container",
		map[string]string{"profiles.example.io/subject-type": "container"},
		map[string]string{"profiles.example.io/managed-by": "User"},
		"/usr/bin/svc-a-v1",
	)
	p2 := makeWorkloadProfile(
		"apps",
		"svc-b",
		"1",
		"container",
		map[string]string{"profiles.example.io/subject-type": "container"},
		map[string]string{"profiles.example.io/managed-by": "User"},
		"/usr/bin/svc-b-v1",
	)

	scheme := runtime.NewScheme()
	dynClient := dynamicfake.NewSimpleDynamicClientWithCustomListKinds(
		scheme,
		map[schema.GroupVersionResource]string{gvr: "RuntimeProfileList"},
		p1,
		p2,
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
	}, 5*time.Second, 20*time.Millisecond)

	resyncBytes, err := proto.Marshal(&types.StringValue{Value: `{"type":"resync"}`})
	require.NoError(t, err)

	var wg sync.WaitGroup
	for g := 0; g < 12; g++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < 5; i++ {
				_ = nc.Publish(k8smeta.WorkloadProfileSyncRequestTopic, resyncBytes)
				time.Sleep(2 * time.Millisecond)
			}
		}()
	}

	p1v2 := makeWorkloadProfile(
		"apps",
		"svc-a",
		"2",
		"container",
		map[string]string{"profiles.example.io/subject-type": "container"},
		map[string]string{"profiles.example.io/managed-by": "User"},
		"/usr/bin/svc-a-v2",
	)
	_, err = dynClient.Resource(gvr).Namespace("apps").Update(
		context.Background(), p1v2, metav1.UpdateOptions{},
	)
	require.NoError(t, err)
	err = dynClient.Resource(gvr).Namespace("apps").Delete(
		context.Background(), "svc-b", metav1.DeleteOptions{},
	)
	require.NoError(t, err)

	wg.Wait()
	require.NoError(t, nc.Publish(k8smeta.WorkloadProfileSyncRequestTopic, resyncBytes))

	// Wait until the stream reflects svc-a-v2 and deletion/absence of svc-b, while checking strict framing.
	require.Eventually(t, func() bool {
		envMu.Lock()
		copied := append([]testProfileEnvelope(nil), envelopes...)
		envMu.Unlock()

		active := make(map[string]string)
		staging := make(map[string]string)
		chunks := make(map[string][]string)
		activeEpoch := ""
		for _, e := range copied {
			switch e.Type {
			case "snapshot_begin":
				if activeEpoch != "" {
					t.Errorf("overlapping snapshot_begin %s while %s active", e.Epoch, activeEpoch)
					return false
				}
				activeEpoch = e.Epoch
				staging = make(map[string]string)
				chunks = make(map[string][]string)
			case "snapshot_end":
				if e.Epoch != activeEpoch {
					t.Errorf("mismatched snapshot_end %s vs %s", e.Epoch, activeEpoch)
					return false
				}
				active = staging
				staging = nil
				chunks = make(map[string][]string)
				activeEpoch = ""
			case "upsert":
				if activeEpoch != "" && e.Epoch != activeEpoch {
					t.Errorf("delta/other epoch %q interleaved inside snapshot %q", e.Epoch, activeEpoch)
					return false
				}
				key := e.Ns + "/" + e.Name
				buf := chunks[key]
				if len(buf) != e.ChunkCount {
					buf = make([]string, e.ChunkCount)
				}
				buf[e.ChunkIdx] = e.Data
				chunks[key] = buf
				complete := true
				for _, part := range buf {
					if part == "" {
						complete = false
						break
					}
				}
				if complete {
					joined := strings.Join(buf, "")
					delete(chunks, key)
					if activeEpoch != "" {
						staging[key] = joined
					} else {
						active[key] = joined
					}
				}
			case "delete":
				if activeEpoch != "" {
					t.Errorf("delete interleaved inside snapshot %q", activeEpoch)
					return false
				}
				delete(active, e.Ns+"/"+e.Name)
			}
		}
		if activeEpoch != "" {
			return false
		}
		_, hasB := active["apps/svc-b"]
		return strings.Contains(active["apps/svc-a"], "/usr/bin/svc-a-v2") && !hasB
	}, 5*time.Second, 25*time.Millisecond)
}

func TestWorkloadProfileWatcher_RetriesFailedGetInListAndWatch(t *testing.T) {
	cfg := k8smeta.WorkloadProfileWatcherConfig{
		Group:             "profiles.example.io",
		Version:           "v1beta1",
		Resource:          "runtimeprofiles",
		RoleAnnotation:    "profile-role",
		BindingKey:        "runtime-profile",
		ChunkSize:         256,
		RetryTransientErr: 30 * time.Millisecond,
	}
	gvr := cfg.GVR()

	prof := makeWorkloadProfile(
		"apps",
		"retry-prof",
		"1",
		"container",
		map[string]string{"profiles.example.io/subject-type": "container"},
		map[string]string{"profiles.example.io/managed-by": "User"},
		"/usr/bin/initial-v1",
	)

	scheme := runtime.NewScheme()
	dynClient := dynamicfake.NewSimpleDynamicClientWithCustomListKinds(
		scheme,
		map[schema.GroupVersionResource]string{gvr: "RuntimeProfileList"},
		prof,
	)

	var failNextGet atomic.Bool
	failNextGet.Store(true)
	var failedGets atomic.Int32
	dynClient.PrependReactor("get", "runtimeprofiles", func(action k8stesting.Action) (bool, runtime.Object, error) {
		if failNextGet.CompareAndSwap(true, false) {
			failedGets.Add(1)
			return true, nil, apierrors.NewInternalError(fmt.Errorf("simulated transient apiserver error"))
		}
		return false, nil, nil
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

	// Initial GET fails once, watcher retries without publishing an empty snapshot, then publishes initial-v1.
	require.Eventually(t, func() bool {
		envMu.Lock()
		defer envMu.Unlock()
		var joined string
		for _, e := range envelopes {
			if e.Type == "upsert" && e.Name == "retry-prof" {
				joined += e.Data
			}
		}
		return strings.Contains(joined, "/usr/bin/initial-v1")
	}, 5*time.Second, 20*time.Millisecond)
	assert.Equal(t, int32(1), failedGets.Load())

	// Inject a second transient GET error on a watch Modified event and verify retry delivers updated-v2.
	failNextGet.Store(true)
	profV2 := makeWorkloadProfile(
		"apps",
		"retry-prof",
		"2",
		"container",
		map[string]string{"profiles.example.io/subject-type": "container"},
		map[string]string{"profiles.example.io/managed-by": "User"},
		"/usr/bin/updated-v2",
	)
	_, err = dynClient.Resource(gvr).Namespace("apps").Update(
		context.Background(), profV2, metav1.UpdateOptions{},
	)
	require.NoError(t, err)

	require.Eventually(t, func() bool {
		envMu.Lock()
		defer envMu.Unlock()
		var joined string
		for _, e := range envelopes {
			if e.Type == "upsert" && e.Name == "retry-prof" {
				joined += e.Data
			}
		}
		return strings.Contains(joined, "/usr/bin/updated-v2")
	}, 5*time.Second, 20*time.Millisecond)
	assert.Equal(t, int32(2), failedGets.Load())
}

func TestWorkloadProfileWatcher_PersistentGetFailureDoesNotBlockHealthyProfilesOrRefetch(t *testing.T) {
	cfg := k8smeta.WorkloadProfileWatcherConfig{
		Group:             "profiles.example.io",
		Version:           "v1beta1",
		Resource:          "runtimeprofiles",
		RoleAnnotation:    "profile-role",
		BindingKey:        "runtime-profile",
		ChunkSize:         256,
		RetryTransientErr: 25 * time.Millisecond,
	}
	gvr := cfg.GVR()

	healthyProf := makeWorkloadProfile(
		"apps",
		"healthy-prof",
		"1",
		"container",
		map[string]string{"profiles.example.io/subject-type": "container"},
		map[string]string{"profiles.example.io/managed-by": "User"},
		"/usr/bin/healthy",
	)
	poisonProf := makeWorkloadProfile(
		"apps",
		"poison-prof",
		"1",
		"container",
		map[string]string{"profiles.example.io/subject-type": "container"},
		map[string]string{"profiles.example.io/managed-by": "User"},
		"/usr/bin/poison-recovered",
	)

	scheme := runtime.NewScheme()
	dynClient := dynamicfake.NewSimpleDynamicClientWithCustomListKinds(
		scheme,
		map[schema.GroupVersionResource]string{gvr: "RuntimeProfileList"},
		healthyProf,
		poisonProf,
	)

	var failPoison atomic.Bool
	failPoison.Store(true)
	var getMu sync.Mutex
	getCounts := make(map[string]int)
	dynClient.PrependReactor("get", "runtimeprofiles", func(action k8stesting.Action) (bool, runtime.Object, error) {
		getAction := action.(k8stesting.GetAction)
		key := getAction.GetNamespace() + "/" + getAction.GetName()
		getMu.Lock()
		getCounts[key]++
		getMu.Unlock()
		if getAction.GetName() == "poison-prof" && failPoison.Load() {
			return true, nil, apierrors.NewInternalError(fmt.Errorf("persistent 500 on poison-prof"))
		}
		return false, nil, nil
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

	// Healthy profile must reach Kelvin in a completed snapshot despite poison-prof always returning 500,
	// and poison-prof must keep retrying without re-fetching healthy-prof.
	require.Eventually(t, func() bool {
		envMu.Lock()
		hasSnapEnd := false
		var healthyData string
		for _, e := range envelopes {
			if e.Type == "snapshot_end" {
				hasSnapEnd = true
			}
			if e.Type == "upsert" && e.Name == "healthy-prof" {
				healthyData += e.Data
			}
		}
		envMu.Unlock()

		getMu.Lock()
		poisonTries := getCounts["apps/poison-prof"]
		getMu.Unlock()

		return hasSnapEnd && strings.Contains(healthyData, "/usr/bin/healthy") && poisonTries >= 6
	}, 5*time.Second, 20*time.Millisecond)

	getMu.Lock()
	healthyGets := getCounts["apps/healthy-prof"]
	poisonGets := getCounts["apps/poison-prof"]
	getMu.Unlock()
	assert.Equal(t, 1, healthyGets, "healthy profile GET count must not grow across poison-prof retries")
	assert.GreaterOrEqual(t, poisonGets, 6)

	// Once the 500 clears, per-key retry delivers poison-prof automatically without needing a watch event.
	failPoison.Store(false)
	require.Eventually(t, func() bool {
		envMu.Lock()
		defer envMu.Unlock()
		var poisonData string
		for _, e := range envelopes {
			if e.Type == "upsert" && e.Name == "poison-prof" {
				poisonData += e.Data
			}
		}
		return strings.Contains(poisonData, "/usr/bin/poison-recovered")
	}, 5*time.Second, 20*time.Millisecond)

	getMu.Lock()
	assert.Equal(t, 1, getCounts["apps/healthy-prof"], "healthy profile still fetched only once")
	getMu.Unlock()
}

func TestShouldIncludeWorkloadProfile_AdmitsFragmentTaxonomyLabelsWhenStatusEmpty(t *testing.T) {
	cfg := k8smeta.WorkloadProfileWatcherConfig{
		Group:          "profiles.example.io",
		Version:        "v1beta1",
		Resource:       "runtimeprofiles",
		RoleAnnotation: "profile-role",
		BindingKey:     "runtime-profile",
	}

	authoredFrag := makeWorkloadProfile(
		"apps",
		"runtime-exec",
		"1",
		"container",
		map[string]string{
			"profiles.example.io/fragment-type":  "runtime",
			"profiles.example.io/fragment-class": "overlay",
			"profiles.example.io/bundle":         "web-frontend-server",
		},
		nil,
		"/usr/lib/ld-linux.so.2",
	)
	assert.True(t, k8smeta.ShouldIncludeWorkloadProfile(authoredFrag, cfg))

	authoredAnnotationOnly := makeWorkloadProfile(
		"apps",
		"app-foo",
		"1",
		"container",
		nil,
		map[string]string{
			"profiles.example.io/fragment-type":  "runtime",
			"profiles.example.io/fragment-class": "admission",
			"profiles.example.io/bundle":         "web-nginx",
		},
		"/usr/lib/libc.so.6",
	)
	assert.True(t, k8smeta.ShouldIncludeWorkloadProfile(authoredAnnotationOnly, cfg))

	learnedWithStatus := makeWorkloadProfile(
		"apps",
		"learned-status",
		"1",
		"container",
		map[string]string{
			"profiles.example.io/fragment-type": "container",
		},
		map[string]string{
			"profiles.example.io/status": "completed",
		},
		"/bin/sh",
	)
	assert.False(t, k8smeta.ShouldIncludeWorkloadProfile(learnedWithStatus, cfg))
}
