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

package k8s_test

import (
	"encoding/json"
	"errors"
	"net/http"
	"net/http/httptest"
	"strings"
	"sync/atomic"
	"testing"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	corev1 "k8s.io/api/core/v1"
	k8serrors "k8s.io/apimachinery/pkg/api/errors"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/runtime/schema"
	"k8s.io/client-go/kubernetes"
	"k8s.io/client-go/rest"

	"px.dev/pixie/src/utils/shared/k8s"
)

func TestKeyValueStringToMap(t *testing.T) {
	keyValueStringToMapTests := []struct {
		name        string
		str         string
		expectedMap map[string]string
		expectError bool
	}{
		{
			name: "basic",
			str:  "PL_KEY_1=value1,PL_KEY_2=value2",
			expectedMap: map[string]string{
				"PL_KEY_1": "value1",
				"PL_KEY_2": "value2",
			},
			expectError: false,
		},
		{
			name: "comma in value",
			str:  `PL_KEY_1="valuea,valueb",PL_KEY_2=value2`,
			expectedMap: map[string]string{
				"PL_KEY_1": "valuea,valueb",
				"PL_KEY_2": "value2",
			},
			expectError: false,
		},
		{
			name: "equals in value",
			str:  `PL_KEY_1="a=b",PL_KEY_2=value2`,
			expectedMap: map[string]string{
				"PL_KEY_1": "a=b",
				"PL_KEY_2": "value2",
			},
			expectError: false,
		},
		{
			name:        "unquoted comma in value",
			str:         `PL_KEY_1=a,b`,
			expectError: true,
		},
		{
			name:        "unquoted equals in value",
			str:         `PL_KEY_1=a=b`,
			expectError: true,
		},
	}

	for _, tc := range keyValueStringToMapTests {
		t.Run(tc.name, func(t *testing.T) {
			outMap, err := k8s.KeyValueStringToMap(tc.str)

			if tc.expectError {
				require.NotNil(t, err)
				return
			}
			require.Nil(t, err)
			assert.Equal(t, tc.expectedMap, outMap)
		})
	}
}

func writeJSON(w http.ResponseWriter, code int, v interface{}) {
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(code)
	_ = json.NewEncoder(w).Encode(v)
}

func writeK8sStatus(w http.ResponseWriter, code int, reason metav1.StatusReason, message string) {
	writeJSON(w, code, metav1.Status{
		TypeMeta: metav1.TypeMeta{Kind: "Status", APIVersion: "v1"},
		Status:   metav1.StatusFailure,
		Reason:   reason,
		Message:  message,
		Code:     int32(code),
	})
}

func serveDiscovery(mux *http.ServeMux) {
	mux.HandleFunc("/api", func(w http.ResponseWriter, r *http.Request) {
		writeJSON(w, http.StatusOK, metav1.APIVersions{
			TypeMeta: metav1.TypeMeta{Kind: "APIVersions"},
			Versions: []string{"v1"},
		})
	})
	mux.HandleFunc("/api/v1", func(w http.ResponseWriter, r *http.Request) {
		writeJSON(w, http.StatusOK, metav1.APIResourceList{
			GroupVersion: "v1",
			APIResources: []metav1.APIResource{
				{Name: "configmaps", Namespaced: true, Kind: "ConfigMap", Verbs: []string{"create", "get", "update"}},
				{Name: "services", Namespaced: true, Kind: "Service", Verbs: []string{"create", "get", "update"}},
				{Name: "persistentvolumeclaims", Namespaced: true, Kind: "PersistentVolumeClaim", Verbs: []string{"create", "get", "update"}},
			},
		})
	})
	mux.HandleFunc("/apis", func(w http.ResponseWriter, r *http.Request) {
		writeJSON(w, http.StatusOK, metav1.APIGroupList{
			TypeMeta: metav1.TypeMeta{Kind: "APIGroupList"},
			Groups: []metav1.APIGroup{
				{
					Name:             "apps",
					Versions:         []metav1.GroupVersionForDiscovery{{GroupVersion: "apps/v1", Version: "v1"}},
					PreferredVersion: metav1.GroupVersionForDiscovery{GroupVersion: "apps/v1", Version: "v1"},
				},
				{
					Name:             "batch",
					Versions:         []metav1.GroupVersionForDiscovery{{GroupVersion: "batch/v1", Version: "v1"}},
					PreferredVersion: metav1.GroupVersionForDiscovery{GroupVersion: "batch/v1", Version: "v1"},
				},
				{
					Name:             "rbac.authorization.k8s.io",
					Versions:         []metav1.GroupVersionForDiscovery{{GroupVersion: "rbac.authorization.k8s.io/v1", Version: "v1"}},
					PreferredVersion: metav1.GroupVersionForDiscovery{GroupVersion: "rbac.authorization.k8s.io/v1", Version: "v1"},
				},
			},
		})
	})
	mux.HandleFunc("/apis/apps/v1", func(w http.ResponseWriter, r *http.Request) {
		writeJSON(w, http.StatusOK, metav1.APIResourceList{
			GroupVersion: "apps/v1",
			APIResources: []metav1.APIResource{
				{Name: "daemonsets", Namespaced: true, Kind: "DaemonSet", Verbs: []string{"create", "get", "update"}},
				{Name: "deployments", Namespaced: true, Kind: "Deployment", Verbs: []string{"create", "get", "update"}},
				{Name: "statefulsets", Namespaced: true, Kind: "StatefulSet", Verbs: []string{"create", "get", "update"}},
			},
		})
	})
	mux.HandleFunc("/apis/batch/v1", func(w http.ResponseWriter, r *http.Request) {
		writeJSON(w, http.StatusOK, metav1.APIResourceList{
			GroupVersion: "batch/v1",
			APIResources: []metav1.APIResource{
				{Name: "jobs", Namespaced: true, Kind: "Job", Verbs: []string{"create", "get", "update"}},
			},
		})
	})
	mux.HandleFunc("/apis/rbac.authorization.k8s.io/v1", func(w http.ResponseWriter, r *http.Request) {
		writeJSON(w, http.StatusOK, metav1.APIResourceList{
			GroupVersion: "rbac.authorization.k8s.io/v1",
			APIResources: []metav1.APIResource{
				{Name: "clusterroles", Namespaced: false, Kind: "ClusterRole", Verbs: []string{"create", "get", "update"}},
			},
		})
	})
}

func newFakeK8sClient(t *testing.T, mux *http.ServeMux) (kubernetes.Interface, *rest.Config) {
	t.Helper()
	serveDiscovery(mux)
	srv := httptest.NewServer(mux)
	t.Cleanup(srv.Close)

	cfg := &rest.Config{Host: srv.URL}
	cs, err := kubernetes.NewForConfig(cfg)
	require.NoError(t, err)
	return cs, cfg
}

func TestApplyYAML_PropagatesRejectedDaemonSetUpdate(t *testing.T) {
	mux := http.NewServeMux()
	mux.HandleFunc("/apis/apps/v1/namespaces/pl/daemonsets", func(w http.ResponseWriter, r *http.Request) {
		require.Equal(t, http.MethodPost, r.Method)
		writeK8sStatus(w, http.StatusConflict, metav1.StatusReasonAlreadyExists, `daemonsets.apps "vizier-pem" already exists`)
	})
	mux.HandleFunc("/apis/apps/v1/namespaces/pl/daemonsets/vizier-pem", func(w http.ResponseWriter, r *http.Request) {
		switch r.Method {
		case http.MethodGet:
			writeJSON(w, http.StatusOK, map[string]interface{}{
				"apiVersion": "apps/v1",
				"kind":       "DaemonSet",
				"metadata": map[string]interface{}{
					"name":            "vizier-pem",
					"namespace":       "pl",
					"resourceVersion": "42",
				},
			})
		case http.MethodPut:
			var body map[string]interface{}
			require.NoError(t, json.NewDecoder(r.Body).Decode(&body))
			meta, _ := body["metadata"].(map[string]interface{})
			assert.Equal(t, "42", meta["resourceVersion"])
			writeK8sStatus(w, http.StatusUnprocessableEntity, metav1.StatusReasonInvalid,
				`DaemonSet.apps "vizier-pem" is invalid: spec.template.spec.containers[0].livenessProbe: Required value: must specify a handler type`)
		default:
			t.Fatalf("unexpected method %s", r.Method)
		}
	})

	cs, cfg := newFakeK8sClient(t, mux)
	yamlDoc := `
apiVersion: apps/v1
kind: DaemonSet
metadata:
  name: vizier-pem
  namespace: pl
spec: {}
`
	err := k8s.ApplyYAML(cs, cfg, "pl", strings.NewReader(yamlDoc), true)
	require.Error(t, err)
	assert.True(t, k8serrors.IsInvalid(err), "expected IsInvalid error, got: %v", err)
	assert.Contains(t, err.Error(), `failed to update daemonsets "vizier-pem"`)
}

func TestApplyYAML_ServiceUpdatePreservesClusterIPAndResourceVersion(t *testing.T) {
	var putCalled atomic.Bool
	mux := http.NewServeMux()
	mux.HandleFunc("/api/v1/namespaces/pl/services", func(w http.ResponseWriter, r *http.Request) {
		require.Equal(t, http.MethodPost, r.Method)
		writeK8sStatus(w, http.StatusConflict, metav1.StatusReasonAlreadyExists, `services "vizier-query-broker" already exists`)
	})
	mux.HandleFunc("/api/v1/namespaces/pl/services/vizier-query-broker", func(w http.ResponseWriter, r *http.Request) {
		switch r.Method {
		case http.MethodGet:
			writeJSON(w, http.StatusOK, map[string]interface{}{
				"apiVersion": "v1",
				"kind":       "Service",
				"metadata": map[string]interface{}{
					"name":            "vizier-query-broker",
					"namespace":       "pl",
					"resourceVersion": "77",
				},
				"spec": map[string]interface{}{
					"clusterIP":  "10.43.0.15",
					"clusterIPs": []string{"10.43.0.15"},
				},
			})
		case http.MethodPut:
			putCalled.Store(true)
			var body map[string]interface{}
			require.NoError(t, json.NewDecoder(r.Body).Decode(&body))
			meta, _ := body["metadata"].(map[string]interface{})
			spec, _ := body["spec"].(map[string]interface{})
			assert.Equal(t, "77", meta["resourceVersion"])
			assert.Equal(t, "10.43.0.15", spec["clusterIP"])
			assert.Equal(t, []interface{}{"10.43.0.15"}, spec["clusterIPs"])
			writeJSON(w, http.StatusOK, body)
		default:
			t.Fatalf("unexpected method %s", r.Method)
		}
	})

	cs, cfg := newFakeK8sClient(t, mux)
	yamlDoc := `
apiVersion: v1
kind: Service
metadata:
  name: vizier-query-broker
  namespace: pl
spec:
  clusterIP: ""
  ports:
    - port: 50300
`
	err := k8s.ApplyYAML(cs, cfg, "pl", strings.NewReader(yamlDoc), true)
	require.NoError(t, err)
	assert.True(t, putCalled.Load())
}

func TestApplyYAML_SkipsImmutableResourcesOnAlreadyExists(t *testing.T) {
	var putCalled atomic.Bool
	mux := http.NewServeMux()
	mux.HandleFunc("/api/v1/namespaces/pl/persistentvolumeclaims", func(w http.ResponseWriter, r *http.Request) {
		require.Equal(t, http.MethodPost, r.Method)
		writeK8sStatus(w, http.StatusConflict, metav1.StatusReasonAlreadyExists, `persistentvolumeclaims "pl-data" already exists`)
	})
	mux.HandleFunc("/api/v1/namespaces/pl/persistentvolumeclaims/pl-data", func(w http.ResponseWriter, r *http.Request) {
		if r.Method == http.MethodPut {
			putCalled.Store(true)
		}
		t.Fatalf("unexpected call %s %s", r.Method, r.URL.Path)
	})
	mux.HandleFunc("/apis/batch/v1/namespaces/pl/jobs", func(w http.ResponseWriter, r *http.Request) {
		require.Equal(t, http.MethodPost, r.Method)
		writeK8sStatus(w, http.StatusConflict, metav1.StatusReasonAlreadyExists, `jobs.batch "pl-init" already exists`)
	})
	mux.HandleFunc("/apis/batch/v1/namespaces/pl/jobs/pl-init", func(w http.ResponseWriter, r *http.Request) {
		if r.Method == http.MethodPut {
			putCalled.Store(true)
		}
		t.Fatalf("unexpected call %s %s", r.Method, r.URL.Path)
	})

	cs, cfg := newFakeK8sClient(t, mux)
	yamlDoc := `
apiVersion: v1
kind: PersistentVolumeClaim
metadata:
  name: pl-data
  namespace: pl
spec: {}
---
apiVersion: batch/v1
kind: Job
metadata:
  name: pl-init
  namespace: pl
spec: {}
`
	err := k8s.ApplyYAML(cs, cfg, "pl", strings.NewReader(yamlDoc), true)
	require.NoError(t, err)
	assert.False(t, putCalled.Load())
}

func TestApplyYAML_RetriesOnConflict(t *testing.T) {
	var getCount atomic.Int32
	var putCount atomic.Int32
	mux := http.NewServeMux()
	mux.HandleFunc("/apis/apps/v1/namespaces/pl/daemonsets", func(w http.ResponseWriter, r *http.Request) {
		require.Equal(t, http.MethodPost, r.Method)
		writeK8sStatus(w, http.StatusConflict, metav1.StatusReasonAlreadyExists, `daemonsets.apps "vizier-pem" already exists`)
	})
	mux.HandleFunc("/apis/apps/v1/namespaces/pl/daemonsets/vizier-pem", func(w http.ResponseWriter, r *http.Request) {
		switch r.Method {
		case http.MethodGet:
			rv := "10"
			if getCount.Add(1) > 1 {
				rv = "11"
			}
			writeJSON(w, http.StatusOK, map[string]interface{}{
				"apiVersion": "apps/v1",
				"kind":       "DaemonSet",
				"metadata": map[string]interface{}{
					"name":            "vizier-pem",
					"namespace":       "pl",
					"resourceVersion": rv,
				},
			})
		case http.MethodPut:
			var body map[string]interface{}
			require.NoError(t, json.NewDecoder(r.Body).Decode(&body))
			meta, _ := body["metadata"].(map[string]interface{})
			if putCount.Add(1) == 1 {
				assert.Equal(t, "10", meta["resourceVersion"])
				writeK8sStatus(w, http.StatusConflict, metav1.StatusReasonConflict, "the object has been modified; please apply your changes to the latest version and try again")
				return
			}
			assert.Equal(t, "11", meta["resourceVersion"])
			writeJSON(w, http.StatusOK, body)
		default:
			t.Fatalf("unexpected method %s", r.Method)
		}
	})

	cs, cfg := newFakeK8sClient(t, mux)
	yamlDoc := `
apiVersion: apps/v1
kind: DaemonSet
metadata:
  name: vizier-pem
  namespace: pl
spec: {}
`
	err := k8s.ApplyYAML(cs, cfg, "pl", strings.NewReader(yamlDoc), true)
	require.NoError(t, err)
	assert.Equal(t, int32(2), getCount.Load())
	assert.Equal(t, int32(2), putCount.Load())
}

func TestApplyYAML_DoesNotMutateCallerRestConfig(t *testing.T) {
	mux := http.NewServeMux()
	mux.HandleFunc("/apis/apps/v1/namespaces/pl/daemonsets", func(w http.ResponseWriter, r *http.Request) {
		require.Equal(t, http.MethodPost, r.Method)
		writeJSON(w, http.StatusCreated, map[string]interface{}{
			"apiVersion": "apps/v1",
			"kind":       "DaemonSet",
			"metadata": map[string]interface{}{
				"name":      "vizier-pem",
				"namespace": "pl",
			},
		})
	})

	cs, cfg := newFakeK8sClient(t, mux)
	assert.Nil(t, cfg.GroupVersion)

	yamlDoc := `
apiVersion: apps/v1
kind: DaemonSet
metadata:
  name: vizier-pem
  namespace: pl
spec: {}
`
	err := k8s.ApplyYAML(cs, cfg, "pl", strings.NewReader(yamlDoc), true)
	require.NoError(t, err)
	assert.Nil(t, cfg.GroupVersion, "caller rest.Config GroupVersion must not be mutated")
}

func TestApplyYAML_RejectedMiddleObjectStillUpdatesSubsequentObjects(t *testing.T) {
	var cmPutCalled atomic.Bool
	var dsPutCalled atomic.Bool
	var deployPutCalled atomic.Bool

	mux := http.NewServeMux()
	mux.HandleFunc("/api/v1/namespaces/pl/configmaps", func(w http.ResponseWriter, r *http.Request) {
		require.Equal(t, http.MethodPost, r.Method)
		writeK8sStatus(w, http.StatusConflict, metav1.StatusReasonAlreadyExists, `configmaps "cm-before" already exists`)
	})
	mux.HandleFunc("/api/v1/namespaces/pl/configmaps/cm-before", func(w http.ResponseWriter, r *http.Request) {
		switch r.Method {
		case http.MethodGet:
			writeJSON(w, http.StatusOK, map[string]interface{}{
				"apiVersion": "v1",
				"kind":       "ConfigMap",
				"metadata":   map[string]interface{}{"name": "cm-before", "namespace": "pl", "resourceVersion": "1"},
			})
		case http.MethodPut:
			cmPutCalled.Store(true)
			var body map[string]interface{}
			require.NoError(t, json.NewDecoder(r.Body).Decode(&body))
			writeJSON(w, http.StatusOK, body)
		default:
			t.Fatalf("unexpected method %s", r.Method)
		}
	})
	mux.HandleFunc("/apis/apps/v1/namespaces/pl/daemonsets", func(w http.ResponseWriter, r *http.Request) {
		require.Equal(t, http.MethodPost, r.Method)
		writeK8sStatus(w, http.StatusConflict, metav1.StatusReasonAlreadyExists, `daemonsets.apps "vizier-pem" already exists`)
	})
	mux.HandleFunc("/apis/apps/v1/namespaces/pl/daemonsets/vizier-pem", func(w http.ResponseWriter, r *http.Request) {
		switch r.Method {
		case http.MethodGet:
			writeJSON(w, http.StatusOK, map[string]interface{}{
				"apiVersion": "apps/v1",
				"kind":       "DaemonSet",
				"metadata":   map[string]interface{}{"name": "vizier-pem", "namespace": "pl", "resourceVersion": "2"},
			})
		case http.MethodPut:
			dsPutCalled.Store(true)
			writeK8sStatus(w, http.StatusUnprocessableEntity, metav1.StatusReasonInvalid, `DaemonSet.apps "vizier-pem" is invalid`)
		default:
			t.Fatalf("unexpected method %s", r.Method)
		}
	})
	mux.HandleFunc("/apis/apps/v1/namespaces/pl/deployments", func(w http.ResponseWriter, r *http.Request) {
		require.Equal(t, http.MethodPost, r.Method)
		writeK8sStatus(w, http.StatusConflict, metav1.StatusReasonAlreadyExists, `deployments.apps "kelvin" already exists`)
	})
	mux.HandleFunc("/apis/apps/v1/namespaces/pl/deployments/kelvin", func(w http.ResponseWriter, r *http.Request) {
		switch r.Method {
		case http.MethodGet:
			writeJSON(w, http.StatusOK, map[string]interface{}{
				"apiVersion": "apps/v1",
				"kind":       "Deployment",
				"metadata":   map[string]interface{}{"name": "kelvin", "namespace": "pl", "resourceVersion": "3"},
			})
		case http.MethodPut:
			deployPutCalled.Store(true)
			var body map[string]interface{}
			require.NoError(t, json.NewDecoder(r.Body).Decode(&body))
			writeJSON(w, http.StatusOK, body)
		default:
			t.Fatalf("unexpected method %s", r.Method)
		}
	})

	cs, cfg := newFakeK8sClient(t, mux)
	yamlDoc := `
apiVersion: v1
kind: ConfigMap
metadata:
  name: cm-before
  namespace: pl
data:
  k: v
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
`
	err := k8s.ApplyYAML(cs, cfg, "pl", strings.NewReader(yamlDoc), true)
	assert.True(t, cmPutCalled.Load(), "expected PUT on ConfigMap/cm-before")
	assert.True(t, dsPutCalled.Load(), "expected PUT on DaemonSet/vizier-pem")
	assert.True(t, deployPutCalled.Load(), "expected PUT on Deployment/kelvin after rejected middle object")
	require.Error(t, err)
	assert.Contains(t, err.Error(), `daemonsets "vizier-pem"`)
	assert.True(t, k8serrors.IsInvalid(err), "expected IsInvalid error, got: %v", err)
	assert.True(t, k8s.AllInvalidErrors(err), "expected AllInvalidErrors to be true, got: %v", err)
}

func TestAllInvalidErrors_MixedInvalidAndTransientReturnsFalse(t *testing.T) {
	invalidErr1 := k8serrors.NewInvalid(schema.GroupKind{Group: "apps", Kind: "DaemonSet"}, "vizier-pem", nil)
	invalidErr2 := k8serrors.NewInvalid(schema.GroupKind{Group: "apps", Kind: "Deployment"}, "kelvin", nil)
	unavailableErr := k8serrors.NewServiceUnavailable("apiserver busy")

	assert.False(t, k8s.AllInvalidErrors(nil))
	assert.False(t, k8s.AllInvalidErrors(unavailableErr))
	assert.False(t, k8s.AllInvalidErrors(errors.Join(invalidErr1, unavailableErr)))
	assert.True(t, k8s.AllInvalidErrors(invalidErr1))
	assert.True(t, k8s.AllInvalidErrors(errors.Join(invalidErr1, invalidErr2)))
	assert.True(t, k8s.AllInvalidErrors(errors.Join(k8serrors.NewInvalid(schema.GroupKind{Group: "apps", Kind: "DaemonSet"}, "a", nil), invalidErr2)))
}

func TestApplyYAML_StatefulSetVolumeClaimTemplatesDiffOnlySkipsWithWarning(t *testing.T) {
	var putCalled atomic.Bool
	mux := http.NewServeMux()
	mux.HandleFunc("/apis/apps/v1/namespaces/pl/statefulsets", func(w http.ResponseWriter, r *http.Request) {
		require.Equal(t, http.MethodPost, r.Method)
		writeK8sStatus(w, http.StatusConflict, metav1.StatusReasonAlreadyExists, `statefulsets.apps "pl-etcd" already exists`)
	})
	mux.HandleFunc("/apis/apps/v1/namespaces/pl/statefulsets/pl-etcd", func(w http.ResponseWriter, r *http.Request) {
		switch r.Method {
		case http.MethodGet:
			writeJSON(w, http.StatusOK, map[string]interface{}{
				"apiVersion": "apps/v1",
				"kind":       "StatefulSet",
				"metadata":   map[string]interface{}{"name": "pl-etcd", "namespace": "pl", "resourceVersion": "5"},
				"spec": map[string]interface{}{
					"serviceName": "pl-etcd",
					"template": map[string]interface{}{
						"spec": map[string]interface{}{
							"dnsPolicy": "ClusterFirst",
							"containers": []interface{}{
								map[string]interface{}{"name": "etcd", "image": "etcd:v3.5"},
							},
						},
					},
					"volumeClaimTemplates": []interface{}{
						map[string]interface{}{
							"metadata": map[string]interface{}{"name": "data"},
							"spec": map[string]interface{}{
								"volumeMode": "Filesystem",
								"resources": map[string]interface{}{
									"requests": map[string]interface{}{"storage": "10Gi"},
								},
							},
						},
					},
				},
			})
		case http.MethodPut:
			putCalled.Store(true)
			writeK8sStatus(w, http.StatusUnprocessableEntity, metav1.StatusReasonInvalid, "volumeClaimTemplates is immutable")
		default:
			t.Fatalf("unexpected method %s", r.Method)
		}
	})

	cs, cfg := newFakeK8sClient(t, mux)
	yamlDoc := `
apiVersion: apps/v1
kind: StatefulSet
metadata:
  name: pl-etcd
  namespace: pl
spec:
  serviceName: pl-etcd
  template:
    spec:
      containers:
        - name: etcd
          image: etcd:v3.5
  volumeClaimTemplates:
    - metadata:
        name: data
      spec:
        resources:
          requests:
            storage: 20Gi
`
	err := k8s.ApplyYAML(cs, cfg, "pl", strings.NewReader(yamlDoc), true)
	require.NoError(t, err)
	assert.False(t, putCalled.Load(), "PUT must not be called when only immutable volumeClaimTemplates differ")
}

func TestApplyYAML_StatefulSetVolumeClaimTemplatesAndImageDiffReturnsInvalid(t *testing.T) {
	var putCalled atomic.Bool
	mux := http.NewServeMux()
	mux.HandleFunc("/apis/apps/v1/namespaces/pl/statefulsets", func(w http.ResponseWriter, r *http.Request) {
		require.Equal(t, http.MethodPost, r.Method)
		writeK8sStatus(w, http.StatusConflict, metav1.StatusReasonAlreadyExists, `statefulsets.apps "pl-etcd" already exists`)
	})
	mux.HandleFunc("/apis/apps/v1/namespaces/pl/statefulsets/pl-etcd", func(w http.ResponseWriter, r *http.Request) {
		switch r.Method {
		case http.MethodGet:
			writeJSON(w, http.StatusOK, map[string]interface{}{
				"apiVersion": "apps/v1",
				"kind":       "StatefulSet",
				"metadata":   map[string]interface{}{"name": "pl-etcd", "namespace": "pl", "resourceVersion": "5"},
				"spec": map[string]interface{}{
					"serviceName": "pl-etcd",
					"template": map[string]interface{}{
						"spec": map[string]interface{}{
							"dnsPolicy": "ClusterFirst",
							"containers": []interface{}{
								map[string]interface{}{"name": "etcd", "image": "etcd:v3.5"},
							},
						},
					},
					"volumeClaimTemplates": []interface{}{
						map[string]interface{}{
							"metadata": map[string]interface{}{"name": "data"},
							"spec": map[string]interface{}{
								"volumeMode": "Filesystem",
								"resources": map[string]interface{}{
									"requests": map[string]interface{}{"storage": "10Gi"},
								},
							},
						},
					},
				},
			})
		case http.MethodPut:
			putCalled.Store(true)
			writeK8sStatus(w, http.StatusUnprocessableEntity, metav1.StatusReasonInvalid, `StatefulSet.apps "pl-etcd" is invalid: spec: Forbidden: updates to statefulset spec for fields other than ...`)
		default:
			t.Fatalf("unexpected method %s", r.Method)
		}
	})

	cs, cfg := newFakeK8sClient(t, mux)
	yamlDoc := `
apiVersion: apps/v1
kind: StatefulSet
metadata:
  name: pl-etcd
  namespace: pl
spec:
  serviceName: pl-etcd
  template:
    spec:
      containers:
        - name: etcd
          image: etcd:v3.6
  volumeClaimTemplates:
    - metadata:
        name: data
      spec:
        resources:
          requests:
            storage: 20Gi
`
	err := k8s.ApplyYAML(cs, cfg, "pl", strings.NewReader(yamlDoc), true)
	assert.True(t, putCalled.Load(), "PUT must be called when mutable image also differs alongside immutable volumeClaimTemplates")
	require.Error(t, err)
	assert.True(t, k8serrors.IsInvalid(err), "expected IsInvalid error, got: %v", err)
}

func TestApplyResources_UpdateWithTypedSliceDoesNotPanic(t *testing.T) {
	var putCalled atomic.Bool
	mux := http.NewServeMux()
	mux.HandleFunc("/apis/apps/v1/namespaces/pl/daemonsets", func(w http.ResponseWriter, r *http.Request) {
		require.Equal(t, http.MethodPost, r.Method)
		writeK8sStatus(w, http.StatusConflict, metav1.StatusReasonAlreadyExists, `daemonsets.apps "vizier-pem" already exists`)
	})
	mux.HandleFunc("/apis/apps/v1/namespaces/pl/daemonsets/vizier-pem", func(w http.ResponseWriter, r *http.Request) {
		switch r.Method {
		case http.MethodGet:
			writeJSON(w, http.StatusOK, map[string]interface{}{
				"apiVersion": "apps/v1",
				"kind":       "DaemonSet",
				"metadata": map[string]interface{}{
					"name":            "vizier-pem",
					"namespace":       "pl",
					"resourceVersion": "9",
				},
			})
		case http.MethodPut:
			putCalled.Store(true)
			var body map[string]interface{}
			require.NoError(t, json.NewDecoder(r.Body).Decode(&body))
			meta, _ := body["metadata"].(map[string]interface{})
			assert.Equal(t, "9", meta["resourceVersion"])
			writeJSON(w, http.StatusOK, body)
		default:
			t.Fatalf("unexpected method %s", r.Method)
		}
	})

	cs, cfg := newFakeK8sClient(t, mux)
	yamlDoc := `
apiVersion: apps/v1
kind: DaemonSet
metadata:
  name: vizier-pem
  namespace: pl
spec:
  template:
    spec:
      containers:
        - name: pem
          image: pem:test
`
	resources, err := k8s.GetResourcesFromYAML(strings.NewReader(yamlDoc))
	require.NoError(t, err)
	require.Len(t, resources, 1)

	// Inject a typed []corev1.Toleration slice that panics unstructured.DeepCopy.
	tolerationSeconds := int64(60)
	spec := resources[0].Object.Object["spec"].(map[string]interface{})
	tmpl := spec["template"].(map[string]interface{})
	podSpec := tmpl["spec"].(map[string]interface{})
	podSpec["tolerations"] = []corev1.Toleration{
		{
			Key:               "dedicated",
			Operator:          corev1.TolerationOpEqual,
			Value:             "pixie",
			Effect:            corev1.TaintEffectNoSchedule,
			TolerationSeconds: &tolerationSeconds,
		},
	}

	require.NotPanics(t, func() {
		err = k8s.ApplyResources(cs, cfg, resources, "pl", nil, true)
	})
	require.NoError(t, err)
	assert.True(t, putCalled.Load())
}
