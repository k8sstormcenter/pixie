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
	"context"
	"fmt"
	"sync"
	"testing"
	"time"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	"google.golang.org/grpc"
	v1 "k8s.io/api/core/v1"
	k8serrors "k8s.io/apimachinery/pkg/api/errors"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/runtime"
	"k8s.io/apimachinery/pkg/runtime/schema"
	k8stypes "k8s.io/apimachinery/pkg/types"
	testclient "k8s.io/client-go/kubernetes/fake"
	ctrl "sigs.k8s.io/controller-runtime"
	"sigs.k8s.io/controller-runtime/pkg/client"
	"sigs.k8s.io/controller-runtime/pkg/client/fake"
	"sigs.k8s.io/controller-runtime/pkg/event"

	"px.dev/pixie/src/operator/apis/px.dev/v1alpha1"
)

type fakeVizierClient struct {
	client.Client
	mu     sync.Mutex
	vizier *v1alpha1.Vizier
}

type fakeVizierStatusWriter struct {
	client.SubResourceWriter
	parent *fakeVizierClient
}

func (f *fakeVizierClient) Get(
	ctx context.Context,
	key client.ObjectKey,
	obj client.Object,
	opts ...client.GetOption,
) error {
	f.mu.Lock()
	defer f.mu.Unlock()
	if f.vizier == nil || f.vizier.Namespace != key.Namespace || f.vizier.Name != key.Name {
		return k8serrors.NewNotFound(schema.GroupResource{Group: "px.dev", Resource: "viziers"}, key.Name)
	}
	vzOut := obj.(*v1alpha1.Vizier)
	f.vizier.DeepCopyInto(vzOut)
	return nil
}

func (f *fakeVizierClient) Update(ctx context.Context, obj client.Object, opts ...client.UpdateOption) error {
	f.mu.Lock()
	defer f.mu.Unlock()
	vzIn := obj.(*v1alpha1.Vizier)
	f.vizier = vzIn.DeepCopy()
	return nil
}

func (f *fakeVizierClient) Status() client.SubResourceWriter {
	return &fakeVizierStatusWriter{parent: f}
}

func (w *fakeVizierStatusWriter) Update(
	ctx context.Context,
	obj client.Object,
	opts ...client.SubResourceUpdateOption,
) error {
	w.parent.mu.Lock()
	defer w.parent.mu.Unlock()
	vzIn := obj.(*v1alpha1.Vizier)
	if w.parent.vizier != nil {
		w.parent.vizier.Status = *vzIn.Status.DeepCopy()
	}
	return nil
}

func TestVizierReconciler_DeleteStopsMonitorBeforeDeleteVizier(t *testing.T) {
	fc := &fakeVizierClient{}
	monitorCtx, monitorCancel := context.WithCancel(context.Background())
	defer monitorCancel()

	oldMonitor := &VizierMonitor{
		ctx:            monitorCtx,
		cancel:         monitorCancel,
		namespace:      "pl",
		namespacedName: k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"},
		expectedUID:    "uid-old",
		vzGet:          fc.Get,
		vzUpdate:       fc.Status().Update,
		podStates:      &concurrentPodMap{unsafeMap: make(map[string]map[string]*podWrapper)},
		nodeState:      okState(),
		pvcState:       okState(),
		certState:      okState(),
	}

	deleteCalled := false
	monitorQuitBeforeDelete := false

	var r *VizierReconciler
	r = &VizierReconciler{
		Client:  fc,
		monitor: oldMonitor,
		deleteFn: func(ctx context.Context, req ctrl.Request) error {
			deleteCalled = true
			monitorQuitBeforeDelete = (r.monitor == nil && monitorCtx.Err() == context.Canceled)

			// Simulate CLI recreating pl/pixie while deleteVizier is waiting on pod grace periods.
			fc.mu.Lock()
			fc.vizier = &v1alpha1.Vizier{
				ObjectMeta: metav1.ObjectMeta{
					Name:      "pixie",
					Namespace: "pl",
					UID:       "uid-new",
				},
			}
			fc.mu.Unlock()

			// Even if the old monitor attempts a status tick mid-delete, it must not stamp the new CR.
			oldMonitor.reconcileStatus()
			return nil
		},
	}

	req := ctrl.Request{NamespacedName: k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"}}
	_, err := r.Reconcile(context.Background(), req)
	require.NoError(t, err)
	assert.True(t, deleteCalled)
	assert.True(t, monitorQuitBeforeDelete)
	assert.Equal(t, v1alpha1.VizierPhaseNone, fc.vizier.Status.VizierPhase)
	assert.Equal(t, v1alpha1.ReconciliationPhaseNone, fc.vizier.Status.ReconciliationPhase)
}

func TestVizierReconciler_RecreatedCRRunsCreateEvenWhenVizierPhaseStamped(t *testing.T) {
	for _, stampedPhase := range []v1alpha1.VizierPhase{
		v1alpha1.VizierPhaseDisconnected,
		v1alpha1.VizierPhaseUnhealthy,
	} {
		t.Run(string(stampedPhase), func(t *testing.T) {
			fc := &fakeVizierClient{
				vizier: &v1alpha1.Vizier{
					ObjectMeta: metav1.ObjectMeta{
						Name:      "pixie",
						Namespace: "pl",
						UID:       "uid-new",
					},
					Spec: v1alpha1.VizierSpec{
						Version: "0.14.0",
					},
					Status: v1alpha1.VizierStatus{
						VizierPhase:         stampedPhase,
						ReconciliationPhase: v1alpha1.ReconciliationPhaseNone,
					},
				},
			}

			staleCtx, staleCancel := context.WithCancel(context.Background())
			defer staleCancel()
			staleMonitor := &VizierMonitor{
				ctx:         staleCtx,
				cancel:      staleCancel,
				namespace:   "pl",
				expectedUID: "uid-old",
			}

			createCalled := false
			staleMonitorStoppedBeforeCreate := false
			updateDeployCalled := false

			var r *VizierReconciler
			r = &VizierReconciler{
				Client:  fc,
				monitor: staleMonitor,
				createFn: func(ctx context.Context, req ctrl.Request, vz *v1alpha1.Vizier) error {
					createCalled = true
					staleMonitorStoppedBeforeCreate = (r.monitor == nil && staleCtx.Err() == context.Canceled)
					return nil
				},
				deployFn: func(ctx context.Context, req ctrl.Request, vz *v1alpha1.Vizier, update bool) error {
					if update {
						updateDeployCalled = true
					}
					return nil
				},
			}

			req := ctrl.Request{NamespacedName: k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"}}
			_, err := r.Reconcile(context.Background(), req)
			require.NoError(t, err)
			assert.True(t, createCalled)
			assert.True(t, staleMonitorStoppedBeforeCreate)
			assert.False(t, updateDeployCalled)
		})
	}
}

func TestReconcile_DoesNotRecreateWhenVizierPhaseAlreadySet(t *testing.T) {
	for _, existingPhase := range []v1alpha1.VizierPhase{
		v1alpha1.VizierPhaseHealthy,
		v1alpha1.VizierPhaseDisconnected,
	} {
		t.Run(string(existingPhase), func(t *testing.T) {
			vz := &v1alpha1.Vizier{
				ObjectMeta: metav1.ObjectMeta{
					Name:      "pixie",
					Namespace: "pl",
					UID:       "uid-existing",
				},
				Spec: v1alpha1.VizierSpec{
					Version: "0.14.0",
				},
				Status: v1alpha1.VizierStatus{
					VizierPhase:         existingPhase,
					ReconciliationPhase: v1alpha1.ReconciliationPhaseNone,
				},
			}
			checksum, err := getSpecChecksum(vz)
			require.NoError(t, err)
			vz.Status.Checksum = checksum

			fc := &fakeVizierClient{vizier: vz}
			activeMonitor := &VizierMonitor{
				namespace:   "pl",
				expectedUID: "uid-existing",
			}

			createCalled := false
			deployCalled := false
			r := &VizierReconciler{
				Client:  fc,
				monitor: activeMonitor,
				createFn: func(ctx context.Context, req ctrl.Request, vz *v1alpha1.Vizier) error {
					createCalled = true
					return nil
				},
				deployFn: func(ctx context.Context, req ctrl.Request, vz *v1alpha1.Vizier, update bool) error {
					deployCalled = true
					return nil
				},
			}

			req := ctrl.Request{NamespacedName: k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"}}
			_, err = r.Reconcile(context.Background(), req)
			require.NoError(t, err)
			assert.False(t, createCalled)
			assert.False(t, deployCalled)
		})
	}
}

func TestVizierReconciler_MissingCoreResourcesTriggersBootstrap(t *testing.T) {
	cloudCfg := &v1.ConfigMap{
		ObjectMeta: metav1.ObjectMeta{Name: cloudConfigMapName, Namespace: "pl"},
	}
	clusterSec := &v1.Secret{
		ObjectMeta: metav1.ObjectMeta{Name: clusterSecretsName, Namespace: "pl"},
	}
	tlsSec := &v1.Secret{
		ObjectMeta: metav1.ObjectMeta{Name: serviceTLSCertsSecret, Namespace: "pl"},
	}

	tests := []struct {
		name               string
		objects            []runtime.Object
		expectDeployCalled bool
	}{
		{
			name:               "all core configs and secrets present skips matching checksum",
			objects:            []runtime.Object{cloudCfg, clusterSec, tlsSec},
			expectDeployCalled: false,
		},
		{
			name:               "missing pl-cloud-config forces reconciliation",
			objects:            []runtime.Object{clusterSec, tlsSec},
			expectDeployCalled: true,
		},
		{
			name:               "missing pl-cluster-secrets forces reconciliation",
			objects:            []runtime.Object{cloudCfg, tlsSec},
			expectDeployCalled: true,
		},
		{
			name:               "missing service-tls-certs forces reconciliation",
			objects:            []runtime.Object{cloudCfg, clusterSec},
			expectDeployCalled: true,
		},
	}

	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			vz := &v1alpha1.Vizier{
				ObjectMeta: metav1.ObjectMeta{
					Name:      "pixie",
					Namespace: "pl",
					UID:       "uid-1",
				},
				Spec: v1alpha1.VizierSpec{
					Version: "0.14.0",
				},
			}
			checksum, err := getSpecChecksum(vz)
			require.NoError(t, err)
			vz.Status.ReconciliationPhase = v1alpha1.ReconciliationPhaseReady
			vz.Status.VizierPhase = v1alpha1.VizierPhaseHealthy
			vz.Status.Checksum = checksum

			deployCalled := false
			r := &VizierReconciler{
				Client:       &fakeVizierClient{vizier: vz},
				k8sClientset: testclient.NewSimpleClientset(tc.objects...),
				deployFn: func(ctx context.Context, req ctrl.Request, vz *v1alpha1.Vizier, update bool) error {
					deployCalled = true
					return nil
				},
			}

			req := ctrl.Request{NamespacedName: k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"}}
			err = r.updateVizier(context.Background(), req, vz)
			require.NoError(t, err)
			assert.Equal(t, tc.expectDeployCalled, deployCalled)
		})
	}
}

func TestGetCloudClientConnection_RespectsContextTimeout(t *testing.T) {
	ctx, cancel := context.WithTimeout(context.Background(), 50*time.Millisecond)
	defer cancel()

	start := time.Now()
	conn, err := getCloudClientConnection(ctx, "127.0.0.1:1", "", grpc.WithBlock())
	elapsed := time.Since(start)
	assert.Error(t, err)
	assert.Nil(t, conn)
	assert.Less(t, elapsed, 2*time.Second)
}

func TestDeployCerts_PreservesExistingJWTSigningKey(t *testing.T) {
	vz := &v1alpha1.Vizier{
		ObjectMeta: metav1.ObjectMeta{Name: "pixie", Namespace: "pl"},
		Spec: v1alpha1.VizierSpec{
			Pod: &v1alpha1.PodPolicy{
				Labels:      map[string]string{},
				Annotations: map[string]string{},
			},
		},
	}

	t.Run("preserves non-empty key on update", func(t *testing.T) {
		sec := &v1.Secret{
			ObjectMeta: metav1.ObjectMeta{Name: clusterSecretsName, Namespace: "pl"},
			Data: map[string][]byte{
				clusterSecretJWTKey: []byte("original-key"),
			},
		}
		cs := testclient.NewSimpleClientset(sec)
		// ApplyResources will fail without a real discovery client, but the secret check/update runs before it.
		_ = deployCerts(context.Background(), "pl", vz, cs, nil, true)

		got, err := cs.CoreV1().Secrets("pl").Get(context.Background(), clusterSecretsName, metav1.GetOptions{})
		require.NoError(t, err)
		assert.Equal(t, []byte("original-key"), got.Data[clusterSecretJWTKey])
	})

	t.Run("generates key when empty", func(t *testing.T) {
		sec := &v1.Secret{
			ObjectMeta: metav1.ObjectMeta{Name: clusterSecretsName, Namespace: "pl"},
			Data: map[string][]byte{
				clusterSecretJWTKey: {},
			},
		}
		cs := testclient.NewSimpleClientset(sec)
		_ = deployCerts(context.Background(), "pl", vz, cs, nil, true)

		got, err := cs.CoreV1().Secrets("pl").Get(context.Background(), clusterSecretsName, metav1.GetOptions{})
		require.NoError(t, err)
		assert.NotEmpty(t, got.Data[clusterSecretJWTKey])
	})
}

func TestVizierDataPlanePodPredicate(t *testing.T) {
	pred := vizierDataPlanePodPredicate()

	pemPod := &v1.Pod{ObjectMeta: metav1.ObjectMeta{Name: "vizier-pem-1", Labels: map[string]string{"app": "pl-monitoring", "name": vizierPemLabel}}}
	qbPod := &v1.Pod{ObjectMeta: metav1.ObjectMeta{Name: "vizier-query-broker-1", Labels: map[string]string{"app": "pl-monitoring", "name": vizierQueryBrokerLabel}}}
	metadataPod := &v1.Pod{ObjectMeta: metav1.ObjectMeta{Name: "vizier-metadata-0", Labels: map[string]string{"app": "pl-monitoring", "name": vizierMetadataLabel}}}
	otherPod := &v1.Pod{ObjectMeta: metav1.ObjectMeta{Name: "clickhouse-0", Labels: map[string]string{"app": "clickhouse"}}}
	unlabeledPod := &v1.Pod{ObjectMeta: metav1.ObjectMeta{Name: "misc"}}

	assert.True(t, pred.Create(event.CreateEvent{Object: pemPod}))
	assert.True(t, pred.Create(event.CreateEvent{Object: qbPod}))
	assert.False(t, pred.Create(event.CreateEvent{Object: metadataPod}))
	assert.False(t, pred.Create(event.CreateEvent{Object: otherPod}))
	assert.False(t, pred.Create(event.CreateEvent{Object: unlabeledPod}))
	assert.False(t, pred.Generic(event.GenericEvent{Object: pemPod}))
}

func TestPodWatch_50StatusUpdatesWithoutReadyFlipCauseZeroDeploys(t *testing.T) {
	scheme := runtime.NewScheme()
	require.NoError(t, v1alpha1.AddToScheme(scheme))
	require.NoError(t, v1.AddToScheme(scheme))

	vz := &v1alpha1.Vizier{
		ObjectMeta: metav1.ObjectMeta{
			Name:      "pixie",
			Namespace: "pl",
			UID:       "uid-1",
		},
	}
	pemPod := &v1.Pod{
		ObjectMeta: metav1.ObjectMeta{
			Name:            "vizier-pem-1",
			Namespace:       "pl",
			ResourceVersion: "1",
			Labels:          map[string]string{"app": "pl-monitoring", "name": vizierPemLabel},
		},
		Status: v1.PodStatus{
			Conditions: []v1.PodCondition{
				{Type: v1.PodReady, Status: v1.ConditionFalse},
				{Type: v1.PodScheduled, Status: v1.ConditionTrue},
				{Type: v1.ContainersReady, Status: v1.ConditionFalse},
			},
			ContainerStatuses: []v1.ContainerStatus{
				{Name: "pem", RestartCount: 0},
			},
		},
	}
	qbPod := &v1.Pod{
		ObjectMeta: metav1.ObjectMeta{
			Name:            "vizier-query-broker-1",
			Namespace:       "pl",
			ResourceVersion: "1",
			Labels:          map[string]string{"app": "pl-monitoring", "name": vizierQueryBrokerLabel},
		},
		Status: v1.PodStatus{
			Conditions: []v1.PodCondition{
				{Type: v1.PodReady, Status: v1.ConditionFalse},
				{Type: v1.PodScheduled, Status: v1.ConditionTrue},
				{Type: v1.ContainersReady, Status: v1.ConditionFalse},
			},
			ContainerStatuses: []v1.ContainerStatus{
				{Name: "query-broker", RestartCount: 0},
			},
		},
	}

	c := fake.NewClientBuilder().
		WithScheme(scheme).
		WithObjects(vz, pemPod, qbPod).
		Build()

	deployCalls := 0
	createCalls := 0
	r := &VizierReconciler{
		Client: c,
		Scheme: scheme,
		createFn: func(ctx context.Context, req ctrl.Request, vz *v1alpha1.Vizier) error {
			createCalls++
			return nil
		},
		deployFn: func(ctx context.Context, req ctrl.Request, vz *v1alpha1.Vizier, update bool) error {
			deployCalls++
			return nil
		},
	}

	pred := vizierDataPlanePodPredicate()
	prev := pemPod.DeepCopy()
	for i := 1; i <= 50; i++ {
		next := prev.DeepCopy()
		next.ResourceVersion = fmt.Sprintf("%d", i+1)
		next.Status.PodIP = fmt.Sprintf("10.0.0.%d", i)
		next.Status.ContainerStatuses[0].RestartCount = int32(i)
		next.Status.Conditions = []v1.PodCondition{
			{Type: v1.PodReady, Status: v1.ConditionFalse},
			{Type: v1.PodScheduled, Status: v1.ConditionTrue, Message: fmt.Sprintf("sched-%d", i)},
			{Type: v1.ContainersReady, Status: v1.ConditionFalse, Message: fmt.Sprintf("cr-%d", i)},
		}
		assert.False(t, pred.Update(event.UpdateEvent{ObjectOld: prev, ObjectNew: next}), "update %d without PodReady flip must be dropped", i)
		prev = next
	}
	assert.Equal(t, 0, deployCalls)
	assert.Equal(t, 0, createCalls)

	// Flip PodReady False -> True on vizier-pem and vizier-query-broker.
	pemReady := prev.DeepCopy()
	pemReady.Status.Conditions = []v1.PodCondition{{Type: v1.PodReady, Status: v1.ConditionTrue}}
	require.True(t, pred.Update(event.UpdateEvent{ObjectOld: prev, ObjectNew: pemReady}))
	var currentPEM v1.Pod
	require.NoError(t, c.Get(context.Background(), k8stypes.NamespacedName{Namespace: "pl", Name: "vizier-pem-1"}, &currentPEM))
	currentPEM.Status.Conditions = pemReady.Status.Conditions
	require.NoError(t, c.Status().Update(context.Background(), &currentPEM))

	reqs := r.mapVizierPodToRequests(&currentPEM)
	assert.Empty(t, reqs)

	qbReady := qbPod.DeepCopy()
	qbReady.Status.Conditions = []v1.PodCondition{{Type: v1.PodReady, Status: v1.ConditionTrue}}
	require.True(t, pred.Update(event.UpdateEvent{ObjectOld: qbPod, ObjectNew: qbReady}))
	var currentQB v1.Pod
	require.NoError(t, c.Get(context.Background(), k8stypes.NamespacedName{Namespace: "pl", Name: "vizier-query-broker-1"}, &currentQB))
	currentQB.Status.Conditions = qbReady.Status.Conditions
	require.NoError(t, c.Status().Update(context.Background(), &currentQB))

	reqs = r.mapVizierPodToRequests(&currentQB)
	assert.Empty(t, reqs)
	assert.Equal(t, 0, deployCalls)
	assert.Equal(t, 0, createCalls)

	var updatedVZ v1alpha1.Vizier
	require.NoError(t, c.Get(context.Background(), k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"}, &updatedVZ))
	var found *metav1.Condition
	for i := range updatedVZ.Status.Conditions {
		if updatedVZ.Status.Conditions[i].Type == dataPlaneReadyConditionType {
			found = &updatedVZ.Status.Conditions[i]
			break
		}
	}
	require.NotNil(t, found)
	assert.Equal(t, metav1.ConditionTrue, found.Status)
	assert.Equal(t, "DataPlaneReady", found.Reason)
}
