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

package metrics

import (
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/pem"
	"math/big"
	"testing"
	"time"

	"github.com/gogo/protobuf/proto"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	"golang.org/x/sync/errgroup"

	"px.dev/pixie/src/e2e_test/perf_tool/experimentpb"
)

func TestParseNATSMetricsMessage(t *testing.T) {
	promText := `# HELP proc_fork_events_lost Count of lost process creation events
# TYPE proc_fork_events_lost counter
proc_fork_events_lost 12 1766000000000
# HELP proc_exit_events_lost Count of lost process exit events
# TYPE proc_exit_events_lost counter
proc_exit_events_lost 4 1766000000000
# HELP cgroup_events_lost Count of lost cgroup events
# TYPE cgroup_events_lost counter
cgroup_events_lost 0 1766000000000
# HELP proc_exit_cgroup_throttled Throttled proc exit events per cgroup
# TYPE proc_exit_cgroup_throttled counter
proc_exit_cgroup_throttled{cgroup="/kubepods/burstable/pod123"} 87 1766000000000
# HELP proc_fork_cgroup_throttled Throttled proc fork events per cgroup
# TYPE proc_fork_cgroup_throttled counter
proc_fork_cgroup_throttled{cgroup="/kubepods/burstable/pod123"} 91 1766000000000
# HELP table_batches_expired Total batches expired from the table in the table's lifetime
# TYPE table_batches_expired counter
table_batches_expired{name="proc_exit_events"} 34 1766000000000
table_batches_expired{name="http_events"} 2 1766000000000
# HELP unrelated_metric Ignored metric not in MetricNames
# TYPE unrelated_metric gauge
unrelated_metric 999 1766000000000
`
	msg := &natsMetricsMessage{
		PromMetricsText: promText,
		PodName:         "vizier-pem-xyz99",
	}
	raw, err := proto.Marshal(msg)
	require.NoError(t, err)

	metricNames := map[string]string{
		"proc_fork_events_lost":      "proc_fork_events_lost",
		"proc_exit_events_lost":      "proc_exit_events_lost",
		"cgroup_events_lost":         "cgroup_events_lost",
		"proc_exit_cgroup_throttled": "proc_exit_cgroup_throttled",
		"proc_fork_cgroup_throttled": "proc_fork_cgroup_throttled",
		"table_batches_expired":      "pem_prom_table_batches_expired",
	}

	fallbackTS := time.Date(2026, 12, 18, 12, 0, 0, 0, time.UTC)
	rows, err := parseNATSMetricsMessage(raw, metricNames, fallbackTS)
	require.NoError(t, err)
	require.Len(t, rows, 7)

	expectedTS := time.Unix(0, 1766000000000*int64(time.Millisecond)).UTC()
	byKey := make(map[string]*ResultRow, len(rows))
	for _, r := range rows {
		assert.Equal(t, expectedTS, r.Timestamp)
		assert.Equal(t, "vizier-pem-xyz99", r.Tags["pod"])
		key := r.Name + "|" + r.Tags["cgroup"] + "|" + r.Tags["name"]
		byKey[key] = r
	}

	require.Contains(t, byKey, "proc_fork_events_lost||")
	assert.Equal(t, 12.0, byKey["proc_fork_events_lost||"].Value)

	require.Contains(t, byKey, "proc_exit_events_lost||")
	assert.Equal(t, 4.0, byKey["proc_exit_events_lost||"].Value)

	require.Contains(t, byKey, "cgroup_events_lost||")
	assert.Equal(t, 0.0, byKey["cgroup_events_lost||"].Value)

	require.Contains(t, byKey, "proc_exit_cgroup_throttled|/kubepods/burstable/pod123|")
	assert.Equal(t, 87.0, byKey["proc_exit_cgroup_throttled|/kubepods/burstable/pod123|"].Value)

	require.Contains(t, byKey, "proc_fork_cgroup_throttled|/kubepods/burstable/pod123|")
	assert.Equal(t, 91.0, byKey["proc_fork_cgroup_throttled|/kubepods/burstable/pod123|"].Value)

	require.Contains(t, byKey, "pem_prom_table_batches_expired||proc_exit_events")
	assert.Equal(t, 34.0, byKey["pem_prom_table_batches_expired||proc_exit_events"].Value)

	require.Contains(t, byKey, "pem_prom_table_batches_expired||http_events")
	assert.Equal(t, 2.0, byKey["pem_prom_table_batches_expired||http_events"].Value)
}

func TestBuildNATSTLSConfig(t *testing.T) {
	priv, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	require.NoError(t, err)

	tmpl := &x509.Certificate{
		SerialNumber:          big.NewInt(1),
		Subject:               pkix.Name{CommonName: "pl-nats"},
		NotBefore:             time.Now().Add(-time.Hour),
		NotAfter:              time.Now().Add(time.Hour),
		IsCA:                  true,
		KeyUsage:              x509.KeyUsageCertSign | x509.KeyUsageDigitalSignature,
		BasicConstraintsValid: true,
		DNSNames:              []string{"pl-nats", "localhost"},
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, tmpl, &priv.PublicKey, priv)
	require.NoError(t, err)
	certPEM := pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der})
	keyDER, err := x509.MarshalECPrivateKey(priv)
	require.NoError(t, err)
	keyPEM := pem.EncodeToMemory(&pem.Block{Type: "EC PRIVATE KEY", Bytes: keyDER})

	tlsCfg, err := buildNATSTLSConfig(map[string][]byte{
		"ca.crt":     certPEM,
		"client.crt": certPEM,
		"client.key": keyPEM,
	})
	require.NoError(t, err)
	assert.Equal(t, "pl-nats", tlsCfg.ServerName)
	assert.Len(t, tlsCfg.Certificates, 1)
	assert.NotNil(t, tlsCfg.RootCAs)

	_, err = buildNATSTLSConfig(map[string][]byte{"ca.crt": certPEM})
	require.Error(t, err)
}

func TestPEMNATSMetricsRecorderGracefulRetryOnMissingCluster(t *testing.T) {
	eg := &errgroup.Group{}
	resultCh := make(chan *ResultRow, 8)
	rec := &prometheusRecorderImpl{
		spec: &experimentpb.PrometheusScrapeSpec{
			Name:            pemNATSMetricsRecorderName,
			Namespace:       "pl",
			MatchLabelKey:   "name",
			MatchLabelValue: "pl-nats",
			Port:            4222,
		},
		eg:       eg,
		resultCh: resultCh,
	}

	require.NoError(t, rec.Start(context.Background()))
	rec.Close()
	require.NoError(t, eg.Wait())
}

func TestParseNATSMetricsDirectQueryBrokerAndBPFTraceMetrics(t *testing.T) {
	promText := `# HELP pem_direct_query_requests_total Total number of direct-query ExecuteScript RPCs received by PEM.
# TYPE pem_direct_query_requests_total counter
pem_direct_query_requests_total 142 1766000005000
# HELP pem_direct_query_active_rpcs Number of direct-query ExecuteScript RPCs currently in flight.
# TYPE pem_direct_query_active_rpcs gauge
pem_direct_query_active_rpcs 3 1766000005000
# HELP pem_direct_query_inproc_channels_created_total Total number of in-process ResultSink channels created for direct-query.
# TYPE pem_direct_query_inproc_channels_created_total counter
pem_direct_query_inproc_channels_created_total 1 1766000005000
# HELP pem_broker_queries_in_flight Number of broker queries currently executing on this agent.
# TYPE pem_broker_queries_in_flight gauge
pem_broker_queries_in_flight 2 1766000005000
# HELP pem_broker_queries_queued_total Total number of broker queries queued due to concurrency limit.
# TYPE pem_broker_queries_queued_total counter
pem_broker_queries_queued_total 7 1766000005000
# HELP dynamic_bpftrace_events_throttled_total Count of dynamic bpftrace events throttled by per-connector rate cap
# TYPE dynamic_bpftrace_events_throttled_total counter
dynamic_bpftrace_events_throttled_total{table="dx_execve"} 29 1766000005000
`
	msg := &natsMetricsMessage{
		PromMetricsText: promText,
		PodName:         "vizier-pem-m6node",
	}
	raw, err := proto.Marshal(msg)
	require.NoError(t, err)

	// Verify effectivePEMNATSMetricNames scrapes all M6, broker, and bpftrace throttling metrics by default
	// while still honoring caller overrides.
	metricNames := effectivePEMNATSMetricNames(map[string]string{
		"custom_override_metric": "custom_override_metric_out",
	})
	assert.Equal(t, "custom_override_metric_out", metricNames["custom_override_metric"])

	fallbackTS := time.Date(2026, 12, 19, 12, 0, 0, 0, time.UTC)
	rows, err := parseNATSMetricsMessage(raw, metricNames, fallbackTS)
	require.NoError(t, err)
	require.Len(t, rows, 6)

	expectedTS := time.Unix(0, 1766000005000*int64(time.Millisecond)).UTC()
	byKey := make(map[string]*ResultRow, len(rows))
	for _, r := range rows {
		assert.Equal(t, expectedTS, r.Timestamp)
		assert.Equal(t, "vizier-pem-m6node", r.Tags["pod"])
		byKey[r.Name+"|"+r.Tags["table"]] = r
	}

	require.Contains(t, byKey, "pem_direct_query_requests_total|")
	assert.Equal(t, 142.0, byKey["pem_direct_query_requests_total|"].Value)

	require.Contains(t, byKey, "pem_direct_query_active_rpcs|")
	assert.Equal(t, 3.0, byKey["pem_direct_query_active_rpcs|"].Value)

	require.Contains(t, byKey, "pem_direct_query_inproc_channels_created_total|")
	assert.Equal(t, 1.0, byKey["pem_direct_query_inproc_channels_created_total|"].Value)

	require.Contains(t, byKey, "pem_broker_queries_in_flight|")
	assert.Equal(t, 2.0, byKey["pem_broker_queries_in_flight|"].Value)

	require.Contains(t, byKey, "pem_broker_queries_queued_total|")
	assert.Equal(t, 7.0, byKey["pem_broker_queries_queued_total|"].Value)

	require.Contains(t, byKey, "dynamic_bpftrace_events_throttled_total|dx_execve")
	assert.Equal(t, 29.0, byKey["dynamic_bpftrace_events_throttled_total|dx_execve"].Value)
}
