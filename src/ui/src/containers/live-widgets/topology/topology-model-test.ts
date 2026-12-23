import assert from 'assert';
import {
  buildTopologyModel,
  parseAdmissionLines,
} from './topology-model';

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

assert.strictEqual(parsed.length, 5, '64-hex SHA256 identifier must be ignored');
assert.strictEqual(parsed[0].peerKind, 'entity');
assert.strictEqual(parsed[0].entityName, 'host');
assert.strictEqual(parsed[1].peerKind, 'service');
assert.strictEqual(parsed[1].targetNamespace, 'sim-nginx');
assert.strictEqual(parsed[1].serviceName, 'nginx');
assert.strictEqual(parsed[2].peerKind, 'address');
assert.deepStrictEqual(parsed[2].addresses, ['127.0.0.1']);
assert.strictEqual(parsed[3].peerKind, 'pods');
assert.strictEqual(parsed[3].targetNamespace, 'pl');
assert.strictEqual(parsed[3].selectors.name, 'vizier-metadata');
assert.strictEqual(parsed[4].peerKind, 'pods');
assert.strictEqual(parsed[4].targetNamespace, 'sim-nginx');
assert.strictEqual(parsed[4].selectors.app, 'traffic');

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
assert.strictEqual(model.counts.bound, 4, `expected 4 bound, got ${JSON.stringify(model.counts)}`);
assert.strictEqual(model.counts.uncovered, 1, `expected 1 uncovered, got ${JSON.stringify(model.counts)}`);
assert.strictEqual(model.counts.declared_only, 1, `expected 1 declared_only, got ${JSON.stringify(model.counts)}`);
assert.strictEqual(model.counts.total, 6);
assert.strictEqual(model.sbobCount, 2);

const orphanSbobNodes = model.nodes.filter((n) => n.id.endsWith('-admission'));
assert.strictEqual(orphanSbobNodes.length, 0, `unexpected disconnected -admission nodes: ${orphanSbobNodes.map((n) => n.id).join(',')}`);

const declEdge = model.edges.find((e) => e.coverage === 'declared_only');
assert.ok(declEdge, 'expected declared_only edge');
assert.strictEqual(declEdge.src, 'sim-nginx/traffic-6b96688bfd-jvzz9', 'declared edge must attach to live workload node');
assert.strictEqual(declEdge.dst, 'unused.example.com');

console.log('TOPOLOGY_MODEL_TEST_OK', JSON.stringify(model.counts));
