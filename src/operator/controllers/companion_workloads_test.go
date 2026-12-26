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
	"testing"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	appsv1 "k8s.io/api/apps/v1"
	corev1 "k8s.io/api/core/v1"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	k8stypes "k8s.io/apimachinery/pkg/types"
	testclient "k8s.io/client-go/kubernetes/fake"
	ctrl "sigs.k8s.io/controller-runtime"

	"px.dev/pixie/src/operator/apis/px.dev/v1alpha1"
)

func makeDockerConfigSecret(ns, name string) *corev1.Secret {
	return &corev1.Secret{
		ObjectMeta: metav1.ObjectMeta{Name: name, Namespace: ns},
		Type:       corev1.SecretTypeDockerConfigJson,
		Data: map[string][]byte{
			corev1.DockerConfigJsonKey: []byte(`{"auths":{"ghcr.io":{"auth":"dXNlcjpwYXNz"}}}`),
		},
	}
}

func TestReconcileCompanionWorkloads_UpdatesDaemonSetsAcrossNamespaces(t *testing.T) {
	dsPL := &appsv1.DaemonSet{
		ObjectMeta: metav1.ObjectMeta{Name: "metrics-agent", Namespace: "pl"},
		Spec: appsv1.DaemonSetSpec{
			Template: corev1.PodTemplateSpec{
				Spec: corev1.PodSpec{
					ImagePullSecrets: []corev1.LocalObjectReference{{Name: "registry-pull"}},
					Containers:       []corev1.Container{{Name: "agent", Image: "ghcr.io/example/metrics-agent:old"}},
				},
			},
		},
	}
	dsObs := &appsv1.DaemonSet{
		ObjectMeta: metav1.ObjectMeta{Name: "telemetry-agent", Namespace: "observability"},
		Spec: appsv1.DaemonSetSpec{
			Template: corev1.PodTemplateSpec{
				Spec: corev1.PodSpec{
					Containers: []corev1.Container{{Name: "agent", Image: "ghcr.io/example/telemetry-agent:old"}},
				},
			},
		},
	}

	cs := testclient.NewSimpleClientset(
		dsPL,
		dsObs,
		makeDockerConfigSecret("pl", "registry-pull"),
		makeDockerConfigSecret("observability", "obs-registry-pull"),
	)

	rawJSON := `[
		{"kind":"DaemonSet","name":"metrics-agent","container":"agent","image":"ghcr.io/example/metrics-agent@sha256:1111"},
		{"namespace":"observability","kind":"","name":"telemetry-agent","image":"ghcr.io/example/telemetry-agent@sha256:2222","pullSecret":"obs-registry-pull"}
	]`

	require.NoError(t, reconcileCompanionWorkloads(context.Background(), cs, "pl", rawJSON))

	gotPL, err := cs.AppsV1().DaemonSets("pl").Get(context.Background(), "metrics-agent", metav1.GetOptions{})
	require.NoError(t, err)
	assert.Equal(t, "ghcr.io/example/metrics-agent@sha256:1111", gotPL.Spec.Template.Spec.Containers[0].Image)

	gotObs, err := cs.AppsV1().DaemonSets("observability").Get(context.Background(), "telemetry-agent", metav1.GetOptions{})
	require.NoError(t, err)
	assert.Equal(t, "ghcr.io/example/telemetry-agent@sha256:2222", gotObs.Spec.Template.Spec.Containers[0].Image)
	assert.Equal(t, []corev1.LocalObjectReference{{Name: "obs-registry-pull"}}, gotObs.Spec.Template.Spec.ImagePullSecrets)
}

func TestReconcileCompanionWorkloads_UpdatesDeployment(t *testing.T) {
	dep := &appsv1.Deployment{
		ObjectMeta: metav1.ObjectMeta{Name: "telemetry-exporter", Namespace: "pl"},
		Spec: appsv1.DeploymentSpec{
			Template: corev1.PodTemplateSpec{
				Spec: corev1.PodSpec{
					ImagePullSecrets: []corev1.LocalObjectReference{{Name: "registry-pull"}},
					Containers:       []corev1.Container{{Name: "exporter", Image: "ghcr.io/example/exporter:old"}},
				},
			},
		},
	}

	cs := testclient.NewSimpleClientset(dep, makeDockerConfigSecret("pl", "registry-pull"))
	rawJSON := `[{"name":"telemetry-exporter","image":"ghcr.io/example/exporter@sha256:3333"}]`

	require.NoError(t, reconcileCompanionWorkloads(context.Background(), cs, "pl", rawJSON))

	got, err := cs.AppsV1().Deployments("pl").Get(context.Background(), "telemetry-exporter", metav1.GetOptions{})
	require.NoError(t, err)
	assert.Equal(t, "ghcr.io/example/exporter@sha256:3333", got.Spec.Template.Spec.Containers[0].Image)
}

func TestReconcileCompanionWorkloads_PullSecretGateNoOps(t *testing.T) {
	rawJSON := `[{"kind":"DaemonSet","name":"metrics-agent","image":"ghcr.io/example/metrics-agent@sha256:new"}]`

	tests := []struct {
		name     string
		pullRefs []corev1.LocalObjectReference
		secret   *corev1.Secret
		specJSON string
	}{
		{
			name:     "no imagePullSecrets and empty spec pullSecret",
			pullRefs: nil,
			secret:   nil,
			specJSON: rawJSON,
		},
		{
			name:     "pull secret missing in namespace",
			pullRefs: []corev1.LocalObjectReference{{Name: "registry-pull"}},
			secret:   nil,
			specJSON: rawJSON,
		},
		{
			name:     "pull secret has wrong SecretType",
			pullRefs: []corev1.LocalObjectReference{{Name: "registry-pull"}},
			secret: &corev1.Secret{
				ObjectMeta: metav1.ObjectMeta{Name: "registry-pull", Namespace: "pl"},
				Type:       corev1.SecretTypeOpaque,
				Data:       map[string][]byte{corev1.DockerConfigJsonKey: []byte(`{"auths":{}}`)},
			},
			specJSON: rawJSON,
		},
		{
			name:     "pull secret has empty dockerconfigjson",
			pullRefs: []corev1.LocalObjectReference{{Name: "registry-pull"}},
			secret: &corev1.Secret{
				ObjectMeta: metav1.ObjectMeta{Name: "registry-pull", Namespace: "pl"},
				Type:       corev1.SecretTypeDockerConfigJson,
				Data:       map[string][]byte{corev1.DockerConfigJsonKey: []byte("   ")},
			},
			specJSON: rawJSON,
		},
	}

	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			ds := &appsv1.DaemonSet{
				ObjectMeta: metav1.ObjectMeta{Name: "metrics-agent", Namespace: "pl"},
				Spec: appsv1.DaemonSetSpec{
					Template: corev1.PodTemplateSpec{
						Spec: corev1.PodSpec{
							ImagePullSecrets: tc.pullRefs,
							Containers:       []corev1.Container{{Name: "agent", Image: "ghcr.io/example/metrics-agent:old"}},
						},
					},
				},
			}
			cs := testclient.NewSimpleClientset(ds)
			if tc.secret != nil {
				_, err := cs.CoreV1().Secrets("pl").Create(context.Background(), tc.secret, metav1.CreateOptions{})
				require.NoError(t, err)
			}

			require.NoError(t, reconcileCompanionWorkloads(context.Background(), cs, "pl", tc.specJSON))

			got, err := cs.AppsV1().DaemonSets("pl").Get(context.Background(), "metrics-agent", metav1.GetOptions{})
			require.NoError(t, err)
			assert.Equal(t, "ghcr.io/example/metrics-agent:old", got.Spec.Template.Spec.Containers[0].Image)
		})
	}
}

func TestReconcileCompanionWorkloads_MissingWorkloadNoOp(t *testing.T) {
	cs := testclient.NewSimpleClientset(makeDockerConfigSecret("pl", "registry-pull"))
	rawJSON := `[
		{"kind":"DaemonSet","name":"absent-ds","image":"ghcr.io/example/a@sha256:1","pullSecret":"registry-pull"},
		{"kind":"Deployment","name":"absent-dep","image":"ghcr.io/example/b@sha256:2","pullSecret":"registry-pull"},
		{"name":"absent-any","image":"ghcr.io/example/c@sha256:3","pullSecret":"registry-pull"}
	]`
	require.NoError(t, reconcileCompanionWorkloads(context.Background(), cs, "pl", rawJSON))
}

func TestExtractCompanionWorkloads_StripsReservedKey(t *testing.T) {
	yamlMap := map[string]string{
		"secrets":                 "kind: Secret",
		companionWorkloadsYAMLKey: `[{"name":"metrics-agent","image":"ghcr.io/example/a@sha256:1"}]`,
	}
	got := extractCompanionWorkloads(yamlMap)
	assert.JSONEq(t, `[{"name":"metrics-agent","image":"ghcr.io/example/a@sha256:1"}]`, got)
	_, stillPresent := yamlMap[companionWorkloadsYAMLKey]
	assert.False(t, stillPresent)
	assert.Equal(t, "kind: Secret", yamlMap["secrets"])
}

func TestUpdateVizier_MonotonicAutoUpdateGuard(t *testing.T) {
	t.Run("rejects downgrade when DisableAutoUpdate is false", func(t *testing.T) {
		vz := &v1alpha1.Vizier{
			ObjectMeta: metav1.ObjectMeta{Name: "pixie", Namespace: "pl", UID: "uid-1"},
			Spec:       v1alpha1.VizierSpec{Version: "0.14.15", DisableAutoUpdate: false},
			Status: v1alpha1.VizierStatus{
				Version:             "0.14.23",
				VizierPhase:         v1alpha1.VizierPhaseHealthy,
				ReconciliationPhase: v1alpha1.ReconciliationPhaseReady,
				Checksum:            []byte("older-checksum"),
			},
		}
		fc := &fakeVizierClient{vizier: vz.DeepCopy()}
		deployCalled := false
		r := &VizierReconciler{
			Client: fc,
			deployFn: func(ctx context.Context, req ctrl.Request, vz *v1alpha1.Vizier, update bool) error {
				deployCalled = true
				return nil
			},
		}

		req := ctrl.Request{NamespacedName: k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"}}
		require.NoError(t, r.updateVizier(context.Background(), req, vz))
		assert.False(t, deployCalled)
		assert.Equal(t, "0.14.23", fc.vizier.Spec.Version)
	})

	t.Run("allows upgrade when DisableAutoUpdate is false", func(t *testing.T) {
		vz := &v1alpha1.Vizier{
			ObjectMeta: metav1.ObjectMeta{Name: "pixie", Namespace: "pl", UID: "uid-1"},
			Spec:       v1alpha1.VizierSpec{Version: "0.14.24", DisableAutoUpdate: false},
			Status: v1alpha1.VizierStatus{
				Version:             "0.14.23",
				VizierPhase:         v1alpha1.VizierPhaseHealthy,
				ReconciliationPhase: v1alpha1.ReconciliationPhaseReady,
				Checksum:            []byte("older-checksum"),
			},
		}
		fc := &fakeVizierClient{vizier: vz.DeepCopy()}
		deployCalled := false
		r := &VizierReconciler{
			Client: fc,
			deployFn: func(ctx context.Context, req ctrl.Request, vz *v1alpha1.Vizier, update bool) error {
				deployCalled = true
				return nil
			},
		}

		req := ctrl.Request{NamespacedName: k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"}}
		require.NoError(t, r.updateVizier(context.Background(), req, vz))
		assert.True(t, deployCalled)
	})

	t.Run("allows manual pin downgrade when DisableAutoUpdate is true", func(t *testing.T) {
		vz := &v1alpha1.Vizier{
			ObjectMeta: metav1.ObjectMeta{Name: "pixie", Namespace: "pl", UID: "uid-1"},
			Spec:       v1alpha1.VizierSpec{Version: "0.14.15", DisableAutoUpdate: true},
			Status: v1alpha1.VizierStatus{
				Version:             "0.14.23",
				VizierPhase:         v1alpha1.VizierPhaseHealthy,
				ReconciliationPhase: v1alpha1.ReconciliationPhaseReady,
				Checksum:            []byte("older-checksum"),
			},
		}
		fc := &fakeVizierClient{vizier: vz.DeepCopy()}
		deployCalled := false
		r := &VizierReconciler{
			Client: fc,
			deployFn: func(ctx context.Context, req ctrl.Request, vz *v1alpha1.Vizier, update bool) error {
				deployCalled = true
				return nil
			},
		}

		req := ctrl.Request{NamespacedName: k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"}}
		require.NoError(t, r.updateVizier(context.Background(), req, vz))
		assert.True(t, deployCalled)
	})
}
