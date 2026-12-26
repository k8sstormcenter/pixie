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

import goldenChExport from './testdata/golden-ch-export.json';
import {
  buildTopologyModel,
  parseAdmissionLines,
} from './topology-model';

describe('topology-model', () => {
  it('parses entity, service, address, and cross-namespace pods rules while ignoring SHA256 lines', () => {
    const parsed = parseAdmissionLines(
      'nginx-nginx-admission',
      'sim-nginx',
      'nginx',
      'ingress',
      [
        'entity:host 80/TCP',
        'service:sim-nginx/nginx 80/TCP,443/TCP,8080/TCP',
        'address:127.0.0.1 10250/TCP',
        'pods:metadata.name=pl/app=pl-monitoring,name=vizier-metadata 50400/TCP',
        'pods:app=traffic,learning-period=45s 80/TCP,443/TCP,8080/TCP',
        'bedbcb84497ac57249e856782c3252c8dcb33e4d00ea918877921ca170a8ee1f 80/TCP',
      ].join('\n'),
    );

    expect(parsed).toHaveLength(5);
    expect(parsed[0].peerKind).toBe('entity');
    expect(parsed[0].entityName).toBe('host');
    expect(parsed[1].peerKind).toBe('service');
    expect(parsed[1].targetNamespace).toBe('sim-nginx');
    expect(parsed[1].serviceName).toBe('nginx');
    expect(parsed[2].peerKind).toBe('address');
    expect(parsed[2].addresses).toEqual(['127.0.0.1']);
    expect(parsed[3].peerKind).toBe('pods');
    expect(parsed[3].targetNamespace).toBe('pl');
    expect(parsed[3].selectors.name).toBe('vizier-metadata');
    expect(parsed[4].peerKind).toBe('pods');
    expect(parsed[4].targetNamespace).toBe('sim-nginx');
    expect(parsed[4].selectors.app).toBe('traffic');
  });

  it('classifies bound, uncovered, and declared_only edges without orphan -admission nodes', () => {
    const rows = [
      {
        row_kind: 'declared',
        src_entity: 'nginx-nginx-admission',
        src_ns: 'sim-nginx',
        src_container: 'nginx',
        src_bundle: 'nginx-nginx',
        src_workload: 'nginx',
        src_sbob: 'nginx-nginx-admission',
        src_signed: 0,
        src_egress: '',
        src_ingress: [
          'entity:host 80/TCP',
          'pods:app=traffic,learning-period=45s 80/TCP,443/TCP,8080/TCP',
        ].join('\n'),
      },
      {
        row_kind: 'declared',
        src_entity: 'traffic-traffic-admission',
        src_ns: 'sim-nginx',
        src_container: 'traffic',
        src_bundle: 'traffic-traffic',
        src_workload: 'traffic',
        src_sbob: 'traffic-traffic-admission',
        src_signed: 0,
        src_egress: [
          'kube-dns.kube-system.svc.cluster.local. 53/UDP',
          'service:sim-nginx/nginx 80/TCP,443/TCP,8080/TCP',
          'unused.example.com. 8443/TCP',
        ].join('\n'),
        src_ingress: '',
      },
      {
        row_kind: 'observed',
        src_entity: 'sim-nginx/traffic-6b96688bfd-jvzz9',
        src_kind: 'workload',
        src_ns: 'sim-nginx',
        dst_entity: 'sim-nginx/nginx',
        dst_kind: 'workload',
        dst_ns: 'sim-nginx',
        protocol: 'HTTP',
        port: 80,
        ssl: 0,
        conn_open: 18,
        bytes_sent: 1024,
        bytes_recv: 2048,
        direction: 'egress',
        pq_ready: -1,
      },
      {
        row_kind: 'observed',
        src_entity: 'sim-nginx/traffic-6b96688bfd-jvzz9',
        src_kind: 'workload',
        src_ns: 'sim-nginx',
        dst_entity: 'kube-system/kube-dns',
        dst_kind: 'workload',
        dst_ns: 'kube-system',
        protocol: 'DNS',
        port: 53,
        ssl: 0,
        conn_open: 100,
        bytes_sent: 512,
        bytes_recv: 512,
        direction: 'egress',
        pq_ready: -1,
      },
      {
        row_kind: 'observed',
        src_entity: '10.42.5.1',
        src_kind: 'external',
        src_ns: '',
        dst_entity: 'sim-nginx/nginx-78fc8c4b9c-q9g2w',
        dst_kind: 'workload',
        dst_ns: 'sim-nginx',
        protocol: 'TCP',
        port: 80,
        ssl: 0,
        conn_open: 2,
        bytes_sent: 128,
        bytes_recv: 128,
        direction: 'ingress',
        pq_ready: -1,
      },
      {
        row_kind: 'observed',
        src_entity: 'sim-nginx/traffic-6b96688bfd-jvzz9',
        src_kind: 'workload',
        src_ns: 'sim-nginx',
        dst_entity: 'sim-nginx/nginx-78fc8c4b9c-nm9fr',
        dst_kind: 'workload',
        dst_ns: 'sim-nginx',
        protocol: 'TLS',
        port: 0,
        ssl: 1,
        conn_open: 4,
        bytes_sent: 256,
        bytes_recv: 256,
        direction: 'ingress',
        pq_ready: 0,
      },
      {
        row_kind: 'observed',
        src_entity: 'sim-nginx/nginx-78fc8c4b9c-nm9fr',
        src_kind: 'workload',
        src_ns: 'sim-nginx',
        dst_entity: '198.51.100.42',
        dst_kind: 'external',
        dst_ns: '',
        protocol: 'TCP',
        port: 4444,
        ssl: 0,
        conn_open: 1,
        bytes_sent: 64,
        bytes_recv: 0,
        direction: 'egress',
        pq_ready: -1,
      },
    ];

    const model = buildTopologyModel(rows);
    expect(model.counts.bound).toBe(4);
    expect(model.counts.uncovered).toBe(1);
    expect(model.counts.declared_only).toBe(1);
    expect(model.counts.total).toBe(6);
    expect(model.sbobCount).toBe(2);

    const orphanSbobNodes = model.nodes.filter((n) => n.id.endsWith('-admission'));
    expect(orphanSbobNodes).toHaveLength(0);

    const declEdge = model.edges.find((e) => e.coverage === 'declared_only');
    expect(declEdge).toBeDefined();
    expect(declEdge?.src).toBe('sim-nginx/traffic-6b96688bfd-jvzz9');
    expect(declEdge?.dst).toBe('unused.example.com');
  });

  it('validates golden-ch-export.json contract (bound > 0, zero -admission orphan islands, zero legacy states)', () => {
    const model = buildTopologyModel(goldenChExport);
    expect(model.counts.bound).toBeGreaterThan(0);
    expect(model.counts.uncovered).toBeGreaterThan(0);
    expect(model.counts.declared_only).toBeGreaterThan(0);

    const orphanSbobNodes = model.nodes.filter((n) => n.id.endsWith('-admission'));
    expect(orphanSbobNodes).toHaveLength(0);

    const allowedStates = new Set(['bound', 'uncovered', 'declared_only']);
    for (const edge of model.edges) {
      expect(allowedStates.has(edge.coverage)).toBe(true);
    }

    expect(model.counts.total).toBe(
      model.counts.bound + model.counts.uncovered + model.counts.declared_only,
    );
  });
});
