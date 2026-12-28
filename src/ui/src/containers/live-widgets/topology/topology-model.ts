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

export type EntityKind =
  | 'workload'
  | 'job'
  | 'node'
  | 'external'
  | 'sbob'
  | 'file'
  | 'program'
  | 'address'
  | 'name'
  | 'right'
  | 'other';

/**
 * CoverageState — how a topology edge relates DECLARED allowlist rules to OBSERVED flows
 * within the selected time window (source of truth: sbob_topology.pxl `row_kind`):
 *
 *   'bound'         — OBSERVED flow matched >=1 DECLARED rule in the merged SBoB fragment set
 *                     (base + admission + overlay). Drawn SOLID, green #22c55e.
 *   'uncovered'     — OBSERVED flow matched 0 declared rules (real traffic, no allowlist).
 *                     Drawn SOLID, red #ef4444.
 *   'declared_only' — DECLARED allowlist rule (kubescape_profiles / workload_profiles
 *                     egress|ingress) with 0 matching observed flows in this window.
 *                     NORMAL for idle allowlist entries — NOT a missing TLS/DNS/HTTP capture.
 *                     Drawn DASHED, sky #38bdf8 (node border #38bdf8). Hidden by the
 *                     'Declared' toolbar toggle; summarized in model.counts.{...}.
 *
 * Reading rule: SOLID = observed (green=bound, red=uncovered); DASHED cyan = declared-but-idle
 * (no traffic in this window), e.g. an allowlisted 443->auth.docker.io egress that wasn't called.
 */
export type CoverageState = 'bound' | 'uncovered' | 'declared_only';

export interface ParsedPortSpec {
  port: number;
  l4: string;
}

export interface AdmissionRule {
  ownerName: string;
  ownerNamespace: string;
  ownerContainer: string;
  direction: 'egress' | 'ingress';
  raw: string;
  peerKind: 'service' | 'entity' | 'address' | 'pods' | 'dns' | 'raw';
  targetNamespace: string;
  serviceName: string;
  entityName: string;
  addresses: string[];
  selectors: Record<string, string>;
  hosts: string[];
  ports: ParsedPortSpec[];
}

export interface TopologyNode {
  id: string;
  label: string;
  kind: EntityKind;
  namespace: string;
  container: string;
  fragmentName: string;
  sbobName: string;
  workloadKind: string;
  signed: boolean;
  edgeCount: number;
  uncoveredCount: number;
  coveredCount: number;
  declaredOnlyCount: number;
  bytesTotal: number;
  x: number;
  y: number;
  vx: number;
  vy: number;
  pinned?: boolean;
}

export interface TopologyEdge {
  id: string;
  src: string;
  dst: string;
  protocol: string;
  port: number;
  ssl: boolean;
  connCount: number;
  bytesSent: number;
  bytesRecv: number;
  direction: 'egress' | 'ingress' | 'both' | 'declared';
  coverage: CoverageState;
  sbobName: string;
  matchedRule: string;
  srcFragment: string;
  dstFragment: string;
  rowKind: 'observed' | 'declared';
  matchReason: string;
  tlsVersion: string;
  tlsCipher: string;
  tlsGroup: string;
  pqReady: number;
  pqCount: number;
  classicCount: number;
  pqState: PqState;
}

export interface TopologyModel {
  nodes: TopologyNode[];
  edges: TopologyEdge[];
  protocols: string[];
  counts: {
    total: number;
    bound: number;
    uncovered: number;
    declared_only: number;
    pq_ready: number;
    pq_mixed: number;
    pq_classical: number;
  };
  sbobCount: number;
  hasObserved: boolean;
  hasDeclared: boolean;
}

export const COVERAGE_META: Record<CoverageState, { label: string; color: string; short: string }> = {
  bound: { label: 'Bound', color: '#22c55e', short: 'BOUND' },
  uncovered: { label: 'Uncovered', color: '#ef4444', short: 'UNCOVERED' },
  declared_only: { label: 'Declared only', color: '#38bdf8', short: 'DECLARED' },
};

export const ENTITY_META: Record<EntityKind, { label: string; color: string }> = {
  workload: { label: 'Workload', color: '#e879f9' },
  job: { label: 'Job', color: '#a3e635' },
  node: { label: 'Node', color: '#8b5cf6' },
  external: { label: 'External', color: '#60a5fa' },
  sbob: { label: 'SBoB peer', color: '#2dd4bf' },
  file: { label: 'Files', color: '#f59e0b' },
  program: { label: 'Programs', color: '#a78bfa' },
  address: { label: 'Addresses', color: '#f472b6' },
  name: { label: 'Names asked', color: '#34d399' },
  right: { label: 'Rights', color: '#fb7185' },
  other: { label: 'Other', color: '#94a3b8' },
};

export const PROTOCOL_COLORS: Record<string, string> = {
  HTTP: '#ec4899',
  HTTP2: '#f472b6',
  PGSQL: '#c084fc',
  MYSQL: '#a16207',
  CQL: '#d946ef',
  KAFKA: '#fb7185',
  AMQP: '#be185d',
  REDIS: '#e11d48',
  DNS: '#facc15',
  TLS: '#06b6d4',
  TCP: '#94a3b8',
  MUX: '#14b8a6',
  MONGO: '#84cc16',
  NATS: '#6366f1',
  UNKNOWN: '#64748b',
};

export const PROTOCOL_SYMBOLS: Record<string, string> = {
  HTTP: '⇄',
  HTTP2: '⇄',
  PGSQL: '▤',
  MYSQL: '▦',
  CQL: '◈',
  KAFKA: '»',
  AMQP: '⊞',
  REDIS: '✦',
  DNS: '◎',
  TLS: '◆',
  TCP: '▬',
  MUX: '⧖',
  MONGO: '◉',
  NATS: '▸',
  UNKNOWN: '·',
};

export type PqState = 'none' | 'pq' | 'mixed' | 'classic';

export const TOPOLOGY_REQUIRED_COLS = ['row_kind', 'src_entity', 'dst_entity', 'protocol', 'port'];

export function isTopologyColumns(colNames: string[]): boolean {
  const s = new Set(colNames);
  return TOPOLOGY_REQUIRED_COLS.every((c) => s.has(c));
}

function asStr(v: unknown): string {
  if (v === null || v === undefined) return '';
  return String(v).trim();
}

function asNum(v: unknown): number {
  const n = Number(v);
  return Number.isFinite(n) ? n : 0;
}

function stripTrailingDot(host: string): string {
  return host.replace(/\.+$/, '').toLowerCase();
}

function normalizeHost(raw: string): string {
  const s = stripTrailingDot(raw.trim());
  const idx = s.indexOf('.svc.cluster');
  if (idx > 0) return s.slice(0, idx);
  return s;
}

function inferPortProtocol(port: number, l4: string): string {
  if (port === 53) return 'DNS';
  if (port === 5432) return 'PGSQL';
  if (port === 3306) return 'MYSQL';
  if (port === 9042) return 'CQL';
  if (port === 9092) return 'KAFKA';
  if (port === 5672 || port === 5671) return 'AMQP';
  if (port === 6379) return 'REDIS';
  if (port === 27017) return 'MONGO';
  if (port === 4222) return 'NATS';
  if (port === 80 || port === 443 || port === 8080 || port === 8443 || port === 4433 || port === 4434) return 'HTTP';
  return l4 ? l4.toUpperCase() : 'TCP';
}

const SHA256_RE = /^[0-9a-f]{64}$/i;
const IPV4_RE = /^(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})$/;
const HOST_TLS_PORTS = new Set([443, 6443, 8443, 9440, 10250]);
const SELECTOR_MATCH_KEYS = ['name', 'app.kubernetes.io/name', 'app', 'k8s-app', 'component', 'chi', 'chk'];

function isRFC1918(ip: string): boolean {
  const m = IPV4_RE.exec(ip);
  if (!m) return false;
  const a = Number(m[1]);
  const b = Number(m[2]);
  if (a === 10) return true;
  if (a === 172 && b >= 16 && b <= 31) return true;
  if (a === 192 && b === 168) return true;
  return false;
}

function isHostGatewayIP(ip: string): boolean {
  if (ip === '127.0.0.1' || ip === '::1') return true;
  const m = IPV4_RE.exec(ip);
  if (!m) return false;
  const a = Number(m[1]);
  const b = Number(m[2]);
  const d = Number(m[4]);
  if (d !== 1) return false;
  return a === 10 || (a === 172 && b >= 16 && b <= 31) || (a === 192 && b === 168);
}

function isInternalPeer(peer: string): boolean {
  return peer.includes('/') || peer.startsWith('node:') || isRFC1918(peer) || peer === '127.0.0.1';
}

function splitPeerEntity(peer: string): { ns: string; local: string } {
  const slash = peer.indexOf('/');
  if (slash > 0) {
    return { ns: peer.slice(0, slash), local: peer.slice(slash + 1) };
  }
  return { ns: '', local: peer };
}

function localMatchesWorkload(local: string, workload: string): boolean {
  const l = local.toLowerCase();
  const w = workload.toLowerCase();
  if (!w) return false;
  return l === w || l.startsWith(`${w}-`);
}

function deriveWorkloadKey(
  sbobName: string,
  ns: string,
  container: string,
  explicitWorkload: string,
): { ns: string; key: string; isHostBase: boolean } {
  const lowerName = sbobName.toLowerCase();
  const hostOverlayMatch = /^k3s-[a-z0-9-]+-overlay-(.+)$/.exec(lowerName)
    || /^k0s-[a-z0-9-]+-overlay-(.+)$/.exec(lowerName)
    || /^host-[a-z0-9-]+-overlay-(.+)$/.exec(lowerName);
  if (hostOverlayMatch) {
    return { ns, key: `node:${hostOverlayMatch[1]}`, isHostBase: false };
  }
  if (
    ns === 'honey'
    && (
      explicitWorkload.startsWith('host-')
      || /^k[03]s-(custom|kernel|packages|runtime)(-admission)?$/.test(lowerName)
    )
  ) {
    return { ns, key: 'node:__host_base__', isHostBase: true };
  }
  if (explicitWorkload && !explicitWorkload.startsWith('host-')) {
    return { ns, key: explicitWorkload, isHostBase: false };
  }
  let base = sbobName
    .replace(/-overlay-r\d+(-admission)?$/i, '')
    .replace(/-(admission|base|runtime-exec|runtime|overlay)$/i, '');
  if (container && base.endsWith(`-${container}`)) {
    base = base.slice(0, base.length - container.length - 1);
  }
  return { ns, key: base || sbobName, isHostBase: false };
}

export function parseAdmissionLines(
  ownerName: string,
  ownerNamespace: string,
  ownerContainer: string,
  direction: 'egress' | 'ingress',
  blob: string,
): AdmissionRule[] {
  if (!blob) return [];
  const rules: AdmissionRule[] = [];
  for (const rawLine of blob.split('\n')) {
    const line = rawLine.trim();
    if (!line) continue;
    const spaceIdx = line.lastIndexOf(' ');
    const targetPart = spaceIdx > 0 ? line.slice(0, spaceIdx).trim() : line;
    const portPart = spaceIdx > 0 ? line.slice(spaceIdx + 1).trim() : '';
    const ports: ParsedPortSpec[] = [];
    if (portPart && portPart !== '/') {
      for (const pTok of portPart.split(',')) {
        const [pStr, l4] = pTok.trim().split('/');
        const pNum = Number(pStr);
        if (Number.isFinite(pNum) && pNum > 0) {
          ports.push({ port: pNum, l4: (l4 || 'TCP').toUpperCase() });
        }
      }
    }
    if (targetPart.startsWith('service:')) {
      const ref = targetPart.slice('service:'.length).trim();
      const slash = ref.indexOf('/');
      const targetNamespace = slash > 0 ? ref.slice(0, slash) : ownerNamespace;
      const serviceName = slash > 0 ? ref.slice(slash + 1) : ref;
      if (serviceName) {
        rules.push({
          ownerName,
          ownerNamespace,
          ownerContainer,
          direction,
          raw: line,
          peerKind: 'service',
          targetNamespace,
          serviceName,
          entityName: '',
          addresses: [],
          selectors: {},
          hosts: [],
          ports,
        });
      }
    } else if (targetPart.startsWith('entity:')) {
      const entityName = targetPart.slice('entity:'.length).trim().toLowerCase();
      if (entityName) {
        rules.push({
          ownerName,
          ownerNamespace,
          ownerContainer,
          direction,
          raw: line,
          peerKind: 'entity',
          targetNamespace: '',
          serviceName: '',
          entityName,
          addresses: [],
          selectors: {},
          hosts: [],
          ports,
        });
      }
    } else if (targetPart.startsWith('address:')) {
      const addresses = targetPart
        .slice('address:'.length)
        .split(',')
        .map((a) => a.trim())
        .filter((a) => a.length > 0);
      if (addresses.length > 0) {
        rules.push({
          ownerName,
          ownerNamespace,
          ownerContainer,
          direction,
          raw: line,
          peerKind: 'address',
          targetNamespace: '',
          serviceName: '',
          entityName: '',
          addresses,
          selectors: {},
          hosts: [],
          ports,
        });
      }
    } else if (targetPart.startsWith('pods:')) {
      let rest = targetPart.slice('pods:'.length).trim();
      let targetNamespace = ownerNamespace;
      const nsMatch = /^metadata\.name=([^/]+)\/(.*)$/.exec(rest);
      if (nsMatch) {
        targetNamespace = nsMatch[1].trim();
        rest = nsMatch[2].trim();
      }
      const selectors: Record<string, string> = {};
      for (const kv of rest.split(',')) {
        const eq = kv.indexOf('=');
        if (eq > 0) {
          selectors[kv.slice(0, eq).trim()] = kv.slice(eq + 1).trim();
        }
      }
      rules.push({
        ownerName,
        ownerNamespace,
        ownerContainer,
        direction,
        raw: line,
        peerKind: 'pods',
        targetNamespace,
        serviceName: '',
        entityName: '',
        addresses: [],
        selectors,
        hosts: [],
        ports,
      });
    } else {
      const hosts = targetPart
        .split(',')
        .map((h) => h.trim())
        .filter((h) => h.length > 0 && !SHA256_RE.test(h));
      if (hosts.length > 0) {
        rules.push({
          ownerName,
          ownerNamespace,
          ownerContainer,
          direction,
          raw: line,
          peerKind: 'dns',
          targetNamespace: '',
          serviceName: '',
          entityName: '',
          addresses: [],
          selectors: {},
          hosts,
          ports,
        });
      }
    }
  }
  return rules;
}

function portMatches(
  rule: AdmissionRule,
  port: number,
  direction: 'egress' | 'ingress',
  protocol: string,
): boolean {
  if (rule.ports.length === 0) return true;
  if (port > 0) return rule.ports.some((p) => p.port === port);
  if (direction === 'ingress') {
    if (protocol === 'TLS') {
      return rule.ports.some((p) => HOST_TLS_PORTS.has(p.port)) || rule.ports.length > 0;
    }
    return rule.ports.length > 0;
  }
  return false;
}

function hostMatches(rule: AdmissionRule, peer: string): boolean {
  const peerNorm = normalizeHost(peer);
  const peerRaw = stripTrailingDot(peer);
  const peerParts = splitPeerEntity(peerNorm);
  if (peerNorm.includes('coredns') && rule.hosts.some((h) => h.includes('kube-dns'))) return true;
  if (peerNorm.includes('kube-dns') && rule.hosts.some((h) => h.includes('kube-dns'))) return true;
  return rule.hosts.some((h) => {
    const hNorm = normalizeHost(h);
    const hRaw = stripTrailingDot(h);
    if (!hNorm) return false;
    if (peerRaw === hRaw || peerNorm === hNorm) return true;
    const hParts = hNorm.split('.');
    if (hParts.length === 2) {
      const [hSvc, hNs] = hParts;
      if (peerParts.ns === hNs && localMatchesWorkload(peerParts.local, hSvc)) return true;
    }
    if (peerNorm.includes(hNorm) || hRaw.includes(peerRaw)) return true;
    const hFirst = hParts[0];
    if (hFirst && hFirst.length >= 4 && peerNorm.startsWith(hFirst)) return true;
    return false;
  });
}

function matchRuleAgainstPeer(
  rules: AdmissionRule[],
  peerLabel: string,
  peerNs: string,
  port: number,
  direction: 'egress' | 'ingress',
  protocol: string,
): { rule: AdmissionRule; reason: string } | null {
  const { ns: splitNs, local: peerLocal } = splitPeerEntity(peerLabel);
  const effectivePeerNs = peerNs || splitNs;
  for (const r of rules) {
    if (!portMatches(r, port, direction, protocol)) continue;
    if (r.peerKind === 'service') {
      const expectedFull = r.targetNamespace ? `${r.targetNamespace}/${r.serviceName}` : r.serviceName;
      if (
        peerLabel === expectedFull
        || (effectivePeerNs === r.targetNamespace && localMatchesWorkload(peerLocal, r.serviceName))
      ) {
        return { rule: r, reason: `service:${expectedFull}` };
      }
    } else if (r.peerKind === 'entity') {
      if (r.entityName === 'host' && (peerLabel.startsWith('node:') || isHostGatewayIP(peerLabel))) {
        return { rule: r, reason: 'entity:host' };
      }
      if (r.entityName === 'cluster' && isInternalPeer(peerLabel)) {
        return { rule: r, reason: 'entity:cluster' };
      }
      if (r.entityName === 'world' && !isInternalPeer(peerLabel)) {
        return { rule: r, reason: 'entity:world' };
      }
    } else if (r.peerKind === 'address') {
      if (r.addresses.includes(peerLabel)) {
        return { rule: r, reason: `address:${peerLabel}` };
      }
    } else if (r.peerKind === 'dns') {
      if (hostMatches(r, peerLabel)) {
        return { rule: r, reason: `dns:${r.hosts[0]}` };
      }
    } else if (r.peerKind === 'pods') {
      if (r.targetNamespace && effectivePeerNs && effectivePeerNs !== r.targetNamespace) {
        continue;
      }
      for (const k of SELECTOR_MATCH_KEYS) {
        const val = r.selectors[k];
        if (val && localMatchesWorkload(peerLocal, val)) {
          return { rule: r, reason: `pods:${k}=${val}` };
        }
      }
    }
  }
  return null;
}

function rulePeerDisplay(rule: AdmissionRule): { id: string; kind: EntityKind; ns: string } {
  if (rule.peerKind === 'service') {
    const id = rule.targetNamespace ? `${rule.targetNamespace}/${rule.serviceName}` : rule.serviceName;
    return { id, kind: 'workload', ns: rule.targetNamespace };
  }
  if (rule.peerKind === 'entity') {
    return { id: `entity:${rule.entityName}`, kind: rule.entityName === 'host' ? 'node' : 'external', ns: '' };
  }
  if (rule.peerKind === 'address') {
    const ip = rule.addresses[0];
    return { id: ip, kind: isRFC1918(ip) || ip === '127.0.0.1' ? 'node' : 'external', ns: '' };
  }
  if (rule.peerKind === 'dns') {
    const h = normalizeHost(rule.hosts[0]);
    const hParts = h.split('.');
    if (
      hParts.length === 2
      && !h.includes('docker.io')
      && !h.includes('githubusercontent')
      && !h.includes('pypi.org')
    ) {
      return { id: `${hParts[1]}/${hParts[0]}`, kind: 'workload', ns: hParts[1] };
    }
    return { id: h, kind: 'external', ns: '' };
  }
  const nsPrefix = rule.targetNamespace && rule.targetNamespace !== rule.ownerNamespace
    ? `${rule.targetNamespace}/`
    : '';
  const sel = Object.entries(rule.selectors).map(([k, v]) => `${k}=${v}`).join(',');
  return { id: `sel:${nsPrefix}${sel}`, kind: 'sbob', ns: rule.targetNamespace || rule.ownerNamespace };
}

function normKind(raw: string): EntityKind {
  const k = raw.toLowerCase();
  if (k === 'node') return 'node';
  if (k === 'job' || k === 'cronjob') return 'job';
  if (k === 'external') return 'external';
  if (k === 'sbob') return 'sbob';
  return 'workload';
}

function shortEntityLabel(id: string): string {
  const cleaned = stripTrailingDot(id);
  const svcIdx = cleaned.indexOf('.svc.cluster');
  if (svcIdx > 0) return cleaned.slice(0, svcIdx);
  if (cleaned.length > 36) return `${cleaned.slice(0, 33)}...`;
  return cleaned;
}

function hashSeed(s: string): number {
  let h = 2166136261;
  for (let i = 0; i < s.length; i += 1) {
    h ^= s.charCodeAt(i);
    h = Math.imul(h, 16777619);
  }
  return (h >>> 0) / 4294967295;
}

function computeLayout(nodes: TopologyNode[], edges: TopologyEdge[]): void {
  const n = nodes.length;
  if (n === 0) return;
  const colOrder: Record<EntityKind, number> = {
    external: 0,
    sbob: 0.4,
    workload: 1,
    job: 1.5,
    node: 2,
    file: 2,
    program: 2,
    address: 2,
    name: 2,
    right: 2,
    other: 2,
  };
  const groups = new Map<string, TopologyNode[]>();
  for (const nd of nodes) {
    const gKey = nd.kind === 'external'
      ? 'ext'
      : nd.kind === 'node'
        ? 'node'
        : nd.kind === 'sbob'
          ? 'sbob'
          : (nd.namespace || 'default');
    const arr = groups.get(gKey) || [];
    arr.push(nd);
    groups.set(gKey, arr);
  }
  const width = Math.max(1250, Math.sqrt(n) * 330);
  const height = Math.max(430, Math.sqrt(n) * 120);
  const bucketIdx = new Map<EntityKind, number>();
  const bucketCount = new Map<EntityKind, number>();
  for (const nd of nodes) {
    bucketCount.set(nd.kind, (bucketCount.get(nd.kind) || 0) + 1);
  }
  for (const nd of nodes) {
    const idx = bucketIdx.get(nd.kind) || 0;
    bucketIdx.set(nd.kind, idx + 1);
    const total = Math.max(1, bucketCount.get(nd.kind) || 1);
    const colFrac = colOrder[nd.kind] / 2;
    const jitter = (hashSeed(nd.id) - 0.5) * 90;
    nd.x = (colFrac - 0.5) * width * 0.8 + jitter;
    nd.y = ((idx + 0.5) / total - 0.5) * height * 0.82;
    nd.vx = 0;
    nd.vy = 0;
  }
  const nodeMap = new Map<string, TopologyNode>();
  for (const nd of nodes) nodeMap.set(nd.id, nd);
  const iters = n > 120 ? 90 : 170;
  const kRepel = 22000;
  const idealLen = 190;
  for (let it = 0; it < iters; it += 1) {
    const cooling = 1 - it / iters;
    for (let i = 0; i < n; i += 1) {
      const a = nodes[i];
      for (let j = i + 1; j < n; j += 1) {
        const b = nodes[j];
        let dx = a.x - b.x;
        let dy = a.y - b.y;
        const distSq = dx * dx + dy * dy + 16;
        const dist = Math.sqrt(distSq);
        if (dist > 680) continue;
        const force = kRepel / distSq;
        dx = (dx / dist) * force;
        dy = (dy / dist) * force;
        a.vx += dx;
        a.vy += dy;
        b.vx -= dx;
        b.vy -= dy;
      }
    }
    for (const e of edges) {
      const a = nodeMap.get(e.src);
      const b = nodeMap.get(e.dst);
      if (!a || !b || a === b) continue;
      const dx = b.x - a.x;
      const dy = b.y - a.y;
      const dist = Math.sqrt(dx * dx + dy * dy + 1);
      const spring = (dist - idealLen) * 0.032;
      const fx = (dx / dist) * spring;
      const fy = (dy / dist) * spring;
      a.vx += fx;
      a.vy += fy;
      b.vx -= fx;
      b.vy -= fy;
    }
    for (const nd of nodes) {
      const anchorX = ((colOrder[nd.kind] / 2) - 0.5) * width * 0.72;
      nd.vx += (anchorX - nd.x) * 0.008;
      nd.vy += (0 - nd.y) * 0.004;
      nd.vx *= 0.6;
      nd.vy *= 0.6;
      const maxStep = 28 * cooling + 2;
      const sp = Math.sqrt(nd.vx * nd.vx + nd.vy * nd.vy);
      if (sp > maxStep) {
        nd.vx = (nd.vx / sp) * maxStep;
        nd.vy = (nd.vy / sp) * maxStep;
      }
      nd.x += nd.vx;
      nd.y += nd.vy;
    }
  }
}

export function buildTopologyModel(rows: Array<Record<string, any>>): TopologyModel {
  const nodeMap = new Map<string, TopologyNode>();
  const upsertNode = (
    id: string,
    kind: EntityKind,
    ns: string,
    container: string,
    fragment: string,
    sbob: string,
    workloadKind: string,
    signed: boolean,
  ): TopologyNode => {
    const existing = nodeMap.get(id);
    if (existing) {
      if (!existing.fragmentName && fragment) existing.fragmentName = fragment;
      if (!existing.sbobName && sbob) existing.sbobName = sbob;
      if (!existing.namespace && ns) existing.namespace = ns;
      if (!existing.container && container) existing.container = container;
      if (!existing.workloadKind && workloadKind) existing.workloadKind = workloadKind;
      if (signed) existing.signed = true;
      if (existing.kind === 'external' && kind !== 'external') existing.kind = kind;
      return existing;
    }
    const created: TopologyNode = {
      id,
      label: shortEntityLabel(id),
      kind,
      namespace: ns,
      container,
      fragmentName: fragment,
      sbobName: sbob,
      workloadKind,
      signed,
      edgeCount: 0,
      uncoveredCount: 0,
      coveredCount: 0,
      declaredOnlyCount: 0,
      bytesTotal: 0,
      x: 0,
      y: 0,
      vx: 0,
      vy: 0,
    };
    nodeMap.set(id, created);
    return created;
  };

  interface WorkloadRules {
    workloadKey: string;
    name: string;
    ns: string;
    container: string;
    signed: boolean;
    egress: AdmissionRule[];
    ingress: AdmissionRule[];
  }
  const declaredFragments = new Set<string>();
  const workloadRules = new Map<string, WorkloadRules>();
  const hostBaseRules: AdmissionRule[] = [];
  const hostBaseIngress: AdmissionRule[] = [];

  for (const r of rows) {
    if (asStr(r.row_kind) !== 'declared') continue;
    const sbobName = asStr(r.src_sbob) || asStr(r.src_entity);
    const ns = asStr(r.src_ns);
    const container = asStr(r.src_container);
    const explicitWorkload = asStr(r.src_workload);
    const signed = asNum(r.src_signed) === 1;
    declaredFragments.add(`${ns}/${sbobName}`);
    const egress = parseAdmissionLines(sbobName, ns, container, 'egress', asStr(r.src_egress));
    const ingress = parseAdmissionLines(sbobName, ns, container, 'ingress', asStr(r.src_ingress));
    const derived = deriveWorkloadKey(sbobName, ns, container, explicitWorkload);
    if (derived.isHostBase) {
      hostBaseRules.push(...egress);
      hostBaseIngress.push(...ingress);
    }
    const wKey = `${derived.ns}/${derived.key}`;
    const existing = workloadRules.get(wKey);
    if (existing) {
      existing.egress.push(...egress);
      existing.ingress.push(...ingress);
      if (signed) existing.signed = true;
      if (!existing.container && container) existing.container = container;
      if (sbobName.endsWith('-admission')) existing.name = sbobName;
    } else {
      workloadRules.set(wKey, {
        workloadKey: derived.key,
        name: sbobName,
        ns: derived.ns,
        container,
        signed,
        egress: [...egress],
        ingress: [...ingress],
      });
    }
  }

  for (const rec of workloadRules.values()) {
    if (rec.workloadKey.startsWith('node:') && rec.workloadKey !== 'node:__host_base__') {
      rec.egress.push(...hostBaseRules);
      rec.ingress.push(...hostBaseIngress);
    }
  }

  const findWorkloadRulesForEntity = (entityId: string, ns: string): WorkloadRules | undefined => {
    if (entityId.startsWith('node:')) {
      for (const rec of workloadRules.values()) {
        if (rec.workloadKey === entityId) return rec;
      }
      return undefined;
    }
    const { ns: splitNs, local } = splitPeerEntity(entityId);
    const effectiveNs = ns || splitNs;
    let best: WorkloadRules | undefined;
    let bestLen = -1;
    for (const rec of workloadRules.values()) {
      if (rec.ns !== effectiveNs || rec.workloadKey.startsWith('node:')) continue;
      if (localMatchesWorkload(local, rec.workloadKey) && rec.workloadKey.length > bestLen) {
        best = rec;
        bestLen = rec.workloadKey.length;
      }
    }
    return best;
  };

  const edgeMap = new Map<string, TopologyEdge>();
  const matchedRuleKeys = new Set<string>();
  const protoSet = new Set<string>();
  let hasObserved = false;

  for (const r of rows) {
    if (asStr(r.row_kind) !== 'observed') continue;
    const src = asStr(r.src_entity);
    const dst = asStr(r.dst_entity);
    if (!src || !dst) continue;
    hasObserved = true;
    const srcNs = asStr(r.src_ns);
    const dstNs = asStr(r.dst_ns);
    const srcCont = asStr(r.src_container);
    const dstCont = asStr(r.dst_container);
    const srcKind = normKind(asStr(r.src_kind));
    const dstKind = normKind(asStr(r.dst_kind));
    const srcSbobRec = findWorkloadRulesForEntity(src, srcNs);
    const dstSbobRec = findWorkloadRulesForEntity(dst, dstNs);
    const srcFrag = asStr(r.src_fragment);
    const dstFrag = asStr(r.dst_fragment);
    const protocol = (asStr(r.protocol) || 'UNKNOWN').toUpperCase();
    const rawPort = asNum(r.port);
    const directionRaw = asStr(r.direction);
    const direction = directionRaw === 'ingress' ? 'ingress' : 'egress';
    const port = direction === 'ingress' && protocol === 'TLS' && rawPort >= 32768 ? 0 : rawPort;
    const ssl = asNum(r.ssl) === 1 || asStr(r.ssl) === 'true';
    const connCount = Math.max(0, asNum(r.conn_open));
    const bytesSent = Math.max(0, asNum(r.bytes_sent));
    const bytesRecv = Math.max(0, asNum(r.bytes_recv));
    const tlsVersion = asStr(r.tls_version);
    const tlsCipher = asStr(r.tls_cipher);
    const tlsGroup = asStr(r.tls_group);
    const pqReady = r.pq_ready === undefined || r.pq_ready === null || r.pq_ready === '' ? -1 : asNum(r.pq_ready);
    protoSet.add(protocol);

    upsertNode(
      src,
      srcKind,
      srcNs,
      srcCont,
      srcFrag,
      srcSbobRec ? srcSbobRec.name : asStr(r.src_sbob),
      asStr(r.src_workload_kind),
      srcSbobRec ? srcSbobRec.signed : false,
    );
    upsertNode(
      dst,
      dstKind,
      dstNs,
      dstCont,
      dstFrag,
      dstSbobRec ? dstSbobRec.name : asStr(r.dst_sbob),
      asStr(r.dst_workload_kind),
      dstSbobRec ? dstSbobRec.signed : false,
    );

    const eMatch = srcSbobRec ? matchRuleAgainstPeer(srcSbobRec.egress, dst, dstNs, port, 'egress', protocol) : null;
    const iMatch = dstSbobRec ? matchRuleAgainstPeer(dstSbobRec.ingress, src, srcNs, port, 'ingress', protocol) : null;
    let coverage: CoverageState = 'uncovered';
    let sbobName = '';
    let matchedRule = '';
    let matchReason = 'no matching bound SBoB rule';
    const best = eMatch || iMatch;
    if (best) {
      coverage = 'bound';
      sbobName = best.rule.ownerName;
      matchedRule = best.rule.raw;
      matchReason = `${best.rule.direction} ${best.reason}`;
      matchedRuleKeys.add(`${best.rule.ownerNamespace}/${best.rule.ownerName}|${best.rule.direction}|${best.rule.raw}`);
    }

    const eKey = `${src}|${dst}|${protocol}|${port}`;
    const existing = edgeMap.get(eKey);
    const incPq = pqReady === 1 ? Math.max(1, connCount) : 0;
    const incClassic = pqReady === 0 ? Math.max(1, connCount) : 0;
    if (existing) {
      existing.connCount += connCount;
      existing.bytesSent += bytesSent;
      existing.bytesRecv += bytesRecv;
      existing.pqCount += incPq;
      existing.classicCount += incClassic;
      if (existing.pqCount > 0 && existing.classicCount > 0) existing.pqState = 'mixed';
      else if (existing.pqCount > 0) existing.pqState = 'pq';
      else if (existing.classicCount > 0) existing.pqState = 'classic';
      if (existing.direction !== direction) existing.direction = 'both';
      if (ssl) existing.ssl = true;
      if (pqReady === 1 && !existing.tlsGroup && tlsGroup) {
        existing.tlsVersion = tlsVersion;
        existing.tlsCipher = tlsCipher;
        existing.tlsGroup = tlsGroup;
      } else if (existing.pqReady < 0 && pqReady >= 0) {
        existing.pqReady = pqReady;
        existing.tlsVersion = tlsVersion;
        existing.tlsCipher = tlsCipher;
        existing.tlsGroup = tlsGroup;
      }
      if (existing.coverage === 'uncovered' && coverage !== 'uncovered') {
        existing.coverage = coverage;
        existing.sbobName = sbobName;
        existing.matchedRule = matchedRule;
        existing.matchReason = matchReason;
      }
    } else {
      const pqState: PqState = incPq > 0 && incClassic > 0
        ? 'mixed'
        : incPq > 0
          ? 'pq'
          : incClassic > 0
            ? 'classic'
            : 'none';
      edgeMap.set(eKey, {
        id: eKey,
        src,
        dst,
        protocol,
        port,
        ssl,
        connCount,
        bytesSent,
        bytesRecv,
        direction,
        coverage,
        sbobName,
        matchedRule,
        srcFragment: srcFrag,
        dstFragment: dstFrag,
        rowKind: 'observed',
        matchReason,
        tlsVersion,
        tlsCipher,
        tlsGroup,
        pqReady,
        pqCount: incPq,
        classicCount: incClassic,
        pqState,
      });
    }
  }

  const resolveOwnerNodeId = (rec: WorkloadRules): string => {
    if (rec.workloadKey.startsWith('node:')) {
      return rec.workloadKey === 'node:__host_base__' ? 'honey/k3s-host' : rec.workloadKey;
    }
    const exactId = `${rec.ns}/${rec.workloadKey}`;
    if (nodeMap.has(exactId)) return exactId;
    for (const nd of nodeMap.values()) {
      if (
        nd.namespace === rec.ns
        && nd.kind === 'workload'
        && localMatchesWorkload(splitPeerEntity(nd.id).local, rec.workloadKey)
      ) {
        return nd.id;
      }
    }
    return exactId;
  };

  let hasDeclared = false;
  for (const rec of workloadRules.values()) {
    if (rec.workloadKey === 'node:__host_base__') continue;
    const ownerNodeId = resolveOwnerNodeId(rec);
    const ownerKind: EntityKind = rec.workloadKey.startsWith('node:') ? 'node' : 'workload';
    for (const rule of rec.egress) {
      const key = `${rule.ownerNamespace}/${rule.ownerName}|egress|${rule.raw}`;
      if (matchedRuleKeys.has(key)) continue;
      hasDeclared = true;
      const peer = rulePeerDisplay(rule);
      const port = rule.ports.length > 0 ? rule.ports[0].port : 0;
      const l4 = rule.ports.length > 0 ? rule.ports[0].l4 : 'TCP';
      const proto = inferPortProtocol(port, l4);
      protoSet.add(proto);
      upsertNode(ownerNodeId, ownerKind, rec.ns, rec.container, rec.name, rec.name, 'SBoB', rec.signed);
      upsertNode(peer.id, peer.kind, peer.ns, '', '', '', '', false);
      const eKey = `decl|${ownerNodeId}|${peer.id}|${proto}|${port}`;
      if (!edgeMap.has(eKey)) {
        edgeMap.set(eKey, {
          id: eKey,
          src: ownerNodeId,
          dst: peer.id,
          protocol: proto,
          port,
          ssl: HOST_TLS_PORTS.has(port) || port === 4433 || port === 4434,
          connCount: 0,
          bytesSent: 0,
          bytesRecv: 0,
          direction: 'declared',
          coverage: 'declared_only',
          sbobName: rule.ownerName,
          matchedRule: rule.raw,
          srcFragment: rule.ownerName,
          dstFragment: '',
          rowKind: 'declared',
          matchReason: 'declared egress (no observed traffic in window)',
          tlsVersion: '',
          tlsCipher: '',
          tlsGroup: '',
          pqReady: -1,
          pqCount: 0,
          classicCount: 0,
          pqState: 'none',
        });
      }
    }
    for (const rule of rec.ingress) {
      const key = `${rule.ownerNamespace}/${rule.ownerName}|ingress|${rule.raw}`;
      if (matchedRuleKeys.has(key)) continue;
      hasDeclared = true;
      const peer = rulePeerDisplay(rule);
      const port = rule.ports.length > 0 ? rule.ports[0].port : 0;
      const l4 = rule.ports.length > 0 ? rule.ports[0].l4 : 'TCP';
      const proto = inferPortProtocol(port, l4);
      protoSet.add(proto);
      upsertNode(ownerNodeId, ownerKind, rec.ns, rec.container, rec.name, rec.name, 'SBoB', rec.signed);
      upsertNode(peer.id, peer.kind, peer.ns, '', '', '', '', false);
      const eKey = `decl|${peer.id}|${ownerNodeId}|${proto}|${port}`;
      if (!edgeMap.has(eKey)) {
        edgeMap.set(eKey, {
          id: eKey,
          src: peer.id,
          dst: ownerNodeId,
          protocol: proto,
          port,
          ssl: HOST_TLS_PORTS.has(port) || port === 4433 || port === 4434,
          connCount: 0,
          bytesSent: 0,
          bytesRecv: 0,
          direction: 'declared',
          coverage: 'declared_only',
          sbobName: rule.ownerName,
          matchedRule: rule.raw,
          srcFragment: '',
          dstFragment: rule.ownerName,
          rowKind: 'declared',
          matchReason: 'declared ingress (no observed traffic in window)',
          tlsVersion: '',
          tlsCipher: '',
          tlsGroup: '',
          pqReady: -1,
          pqCount: 0,
          classicCount: 0,
          pqState: 'none',
        });
      }
    }
  }

  const edges = Array.from(edgeMap.values());
  const counts = {
    total: edges.length,
    bound: 0,
    uncovered: 0,
    declared_only: 0,
    pq_ready: 0,
    pq_mixed: 0,
    pq_classical: 0,
  };
  for (const e of edges) {
    counts[e.coverage] += 1;
    if (e.pqState === 'pq') counts.pq_ready += 1;
    else if (e.pqState === 'mixed') counts.pq_mixed += 1;
    else if (e.pqState === 'classic') counts.pq_classical += 1;
    const sNode = nodeMap.get(e.src);
    const dNode = nodeMap.get(e.dst);
    const bytes = e.bytesSent + e.bytesRecv;
    if (sNode) {
      sNode.edgeCount += 1;
      sNode.bytesTotal += bytes;
      if (e.coverage === 'uncovered') sNode.uncoveredCount += 1;
      else if (e.coverage === 'declared_only') sNode.declaredOnlyCount += 1;
      else sNode.coveredCount += 1;
    }
    if (dNode && dNode !== sNode) {
      dNode.edgeCount += 1;
      dNode.bytesTotal += bytes;
      if (e.coverage === 'uncovered') dNode.uncoveredCount += 1;
      else if (e.coverage === 'declared_only') dNode.declaredOnlyCount += 1;
      else dNode.coveredCount += 1;
    }
  }

  const nodes = Array.from(nodeMap.values());
  computeLayout(nodes, edges);

  return {
    nodes,
    edges,
    protocols: Array.from(protoSet).sort(),
    counts,
    sbobCount: declaredFragments.size,
    hasObserved,
    hasDeclared,
  };
}
