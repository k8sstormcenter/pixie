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

package services

import (
	"context"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"net/url"
	"sync"
	"testing"
	"time"

	"github.com/sercand/kuberesolver/v6"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	"google.golang.org/grpc/resolver"
	"google.golang.org/grpc/serviceconfig"
	"k8s.io/client-go/rest"
)

type testClientConn struct {
	mu     sync.Mutex
	states []resolver.State
	ch     chan resolver.State
}

func newTestClientConn() *testClientConn {
	return &testClientConn{
		ch: make(chan resolver.State, 8),
	}
}

func (t *testClientConn) UpdateState(s resolver.State) error {
	t.mu.Lock()
	t.states = append(t.states, s)
	t.mu.Unlock()
	select {
	case t.ch <- s:
	default:
	}
	return nil
}

func (t *testClientConn) ReportError(error)             {}
func (t *testClientConn) NewAddress([]resolver.Address) {}
func (t *testClientConn) NewServiceConfig(string)       {}
func (t *testClientConn) ParseServiceConfig(string) *serviceconfig.ParseResult {
	return nil
}

func mustResolverTarget(t *testing.T, raw string) resolver.Target {
	t.Helper()
	u, err := url.Parse(raw)
	require.NoError(t, err)
	return resolver.Target{URL: *u}
}

func TestCompatK8sClient_EndpointSlicePrimary(t *testing.T) {
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		assert.Equal(t, "/apis/discovery.k8s.io/v1/watch/namespaces/plc/endpointslices", r.URL.Path)
		assert.Equal(t, "kubernetes.io/service-name=vzmgr-service", r.URL.Query().Get("labelSelector"))
		ready := true
		ev := kuberesolver.Event{
			Type: kuberesolver.Added,
			Object: kuberesolver.EndpointSlice{
				Endpoints: []kuberesolver.Endpoint{
					{
						Addresses:  []string{"10.42.0.15"},
						Conditions: kuberesolver.EndpointConditions{Ready: &ready},
					},
				},
				Ports: []kuberesolver.EndpointPort{{Name: "tcp-grpc", Port: 51800}},
			},
		}
		require.NoError(t, json.NewEncoder(w).Encode(ev))
	}))
	defer srv.Close()

	cl, err := newCompatK8sClientFromRESTConfig(&rest.Config{Host: srv.URL})
	require.NoError(t, err)

	cc := newTestClientConn()
	b := kuberesolver.NewBuilder(cl, "kubernetes")
	res, err := b.Build(mustResolverTarget(t, "kubernetes:///vzmgr-service.plc:51800"), cc, resolver.BuildOptions{})
	require.NoError(t, err)
	defer res.Close()

	select {
	case st := <-cc.ch:
		require.Len(t, st.Addresses, 1)
		assert.Equal(t, "10.42.0.15:51800", st.Addresses[0].Addr)
		assert.Equal(t, "vzmgr-service.plc", st.Addresses[0].ServerName)
	case <-time.After(3 * time.Second):
		t.Fatal("timed out waiting for EndpointSlice resolver state update")
	}
}

func TestCompatK8sClient_FallbackOn403WatchAndEmptySubsets(t *testing.T) {
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		switch r.URL.Path {
		case "/apis/discovery.k8s.io/v1/watch/namespaces/plc/endpointslices":
			w.WriteHeader(http.StatusForbidden)
			_, _ = w.Write([]byte(`{"kind":"Status","code":403}`))
		case "/api/v1/watch/namespaces/plc/endpoints":
			assert.Equal(t, "metadata.name=artifact-tracker-service", r.URL.Query().Get("fieldSelector"))
			assert.Empty(t, r.URL.Query().Get("allowWatchBookmarks"))
			enc := json.NewEncoder(w)
			// 1) Cold-boot empty subsets event (must NOT panic even for portless target).
			require.NoError(t, enc.Encode(map[string]any{
				"type":   "ADDED",
				"object": map[string]any{"subsets": []any{}},
			}))
			// 2) Bookmark event should be ignored safely without breaking the watch stream.
			require.NoError(t, enc.Encode(map[string]any{
				"type":   "BOOKMARK",
				"object": map[string]any{},
			}))
			// 3) Ready endpoint arrives.
			require.NoError(t, enc.Encode(map[string]any{
				"type": "MODIFIED",
				"object": map[string]any{
					"subsets": []any{
						map[string]any{
							"addresses": []any{map[string]any{"ip": "10.42.1.22"}},
							"ports":     []any{map[string]any{"name": "grpc", "port": 50750}},
						},
					},
				},
			}))
		default:
			t.Errorf("unexpected path: %s", r.URL.Path)
			w.WriteHeader(http.StatusNotFound)
		}
	}))
	defer srv.Close()

	cl, err := newCompatK8sClientFromRESTConfig(&rest.Config{Host: srv.URL})
	require.NoError(t, err)

	cc := newTestClientConn()
	b := kuberesolver.NewBuilder(cl, "kubernetes")
	// Omit port on purpose so makeAddresses exercises useFirstPort / e.Ports[0] on empty subsets!
	res, err := b.Build(mustResolverTarget(t, "kubernetes:///artifact-tracker-service.plc"), cc, resolver.BuildOptions{})
	require.NoError(t, err)
	defer res.Close()

	select {
	case st := <-cc.ch:
		require.Len(t, st.Addresses, 1)
		assert.Equal(t, "10.42.1.22:50750", st.Addresses[0].Addr)
		assert.Equal(t, "artifact-tracker-service.plc", st.Addresses[0].ServerName)
	case <-time.After(3 * time.Second):
		t.Fatal("timed out waiting for v1/Endpoints fallback resolver state update")
	}
}

func TestCompatK8sClient_FallbackOn403List(t *testing.T) {
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		switch r.URL.Path {
		case "/apis/discovery.k8s.io/v1/namespaces/plc/endpointslices":
			w.WriteHeader(http.StatusForbidden)
		case "/api/v1/namespaces/plc/endpoints":
			assert.Equal(t, "metadata.name=profile-service", r.URL.Query().Get("fieldSelector"))
			require.NoError(t, json.NewEncoder(w).Encode(map[string]any{
				"items": []any{
					map[string]any{
						"subsets": []any{
							map[string]any{
								"addresses": []any{map[string]any{"ip": "10.42.2.9"}},
								"ports":     []any{map[string]any{"name": "grpc", "port": 51500}},
							},
						},
					},
				},
			}))
		default:
			w.WriteHeader(http.StatusNotFound)
		}
	}))
	defer srv.Close()

	cl, err := newCompatK8sClientFromRESTConfig(&rest.Config{Host: srv.URL})
	require.NoError(t, err)

	req, err := cl.GetRequest(srv.URL + "/apis/discovery.k8s.io/v1/namespaces/plc/endpointslices?labelSelector=kubernetes.io/service-name=profile-service")
	require.NoError(t, err)
	resp, err := cl.Do(req.WithContext(context.Background()))
	require.NoError(t, err)
	defer resp.Body.Close()
	assert.Equal(t, http.StatusOK, resp.StatusCode)

	var got kuberesolver.EndpointSliceList
	require.NoError(t, json.NewDecoder(resp.Body).Decode(&got))
	require.Len(t, got.Items, 1)
	require.Len(t, got.Items[0].Endpoints, 1)
	assert.Equal(t, []string{"10.42.2.9"}, got.Items[0].Endpoints[0].Addresses)
	require.NotNil(t, got.Items[0].Endpoints[0].Conditions.Ready)
	assert.True(t, *got.Items[0].Endpoints[0].Conditions.Ready)
}

func TestLazyKubeResolverBuilder_OutsideCluster(t *testing.T) {
	t.Setenv("KUBERNETES_SERVICE_HOST", "")
	t.Setenv("KUBERNETES_SERVICE_PORT", "")

	b := &lazyKubeResolverBuilder{schema: "kubernetes"}
	assert.Equal(t, "kubernetes", b.Scheme())

	_, err := b.Build(mustResolverTarget(t, "kubernetes:///auth-service.plc:50100"), newTestClientConn(), resolver.BuildOptions{})
	require.Error(t, err)
}
