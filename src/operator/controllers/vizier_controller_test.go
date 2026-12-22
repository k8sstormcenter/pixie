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
	"reflect"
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
	"sigs.k8s.io/controller-runtime/pkg/builder"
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

func TestCoreResourceDeletePredicate(t *testing.T) {
	pred := coreResourceDeletePredicate()

	cloudCfg := &v1.ConfigMap{ObjectMeta: metav1.ObjectMeta{Name: cloudConfigMapName, Namespace: "pl"}}
	otherCfg := &v1.ConfigMap{ObjectMeta: metav1.ObjectMeta{Name: "other-cm", Namespace: "pl"}}
	clusterSec := &v1.Secret{ObjectMeta: metav1.ObjectMeta{Name: clusterSecretsName, Namespace: "pl"}}
	tlsSec := &v1.Secret{ObjectMeta: metav1.ObjectMeta{Name: serviceTLSCertsSecret, Namespace: "pl"}}
	otherSec := &v1.Secret{ObjectMeta: metav1.ObjectMeta{Name: "other-secret", Namespace: "pl"}}

	// Create, Update, and Generic must always return false even for core resources.
	for _, obj := range []client.Object{cloudCfg, clusterSec, tlsSec} {
		assert.False(t, pred.Create(event.CreateEvent{Object: obj}))
		assert.False(t, pred.Update(event.UpdateEvent{ObjectOld: obj, ObjectNew: obj}))
		assert.False(t, pred.Generic(event.GenericEvent{Object: obj}))
	}

	// Delete returns false for unrelated ConfigMaps and Secrets.
	assert.False(t, pred.Delete(event.DeleteEvent{Object: otherCfg}))
	assert.False(t, pred.Delete(event.DeleteEvent{Object: otherSec}))

	// Delete returns true only for the 3 core Vizier objects (both typed and PartialObjectMetadata from builder.OnlyMetadata).
	assert.True(t, pred.Delete(event.DeleteEvent{Object: cloudCfg}))
	assert.True(t, pred.Delete(event.DeleteEvent{Object: clusterSec}))
	assert.True(t, pred.Delete(event.DeleteEvent{Object: tlsSec}))

	partialCM := &metav1.PartialObjectMetadata{
		TypeMeta:   metav1.TypeMeta{APIVersion: "v1", Kind: "ConfigMap"},
		ObjectMeta: metav1.ObjectMeta{Name: cloudConfigMapName, Namespace: "pl"},
	}
	partialClusterSec := &metav1.PartialObjectMetadata{
		TypeMeta:   metav1.TypeMeta{APIVersion: "v1", Kind: "Secret"},
		ObjectMeta: metav1.ObjectMeta{Name: clusterSecretsName, Namespace: "pl"},
	}
	partialOtherSec := &metav1.PartialObjectMetadata{
		TypeMeta:   metav1.TypeMeta{APIVersion: "v1", Kind: "Secret"},
		ObjectMeta: metav1.ObjectMeta{Name: "other-secret", Namespace: "pl"},
	}
	assert.True(t, pred.Delete(event.DeleteEvent{Object: partialCM}))
	assert.True(t, pred.Delete(event.DeleteEvent{Object: partialClusterSec}))
	assert.False(t, pred.Delete(event.DeleteEvent{Object: partialOtherSec}))

	// Verify coreResourceWatchOptions enforces builder.OnlyMetadata so Secret/ConfigMap contents are never cached in memory.
	opts := coreResourceWatchOptions()
	hasOnlyMetadata := false
	for _, opt := range opts {
		if reflect.DeepEqual(opt, builder.OnlyMetadata) {
			hasOnlyMetadata = true
			break
		}
	}
	assert.True(t, hasOnlyMetadata, "Secret and ConfigMap watches must use builder.OnlyMetadata")

	// Verify mapCoreResourceDeleteToRequests enqueues Vizier CRs in the same namespace.
	scheme := runtime.NewScheme()
	require.NoError(t, v1alpha1.AddToScheme(scheme))
	vz := &v1alpha1.Vizier{
		ObjectMeta: metav1.ObjectMeta{Name: "pixie", Namespace: "pl"},
	}
	otherVZ := &v1alpha1.Vizier{
		ObjectMeta: metav1.ObjectMeta{Name: "other", Namespace: "other-ns"},
	}
	r := &VizierReconciler{
		Client: fake.NewClientBuilder().WithScheme(scheme).WithObjects(vz, otherVZ).Build(),
		Scheme: scheme,
	}
	reqs := r.mapCoreResourceDeleteToRequests(cloudCfg)
	require.Len(t, reqs, 1)
	assert.Equal(t, k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"}, reqs[0].NamespacedName)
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

	// Immediate retry is NOT blocked by stale Updating phase and succeeds.
	err = r.updateVizier(context.Background(), req, &current)
	require.NoError(t, err)
	assert.Equal(t, 2, attempts)

	require.NoError(t, k8sClient.Get(context.Background(), req.NamespacedName, &current))
	assert.Equal(t, v1alpha1.ReconciliationPhaseReady, current.Status.ReconciliationPhase)
}
