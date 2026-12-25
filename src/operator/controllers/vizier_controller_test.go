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
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	"google.golang.org/grpc"
	appsv1 "k8s.io/api/apps/v1"
	v1 "k8s.io/api/core/v1"
	k8serrors "k8s.io/apimachinery/pkg/api/errors"
	"k8s.io/apimachinery/pkg/api/resource"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/apis/meta/v1/unstructured"
	"k8s.io/apimachinery/pkg/runtime"
	"k8s.io/apimachinery/pkg/runtime/schema"
	k8stypes "k8s.io/apimachinery/pkg/types"
	"k8s.io/client-go/kubernetes"
	testclient "k8s.io/client-go/kubernetes/fake"
	metadatafake "k8s.io/client-go/metadata/fake"
	"k8s.io/client-go/rest"
	"k8s.io/client-go/tools/cache"
	ctrl "sigs.k8s.io/controller-runtime"
	"sigs.k8s.io/controller-runtime/pkg/client"
	"sigs.k8s.io/controller-runtime/pkg/event"

	"px.dev/pixie/src/operator/apis/px.dev/v1alpha1"
	version "px.dev/pixie/src/shared/goversion"
	"px.dev/pixie/src/utils/shared/k8s"
)

type fakeVizierClient struct {
	client.Client
	mu             sync.Mutex
	vizier         *v1alpha1.Vizier
	conflictStatus int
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
	if w.parent.conflictStatus > 0 {
		w.parent.conflictStatus--
		return k8serrors.NewConflict(schema.GroupResource{Group: "px.dev", Resource: "viziers"}, "pixie", fmt.Errorf("object has been modified"))
	}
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

func TestReconcile_ExistingInstallStatesNeverRecreate(t *testing.T) {
	nonNoneVizierPhases := []v1alpha1.VizierPhase{
		v1alpha1.VizierPhaseHealthy,
		v1alpha1.VizierPhaseUpdating,
		v1alpha1.VizierPhaseUnhealthy,
		v1alpha1.VizierPhaseDisconnected,
		v1alpha1.VizierPhaseDegraded,
	}
	allReconPhases := []v1alpha1.ReconciliationPhase{
		v1alpha1.ReconciliationPhaseNone,
		v1alpha1.ReconciliationPhaseReady,
		v1alpha1.ReconciliationPhaseUpdating,
		v1alpha1.ReconciliationPhaseFailed,
	}
	nonNoneReconPhases := []v1alpha1.ReconciliationPhase{
		v1alpha1.ReconciliationPhaseReady,
		v1alpha1.ReconciliationPhaseUpdating,
		v1alpha1.ReconciliationPhaseFailed,
	}

	type testCase struct {
		vzPhase    v1alpha1.VizierPhase
		reconPhase v1alpha1.ReconciliationPhase
	}
	var cases []testCase
	for _, vp := range nonNoneVizierPhases {
		for _, rp := range allReconPhases {
			cases = append(cases, testCase{vzPhase: vp, reconPhase: rp})
		}
	}
	for _, rp := range nonNoneReconPhases {
		cases = append(cases, testCase{vzPhase: v1alpha1.VizierPhaseNone, reconPhase: rp})
	}

	for _, tc := range cases {
		name := fmt.Sprintf("vizier=%s/recon=%s", tc.vzPhase, tc.reconPhase)
		t.Run(name, func(t *testing.T) {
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
					VizierPhase:         tc.vzPhase,
					ReconciliationPhase: tc.reconPhase,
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

func TestVizierReconciler_MissingCoreResourcesTriggersSurgicalRepair(t *testing.T) {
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
		name                 string
		objects              []runtime.Object
		expectRepairCalled   bool
		expectMissingConfigs bool
		expectMissingCerts   bool
	}{
		{
			name:                 "all core configs and secrets present skips matching checksum",
			objects:              []runtime.Object{cloudCfg, clusterSec, tlsSec},
			expectRepairCalled:   false,
			expectMissingConfigs: false,
			expectMissingCerts:   false,
		},
		{
			name:                 "missing pl-cloud-config triggers config-only surgical repair",
			objects:              []runtime.Object{clusterSec, tlsSec},
			expectRepairCalled:   true,
			expectMissingConfigs: true,
			expectMissingCerts:   false,
		},
		{
			name:                 "missing pl-cluster-secrets triggers config-only surgical repair",
			objects:              []runtime.Object{cloudCfg, tlsSec},
			expectRepairCalled:   true,
			expectMissingConfigs: true,
			expectMissingCerts:   false,
		},
		{
			name:                 "missing service-tls-certs triggers cert-only surgical repair",
			objects:              []runtime.Object{cloudCfg, clusterSec},
			expectRepairCalled:   true,
			expectMissingConfigs: false,
			expectMissingCerts:   true,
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
			repairCalled := false
			var gotMissingConfigs, gotMissingCerts bool
			r := &VizierReconciler{
				Client:       &fakeVizierClient{vizier: vz},
				k8sClientset: testclient.NewSimpleClientset(tc.objects...),
				deployFn: func(ctx context.Context, req ctrl.Request, vz *v1alpha1.Vizier, update bool) error {
					deployCalled = true
					return nil
				},
				repairCoreFn: func(ctx context.Context, ns string, vz *v1alpha1.Vizier, missingConfigs, missingCerts bool) error {
					repairCalled = true
					gotMissingConfigs = missingConfigs
					gotMissingCerts = missingCerts
					return nil
				},
			}

			req := ctrl.Request{NamespacedName: k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"}}
			err = r.updateVizier(context.Background(), req, vz)
			require.NoError(t, err)
			assert.False(t, deployCalled, "matching checksum must never trigger full deployVizier")
			assert.Equal(t, tc.expectRepairCalled, repairCalled)
			assert.Equal(t, tc.expectMissingConfigs, gotMissingConfigs)
			assert.Equal(t, tc.expectMissingCerts, gotMissingCerts)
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

func TestNamespaceCoreDeleteWatch_MetadataOnlyAndNamespaced(t *testing.T) {
	assert.True(t, isCoreVizierResourceName("configmaps", cloudConfigMapName))
	assert.False(t, isCoreVizierResourceName("configmaps", "other-cm"))
	assert.True(t, isCoreVizierResourceName("secrets", clusterSecretsName))
	assert.True(t, isCoreVizierResourceName("secrets", serviceTLSCertsSecret))
	assert.False(t, isCoreVizierResourceName("secrets", "other-secret"))

	tombstoneName, ok := extractDeletedObjectName(cache.DeletedFinalStateUnknown{
		Key: "pl/" + cloudConfigMapName,
		Obj: &metav1.PartialObjectMetadata{
			ObjectMeta: metav1.ObjectMeta{Name: cloudConfigMapName, Namespace: "pl"},
		},
	})
	require.True(t, ok)
	assert.Equal(t, cloudConfigMapName, tombstoneName)

	scheme := runtime.NewScheme()
	require.NoError(t, metav1.AddMetaToScheme(scheme))

	plCloudCM := &metav1.PartialObjectMetadata{
		TypeMeta:   metav1.TypeMeta{APIVersion: "v1", Kind: "ConfigMap"},
		ObjectMeta: metav1.ObjectMeta{Name: cloudConfigMapName, Namespace: "pl"},
	}
	plOtherSec := &metav1.PartialObjectMetadata{
		TypeMeta:   metav1.TypeMeta{APIVersion: "v1", Kind: "Secret"},
		ObjectMeta: metav1.ObjectMeta{Name: "unrelated-secret", Namespace: "pl"},
	}
	otherNSCloudCM := &metav1.PartialObjectMetadata{
		TypeMeta:   metav1.TypeMeta{APIVersion: "v1", Kind: "ConfigMap"},
		ObjectMeta: metav1.ObjectMeta{Name: cloudConfigMapName, Namespace: "other-ns"},
	}

	mc := metadatafake.NewSimpleMetadataClient(scheme, plCloudCM, plOtherSec, otherNSCloudCM)
	r := &VizierReconciler{}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	nn := k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"}
	mon := &VizierMonitor{
		ctx:            ctx,
		cancel:         cancel,
		namespace:      "pl",
		namespacedName: nn,
		metadataClient: mc,
		onCoreDelete: func() {
			r.enqueueCoreRepair(nn)
		},
	}
	mon.startNamespaceCoreDeleteWatch()

	// Wait briefly for initial namespace-scoped metadata informer sync.
	time.Sleep(100 * time.Millisecond)

	cmGVR := schema.GroupVersionResource{Group: "", Version: "v1", Resource: "configmaps"}
	secGVR := schema.GroupVersionResource{Group: "", Version: "v1", Resource: "secrets"}

	// Deleting pl-cloud-config in another namespace or an unrelated Secret in pl must NOT enqueue repair.
	require.NoError(t, mc.Resource(cmGVR).Namespace("other-ns").Delete(ctx, cloudConfigMapName, metav1.DeleteOptions{}))
	require.NoError(t, mc.Resource(secGVR).Namespace("pl").Delete(ctx, "unrelated-secret", metav1.DeleteOptions{}))
	select {
	case ev := <-r.ensureRepairChannel():
		t.Fatalf("unexpected repair event for non-target delete: %+v", ev)
	case <-time.After(150 * time.Millisecond):
	}

	// Deleting pl/pl-cloud-config MUST enqueue a repair event for pl/pixie.
	require.NoError(t, mc.Resource(cmGVR).Namespace("pl").Delete(ctx, cloudConfigMapName, metav1.DeleteOptions{}))
	select {
	case ev := <-r.ensureRepairChannel():
		assert.Equal(t, "pl", ev.Object.GetNamespace())
		assert.Equal(t, "pixie", ev.Object.GetName())
	case <-time.After(2 * time.Second):
		t.Fatal("expected repair event on pl/pl-cloud-config deletion")
	}

	// Verify metadata informer never issued cluster-scoped (empty-namespace) List/Watch actions.
	for _, act := range mc.Actions() {
		if act.GetVerb() == "list" || act.GetVerb() == "watch" {
			assert.Equal(t, "pl", act.GetNamespace(), "metadata informer List/Watch must be strictly scoped to Vizier namespace")
		}
	}
}

func TestUpdateVizier_TransientDeployErrorDoesNotLockOutRetry(t *testing.T) {
	vz := &v1alpha1.Vizier{
		ObjectMeta: metav1.ObjectMeta{Name: "pixie", Namespace: "pl", UID: "uid-1"},
		Spec:       v1alpha1.VizierSpec{Version: "0.14.21"},
		Status: v1alpha1.VizierStatus{
			VizierPhase:         v1alpha1.VizierPhaseHealthy,
			ReconciliationPhase: v1alpha1.ReconciliationPhaseUpdating,
			Checksum:            []byte("old-checksum"),
		},
	}

	k8sClient := &fakeVizierClient{vizier: vz}
	attempts := 0
	r := &VizierReconciler{
		Client: k8sClient,
		deployFn: func(ctx context.Context, req ctrl.Request, cur *v1alpha1.Vizier, update bool) error {
			attempts++
			if attempts == 1 {
				return fmt.Errorf("transient cloud rpc error")
			}
			checksum, err := getSpecChecksum(cur)
			require.NoError(t, err)
			cur.Status.Checksum = checksum
			cur.SetReconciliationPhase(v1alpha1.ReconciliationPhaseReady)
			cur.Status.Message = ""
			return k8sClient.Status().Update(ctx, cur)
		},
	}

	req := ctrl.Request{NamespacedName: k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"}}

	// First attempt fails transiently and clears ReconciliationPhaseUpdating to Failed.
	var current v1alpha1.Vizier
	require.NoError(t, k8sClient.Get(context.Background(), req.NamespacedName, &current))
	err := r.updateVizier(context.Background(), req, &current)
	require.Error(t, err)
	assert.Equal(t, 1, attempts)

	require.NoError(t, k8sClient.Get(context.Background(), req.NamespacedName, &current))
	assert.Equal(t, v1alpha1.ReconciliationPhaseFailed, current.Status.ReconciliationPhase)
	assert.Equal(t, "transient cloud rpc error", current.Status.Message)

	// Immediate retry is NOT blocked by stale Updating phase and succeeds.
	err = r.updateVizier(context.Background(), req, &current)
	require.NoError(t, err)
	assert.Equal(t, 2, attempts)

	require.NoError(t, k8sClient.Get(context.Background(), req.NamespacedName, &current))
	assert.Equal(t, v1alpha1.ReconciliationPhaseReady, current.Status.ReconciliationPhase)
	assert.Empty(t, current.Status.Message)
}

func TestVizierSpecOrInitPredicate(t *testing.T) {
	pred := vizierSpecOrInitPredicate()

	base := func() *v1alpha1.Vizier {
		return &v1alpha1.Vizier{
			ObjectMeta: metav1.ObjectMeta{
				Name:        "pixie",
				Namespace:   "pl",
				Generation:  2,
				Labels:      map[string]string{"a": "1"},
				Annotations: map[string]string{"k": "v"},
			},
			Status: v1alpha1.VizierStatus{
				VizierPhase:         v1alpha1.VizierPhaseHealthy,
				ReconciliationPhase: v1alpha1.ReconciliationPhaseReady,
			},
		}
	}

	assert.True(t, pred.Create(event.CreateEvent{Object: base()}))
	assert.True(t, pred.Delete(event.DeleteEvent{Object: base()}))
	assert.True(t, pred.Generic(event.GenericEvent{Object: base()}))

	t.Run("ignores pure status-only updates", func(t *testing.T) {
		oldObj := base()
		newObj := base()
		newObj.Status.VizierPhase = v1alpha1.VizierPhaseDegraded
		now := metav1.Now()
		newObj.Status.LastReconciliationPhaseTime = &now
		newObj.Status.Conditions = []metav1.Condition{
			{Type: dataPlaneReadyConditionType, Status: metav1.ConditionTrue, Reason: "DataPlaneReady"},
		}
		assert.False(t, pred.Update(event.UpdateEvent{ObjectOld: oldObj, ObjectNew: newObj}))
	})

	t.Run("allows nil objects", func(t *testing.T) {
		assert.True(t, pred.Update(event.UpdateEvent{ObjectOld: nil, ObjectNew: base()}))
		assert.True(t, pred.Update(event.UpdateEvent{ObjectOld: base(), ObjectNew: nil}))
	})

	t.Run("allows generation change", func(t *testing.T) {
		oldObj := base()
		newObj := base()
		newObj.Generation++
		assert.True(t, pred.Update(event.UpdateEvent{ObjectOld: oldObj, ObjectNew: newObj}))
	})

	t.Run("allows label change", func(t *testing.T) {
		oldObj := base()
		newObj := base()
		newObj.Labels["b"] = "2"
		assert.True(t, pred.Update(event.UpdateEvent{ObjectOld: oldObj, ObjectNew: newObj}))
	})

	t.Run("allows annotation change", func(t *testing.T) {
		oldObj := base()
		newObj := base()
		newObj.Annotations["k"] = "v2"
		assert.True(t, pred.Update(event.UpdateEvent{ObjectOld: oldObj, ObjectNew: newObj}))
	})

	t.Run("allows deletion timestamp", func(t *testing.T) {
		oldObj := base()
		newObj := base()
		now := metav1.Now()
		newObj.DeletionTimestamp = &now
		assert.True(t, pred.Update(event.UpdateEvent{ObjectOld: oldObj, ObjectNew: newObj}))
	})

	t.Run("allows transition out of ReconciliationPhaseNone", func(t *testing.T) {
		oldObj := base()
		oldObj.Status.ReconciliationPhase = v1alpha1.ReconciliationPhaseNone
		newObj := base()
		newObj.Status.ReconciliationPhase = v1alpha1.ReconciliationPhaseReady
		assert.True(t, pred.Update(event.UpdateEvent{ObjectOld: oldObj, ObjectNew: newObj}))
	})
}

func TestReconcile_CreateSuccessRequeues(t *testing.T) {
	vz := &v1alpha1.Vizier{
		ObjectMeta: metav1.ObjectMeta{Name: "pixie", Namespace: "pl", UID: "uid-new"},
	}
	createCalled := false
	r := &VizierReconciler{
		Client: &fakeVizierClient{vizier: vz},
		createFn: func(ctx context.Context, req ctrl.Request, vz *v1alpha1.Vizier) error {
			createCalled = true
			return nil
		},
	}
	res, err := r.Reconcile(context.Background(), ctrl.Request{
		NamespacedName: k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"},
	})
	require.NoError(t, err)
	assert.True(t, createCalled)
	assert.True(t, res.Requeue)
}

func TestVizierReconciler_ConfigOnlyMissingDoesNotRollWorkloads(t *testing.T) {
	sts := &appsv1.StatefulSet{
		ObjectMeta: metav1.ObjectMeta{
			Name:      "pl-nats",
			Namespace: "pl",
			Labels:    map[string]string{operatorAnnotation: "pixie"},
		},
	}
	dep := &appsv1.Deployment{
		ObjectMeta: metav1.ObjectMeta{
			Name:      "vizier-cloud-connector",
			Namespace: "pl",
			Labels:    map[string]string{operatorAnnotation: "pixie"},
		},
	}
	ds := &appsv1.DaemonSet{
		ObjectMeta: metav1.ObjectMeta{
			Name:      "vizier-pem",
			Namespace: "pl",
			Labels:    map[string]string{operatorAnnotation: "pixie"},
		},
	}
	clusterSec := &v1.Secret{
		ObjectMeta: metav1.ObjectMeta{Name: clusterSecretsName, Namespace: "pl"},
		Data:       map[string][]byte{clusterSecretJWTKey: []byte("keep-me")},
	}
	tlsSec := &v1.Secret{
		ObjectMeta: metav1.ObjectMeta{Name: serviceTLSCertsSecret, Namespace: "pl"},
	}
	cs := testclient.NewSimpleClientset(sts, dep, ds, clusterSec, tlsSec)

	vz := &v1alpha1.Vizier{
		ObjectMeta: metav1.ObjectMeta{Name: "pixie", Namespace: "pl", UID: "uid-1"},
		Spec:       v1alpha1.VizierSpec{Version: "0.14.21"},
	}
	checksum, err := getSpecChecksum(vz)
	require.NoError(t, err)
	vz.Status.ReconciliationPhase = v1alpha1.ReconciliationPhaseReady
	vz.Status.VizierPhase = v1alpha1.VizierPhaseHealthy
	vz.Status.Checksum = checksum

	var gotMissingConfigs, gotMissingCerts bool
	r := &VizierReconciler{
		Client:       &fakeVizierClient{vizier: vz},
		k8sClientset: cs,
		repairCoreFn: func(ctx context.Context, ns string, vz *v1alpha1.Vizier, missingConfigs, missingCerts bool) error {
			gotMissingConfigs = missingConfigs
			gotMissingCerts = missingCerts
			return nil
		},
	}

	req := ctrl.Request{NamespacedName: k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"}}
	require.NoError(t, r.updateVizier(context.Background(), req, vz))
	assert.True(t, gotMissingConfigs)
	assert.False(t, gotMissingCerts)

	gotSTS, err := cs.AppsV1().StatefulSets("pl").Get(context.Background(), "pl-nats", metav1.GetOptions{})
	require.NoError(t, err)
	assert.Empty(t, gotSTS.Spec.Template.Annotations["pixie.px.dev/certs-rotated-at"])

	gotDep, err := cs.AppsV1().Deployments("pl").Get(context.Background(), "vizier-cloud-connector", metav1.GetOptions{})
	require.NoError(t, err)
	assert.Empty(t, gotDep.Spec.Template.Annotations["pixie.px.dev/certs-rotated-at"])

	gotDS, err := cs.AppsV1().DaemonSets("pl").Get(context.Background(), "vizier-pem", metav1.GetOptions{})
	require.NoError(t, err)
	assert.Empty(t, gotDS.Spec.Template.Annotations["pixie.px.dev/certs-rotated-at"])
}

func TestVizierReconciler_EnsureOperatorVersionRetriesOnConflict(t *testing.T) {
	vz := &v1alpha1.Vizier{
		ObjectMeta: metav1.ObjectMeta{Name: "pixie", Namespace: "pl", UID: "uid-1"},
		Status: v1alpha1.VizierStatus{
			VizierPhase:         v1alpha1.VizierPhaseHealthy,
			ReconciliationPhase: v1alpha1.ReconciliationPhaseReady,
		},
	}
	fc := &fakeVizierClient{vizier: vz.DeepCopy(), conflictStatus: 1}
	r := &VizierReconciler{Client: fc}

	nn := k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"}
	localCopy := vz.DeepCopy()
	// Simulate concurrent monitor status update before our retry re-fetches.
	fc.mu.Lock()
	fc.vizier.Status.Version = "0.14.23-beta.4"
	fc.mu.Unlock()

	require.NoError(t, r.ensureOperatorVersion(context.Background(), nn, localCopy))
	assert.Equal(t, version.GetVersion().ToString(), fc.vizier.Status.OperatorVersion)
	assert.Equal(t, "0.14.23-beta.4", fc.vizier.Status.Version)
	assert.Equal(t, v1alpha1.VizierPhaseHealthy, fc.vizier.Status.VizierPhase)
}

func TestVizierReconciler_PreservesUpdateVizierErrorWhenOperatorVersionSucceeds(t *testing.T) {
	clusterSec := &v1.Secret{
		ObjectMeta: metav1.ObjectMeta{Name: clusterSecretsName, Namespace: "pl"},
		Data:       map[string][]byte{clusterSecretJWTKey: []byte("keep-me")},
	}
	tlsSec := &v1.Secret{
		ObjectMeta: metav1.ObjectMeta{Name: serviceTLSCertsSecret, Namespace: "pl"},
	}
	cs := testclient.NewSimpleClientset(clusterSec, tlsSec)

	vz := &v1alpha1.Vizier{
		ObjectMeta: metav1.ObjectMeta{Name: "pixie", Namespace: "pl", UID: "uid-1"},
		Spec:       v1alpha1.VizierSpec{Version: "0.14.23-beta.4"},
	}
	checksum, err := getSpecChecksum(vz)
	require.NoError(t, err)
	vz.Status.ReconciliationPhase = v1alpha1.ReconciliationPhaseReady
	vz.Status.VizierPhase = v1alpha1.VizierPhaseHealthy
	vz.Status.Checksum = checksum

	fc := &fakeVizierClient{vizier: vz.DeepCopy()}
	expectedErr := fmt.Errorf("transient core config repair failure")
	r := &VizierReconciler{
		Client:       fc,
		k8sClientset: cs,
		monitor: &VizierMonitor{
			namespace:   "pl",
			expectedUID: "uid-1",
		},
		repairCoreFn: func(ctx context.Context, ns string, vz *v1alpha1.Vizier, missingConfigs, missingCerts bool) error {
			return expectedErr
		},
	}

	_, recErr := r.Reconcile(context.Background(), ctrl.Request{
		NamespacedName: k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"},
	})
	require.ErrorIs(t, recErr, expectedErr)
	assert.Equal(t, version.GetVersion().ToString(), fc.vizier.Status.OperatorVersion)
}

func TestDeployVizierCore_RejectedDaemonSetUpdateFailsFastAndMarksStatusFailed(t *testing.T) {
	mux := http.NewServeMux()
	mux.HandleFunc("/api", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		_ = json.NewEncoder(w).Encode(metav1.APIVersions{
			TypeMeta: metav1.TypeMeta{Kind: "APIVersions"},
			Versions: []string{"v1"},
		})
	})
	mux.HandleFunc("/api/v1", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		_ = json.NewEncoder(w).Encode(metav1.APIResourceList{GroupVersion: "v1"})
	})
	mux.HandleFunc("/apis", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		_ = json.NewEncoder(w).Encode(metav1.APIGroupList{
			TypeMeta: metav1.TypeMeta{Kind: "APIGroupList"},
			Groups: []metav1.APIGroup{
				{
					Name:             "apps",
					Versions:         []metav1.GroupVersionForDiscovery{{GroupVersion: "apps/v1", Version: "v1"}},
					PreferredVersion: metav1.GroupVersionForDiscovery{GroupVersion: "apps/v1", Version: "v1"},
				},
			},
		})
	})
	mux.HandleFunc("/apis/apps/v1", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		_ = json.NewEncoder(w).Encode(metav1.APIResourceList{
			GroupVersion: "apps/v1",
			APIResources: []metav1.APIResource{
				{Name: "daemonsets", Namespaced: true, Kind: "DaemonSet", Verbs: []string{"create", "get", "update"}},
			},
		})
	})
	mux.HandleFunc("/apis/apps/v1/namespaces/pl/daemonsets", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		w.WriteHeader(http.StatusConflict)
		_ = json.NewEncoder(w).Encode(metav1.Status{
			TypeMeta: metav1.TypeMeta{Kind: "Status", APIVersion: "v1"},
			Status:   metav1.StatusFailure,
			Reason:   metav1.StatusReasonAlreadyExists,
			Message:  `daemonsets.apps "vizier-pem" already exists`,
			Code:     http.StatusConflict,
		})
	})
	mux.HandleFunc("/apis/apps/v1/namespaces/pl/daemonsets/vizier-pem", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		switch r.Method {
		case http.MethodGet:
			_ = json.NewEncoder(w).Encode(map[string]interface{}{
				"apiVersion": "apps/v1",
				"kind":       "DaemonSet",
				"metadata": map[string]interface{}{
					"name":            "vizier-pem",
					"namespace":       "pl",
					"resourceVersion": "42",
				},
			})
		case http.MethodPut:
			w.WriteHeader(http.StatusUnprocessableEntity)
			_ = json.NewEncoder(w).Encode(metav1.Status{
				TypeMeta: metav1.TypeMeta{Kind: "Status", APIVersion: "v1"},
				Status:   metav1.StatusFailure,
				Reason:   metav1.StatusReasonInvalid,
				Message:  `must specify a handler type`,
				Code:     http.StatusUnprocessableEntity,
			})
		default:
			t.Fatalf("unexpected method %s", r.Method)
		}
	})

	srv := httptest.NewServer(mux)
	t.Cleanup(srv.Close)

	restCfg := &rest.Config{Host: srv.URL}
	cs, err := kubernetes.NewForConfig(restCfg)
	require.NoError(t, err)

	oldChecksum := []byte("old-checksum")
	vz := &v1alpha1.Vizier{
		ObjectMeta: metav1.ObjectMeta{Name: "pixie", Namespace: "pl", UID: "uid-1"},
		Spec: v1alpha1.VizierSpec{
			Version: "0.14.24-beta.1",
			Pod: &v1alpha1.PodPolicy{
				Labels:      map[string]string{},
				Annotations: map[string]string{},
			},
		},
		Status: v1alpha1.VizierStatus{
			VizierPhase:         v1alpha1.VizierPhaseHealthy,
			ReconciliationPhase: v1alpha1.ReconciliationPhaseUpdating,
			Version:             "0.14.23-beta.4",
			Checksum:            oldChecksum,
		},
	}

	yamlMap := map[string]string{
		"vizier_persistent": `
apiVersion: apps/v1
kind: DaemonSet
metadata:
  name: vizier-pem
  namespace: pl
spec: {}
`,
	}

	fc := &fakeVizierClient{vizier: vz.DeepCopy()}
	r := &VizierReconciler{
		Client:     fc,
		Clientset:  cs,
		RestConfig: restCfg,
	}
	r.deployFn = func(ctx context.Context, req ctrl.Request, cur *v1alpha1.Vizier, update bool) error {
		return r.deployVizierCore(ctx, req.Namespace, cur, yamlMap, update)
	}

	req := ctrl.Request{NamespacedName: k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"}}
	start := time.Now()
	err = r.updateVizier(context.Background(), req, vz)
	elapsed := time.Since(start)

	require.Error(t, err)
	assert.Less(t, elapsed, 2*time.Second, "invalid update must fail fast without backoff retries")
	assert.True(t, k8serrors.IsInvalid(err), "expected IsInvalid error, got: %v", err)

	var after v1alpha1.Vizier
	require.NoError(t, fc.Get(context.Background(), req.NamespacedName, &after))
	assert.Equal(t, v1alpha1.ReconciliationPhaseFailed, after.Status.ReconciliationPhase)
	assert.Contains(t, after.Status.Message, "vizier-pem")
	assert.Equal(t, "0.14.23-beta.4", after.Status.Version)
	assert.Equal(t, oldChecksum, after.Status.Checksum)
}

func TestDeployVizierCore_MiddleRejectedObjectUpdatesRestAndNamesRejectedInStatus(t *testing.T) {
	var cmPutCalled atomic.Bool
	var dsPutCalled atomic.Bool
	var deployPutCalled atomic.Bool

	mux := http.NewServeMux()
	mux.HandleFunc("/api", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		_ = json.NewEncoder(w).Encode(metav1.APIVersions{
			TypeMeta: metav1.TypeMeta{Kind: "APIVersions"},
			Versions: []string{"v1"},
		})
	})
	mux.HandleFunc("/api/v1", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		_ = json.NewEncoder(w).Encode(metav1.APIResourceList{
			GroupVersion: "v1",
			APIResources: []metav1.APIResource{
				{Name: "configmaps", Namespaced: true, Kind: "ConfigMap", Verbs: []string{"create", "get", "update"}},
			},
		})
	})
	mux.HandleFunc("/apis", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		_ = json.NewEncoder(w).Encode(metav1.APIGroupList{
			TypeMeta: metav1.TypeMeta{Kind: "APIGroupList"},
			Groups: []metav1.APIGroup{
				{
					Name:             "apps",
					Versions:         []metav1.GroupVersionForDiscovery{{GroupVersion: "apps/v1", Version: "v1"}},
					PreferredVersion: metav1.GroupVersionForDiscovery{GroupVersion: "apps/v1", Version: "v1"},
				},
			},
		})
	})
	mux.HandleFunc("/apis/apps/v1", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		_ = json.NewEncoder(w).Encode(metav1.APIResourceList{
			GroupVersion: "apps/v1",
			APIResources: []metav1.APIResource{
				{Name: "daemonsets", Namespaced: true, Kind: "DaemonSet", Verbs: []string{"create", "get", "update"}},
				{Name: "deployments", Namespaced: true, Kind: "Deployment", Verbs: []string{"create", "get", "update"}},
			},
		})
	})
	mux.HandleFunc("/api/v1/namespaces/pl/configmaps", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		w.WriteHeader(http.StatusConflict)
		_ = json.NewEncoder(w).Encode(metav1.Status{
			TypeMeta: metav1.TypeMeta{Kind: "Status", APIVersion: "v1"},
			Status:   metav1.StatusFailure,
			Reason:   metav1.StatusReasonAlreadyExists,
			Message:  `configmaps "pl-tls-config" already exists`,
			Code:     http.StatusConflict,
		})
	})
	mux.HandleFunc("/api/v1/namespaces/pl/configmaps/pl-tls-config", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		switch r.Method {
		case http.MethodGet:
			_ = json.NewEncoder(w).Encode(map[string]interface{}{
				"apiVersion": "v1",
				"kind":       "ConfigMap",
				"metadata":   map[string]interface{}{"name": "pl-tls-config", "namespace": "pl", "resourceVersion": "1"},
			})
		case http.MethodPut:
			cmPutCalled.Store(true)
			var body map[string]interface{}
			require.NoError(t, json.NewDecoder(r.Body).Decode(&body))
			_ = json.NewEncoder(w).Encode(body)
		default:
			t.Fatalf("unexpected method %s", r.Method)
		}
	})
	mux.HandleFunc("/apis/apps/v1/namespaces/pl/daemonsets", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		w.WriteHeader(http.StatusConflict)
		_ = json.NewEncoder(w).Encode(metav1.Status{
			TypeMeta: metav1.TypeMeta{Kind: "Status", APIVersion: "v1"},
			Status:   metav1.StatusFailure,
			Reason:   metav1.StatusReasonAlreadyExists,
			Message:  `daemonsets.apps "vizier-pem" already exists`,
			Code:     http.StatusConflict,
		})
	})
	mux.HandleFunc("/apis/apps/v1/namespaces/pl/daemonsets/vizier-pem", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		switch r.Method {
		case http.MethodGet:
			_ = json.NewEncoder(w).Encode(map[string]interface{}{
				"apiVersion": "apps/v1",
				"kind":       "DaemonSet",
				"metadata":   map[string]interface{}{"name": "vizier-pem", "namespace": "pl", "resourceVersion": "42"},
			})
		case http.MethodPut:
			dsPutCalled.Store(true)
			w.WriteHeader(http.StatusUnprocessableEntity)
			_ = json.NewEncoder(w).Encode(metav1.Status{
				TypeMeta: metav1.TypeMeta{Kind: "Status", APIVersion: "v1"},
				Status:   metav1.StatusFailure,
				Reason:   metav1.StatusReasonInvalid,
				Message:  `must specify a handler type`,
				Code:     http.StatusUnprocessableEntity,
			})
		default:
			t.Fatalf("unexpected method %s", r.Method)
		}
	})
	mux.HandleFunc("/apis/apps/v1/namespaces/pl/deployments", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		w.WriteHeader(http.StatusConflict)
		_ = json.NewEncoder(w).Encode(metav1.Status{
			TypeMeta: metav1.TypeMeta{Kind: "Status", APIVersion: "v1"},
			Status:   metav1.StatusFailure,
			Reason:   metav1.StatusReasonAlreadyExists,
			Message:  `deployments.apps "kelvin" already exists`,
			Code:     http.StatusConflict,
		})
	})
	mux.HandleFunc("/apis/apps/v1/namespaces/pl/deployments/kelvin", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		switch r.Method {
		case http.MethodGet:
			_ = json.NewEncoder(w).Encode(map[string]interface{}{
				"apiVersion": "apps/v1",
				"kind":       "Deployment",
				"metadata":   map[string]interface{}{"name": "kelvin", "namespace": "pl", "resourceVersion": "3"},
			})
		case http.MethodPut:
			deployPutCalled.Store(true)
			var body map[string]interface{}
			require.NoError(t, json.NewDecoder(r.Body).Decode(&body))
			_ = json.NewEncoder(w).Encode(body)
		default:
			t.Fatalf("unexpected method %s", r.Method)
		}
	})

	srv := httptest.NewServer(mux)
	t.Cleanup(srv.Close)

	restCfg := &rest.Config{Host: srv.URL}
	cs, err := kubernetes.NewForConfig(restCfg)
	require.NoError(t, err)

	oldChecksum := []byte("old-checksum")
	vz := &v1alpha1.Vizier{
		ObjectMeta: metav1.ObjectMeta{Name: "pixie", Namespace: "pl", UID: "uid-1"},
		Spec: v1alpha1.VizierSpec{
			Version: "0.14.24-beta.1",
			Pod: &v1alpha1.PodPolicy{
				Labels:      map[string]string{},
				Annotations: map[string]string{},
			},
		},
		Status: v1alpha1.VizierStatus{
			VizierPhase:         v1alpha1.VizierPhaseHealthy,
			ReconciliationPhase: v1alpha1.ReconciliationPhaseUpdating,
			Version:             "0.14.23-beta.4",
			Checksum:            oldChecksum,
		},
	}

	yamlMap := map[string]string{
		"vizier_persistent": `
apiVersion: v1
kind: ConfigMap
metadata:
  name: pl-tls-config
  namespace: pl
data:
  foo: bar
---
apiVersion: apps/v1
kind: DaemonSet
metadata:
  name: vizier-pem
  namespace: pl
spec: {}
---
apiVersion: apps/v1
kind: Deployment
metadata:
  name: kelvin
  namespace: pl
spec: {}
`,
	}

	fc := &fakeVizierClient{vizier: vz.DeepCopy()}
	r := &VizierReconciler{
		Client:     fc,
		Clientset:  cs,
		RestConfig: restCfg,
	}
	r.deployFn = func(ctx context.Context, req ctrl.Request, cur *v1alpha1.Vizier, update bool) error {
		return r.deployVizierCore(ctx, req.Namespace, cur, yamlMap, update)
	}

	req := ctrl.Request{NamespacedName: k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"}}
	start := time.Now()
	err = r.updateVizier(context.Background(), req, vz)
	elapsed := time.Since(start)

	assert.True(t, cmPutCalled.Load(), "expected PUT on ConfigMap/pl-tls-config")
	assert.True(t, dsPutCalled.Load(), "expected PUT on DaemonSet/vizier-pem")
	assert.True(t, deployPutCalled.Load(), "expected PUT on Deployment/kelvin after rejected middle object")
	require.Error(t, err)
	assert.Less(t, elapsed, 2*time.Second, "invalid update must fail fast without backoff retries")
	assert.True(t, k8serrors.IsInvalid(err), "expected IsInvalid error, got: %v", err)

	var after v1alpha1.Vizier
	require.NoError(t, fc.Get(context.Background(), req.NamespacedName, &after))
	assert.Equal(t, v1alpha1.ReconciliationPhaseFailed, after.Status.ReconciliationPhase)
	assert.Contains(t, after.Status.Message, "vizier-pem")
	assert.Equal(t, "0.14.23-beta.4", after.Status.Version)
	assert.Equal(t, oldChecksum, after.Status.Checksum)
}

func TestUpdateResourceConfiguration_UnstructuredDeepCopy(t *testing.T) {
	newWorkload := func(kind string, existingTolerations []interface{}) *k8s.Resource {
		podSpec := map[string]interface{}{
			"containers": []interface{}{
				map[string]interface{}{
					"name":  "vizier-pem",
					"image": "vizier-pem:test",
				},
			},
		}
		if existingTolerations != nil {
			podSpec["tolerations"] = existingTolerations
		}
		return &k8s.Resource{
			Object: &unstructured.Unstructured{
				Object: map[string]interface{}{
					"apiVersion": "apps/v1",
					"kind":       kind,
					"metadata": map[string]interface{}{
						"name":      "vizier-pem",
						"namespace": "pl",
					},
					"spec": map[string]interface{}{
						"template": map[string]interface{}{
							"metadata": map[string]interface{}{},
							"spec":     podSpec,
						},
					},
				},
			},
		}
	}

	t.Run("daemonset with nil tolerations writes untyped nil matching legacy JSON and excludes nodeSelector", func(t *testing.T) {
		existing := []interface{}{
			map[string]interface{}{"operator": "Exists"},
		}
		res := newWorkload("DaemonSet", existing)
		vz := &v1alpha1.Vizier{
			Spec: v1alpha1.VizierSpec{
				Pod: &v1alpha1.PodPolicy{
					Labels:       map[string]string{"app.kubernetes.io/part-of": "pixie"},
					Annotations:  map[string]string{"example.com/anno": "val"},
					NodeSelector: map[string]string{"kubernetes.io/os": "linux"},
					Tolerations:  nil,
					Resources: v1.ResourceRequirements{
						Requests: v1.ResourceList{
							v1.ResourceMemory: resource.MustParse("256Mi"),
						},
					},
					SecurityContext: &v1alpha1.PodSecurityContext{
						Enabled:    true,
						FSGroup:    1000,
						RunAsUser:  1001,
						RunAsGroup: 1002,
					},
				},
			},
		}

		require.NoError(t, updateResourceConfiguration(res, vz))

		podSpec, found, err := unstructured.NestedMap(res.Object.Object, "spec", "template", "spec")
		require.NoError(t, err)
		require.True(t, found)
		rawTol, hasTol := podSpec["tolerations"]
		require.True(t, hasTol, "tolerations key should remain present with untyped nil")
		assert.Nil(t, rawTol, "tolerations must be untyped nil rather than typed ([]v1.Toleration)(nil)")

		var cloned *unstructured.Unstructured
		require.NotPanics(t, func() {
			cloned = res.Object.DeepCopy()
		})

		gotJSON, err := cloned.MarshalJSON()
		require.NoError(t, err)
		assert.Contains(t, string(gotJSON), `"tolerations":null`)

		// Verify byte-for-byte parity with legacy typed ([]v1.Toleration)(nil) JSON output.
		legacy := res.Object.DeepCopy()
		legacySpec := legacy.Object["spec"].(map[string]interface{})["template"].(map[string]interface{})["spec"].(map[string]interface{})
		legacySpec["tolerations"] = ([]v1.Toleration)(nil)
		legacyJSON, err := legacy.MarshalJSON()
		require.NoError(t, err)
		assert.Equal(t, legacyJSON, gotJSON)

		gotLabels, found, err := unstructured.NestedStringMap(cloned.Object, "metadata", "labels")
		require.NoError(t, err)
		require.True(t, found)
		assert.Equal(t, "pixie", gotLabels["app.kubernetes.io/part-of"])

		gotAnnos, found, err := unstructured.NestedStringMap(cloned.Object, "spec", "template", "metadata", "annotations")
		require.NoError(t, err)
		require.True(t, found)
		assert.Equal(t, "val", gotAnnos["example.com/anno"])

		_, found, err = unstructured.NestedStringMap(cloned.Object, "spec", "template", "spec", "nodeSelector")
		require.NoError(t, err)
		assert.False(t, found, "DaemonSet is in nodeSelectorExcludedKinds")

		gotSC, found, err := unstructured.NestedMap(cloned.Object, "spec", "template", "spec", "securityContext")
		require.NoError(t, err)
		require.True(t, found)
		assert.Equal(t, int64(1000), gotSC["fsGroup"])
		assert.Equal(t, int64(1001), gotSC["runAsUser"])
		assert.Equal(t, int64(1002), gotSC["runAsGroup"])
	})

	t.Run("deployment with non-empty tolerations converts to unstructured and deep copies", func(t *testing.T) {
		tolerationSeconds := int64(300)
		res := newWorkload("Deployment", nil)
		vz := &v1alpha1.Vizier{
			Spec: v1alpha1.VizierSpec{
				Pod: &v1alpha1.PodPolicy{
					Labels:       map[string]string{"env": "test"},
					Annotations:  map[string]string{"note": "custom"},
					NodeSelector: map[string]string{"node-role": "worker"},
					Tolerations: []v1.Toleration{
						{
							Key:               "dedicated",
							Operator:          v1.TolerationOpEqual,
							Value:             "observability",
							Effect:            v1.TaintEffectNoSchedule,
							TolerationSeconds: &tolerationSeconds,
						},
						{
							Operator: v1.TolerationOpExists,
						},
					},
					Resources: v1.ResourceRequirements{
						Limits: v1.ResourceList{
							v1.ResourceCPU: resource.MustParse("500m"),
						},
					},
					SecurityContext: &v1alpha1.PodSecurityContext{
						Enabled:    true,
						FSGroup:    2000,
						RunAsUser:  2001,
						RunAsGroup: 2002,
					},
				},
			},
		}

		require.NoError(t, updateResourceConfiguration(res, vz))

		var cloned *unstructured.Unstructured
		require.NotPanics(t, func() {
			cloned = res.Object.DeepCopy()
		})

		gotNS, found, err := unstructured.NestedStringMap(cloned.Object, "spec", "template", "spec", "nodeSelector")
		require.NoError(t, err)
		require.True(t, found)
		assert.Equal(t, "worker", gotNS["node-role"])

		gotTolerations, found, err := unstructured.NestedSlice(cloned.Object, "spec", "template", "spec", "tolerations")
		require.NoError(t, err)
		require.True(t, found)
		require.Len(t, gotTolerations, 2)

		first, ok := gotTolerations[0].(map[string]interface{})
		require.True(t, ok)
		assert.Equal(t, "dedicated", first["key"])
		assert.Equal(t, "Equal", first["operator"])
		assert.Equal(t, "observability", first["value"])
		assert.Equal(t, "NoSchedule", first["effect"])
		assert.Equal(t, int64(300), first["tolerationSeconds"])

		second, ok := gotTolerations[1].(map[string]interface{})
		require.True(t, ok)
		assert.Equal(t, "Exists", second["operator"])
	})
}
