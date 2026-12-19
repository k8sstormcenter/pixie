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

package controllers

import (
	"bytes"
	"context"
	"encoding/json"
	"io"
	"net/http"
	"strings"
	"testing"
	"time"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	appsv1 "k8s.io/api/apps/v1"
	v1 "k8s.io/api/core/v1"
	"k8s.io/apimachinery/pkg/api/resource"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/apis/meta/v1/unstructured"
	"k8s.io/apimachinery/pkg/runtime"
	k8stypes "k8s.io/apimachinery/pkg/types"
	testclient "k8s.io/client-go/kubernetes/fake"
	k8stesting "k8s.io/client-go/testing"
	"sigs.k8s.io/controller-runtime/pkg/client"

	"px.dev/pixie/src/operator/apis/px.dev/v1alpha1"
	"px.dev/pixie/src/utils/shared/k8s"
)

type fakeVarzHTTPClient struct {
	payload string
	status  int
	err     error
}

func (f *fakeVarzHTTPClient) Get(url string) (*http.Response, error) {
	if f.err != nil {
		return nil, f.err
	}
	status := f.status
	if status == 0 {
		status = http.StatusOK
	}
	return &http.Response{
		StatusCode: status,
		Body:       io.NopCloser(bytes.NewBufferString(f.payload)),
	}, nil
}

func mustMarshalVarz(t *testing.T, v natsVarz) string {
	t.Helper()
	b, err := json.Marshal(v)
	require.NoError(t, err)
	return string(b)
}

func makeNATSSTS(replicas int32, memLimit string, annotations map[string]string, withSpread bool) *appsv1.StatefulSet {
	var limits v1.ResourceList
	if memLimit != "" {
		limits = v1.ResourceList{
			v1.ResourceMemory: resource.MustParse(memLimit),
		}
	}
	var spread []v1.TopologySpreadConstraint
	if withSpread {
		spread = []v1.TopologySpreadConstraint{natsHostnameSpreadConstraint()}
	}
	return &appsv1.StatefulSet{
		ObjectMeta: metav1.ObjectMeta{
			Name:        natsStatefulSetName,
			Namespace:   "pl",
			Annotations: annotations,
		},
		Spec: appsv1.StatefulSetSpec{
			Replicas:    &replicas,
			ServiceName: natsStatefulSetName,
			Template: v1.PodTemplateSpec{
				Spec: v1.PodSpec{
					TopologySpreadConstraints: spread,
					Containers: []v1.Container{
						{
							Name:      natsContainerNameOrDefault(),
							Resources: v1.ResourceRequirements{Limits: limits},
						},
					},
				},
			},
		},
	}
}

func natsContainerNameOrDefault() string {
	return natsStatefulSetName
}

func TestNATSAutoScale_DetectorIdleStaysAtOne(t *testing.T) {
	d := &natsSaturationDetector{}
	t0 := time.Date(2026, 12, 19, 0, 0, 0, 0, time.UTC)

	for i := 0; i < 6; i++ {
		dec := d.Evaluate(natsSample{
			Timestamp:   t0.Add(time.Duration(i*10) * time.Second),
			HasVarz:     true,
			MemoryLimit: 512 * 1024 * 1024,
			Varz: natsVarz{
				ServerID:      "srv-1",
				Mem:           17 * 1024 * 1024,
				SlowConsumers: 0,
				InMsgs:        int64(i * 30), // ~3 msgs/s idle Pixie traffic
				OutMsgs:       int64(i * 30),
			},
		})
		assert.False(t, dec.Scale, "sample %d should not trigger scaling", i)
	}
}

func TestNATSAutoScale_DetectorSlowConsumers(t *testing.T) {
	d := &natsSaturationDetector{}
	t0 := time.Date(2026, 12, 19, 0, 0, 0, 0, time.UTC)

	dec := d.Evaluate(natsSample{
		Timestamp:   t0,
		HasVarz:     true,
		MemoryLimit: 512 * 1024 * 1024,
		Varz:        natsVarz{ServerID: "srv-1", Mem: 20 * 1024 * 1024, SlowConsumers: 0, InMsgs: 100},
	})
	assert.False(t, dec.Scale)

	dec = d.Evaluate(natsSample{
		Timestamp:   t0.Add(10 * time.Second),
		HasVarz:     true,
		MemoryLimit: 512 * 1024 * 1024,
		Varz:        natsVarz{ServerID: "srv-1", Mem: 25 * 1024 * 1024, SlowConsumers: 2, InMsgs: 150},
	})
	assert.True(t, dec.Scale)
	assert.Equal(t, natsScaleReasonSlowCons, dec.Reason)
	assert.Contains(t, dec.Message, "slow_consumers delta=2")
}

func TestNATSAutoScale_DetectorMemoryWithLimit(t *testing.T) {
	d := &natsSaturationDetector{}
	t0 := time.Date(2026, 12, 19, 0, 0, 0, 0, time.UTC)
	limit := int64(256 * 1024 * 1024)

	// 58% of 256Mi should not scale.
	dec := d.Evaluate(natsSample{
		Timestamp:   t0,
		HasVarz:     true,
		MemoryLimit: limit,
		Varz:        natsVarz{ServerID: "srv-1", Mem: 150 * 1024 * 1024},
	})
	assert.False(t, dec.Scale)

	// 74% of 256Mi (>= 70%) triggers immediately.
	dec = d.Evaluate(natsSample{
		Timestamp:   t0.Add(10 * time.Second),
		HasVarz:     true,
		MemoryLimit: limit,
		Varz:        natsVarz{ServerID: "srv-1", Mem: 190 * 1024 * 1024},
	})
	assert.True(t, dec.Scale)
	assert.Equal(t, natsScaleReasonMemPress, dec.Reason)
}

func TestNATSAutoScale_DetectorMemoryNoLimitDebounce(t *testing.T) {
	d := &natsSaturationDetector{}
	t0 := time.Date(2026, 12, 19, 0, 0, 0, 0, time.UTC)

	// Single spike >= 200 MiB should not trigger yet.
	dec := d.Evaluate(natsSample{
		Timestamp: t0,
		HasVarz:   true,
		Varz:      natsVarz{ServerID: "srv-1", Mem: 220 * 1024 * 1024},
	})
	assert.False(t, dec.Scale)

	// Dip below threshold resets streak.
	dec = d.Evaluate(natsSample{
		Timestamp: t0.Add(10 * time.Second),
		HasVarz:   true,
		Varz:      natsVarz{ServerID: "srv-1", Mem: 100 * 1024 * 1024},
	})
	assert.False(t, dec.Scale)

	// Two consecutive samples >= 200 MiB trigger scaling.
	dec = d.Evaluate(natsSample{
		Timestamp: t0.Add(20 * time.Second),
		HasVarz:   true,
		Varz:      natsVarz{ServerID: "srv-1", Mem: 210 * 1024 * 1024},
	})
	assert.False(t, dec.Scale)

	dec = d.Evaluate(natsSample{
		Timestamp: t0.Add(30 * time.Second),
		HasVarz:   true,
		Varz:      natsVarz{ServerID: "srv-1", Mem: 250 * 1024 * 1024},
	})
	assert.True(t, dec.Scale)
	assert.Equal(t, natsScaleReasonMemPress, dec.Reason)
}

func TestNATSAutoScale_DetectorMessageRateDebounceAndRestart(t *testing.T) {
	d := &natsSaturationDetector{}
	t0 := time.Date(2026, 12, 19, 0, 0, 0, 0, time.UTC)

	assert.False(t, d.Evaluate(natsSample{
		Timestamp: t0,
		HasVarz:   true,
		Varz:      natsVarz{ServerID: "srv-1", InMsgs: 100},
	}).Scale)

	// First high-rate interval (2,500 msgs/s): streak = 1, no scale yet.
	assert.False(t, d.Evaluate(natsSample{
		Timestamp: t0.Add(10 * time.Second),
		HasVarz:   true,
		Varz:      natsVarz{ServerID: "srv-1", InMsgs: 25100},
	}).Scale)

	// Server restart resets baseline and streak.
	assert.False(t, d.Evaluate(natsSample{
		Timestamp: t0.Add(20 * time.Second),
		HasVarz:   true,
		Varz:      natsVarz{ServerID: "srv-2", InMsgs: 50},
	}).Scale)

	// Two consecutive high-rate intervals on srv-2 trigger scaling.
	assert.False(t, d.Evaluate(natsSample{
		Timestamp: t0.Add(30 * time.Second),
		HasVarz:   true,
		Varz:      natsVarz{ServerID: "srv-2", InMsgs: 20050}, // 2,000 msgs/s
	}).Scale)

	dec := d.Evaluate(natsSample{
		Timestamp: t0.Add(40 * time.Second),
		HasVarz:   true,
		Varz:      natsVarz{ServerID: "srv-2", InMsgs: 45050}, // 2,500 msgs/s
	})
	assert.True(t, dec.Scale)
	assert.Equal(t, natsScaleReasonHighRate, dec.Reason)
}

func TestNATSAutoScale_DetectorOOMKilled(t *testing.T) {
	now := time.Date(2026, 12, 19, 0, 10, 0, 0, time.UTC)

	stalePod := &v1.Pod{
		Status: v1.PodStatus{
			ContainerStatuses: []v1.ContainerStatus{
				{
					RestartCount: 1,
					LastTerminationState: v1.ContainerState{
						Terminated: &v1.ContainerStateTerminated{
							Reason:     "OOMKilled",
							ExitCode:   137,
							FinishedAt: metav1.NewTime(now.Add(-15 * time.Minute)),
						},
					},
				},
			},
		},
	}
	assert.Equal(t, int32(0), getNATSRecentOOMCount(stalePod, now))

	freshPod := &v1.Pod{
		Status: v1.PodStatus{
			ContainerStatuses: []v1.ContainerStatus{
				{
					RestartCount: 1,
					LastTerminationState: v1.ContainerState{
						Terminated: &v1.ContainerStateTerminated{
							Reason:     "OOMKilled",
							ExitCode:   137,
							FinishedAt: metav1.NewTime(now.Add(-30 * time.Second)),
						},
					},
				},
			},
		},
	}
	oomCount := getNATSRecentOOMCount(freshPod, now)
	assert.Equal(t, int32(1), oomCount)

	// Even without /varz (e.g. pod mid-restart), OOMKilled triggers scaling.
	d := &natsSaturationDetector{}
	dec := d.Evaluate(natsSample{
		Timestamp:      now,
		HasVarz:        false,
		RecentOOMCount: oomCount,
	})
	assert.True(t, dec.Scale)
	assert.Equal(t, natsScaleReasonOOMKilled, dec.Reason)
}

func TestEnsureNATSClusterConfig(t *testing.T) {
	t.Run("existing cluster block without routes preserves settings", func(t *testing.T) {
		in := `pid_file: "/var/run/nats/nats.pid"
http: 8222
max_payload: 1MB
max_pending: 1MB
write_deadline: 100ms

cluster {
  port: 6222
}

tls {
  ca_file: "/etc/nats-server-tls-certs/ca.crt"
  verify: true
}
`
		out, hadCluster := ensureNATSClusterConfig(in, "pl", "pl-nats", 3)
		assert.True(t, hadCluster)
		assert.Contains(t, out, "max_payload: 1MB")
		assert.Contains(t, out, "max_pending: 1MB")
		assert.Contains(t, out, "write_deadline: 100ms")
		assert.Contains(t, out, "port: 6222")
		assert.Contains(t, out, `"nats://pl-nats-0.pl-nats.pl.svc.cluster.local:6222"`)
		assert.Contains(t, out, `"nats://pl-nats-1.pl-nats.pl.svc.cluster.local:6222"`)
		assert.Contains(t, out, `"nats://pl-nats-2.pl-nats.pl.svc.cluster.local:6222"`)
		assert.Equal(t, 1, strings.Count(out, "cluster {"))
		assert.Equal(t, 1, strings.Count(out, "routes:"))
	})

	t.Run("existing cluster block with routes updates routes in place", func(t *testing.T) {
		in := `cluster {
  port: 6222
  routes: [
    "nats://pl-nats-0.pl-nats.pl.svc.cluster.local:6222"
  ]
}
`
		out, hadCluster := ensureNATSClusterConfig(in, "pl", "pl-nats", 3)
		assert.True(t, hadCluster)
		assert.Equal(t, 1, strings.Count(out, "routes:"))
		assert.Contains(t, out, `"nats://pl-nats-2.pl-nats.pl.svc.cluster.local:6222"`)
	})

	t.Run("legacy config without cluster block appends it", func(t *testing.T) {
		in := `# cluster { port: 9999 }
pid_file: "/var/run/nats/nats.pid"
http: 8222

tls {
  verify: true
}
`
		out, hadCluster := ensureNATSClusterConfig(in, "custom-ns", "pl-nats", 3)
		assert.False(t, hadCluster)
		assert.Contains(t, out, "verify: true")
		assert.Contains(t, out, "cluster {\n  port: 6222")
		assert.Contains(t, out, `"nats://pl-nats-1.pl-nats.custom-ns.svc.cluster.local:6222"`)
	})
}

func TestScaleNATSCluster_RestartlessAndLegacy(t *testing.T) {
	t.Run("restartless path with cluster block and spread does not delete pl-nats-0", func(t *testing.T) {
		cs := testclient.NewSimpleClientset(
			makeNATSSTS(1, "512Mi", nil, true),
			&v1.ConfigMap{
				ObjectMeta: metav1.ObjectMeta{Name: natsConfigMapName, Namespace: "pl"},
				Data: map[string]string{
					natsConfigKey: "http: 8222\ncluster {\n  port: 6222\n}\n",
				},
			},
		)

		scaled, restartedZero, err := scaleNATSCluster(context.Background(), cs, "pl", time.Second, 10*time.Millisecond)
		require.NoError(t, err)
		assert.True(t, scaled)
		assert.False(t, restartedZero)

		sts, err := cs.AppsV1().StatefulSets("pl").Get(context.Background(), natsStatefulSetName, metav1.GetOptions{})
		require.NoError(t, err)
		assert.Equal(t, int32(3), *sts.Spec.Replicas)

		cm, err := cs.CoreV1().ConfigMaps("pl").Get(context.Background(), natsConfigMapName, metav1.GetOptions{})
		require.NoError(t, err)
		assert.Contains(t, cm.Data[natsConfigKey], "pl-nats-2.pl-nats.pl.svc.cluster.local:6222")

		for _, action := range cs.Actions() {
			assert.False(t, action.GetVerb() == "delete" && action.GetResource().Resource == "pods", "pl-nats-0 must not be deleted on restartless path")
		}
	})

	t.Run("restartless path without spread constraint adds ScheduleAnyway and partition=1", func(t *testing.T) {
		cs := testclient.NewSimpleClientset(
			makeNATSSTS(1, "512Mi", nil, false),
			&v1.ConfigMap{
				ObjectMeta: metav1.ObjectMeta{Name: natsConfigMapName, Namespace: "pl"},
				Data: map[string]string{
					natsConfigKey: "http: 8222\ncluster {\n  port: 6222\n}\n",
				},
			},
		)

		scaled, restartedZero, err := scaleNATSCluster(context.Background(), cs, "pl", time.Second, 10*time.Millisecond)
		require.NoError(t, err)
		assert.True(t, scaled)
		assert.False(t, restartedZero)

		sts, err := cs.AppsV1().StatefulSets("pl").Get(context.Background(), natsStatefulSetName, metav1.GetOptions{})
		require.NoError(t, err)
		assert.Equal(t, int32(3), *sts.Spec.Replicas)
		require.NotNil(t, sts.Spec.UpdateStrategy.RollingUpdate)
		require.NotNil(t, sts.Spec.UpdateStrategy.RollingUpdate.Partition)
		assert.Equal(t, int32(1), *sts.Spec.UpdateStrategy.RollingUpdate.Partition)
		require.Len(t, sts.Spec.Template.Spec.TopologySpreadConstraints, 1)
		assert.Equal(t, v1.ScheduleAnyway, sts.Spec.Template.Spec.TopologySpreadConstraints[0].WhenUnsatisfiable)
	})

	t.Run("legacy path without cluster block waits for peers then restarts pl-nats-0", func(t *testing.T) {
		readyPod := func(name string) *v1.Pod {
			return &v1.Pod{
				ObjectMeta: metav1.ObjectMeta{Name: name, Namespace: "pl"},
				Status: v1.PodStatus{
					Phase: v1.PodRunning,
					Conditions: []v1.PodCondition{
						{Type: v1.PodReady, Status: v1.ConditionTrue},
					},
				},
			}
		}
		cs := testclient.NewSimpleClientset(
			makeNATSSTS(1, "512Mi", nil, false),
			&v1.ConfigMap{
				ObjectMeta: metav1.ObjectMeta{Name: natsConfigMapName, Namespace: "pl"},
				Data: map[string]string{
					natsConfigKey: "http: 8222\n",
				},
			},
			readyPod("pl-nats-0"),
			readyPod("pl-nats-1"),
			readyPod("pl-nats-2"),
		)

		var deletedPods []string
		cs.PrependReactor("delete", "pods", func(action k8stesting.Action) (bool, runtime.Object, error) {
			da := action.(k8stesting.DeleteAction)
			deletedPods = append(deletedPods, da.GetName())
			return false, nil, nil
		})

		scaled, restartedZero, err := scaleNATSCluster(context.Background(), cs, "pl", time.Second, 10*time.Millisecond)
		require.NoError(t, err)
		assert.True(t, scaled)
		assert.True(t, restartedZero)
		assert.Equal(t, []string{"pl-nats-0"}, deletedPods)

		sts, err := cs.AppsV1().StatefulSets("pl").Get(context.Background(), natsStatefulSetName, metav1.GetOptions{})
		require.NoError(t, err)
		assert.Equal(t, int32(3), *sts.Spec.Replicas)
		assert.Equal(t, int32(0), *sts.Spec.UpdateStrategy.RollingUpdate.Partition)
	})

	t.Run("already at 3 replicas is a no-op", func(t *testing.T) {
		cs := testclient.NewSimpleClientset(
			makeNATSSTS(3, "512Mi", nil, true),
		)
		scaled, restartedZero, err := scaleNATSCluster(context.Background(), cs, "pl", time.Second, 10*time.Millisecond)
		require.NoError(t, err)
		assert.False(t, scaled)
		assert.False(t, restartedZero)
	})
}

func TestMonitor_CheckAndAutoScaleNATS(t *testing.T) {
	makePod0 := func() *v1.Pod {
		return &v1.Pod{
			ObjectMeta: metav1.ObjectMeta{
				Name:      natsPodName,
				Namespace: "pl",
				Labels:    map[string]string{"name": natsLabel},
			},
			Status: v1.PodStatus{Phase: v1.PodRunning, PodIP: "10.244.0.10"},
		}
	}

	t.Run("switch off via VizierSpec skips scaling", func(t *testing.T) {
		vz := &v1alpha1.Vizier{
			ObjectMeta: metav1.ObjectMeta{Name: "pixie", Namespace: "pl"},
			Spec:       v1alpha1.VizierSpec{DisableNATSAutoScale: true},
		}
		cs := testclient.NewSimpleClientset(
			makeNATSSTS(1, "256Mi", nil, true),
			&v1.ConfigMap{
				ObjectMeta: metav1.ObjectMeta{Name: natsConfigMapName, Namespace: "pl"},
				Data:       map[string]string{natsConfigKey: "http: 8222\ncluster {\n  port: 6222\n}\n"},
			},
			makePod0(),
		)
		m := &VizierMonitor{
			clientset:      cs,
			namespace:      "pl",
			namespacedName: k8stypes.NamespacedName{Name: "pixie", Namespace: "pl"},
			httpClient: &fakeVarzHTTPClient{
				payload: mustMarshalVarz(t, natsVarz{ServerID: "s1", SlowConsumers: 5, Mem: 250 * 1024 * 1024}),
			},
			podStates: &concurrentPodMap{unsafeMap: map[string]map[string]*podWrapper{}},
			vzGet: func(_ context.Context, _ k8stypes.NamespacedName, obj client.Object, _ ...client.GetOption) error {
				*(obj.(*v1alpha1.Vizier)) = *vz.DeepCopy()
				return nil
			},
			vzUpdate: func(_ context.Context, obj client.Object, _ ...client.SubResourceUpdateOption) error {
				*vz = *(obj.(*v1alpha1.Vizier)).DeepCopy()
				return nil
			},
		}
		m.checkAndAutoScaleNATS()

		sts, err := cs.AppsV1().StatefulSets("pl").Get(context.Background(), natsStatefulSetName, metav1.GetOptions{})
		require.NoError(t, err)
		assert.Equal(t, int32(1), *sts.Spec.Replicas)
	})

	t.Run("switch off via annotation skips scaling", func(t *testing.T) {
		cs := testclient.NewSimpleClientset(
			makeNATSSTS(1, "256Mi", map[string]string{natsAutoScaleAnnotation: "false"}, true),
			makePod0(),
		)
		m := &VizierMonitor{
			clientset: cs,
			namespace: "pl",
			httpClient: &fakeVarzHTTPClient{
				payload: mustMarshalVarz(t, natsVarz{ServerID: "s1", SlowConsumers: 5}),
			},
			podStates: &concurrentPodMap{unsafeMap: map[string]map[string]*podWrapper{}},
		}
		m.checkAndAutoScaleNATS()

		sts, err := cs.AppsV1().StatefulSets("pl").Get(context.Background(), natsStatefulSetName, metav1.GetOptions{})
		require.NoError(t, err)
		assert.Equal(t, int32(1), *sts.Spec.Replicas)
	})

	t.Run("saturation scales 1 to 3 and records event and Vizier condition", func(t *testing.T) {
		vz := &v1alpha1.Vizier{
			ObjectMeta: metav1.ObjectMeta{Name: "pixie", Namespace: "pl", Generation: 2, UID: "uid-123"},
		}
		cs := testclient.NewSimpleClientset(
			makeNATSSTS(1, "256Mi", nil, true),
			&v1.ConfigMap{
				ObjectMeta: metav1.ObjectMeta{Name: natsConfigMapName, Namespace: "pl"},
				Data:       map[string]string{natsConfigKey: "http: 8222\ncluster {\n  port: 6222\n}\n"},
			},
			makePod0(),
		)
		m := &VizierMonitor{
			clientset:      cs,
			namespace:      "pl",
			namespacedName: k8stypes.NamespacedName{Name: "pixie", Namespace: "pl"},
			httpClient: &fakeVarzHTTPClient{
				payload: mustMarshalVarz(t, natsVarz{ServerID: "s1", SlowConsumers: 3, Mem: 120 * 1024 * 1024}),
			},
			podStates: &concurrentPodMap{unsafeMap: map[string]map[string]*podWrapper{}},
			vzGet: func(_ context.Context, _ k8stypes.NamespacedName, obj client.Object, _ ...client.GetOption) error {
				*(obj.(*v1alpha1.Vizier)) = *vz.DeepCopy()
				return nil
			},
			vzUpdate: func(_ context.Context, obj client.Object, _ ...client.SubResourceUpdateOption) error {
				*vz = *(obj.(*v1alpha1.Vizier)).DeepCopy()
				return nil
			},
		}
		m.checkAndAutoScaleNATS()

		sts, err := cs.AppsV1().StatefulSets("pl").Get(context.Background(), natsStatefulSetName, metav1.GetOptions{})
		require.NoError(t, err)
		assert.Equal(t, int32(3), *sts.Spec.Replicas)

		events, err := cs.CoreV1().Events("pl").List(context.Background(), metav1.ListOptions{})
		require.NoError(t, err)
		require.Len(t, events.Items, 1)
		assert.Equal(t, v1.EventTypeNormal, events.Items[0].Type)
		assert.Equal(t, natsEventReasonScaled, events.Items[0].Reason)
		assert.Contains(t, events.Items[0].Message, "restartless")

		require.Len(t, vz.Status.Conditions, 1)
		assert.Equal(t, natsConditionAutoScaled, vz.Status.Conditions[0].Type)
		assert.Equal(t, metav1.ConditionTrue, vz.Status.Conditions[0].Status)
		assert.Equal(t, natsScaleReasonSlowCons, vz.Status.Conditions[0].Reason)
		assert.Equal(t, int64(2), vz.Status.Conditions[0].ObservedGeneration)
	})

	t.Run("restores replicas to 3 after external revert when NATSAutoScaled condition is True", func(t *testing.T) {
		origTime := metav1.NewTime(time.Now().Add(-10 * time.Minute))
		vz := &v1alpha1.Vizier{
			ObjectMeta: metav1.ObjectMeta{Name: "pixie", Namespace: "pl", Generation: 2, UID: "uid-123"},
			Status: v1alpha1.VizierStatus{
				Conditions: []metav1.Condition{
					{
						Type:               natsConditionAutoScaled,
						Status:             metav1.ConditionTrue,
						Reason:             natsScaleReasonHighRate,
						Message:            "original scale",
						LastTransitionTime: origTime,
					},
				},
			},
		}
		cs := testclient.NewSimpleClientset(
			makeNATSSTS(1, "512Mi", nil, true),
			&v1.ConfigMap{
				ObjectMeta: metav1.ObjectMeta{Name: natsConfigMapName, Namespace: "pl"},
				Data:       map[string]string{natsConfigKey: "http: 8222\ncluster {\n  port: 6222\n}\n"},
			},
			makePod0(),
		)
		m := &VizierMonitor{
			clientset:      cs,
			namespace:      "pl",
			namespacedName: k8stypes.NamespacedName{Name: "pixie", Namespace: "pl"},
			httpClient: &fakeVarzHTTPClient{
				payload: mustMarshalVarz(t, natsVarz{ServerID: "s1", SlowConsumers: 0, Mem: 17 * 1024 * 1024, InMsgs: 10}),
			},
			podStates: &concurrentPodMap{unsafeMap: map[string]map[string]*podWrapper{}},
			vzGet: func(_ context.Context, _ k8stypes.NamespacedName, obj client.Object, _ ...client.GetOption) error {
				*(obj.(*v1alpha1.Vizier)) = *vz.DeepCopy()
				return nil
			},
			vzUpdate: func(_ context.Context, obj client.Object, _ ...client.SubResourceUpdateOption) error {
				*vz = *(obj.(*v1alpha1.Vizier)).DeepCopy()
				return nil
			},
		}
		m.checkAndAutoScaleNATS()

		sts, err := cs.AppsV1().StatefulSets("pl").Get(context.Background(), natsStatefulSetName, metav1.GetOptions{})
		require.NoError(t, err)
		assert.Equal(t, int32(3), *sts.Spec.Replicas)

		events, err := cs.CoreV1().Events("pl").List(context.Background(), metav1.ListOptions{})
		require.NoError(t, err)
		require.Len(t, events.Items, 1)
		assert.Equal(t, natsEventReasonRestored, events.Items[0].Reason)
		// Preserves original scale condition intact.
		assert.Equal(t, natsScaleReasonHighRate, vz.Status.Conditions[0].Reason)
		assert.Equal(t, origTime, vz.Status.Conditions[0].LastTransitionTime)
	})
}

func TestPreserveScaledNATSState(t *testing.T) {
	cs := testclient.NewSimpleClientset(makeNATSSTS(3, "512Mi", nil, true))
	resources, err := k8s.GetResourcesFromYAML(strings.NewReader(`
apiVersion: v1
kind: ConfigMap
metadata:
  name: nats-config
data:
  nats.conf: |
    http: 8222
    tls {
      verify: true
    }
---
apiVersion: apps/v1
kind: StatefulSet
metadata:
  name: pl-nats
spec:
  replicas: 1
`))
	require.NoError(t, err)

	preserveScaledNATSState(context.Background(), cs, "pl", resources)

	conf, _, err := unstructured.NestedString(resources[0].Object.Object, "data", natsConfigKey)
	require.NoError(t, err)
	assert.Contains(t, conf, `"nats://pl-nats-2.pl-nats.pl.svc.cluster.local:6222"`)

	replicas, _, err := unstructured.NestedInt64(resources[1].Object.Object, "spec", "replicas")
	require.NoError(t, err)
	assert.Equal(t, int64(3), replicas)
}
