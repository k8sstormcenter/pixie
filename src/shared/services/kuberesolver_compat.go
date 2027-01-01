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
	"bytes"
	"context"
	"crypto/tls"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"strings"
	"sync"

	"github.com/sercand/kuberesolver/v6"
	log "github.com/sirupsen/logrus"
	"google.golang.org/grpc/resolver"
	"k8s.io/client-go/rest"
)

const (
	kubernetesResolverScheme = "kubernetes"
	serviceNameLabelPrefix   = "kubernetes.io/service-name="
	endpointSliceAPIPrefix   = "/apis/discovery.k8s.io/v1/"
)

func registerKubeResolver() {
	resolver.Register(&lazyKubeResolverBuilder{
		schema: kubernetesResolverScheme,
	})
}

type lazyKubeResolverBuilder struct {
	schema string
	mu     sync.Mutex
	inner  resolver.Builder
}

func (b *lazyKubeResolverBuilder) Scheme() string {
	return b.schema
}

func (b *lazyKubeResolverBuilder) Build(target resolver.Target, cc resolver.ClientConn, opts resolver.BuildOptions) (resolver.Resolver, error) {
	b.mu.Lock()
	inner := b.inner
	if inner == nil {
		cl, err := newInClusterCompatK8sClient()
		if err != nil {
			b.mu.Unlock()
			return nil, err
		}
		inner = kuberesolver.NewBuilder(cl, b.schema)
		b.inner = inner
	}
	b.mu.Unlock()
	return inner.Build(target, cc, opts)
}

func newInClusterCompatK8sClient() (kuberesolver.K8sClient, error) {
	cfg, err := rest.InClusterConfig()
	if err != nil {
		return nil, err
	}
	return newCompatK8sClientFromRESTConfig(cfg)
}

func newCompatK8sClientFromRESTConfig(cfg *rest.Config) (kuberesolver.K8sClient, error) {
	rt, err := rest.TransportFor(cfg)
	if err != nil {
		return nil, err
	}
	// Enforce TLS >= 1.2 if the underlying RoundTripper exposes *http.Transport.
	if tr, ok := rt.(*http.Transport); ok {
		if tr.TLSClientConfig == nil {
			tr.TLSClientConfig = &tls.Config{MinVersion: tls.VersionTLS12}
		} else if tr.TLSClientConfig.MinVersion < tls.VersionTLS12 {
			cloned := tr.Clone()
			cloned.TLSClientConfig.MinVersion = tls.VersionTLS12
			rt = cloned
		}
	}
	return &compatK8sClient{
		host:       strings.TrimRight(cfg.Host, "/"),
		httpClient: &http.Client{Transport: rt},
	}, nil
}

// compatK8sClient implements kuberesolver.K8sClient using client-go's rotating
// bearer token transport (TLS >= 1.2, zero fsnotify goroutine leaks) and falls
// back cleanly from discovery.k8s.io/v1 EndpointSlice watch/list to core/v1
// Endpoints when the cluster returns 403 Forbidden or 404 NotFound.
type compatK8sClient struct {
	host       string
	httpClient *http.Client
	warnOnce   sync.Once
}

func (c *compatK8sClient) Host() string {
	return c.host
}

func (c *compatK8sClient) GetRequest(rawURL string) (*http.Request, error) {
	if !strings.HasPrefix(rawURL, c.host) {
		rawURL = c.host + "/" + strings.TrimLeft(rawURL, "/")
	}
	return http.NewRequest(http.MethodGet, rawURL, nil)
}

func (c *compatK8sClient) Do(req *http.Request) (*http.Response, error) {
	resp, err := c.httpClient.Do(req)
	if err != nil {
		return nil, err
	}
	if resp.StatusCode != http.StatusForbidden && resp.StatusCode != http.StatusNotFound {
		return resp, nil
	}

	ns, svc, isWatch, ok := parseEndpointSliceRequest(req.URL)
	if !ok {
		return resp, nil
	}

	c.warnOnce.Do(func() {
		log.WithFields(log.Fields{
			"status":    resp.StatusCode,
			"namespace": ns,
			"service":   svc,
		}).Warn("kuberesolver EndpointSlice access denied or unavailable; falling back to core/v1 Endpoints")
	})

	if isWatch {
		fallbackResp, fbErr := c.doEndpointsWatchFallback(req.Context(), ns, svc)
		if fbErr != nil {
			return resp, nil
		}
		_ = resp.Body.Close()
		return fallbackResp, nil
	}

	fallbackResp, fbErr := c.doEndpointsListFallback(req.Context(), ns, svc)
	if fbErr != nil {
		return resp, nil
	}
	_ = resp.Body.Close()
	return fallbackResp, nil
}

func parseEndpointSliceRequest(u *url.URL) (string, string, bool, bool) {
	if u == nil || !strings.Contains(u.Path, endpointSliceAPIPrefix) {
		return "", "", false, false
	}
	idx := strings.Index(u.Path, endpointSliceAPIPrefix)
	rel := u.Path[idx+len(endpointSliceAPIPrefix):]
	parts := strings.Split(rel, "/")
	var namespace string
	var isWatch bool
	// Watch path: watch/namespaces/<ns>/endpointslices
	// List path:  namespaces/<ns>/endpointslices
	switch {
	case len(parts) == 4 && parts[0] == "watch" && parts[1] == "namespaces" && parts[3] == "endpointslices":
		namespace = parts[2]
		isWatch = true
	case len(parts) == 3 && parts[0] == "namespaces" && parts[2] == "endpointslices":
		namespace = parts[1]
		isWatch = false
	default:
		return "", "", false, false
	}

	selector := u.Query().Get("labelSelector")
	if !strings.HasPrefix(selector, serviceNameLabelPrefix) {
		return "", "", false, false
	}
	service := strings.TrimPrefix(selector, serviceNameLabelPrefix)
	if namespace == "" || service == "" {
		return "", "", false, false
	}
	return namespace, service, isWatch, true
}

func (c *compatK8sClient) doEndpointsListFallback(ctx context.Context, namespace, service string) (*http.Response, error) {
	q := url.Values{}
	q.Set("fieldSelector", "metadata.name="+service)
	epURL := fmt.Sprintf("%s/api/v1/namespaces/%s/endpoints?%s", c.host, url.PathEscape(namespace), q.Encode())

	req, err := http.NewRequestWithContext(ctx, http.MethodGet, epURL, nil)
	if err != nil {
		return nil, err
	}
	resp, err := c.httpClient.Do(req)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("endpoints list fallback returned status %d", resp.StatusCode)
	}

	var epList v1EndpointsList
	if err := json.NewDecoder(resp.Body).Decode(&epList); err != nil {
		return nil, err
	}

	out := kuberesolver.EndpointSliceList{
		Items: make([]kuberesolver.EndpointSlice, 0, len(epList.Items)),
	}
	for _, item := range epList.Items {
		out.Items = append(out.Items, endpointsToEndpointSlice(item))
	}
	buf, err := json.Marshal(out)
	if err != nil {
		return nil, err
	}
	return &http.Response{
		StatusCode: http.StatusOK,
		Header:     http.Header{"Content-Type": []string{"application/json"}},
		Body:       io.NopCloser(bytes.NewReader(buf)),
	}, nil
}

func (c *compatK8sClient) doEndpointsWatchFallback(ctx context.Context, namespace, service string) (*http.Response, error) {
	// Do NOT set allowWatchBookmarks=true: kuberesolver/v6's streamWatcher.Decode
	// only accepts ADDED, MODIFIED, DELETED, and ERROR event types.
	q := url.Values{}
	q.Set("fieldSelector", "metadata.name="+service)
	epURL := fmt.Sprintf("%s/api/v1/watch/namespaces/%s/endpoints?%s", c.host, url.PathEscape(namespace), q.Encode())

	req, err := http.NewRequestWithContext(ctx, http.MethodGet, epURL, nil)
	if err != nil {
		return nil, err
	}
	resp, err := c.httpClient.Do(req)
	if err != nil {
		return nil, err
	}
	if resp.StatusCode != http.StatusOK {
		_ = resp.Body.Close()
		return nil, fmt.Errorf("endpoints watch fallback returned status %d", resp.StatusCode)
	}

	pr, pw := io.Pipe()
	go translateEndpointsWatchStream(resp.Body, pw)

	return &http.Response{
		StatusCode: http.StatusOK,
		Header:     http.Header{"Content-Type": []string{"application/json"}},
		Body:       pr,
	}, nil
}

func translateEndpointsWatchStream(src io.ReadCloser, dst *io.PipeWriter) {
	defer src.Close()
	dec := json.NewDecoder(src)
	enc := json.NewEncoder(dst)
	for {
		var raw struct {
			Type   kuberesolver.EventType `json:"type"`
			Object json.RawMessage        `json:"object"`
		}
		if err := dec.Decode(&raw); err != nil {
			if err == io.EOF {
				_ = dst.Close()
			} else {
				_ = dst.CloseWithError(err)
			}
			return
		}
		switch raw.Type {
		case kuberesolver.Added, kuberesolver.Modified, kuberesolver.Deleted:
			var ep v1Endpoints
			if err := json.Unmarshal(raw.Object, &ep); err != nil {
				_ = dst.CloseWithError(err)
				return
			}
			ev := kuberesolver.Event{
				Type:   raw.Type,
				Object: endpointsToEndpointSlice(ep),
			}
			if err := enc.Encode(ev); err != nil {
				_ = dst.CloseWithError(err)
				return
			}
		case kuberesolver.Error:
			ev := kuberesolver.Event{
				Type:   kuberesolver.Error,
				Object: endpointsToEndpointSlice(v1Endpoints{}),
			}
			_ = enc.Encode(ev)
			_ = dst.Close()
			return
		default:
			// Ignore unsupported event types (e.g. BOOKMARK) without tearing down the stream.
		}
	}
}

type v1EndpointsList struct {
	Items []v1Endpoints `json:"items"`
}

type v1Endpoints struct {
	Subsets []v1EndpointSubset `json:"subsets"`
}

type v1EndpointSubset struct {
	Addresses []v1EndpointAddress `json:"addresses"`
	Ports     []v1EndpointPort    `json:"ports"`
}

type v1EndpointAddress struct {
	IP string `json:"ip"`
}

type v1EndpointPort struct {
	Name string `json:"name"`
	Port int    `json:"port"`
}

func endpointsToEndpointSlice(ep v1Endpoints) kuberesolver.EndpointSlice {
	ready := true
	var endpoints []kuberesolver.Endpoint
	var ports []kuberesolver.EndpointPort
	type portKey struct {
		name string
		port int
	}
	seenPorts := make(map[portKey]struct{})

	for _, sub := range ep.Subsets {
		for _, p := range sub.Ports {
			k := portKey{name: p.Name, port: p.Port}
			if _, exists := seenPorts[k]; !exists {
				seenPorts[k] = struct{}{}
				ports = append(ports, kuberesolver.EndpointPort{
					Name: p.Name,
					Port: p.Port,
				})
			}
		}
		for _, addr := range sub.Addresses {
			if addr.IP == "" {
				continue
			}
			endpoints = append(endpoints, kuberesolver.Endpoint{
				Addresses: []string{addr.IP},
				Conditions: kuberesolver.EndpointConditions{
					Ready: &ready,
				},
			})
		}
	}

	// Guard against kuberesolver/v6 builder.go indexing e.Ports[0] before iterating
	// e.Endpoints when a target omits an explicit port and Subsets is empty at cold boot.
	if len(ports) == 0 {
		ports = []kuberesolver.EndpointPort{{Port: 0}}
	}

	return kuberesolver.EndpointSlice{
		Endpoints: endpoints,
		Ports:     ports,
	}
}
