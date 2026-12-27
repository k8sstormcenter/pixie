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

export type IncidentEntityKind =
  | 'workload'
  | 'file'
  | 'program'
  | 'address'
  | 'name'
  | 'right'
  | 'other';

export type CausalLinkState = 'one' | 'several' | 'before' | 'none' | 'missing';

export type IncidentViewMode = 'proven' | 'alerts';

export type IncidentNodeRole = 'workload' | 'fact' | 'unproven' | 'alert';

export type IncidentTone = 'red' | 'yellow' | 'gap' | 'grey';

export interface TtpMetadata {
  code: string;
  label: string;
  phase: string;
  mitre: string;
  phaseRank: number;
}

export interface TtpCatalogResult {
  catalog: Record<string, TtpMetadata>;
  phaseOrder: string[];
}

export const INCIDENT_KIND_COLORS: Record<IncidentEntityKind, string> = {
  workload: '#38bdf8',
  file: '#f59e0b',
  program: '#a78bfa',
  address: '#f472b6',
  name: '#34d399',
  right: '#fb7185',
  other: '#94a3b8',
};

export const INCIDENT_TOGGLE_KINDS: Array<{ kind: Exclude<IncidentEntityKind, 'workload'>; label: string }> = [
  { kind: 'file', label: 'Files' },
  { kind: 'program', label: 'Programs' },
  { kind: 'address', label: 'Addresses' },
  { kind: 'name', label: 'Names asked' },
  { kind: 'right', label: 'Rights' },
  { kind: 'other', label: 'Other' },
];

export type IncidentSortMode = 'newest' | 'phases';

export interface IncidentCheckItem {
  checkId: string;
  answer: string;
  question: string;
  table: string;
  uniqueIds: string[];
  rowTsSec: number;
}

export interface IncidentCause {
  orderId: string;
  caller: string;
  pod: string;
  proto: string;
  port: number;
  reqEpochSec: number;
  setOffBy: string;
  link: CausalLinkState;
  ttps: string[];
}

export interface IncidentEvent {
  id: string;
  orderId: string;
  uid: string;
  incident: string;
  runId: string;
  pod: string;
  podFull: string;
  kind: Exclude<IncidentEntityKind, 'workload'>;
  what: string;
  rule: string;
  text: string;
  verdict: string;
  reported: boolean;
  ttps: string[];
  provenTtps: string[];
  epochSec: number;
  relSec: number;
  caller: string;
  reqSummary: string;
  reqEpochSec: number;
  link: CausalLinkState;
  fromIncident?: string;
}

export interface IncidentFact {
  id: string;
  incident: string;
  runId: string;
  pod: string;
  podFull: string;
  kind: Exclude<IncidentEntityKind, 'workload'>;
  what: string;
  checkId: string;
  checkLabel: string;
  witnessTable: string;
  uniqueId: string;
  verdict: string;
  reported: boolean;
  tone: IncidentTone;
  epochSec: number;
  relSec: number;
  alertCount: number;
  orderIds: string[];
  ttps: string[];
  alerts: IncidentEvent[];
  caller: string;
  reqSummary: string;
  reqEpochSec: number;
  link: CausalLinkState;
  fromIncident?: string;
}

export interface IncidentRecord {
  incident: string;
  runId: string;
  pods: string[];
  reportedPods: string[];
  podCountSummary: number;
  podFullByShort: Record<string, string>;
  ttps: string[];
  phases: string[];
  phaseRanks: number[];
  redPhaseRanks: number[];
  facts: IncidentFact[];
  unprovenByPod: Record<string, IncidentEvent[]>;
  causes: IncidentCause[];
  events: IncidentEvent[];
  factCountSummary: number;
  alertCountSummary: number;
  minEpochSec: number;
  maxEpochSec: number;
  durationSec: number;
}

export interface IncidentGraphNode {
  id: string;
  kind: IncidentEntityKind;
  role: IncidentNodeRole;
  tone: IncidentTone;
  reported: boolean;
  label: string;
  pod: string;
  podFull: string;
  off: boolean;
  badgeCount: number;
  fact?: IncidentFact;
  events: IncidentEvent[];
  moreCount: number;
  x: number;
  y: number;
  w: number;
  h: number;
}

export interface IncidentGraphEdge {
  id: string;
  src: string;
  dst: string;
  cause: boolean;
  tone: IncidentTone;
  off: boolean;
  hit: boolean;
  link: CausalLinkState;
  requestCount: number;
  requests: string[];
  events: IncidentEvent[];
}

export interface IncidentGraphLayout {
  nodes: IncidentGraphNode[];
  nodeById: Record<string, IncidentGraphNode>;
  edges: IncidentGraphEdge[];
  rootPodId: string;
}

export interface IncidentTableInputs {
  topologyRows?: Array<Record<string, any>>;
  factsRows?: Array<Record<string, any>>;
  alertsRows?: Array<Record<string, any>>;
  incidentsRows?: Array<Record<string, any>>;
}

function asStr(v: unknown): string {
  if (v === null || v === undefined) return '';
  return String(v).trim();
}

export function shortWorkloadName(pod: string): string {
  const idx = pod.indexOf('/');
  return idx >= 0 ? pod.slice(idx + 1) : pod;
}

export function toEpochSeconds(v: unknown): number {
  if (typeof v === 'string') {
    const trimmed = v.trim();
    if (trimmed !== '' && !/^-?\d+(\.\d+)?$/.test(trimmed)) {
      const parsedMs = Date.parse(trimmed);
      if (Number.isFinite(parsedMs) && parsedMs > 0) return parsedMs / 1000;
    }
  }
  const n = Number(v);
  if (!Number.isFinite(n) || n <= 0) return 0;
  if (n > 1e16) return n / 1e9;
  if (n > 1e13) return n / 1e6;
  if (n > 1e10) return n / 1e3;
  return n;
}

export interface TimeWindowBounds {
  startEpochSec: number;
  endEpochSec: number;
  spanSec: number;
  isWallClock: boolean;
}

export function isWallClockEpoch(sec: number): boolean {
  return Number.isFinite(sec) && sec >= 1_000_000_000;
}

export function parseLookbackSeconds(raw: string): number | null {
  const s = asStr(raw);
  const m = s.match(/^-\s*(\d+(?:\.\d+)?)\s*(ns|us|µs|ms|s|sec|secs|m|min|mins|h|hr|hrs|d|w)$/i);
  if (!m) return null;
  const val = Number(m[1]);
  if (!Number.isFinite(val) || val <= 0) return null;
  const unit = m[2].toLowerCase();
  const mult: Record<string, number> = {
    ns: 1e-9,
    us: 1e-6,
    'µs': 1e-6,
    ms: 1e-3,
    s: 1,
    sec: 1,
    secs: 1,
    m: 60,
    min: 60,
    mins: 60,
    h: 3600,
    hr: 3600,
    hrs: 3600,
    d: 86400,
    w: 604800,
  };
  return val * (mult[unit] ?? 1);
}

export function widenLookbackForCase(startTimeArg: string): string {
  const lookback = parseLookbackSeconds(startTimeArg);
  if (lookback !== null && lookback < 86400) {
    return '-24h';
  }
  return asStr(startTimeArg) || '-24h';
}

export function computeTimeWindowBounds(
  startTimeArg: string,
  incidents: IncidentRecord[],
  nowEpochSec: number,
  recordedExample = false,
): TimeWindowBounds {
  let dataMin = 0;
  let dataMax = 0;
  for (const inc of incidents) {
    if (inc.minEpochSec > 0 && (dataMin === 0 || inc.minEpochSec < dataMin)) {
      dataMin = inc.minEpochSec;
    }
    if (inc.maxEpochSec > dataMax) {
      dataMax = inc.maxEpochSec;
    }
  }

  const lookbackSec = parseLookbackSeconds(startTimeArg);
  const trimmed = asStr(startTimeArg);
  const absStart = trimmed && !trimmed.startsWith('-') ? toEpochSeconds(trimmed) : 0;

  let endEpochSec: number;
  if (recordedExample || (dataMax > 0 && !isWallClockEpoch(dataMax))) {
    endEpochSec = dataMax > 0 ? dataMax : Math.max(1, nowEpochSec);
  } else if (
    dataMax > 0
    && nowEpochSec > 0
    && dataMax < nowEpochSec - Math.max((lookbackSec ?? 3600) * 2, 86400)
  ) {
    endEpochSec = dataMax;
  } else {
    endEpochSec = Math.max(nowEpochSec, dataMax);
  }

  let startEpochSec: number;
  if (absStart > 0) {
    startEpochSec = absStart;
    if (endEpochSec <= startEpochSec) {
      endEpochSec = Math.max(dataMax, startEpochSec + 60);
    }
  } else if (lookbackSec !== null && lookbackSec > 0) {
    startEpochSec = Math.max(0, endEpochSec - lookbackSec);
  } else if (dataMin > 0) {
    startEpochSec = dataMin;
  } else {
    startEpochSec = Math.max(0, endEpochSec - 3600);
  }

  const spanSec = Math.max(1, endEpochSec - startEpochSec);
  return {
    startEpochSec,
    endEpochSec,
    spanSec,
    isWallClock: isWallClockEpoch(endEpochSec),
  };
}

export function formatMinutesSeconds(sec: number): string {
  const clamped = Math.max(0, sec);
  const mins = Math.floor(clamped / 60);
  const rem = Math.floor(clamped % 60);
  return `${mins}:${String(rem).padStart(2, '0')}`;
}

export function formatHumanDuration(sec: number): string {
  if (!Number.isFinite(sec) || sec <= 0) return '0s';
  if (sec < 1) return '<1s';
  const roundedSec = Math.round(sec);
  if (roundedSec < 60) return `${roundedSec}s`;
  if (roundedSec < 3600) {
    const mins = Math.floor(roundedSec / 60);
    const rem = Math.floor(roundedSec % 60);
    return rem > 0 ? `${mins}m ${rem}s` : `${mins}m`;
  }
  if (roundedSec < 86400) {
    const hrs = Math.floor(roundedSec / 3600);
    const mins = Math.floor((roundedSec % 3600) / 60);
    return mins > 0 ? `${hrs}h ${mins}m` : `${hrs}h`;
  }
  const days = Math.floor(roundedSec / 86400);
  const hrs = Math.floor((roundedSec % 86400) / 3600);
  return hrs > 0 ? `${days}d ${hrs}h` : `${days}d`;
}

export function formatIncidentSpan(minEpochSec: number, maxEpochSec: number): string {
  if (minEpochSec <= 0 || maxEpochSec <= minEpochSec) return '<1s';
  return `span ${formatHumanDuration(maxEpochSec - minEpochSec)}`;
}

function pad2(n: number): string {
  return String(Math.floor(n)).padStart(2, '0');
}

export function formatUtcTimestamp(epochSec: number, includeSeconds = true, includeDate = false): string {
  if (!isWallClockEpoch(epochSec)) {
    return `+${formatHumanDuration(epochSec)}`;
  }
  const d = new Date(epochSec * 1000);
  const timePart = includeSeconds
    ? `${pad2(d.getUTCHours())}:${pad2(d.getUTCMinutes())}:${pad2(d.getUTCSeconds())}`
    : `${pad2(d.getUTCHours())}:${pad2(d.getUTCMinutes())}`;
  const datePart = includeDate ? `${pad2(d.getUTCMonth() + 1)}-${pad2(d.getUTCDate())} ` : '';
  return `${datePart}${timePart} UTC`;
}

export function formatEndTimeReadout(cutoffEpochSec: number, bounds: TimeWindowBounds): string {
  const agoSec = Math.max(0, bounds.endEpochSec - cutoffEpochSec);
  const showSec = bounds.spanSec <= 900;
  const showDate = bounds.spanSec >= 86400;
  if (agoSec < 1) {
    return bounds.isWallClock
      ? `now (${formatUtcTimestamp(bounds.endEpochSec, showSec, showDate)})`
      : `end (+${formatHumanDuration(bounds.spanSec)})`;
  }
  if (bounds.isWallClock) {
    return `${formatUtcTimestamp(cutoffEpochSec, showSec, showDate)} (-${formatHumanDuration(agoSec)})`;
  }
  const rel = Math.max(0, cutoffEpochSec - bounds.startEpochSec);
  return `+${formatHumanDuration(rel)} (-${formatHumanDuration(agoSec)})`;
}

export function formatEventTimeDetail(epochSec: number, relSec: number): string {
  const relLabel = `+${formatHumanDuration(relSec)}`;
  return isWallClockEpoch(epochSec)
    ? `${formatUtcTimestamp(epochSec, true, false)} (${relLabel})`
    : relLabel;
}

export function formatNodeTimeCompact(epochSec: number, relSec: number): string {
  if (isWallClockEpoch(epochSec)) {
    const d = new Date(epochSec * 1000);
    const clock = `${pad2(d.getUTCHours())}:${pad2(d.getUTCMinutes())}:${pad2(d.getUTCSeconds())}`;
    return relSec >= 1 ? `${clock} (+${formatHumanDuration(relSec)})` : clock;
  }
  return `+${formatHumanDuration(relSec)}`;
}

export function parseCausalLink(raw: unknown): CausalLinkState {
  const s = asStr(raw).toLowerCase();
  if (s === 'one') return 'one';
  if (s === 'several') return 'several';
  if (s === 'before') return 'before';
  if (s === 'none') return 'none';
  return 'missing';
}

export function extractIncidentEntryCaller(
  incidentCol: string,
  srcEntity: string,
  link: CausalLinkState,
): string {
  if (!incidentCol || !srcEntity || (link !== 'one' && link !== 'before')) return '';
  const prefix = `${srcEntity} from `;
  return incidentCol.startsWith(prefix) ? incidentCol.slice(prefix.length).trim() : '';
}

const TONE_PRIORITY: Record<IncidentTone, number> = {
  grey: 0,
  gap: 1,
  yellow: 2,
  red: 3,
};

function mergeTone(a: IncidentTone, b: IncidentTone): IncidentTone {
  return TONE_PRIORITY[b] > TONE_PRIORITY[a] ? b : a;
}

export function formatCausalLinkLabel(link: CausalLinkState): string {
  if (link === 'missing') return 'not recorded';
  if (link === 'none') return 'no request found';
  return link;
}

function mergeCausalLink(a: CausalLinkState, b: CausalLinkState): CausalLinkState {
  const rank: Record<CausalLinkState, number> = {
    one: 4,
    several: 3,
    before: 2,
    missing: 1,
    none: 0,
  };
  return rank[b] > rank[a] ? b : a;
}

export function inferArtifactKind(protocol: string, dstKind: string): Exclude<IncidentEntityKind, 'workload'> {
  const dk = dstKind.toLowerCase();
  if (dk === 'file') return 'file';
  if (dk === 'program') return 'program';
  if (dk === 'address') return 'address';
  if (dk === 'name') return 'name';
  if (dk === 'right') return 'right';
  const p = protocol.trim().toLowerCase();
  if (
    p === 'file' || p === 'open' || p === 'openat' || p === 'openat2'
    || p === 'creat' || p === 'symlink' || p === 'hardlink' || p === 'rename'
  ) {
    return 'file';
  }
  if (p === 'exec' || p === 'execve' || p === 'fork' || p === 'program') return 'program';
  if (
    p === 'net' || p === 'http' || p === 'https' || p === 'http2' || p === 'grpc'
    || p === 'tcp' || p === 'udp' || p === 'tls' || p === 'ssh'
    || p === 'ws' || p === 'wss' || p === 'address'
  ) {
    return 'address';
  }
  if (p === 'dns' || p === 'name') return 'name';
  if (
    p === 'right' || p === 'cap' || p === 'capability' || p === 'capabilities'
    || p === 'ptrace' || p === 'syscall' || p === 'kmod' || p === 'bpf' || p === 'unshare'
  ) {
    return 'right';
  }
  return 'other';
}

function findCauseForPodAt(
  causesByPod: Map<string, IncidentCause[]>,
  pod: string,
  epochSec: number,
): IncidentCause | undefined {
  const list = causesByPod.get(pod);
  if (!list || list.length === 0) return undefined;
  if (epochSec <= 0) return list[0];
  let best: IncidentCause | undefined;
  for (const c of list) {
    if (c.reqEpochSec > 0 && c.reqEpochSec <= epochSec + 1) {
      best = c;
    }
  }
  return best || list[0];
}

export function isIncidentTopologyRows(rows: Array<Record<string, any>>): boolean {
  if (!Array.isArray(rows) || rows.length === 0) return false;
  return rows.some((r) => Boolean(
    r && (
      asStr(r.incident) !== ''
      || r.suspicions !== undefined
      || r.order_id !== undefined
      || r.check_id !== undefined
      || r.link !== undefined
    ),
  ));
}

function parseCsvList(raw: unknown): string[] {
  return asStr(raw)
    .split(',')
    .map((s) => s.trim())
    .filter((s) => s.length > 0);
}

function parseParallelTextList(raw: unknown, expectedLen: number): string[] {
  const s = asStr(raw);
  if (!s) return [];
  if (s.includes('|')) {
    return s.split('|').map((x) => x.trim());
  }
  if (expectedLen === 1) {
    return [s];
  }
  return s.split(',').map((x) => x.trim());
}

function parseReportedFlag(raw: unknown, fallback: boolean): boolean {
  if (raw === undefined || raw === null || asStr(raw) === '') return fallback;
  const s = asStr(raw).toLowerCase();
  if (s === 'true') return true;
  if (s === 'false') return false;
  return Number(s) === 1;
}

export function buildTtpCatalog(
  catalogRows?: Array<Record<string, any>>,
  dataRowLists?: Array<Array<Record<string, any>> | undefined>,
): TtpCatalogResult {
  const catalog: Record<string, TtpMetadata> = {};
  let maxPhaseRank = -1;
  const phaseByRank = new Map<number, string>();

  const registerMeta = (code: string, label: string, phase: string, mitre: string, rankVal: number) => {
    if (!code) return;
    const prev = catalog[code];
    const hasValidRank = Number.isFinite(rankVal) && rankVal >= 0;
    const effectiveRank = hasValidRank ? Math.floor(rankVal) : (prev?.phaseRank ?? -1);
    const effectivePhase = phase || prev?.phase || '';
    const effectiveLabel = label || (prev && prev.label !== code ? prev.label : '') || code;
    const effectiveMitre = mitre || prev?.mitre || '';
    catalog[code] = {
      code,
      label: effectiveLabel,
      phase: effectivePhase,
      mitre: effectiveMitre,
      phaseRank: effectiveRank,
    };
    if (effectiveRank >= 0) {
      if (effectiveRank > maxPhaseRank) maxPhaseRank = effectiveRank;
      if (effectivePhase && !phaseByRank.has(effectiveRank)) {
        phaseByRank.set(effectiveRank, effectivePhase);
      }
    }
  };

  if (Array.isArray(catalogRows)) {
    for (const r of catalogRows) {
      const code = asStr(r?.code);
      if (!code) continue;
      const rawRank = r?.phase_rank;
      const rankNum = rawRank !== undefined && rawRank !== null && asStr(rawRank) !== ''
        ? Number(rawRank)
        : -1;
      registerMeta(
        code,
        asStr(r.label),
        asStr(r.phase),
        asStr(r.mitre).replace(/,+$/, ''),
        rankNum,
      );
    }
  }

  if (Array.isArray(dataRowLists)) {
    for (const list of dataRowLists) {
      if (!Array.isArray(list)) continue;
      for (const r of list) {
        if (!r) continue;
        const codes = parseCsvList(r.suspicions);
        if (codes.length === 0) continue;
        const texts = parseParallelTextList(r.suspicion_text, codes.length);
        const phases = parseParallelTextList(r.phase, codes.length);
        const ranks = parseCsvList(r.phase_rank);
        for (let i = 0; i < codes.length; i += 1) {
          const rStr = ranks[i] ?? '';
          const rNum = rStr !== '' ? Number(rStr) : -1;
          registerMeta(codes[i], texts[i] || '', phases[i] || '', '', rNum);
        }
      }
    }
  }

  // Bar length comes directly from the highest phase_rank in the data (0..maxPhaseRank)
  const phaseOrder: string[] = [];
  if (maxPhaseRank >= 0) {
    for (let rk = 0; rk <= maxPhaseRank; rk += 1) {
      phaseOrder.push(phaseByRank.get(rk) || `Phase ${rk + 1}`);
    }
  } else {
    const seen = new Set<string>();
    for (const meta of Object.values(catalog)) {
      if (meta.phase && !seen.has(meta.phase)) {
        seen.add(meta.phase);
        phaseOrder.push(meta.phase);
      }
    }
  }

  return { catalog, phaseOrder };
}

export function cleanAlertCaption(text: string, rule: string): string {
  let out = text.trim();
  if (rule && out.startsWith(`${rule} `)) {
    out = out.slice(rule.length + 1).trim();
  }
  return out;
}

export function parseCheckRow(r: Record<string, any>): IncidentCheckItem {
  let parsedFields: Record<string, any> = {};
  const rawFields = asStr(r.fields);
  if (rawFields.startsWith('{')) {
    try {
      parsedFields = JSON.parse(rawFields);
    } catch {
      parsedFields = {};
    }
  }
  const rawUids = r.unique_ids ?? parsedFields.unique_ids;
  let uniqueIds: string[] = [];
  if (Array.isArray(rawUids)) {
    uniqueIds = rawUids.map((u) => asStr(u)).filter(Boolean);
  } else if (typeof rawUids === 'string' && rawUids.trim() !== '') {
    const trimmed = rawUids.trim();
    if (trimmed.startsWith('[')) {
      try {
        const arr = JSON.parse(trimmed);
        if (Array.isArray(arr)) uniqueIds = arr.map((u) => asStr(u)).filter(Boolean);
      } catch {
        uniqueIds = [];
      }
    } else {
      uniqueIds = trimmed.split(',').map((u) => u.trim()).filter(Boolean);
    }
  }
  const witnessTable = asStr(r.witness_table || parsedFields.witness_table || r.source_table);
  const rowTsSec = toEpochSeconds(r.row_ts ?? parsedFields.row_ts ?? 0);
  return {
    checkId: asStr(r.check_id),
    answer: asStr(r.answer),
    question: asStr(r.question || r.check_id),
    table: witnessTable,
    uniqueIds,
    rowTsSec,
  };
}

export function partitionChecksForNode(
  checks: IncidentCheckItem[],
  nodeUids: Set<string>,
): { provenByThis: IncidentCheckItem[]; alsoTrueOfPod: IncidentCheckItem[] } {
  const provenByThis: IncidentCheckItem[] = [];
  const alsoTrueOfPod: IncidentCheckItem[] = [];
  for (const c of checks) {
    if (nodeUids.size > 0 && c.uniqueIds.length > 0 && c.uniqueIds.some((u) => nodeUids.has(u))) {
      provenByThis.push(c);
    } else {
      alsoTrueOfPod.push(c);
    }
  }
  return { provenByThis, alsoTrueOfPod };
}

export function relatedFactsForFact(fact: IncidentFact, allFacts: IncidentFact[]): IncidentFact[] {
  if (fact.orderIds.length === 0) return [];
  const orderSet = new Set(fact.orderIds);
  return allFacts.filter(
    (other) => other.id !== fact.id && other.orderIds.some((oid) => orderSet.has(oid)),
  );
}

export function sortIncidents(records: IncidentRecord[], mode: IncidentSortMode = 'newest'): IncidentRecord[] {
  const copy = [...records];
  if (mode === 'phases') {
    copy.sort(
      (a, b) => (b.phases.length - a.phases.length)
        || (b.factCountSummary - a.factCountSummary)
        || (b.pods.length - a.pods.length)
        || (b.maxEpochSec - a.maxEpochSec)
        || a.incident.localeCompare(b.incident),
    );
    return copy;
  }
  copy.sort(
    (a, b) => (b.maxEpochSec - a.maxEpochSec)
      || (b.factCountSummary - a.factCountSummary)
      || (b.events.length - a.events.length)
      || a.incident.localeCompare(b.incident),
  );
  return copy;
}

export function collapseDirectoryLabel(kind: Exclude<IncidentEntityKind, 'workload'>, what: string): string {
  if (kind !== 'file') return what;
  const parts = what.split('/');
  if (parts.length > 4) {
    return `${parts.slice(0, 4).join('/')}/…`;
  }
  const tail = parts.length > 2 ? '…' : (parts[parts.length - 1] || '');
  return `${parts.slice(0, -1).join('/')}/${tail}`;
}

export function buildIncidentCatalogFromTables(
  inputs: IncidentTableInputs,
  catalog: Record<string, TtpMetadata>,
  phaseOrder: string[],
): IncidentRecord[] {
  const topoRows = inputs.topologyRows || [];
  const factsRows = inputs.factsRows || [];
  const alertsRows = inputs.alertsRows || [];
  const incidentsRows = inputs.incidentsRows || [];

  const incKeys = new Set<string>();
  for (const list of [incidentsRows, factsRows, alertsRows, topoRows]) {
    for (const r of list) {
      const k = asStr(r?.incident);
      if (k) incKeys.add(k);
    }
  }

  const summaryByIncHost = new Map<string, Map<string, Record<string, any>>>();
  for (const r of incidentsRows) {
    const k = asStr(r?.incident);
    if (!k) continue;
    const host = asStr(r?.hostname) || '__default__';
    let hostMap = summaryByIncHost.get(k);
    if (!hostMap) {
      hostMap = new Map<string, Record<string, any>>();
      summaryByIncHost.set(k, hostMap);
    }
    const prev = hostMap.get(host);
    if (!prev) {
      hostMap.set(host, { ...r });
      continue;
    }
    const prevLast = toEpochSeconds(prev.last);
    const curLast = toEpochSeconds(r.last);
    const prevFirst = toEpochSeconds(prev.first);
    const curFirst = toEpochSeconds(r.first);
    const mergedFirst = prevFirst > 0 && curFirst > 0
      ? Math.min(prevFirst, curFirst)
      : (prevFirst || curFirst);
    hostMap.set(host, {
      ...prev,
      first: mergedFirst,
      last: Math.max(prevLast, curLast),
      pods: Math.max(Number(prev.pods) || 0, Number(r.pods) || 0),
      facts: Math.max(Number(prev.facts) || 0, Number(r.facts) || 0),
      alerts: Math.max(Number(prev.alerts ?? prev.edges) || 0, Number(r.alerts ?? r.edges) || 0),
      reported: (parseReportedFlag(prev.reported, false) || parseReportedFlag(r.reported, false)) ? 1 : 0,
      suspicions: Array.from(new Set([
        ...parseCsvList(prev.suspicions),
        ...parseCsvList(r.suspicions),
      ])).join(','),
      phase_rank: Array.from(new Set([
        ...parseCsvList(prev.phase_rank),
        ...parseCsvList(r.phase_rank),
      ])).join(','),
    });
  }

  const summaryByInc = new Map<string, Record<string, any>>();
  summaryByIncHost.forEach((hostMap, k) => {
    let merged: Record<string, any> | undefined;
    hostMap.forEach((r) => {
      if (!merged) {
        merged = { ...r };
        return;
      }
      const prevFirst = toEpochSeconds(merged.first);
      const curFirst = toEpochSeconds(r.first);
      const mergedFirst = prevFirst > 0 && curFirst > 0
        ? Math.min(prevFirst, curFirst)
        : (prevFirst || curFirst);
      merged = {
        ...merged,
        first: mergedFirst,
        last: Math.max(toEpochSeconds(merged.last), toEpochSeconds(r.last)),
        pods: Math.max(Number(merged.pods) || 0, Number(r.pods) || 0),
        facts: (Number(merged.facts) || 0) + (Number(r.facts) || 0),
        alerts: (Number(merged.alerts ?? merged.edges) || 0) + (Number(r.alerts ?? r.edges) || 0),
        reported: (parseReportedFlag(merged.reported, false) || parseReportedFlag(r.reported, false)) ? 1 : 0,
        suspicions: Array.from(new Set([
          ...parseCsvList(merged.suspicions),
          ...parseCsvList(r.suspicions),
        ])).join(','),
        phase_rank: Array.from(new Set([
          ...parseCsvList(merged.phase_rank),
          ...parseCsvList(r.phase_rank),
        ])).join(','),
      };
    });
    if (merged) {
      summaryByInc.set(k, merged);
    }
  });

  const records: IncidentRecord[] = [];

  incKeys.forEach((incKey) => {
    const incTopo = topoRows.filter((r) => asStr(r?.incident) === incKey);
    const incFactRows = factsRows.filter((r) => asStr(r?.incident) === incKey);
    const incAlertRows = alertsRows.filter((r) => asStr(r?.incident) === incKey);
    const incSummary = summaryByInc.get(incKey);

    const causes: IncidentCause[] = [];
    const causeByOrder = new Map<string, IncidentCause>();
    const causesByPod = new Map<string, IncidentCause[]>();
    const podSet = new Set<string>();
    const reportedPodSet = new Set<string>();
    const podFullByShort: Record<string, string> = {};
    let runId = '';

    const registerPod = (podRaw: string, podFullRaw = '', isReported = false) => {
      const p = podRaw.trim();
      if (!p) return;
      podSet.add(p);
      if (isReported) {
        reportedPodSet.add(p);
      }
      const pf = podFullRaw.trim() || (p.includes('/') ? p : '');
      if (pf && !podFullByShort[p]) podFullByShort[p] = pf;
    };

    for (const r of incTopo) {
      const rule = asStr(r.rule);
      const dstKind = asStr(r.dst_kind).toLowerCase();
      const rRun = asStr(r.run_id || r.run);
      if (!runId && rRun) runId = rRun;

      if (rule === 'cause' || dstKind === 'workload') {
        const caller = asStr(r.src_entity);
        const pod = asStr(r.dst_entity);
        registerPod(caller);
        registerPod(pod, asStr(r.pod_full));
        const orderId = asStr(r.order_id) || asStr(r.uid);
        const cObj: IncidentCause = {
          orderId,
          caller,
          pod,
          proto: asStr(r.protocol),
          port: Number(r.port) || 0,
          reqEpochSec: toEpochSeconds(r.event_time ?? r.t),
          setOffBy: asStr(r.set_off_by),
          link: parseCausalLink(r.link),
          ttps: parseCsvList(r.suspicions),
        };
        causes.push(cObj);
        if (orderId) causeByOrder.set(orderId, cObj);
        if (pod) {
          const list = causesByPod.get(pod) || [];
          list.push(cObj);
          causesByPod.set(pod, list);
        }
      } else {
        registerPod(asStr(r.src_entity), asStr(r.pod_full));
      }
    }
    causesByPod.forEach((list) => {
      list.sort((a, b) => a.reqEpochSec - b.reqEpochSec);
    });

    // Build alert events from explicit `alerts` table if present, else from non-cause `topology` rows
    const rawEvents: IncidentEvent[] = [];
    const seenAlertIds = new Set<string>();
    let seq = 0;

    const pushAlertRow = (r: Record<string, any>, fallbackPod = '', fallbackProto = '', fallbackWhat = '') => {
      const rule = asStr(r.rule);
      const dstKind = asStr(r.dst_kind).toLowerCase();
      if (rule === 'cause' || dstKind === 'workload') return null;

      const pod = asStr(r.src_entity) || fallbackPod;
      const proto = asStr(r.protocol) || fallbackProto;
      const artKind = inferArtifactKind(proto, dstKind);
      const rawWhat = asStr(r.dst_entity) || fallbackWhat || asStr(r.text) || rule;
      const what = artKind === 'name' ? rawWhat.replace(/\.+$/, '') : rawWhat;
      if (!pod || !what) return null;

      const orderId = asStr(r.order_id) || asStr(r.uid) || `${incKey}#a${seq}`;
      const uid = asStr(r.uid);
      const dedupKey = `${uid}|${orderId}|${rule}|${asStr(r.event_time ?? r.t)}|${what}`;
      seq += 1;

      const epochSec = toEpochSeconds(r.event_time ?? r.t);
      const cause = causeByOrder.get(orderId) || findCauseForPodAt(causesByPod, pod, epochSec);
      const ttps = parseCsvList(r.suspicions);
      if (ttps.length === 0 && cause) {
        ttps.push(...cause.ttps);
      }
      const provenTtps = parseCsvList(r.proven_suspicions);
      const verdict = asStr(r.verdict).toLowerCase();
      const reported = parseReportedFlag(r.reported, false);
      registerPod(pod, asStr(r.pod_full), reported);
      const rowLink = parseCausalLink(r.link);
      const effectiveLink = rowLink !== 'missing' ? rowLink : (cause ? cause.link : 'missing');
      const setOffBy = asStr(r.set_off_by) || (cause ? cause.setOffBy : '');
      const caller = (cause ? cause.caller : '')
        || extractIncidentEntryCaller(asStr(r.incident) || incKey, pod, effectiveLink);
      if (caller) registerPod(caller);
      const pFull = asStr(r.pod_full) || podFullByShort[pod] || pod;

      const ev: IncidentEvent = {
        id: `${uid || orderId}#${seq}`,
        orderId,
        uid,
        incident: incKey,
        runId: asStr(r.run_id || r.run) || runId,
        pod,
        podFull: pFull,
        kind: artKind,
        what,
        rule,
        text: asStr(r.text) || what,
        verdict,
        reported,
        ttps,
        provenTtps,
        epochSec,
        relSec: 0,
        caller,
        reqSummary: setOffBy || (cause && cause.proto ? `${cause.proto}${cause.port ? `:${cause.port}` : ''}` : ''),
        reqEpochSec: cause && cause.reqEpochSec > 0 ? cause.reqEpochSec : epochSec,
        link: effectiveLink,
      };
      if (!seenAlertIds.has(dedupKey)) {
        seenAlertIds.add(dedupKey);
        rawEvents.push(ev);
      }
      return ev;
    };

    const alertSourceRows = incAlertRows.length > 0
      ? incAlertRows
      : (incFactRows.length === 0 ? incTopo : []);
    for (const r of alertSourceRows) {
      pushAlertRow(r);
    }

    // Index alerts by order_id for O(1) fact -> alerts attachment
    const eventsByOrder = new Map<string, IncidentEvent[]>();
    const recordEventOrder = (ev: IncidentEvent) => {
      if (!ev.orderId) return;
      const list = eventsByOrder.get(ev.orderId) || [];
      if (!list.includes(ev)) list.push(ev);
      eventsByOrder.set(ev.orderId, list);
    };
    rawEvents.forEach(recordEventOrder);

    // Build proven facts from `facts` table (or from topology fact rows if `check_id` is carried inline)
    const factSourceRows = incFactRows.length > 0
      ? incFactRows
      : incTopo.filter((r) => asStr(r.check_id || r.check) !== '');
    const factsMap = new Map<string, IncidentFact>();
    const provenOrderIds = new Set<string>();

    for (const r of factSourceRows) {
      const pod = asStr(r.src_entity);
      const checkId = asStr(r.check_id || r.check);
      const artKind = inferArtifactKind(asStr(r.protocol), asStr(r.dst_kind));
      const rawWhat = asStr(r.dst_entity);
      const what = artKind === 'name' ? rawWhat.replace(/\.+$/, '') : rawWhat;
      if (!pod || !what || !checkId) continue;
      const verdict = asStr(r.verdict).toLowerCase();
      const isReportedFact = parseReportedFlag(r.reported, checkId === 'RE1');
      const rowTone: IncidentTone = isReportedFact ? 'red' : (verdict === 'gap' ? 'gap' : 'yellow');
      registerPod(pod, asStr(r.pod_full), isReportedFact);

      const orderIds = parseCsvList(r.order_ids);
      const inlineAlerts: IncidentEvent[] = [];
      if (Array.isArray(r.alerts)) {
        for (const aObj of r.alerts) {
          if (aObj && typeof aObj === 'object') {
            const ev = pushAlertRow(
              { ...aObj, link: aObj.link ?? r.link, set_off_by: aObj.set_off_by ?? r.set_off_by },
              pod,
              asStr(r.protocol),
              what,
            );
            if (ev) {
              recordEventOrder(ev);
              inlineAlerts.push(ev);
              if (ev.orderId && !orderIds.includes(ev.orderId)) {
                orderIds.push(ev.orderId);
              }
            }
          }
        }
      }

      for (const oid of orderIds) provenOrderIds.add(oid);

      const epochSec = toEpochSeconds(r.event_time ?? r.t);
      const firstOrderCause = orderIds.map((oid) => causeByOrder.get(oid)).find(Boolean)
        || findCauseForPodAt(causesByPod, pod, epochSec);
      const rowLink = parseCausalLink(r.link);
      const effectiveLink = rowLink !== 'missing'
        ? rowLink
        : (firstOrderCause ? firstOrderCause.link : 'missing');
      const setOffBy = asStr(r.set_off_by) || (firstOrderCause ? firstOrderCause.setOffBy : '');
      const caller = (firstOrderCause ? firstOrderCause.caller : '')
        || extractIncidentEntryCaller(asStr(r.incident) || incKey, pod, effectiveLink);
      if (caller) registerPod(caller);
      const pFull = asStr(r.pod_full) || podFullByShort[pod] || pod;

      const fKey = `${incKey}|${pod}|${checkId}|${what}`;
      const rowTtps = parseCsvList(r.suspicions);
      const checkLabel = asStr(r.check_text || r.check_label || r.question);
      const existing = factsMap.get(fKey);
      if (existing) {
        if (epochSec > 0 && (existing.epochSec === 0 || epochSec < existing.epochSec)) {
          existing.epochSec = epochSec;
        }
        if (!existing.checkLabel && checkLabel) {
          existing.checkLabel = checkLabel;
        }
        for (const oid of orderIds) {
          if (!existing.orderIds.includes(oid)) existing.orderIds.push(oid);
        }
        for (const t of rowTtps) {
          if (!existing.ttps.includes(t)) existing.ttps.push(t);
        }
        for (const ia of inlineAlerts) {
          if (!existing.alerts.some((x) => x.id === ia.id)) existing.alerts.push(ia);
        }
        existing.tone = mergeTone(existing.tone, rowTone);
        if (isReportedFact && !existing.reported) {
          existing.reported = true;
        }
        if (verdict && existing.verdict !== 'malicious') {
          existing.verdict = verdict;
        }
        const numericAlerts = typeof r.alerts === 'number' || typeof r.alerts === 'string'
          ? Number(r.alerts) || 0
          : 0;
        existing.alertCount = Math.max(
          existing.alertCount, numericAlerts, existing.alerts.length, existing.orderIds.length,
        );
      } else {
        const matchedAlerts: IncidentEvent[] = [...inlineAlerts];
        for (const oid of orderIds) {
          for (const ev of eventsByOrder.get(oid) || []) {
            if (!matchedAlerts.some((x) => x.id === ev.id)) matchedAlerts.push(ev);
          }
        }
        const explicitCount = !Array.isArray(r.alerts) ? (Number(r.alerts) || 0) : r.alerts.length;
        const alertCount = Math.max(explicitCount, matchedAlerts.length, orderIds.length, 1);
        factsMap.set(fKey, {
          id: fKey,
          incident: incKey,
          runId: asStr(r.run_id || r.run) || runId,
          pod,
          podFull: pFull,
          kind: artKind,
          what,
          checkId,
          checkLabel,
          witnessTable: asStr(r.witness_table),
          uniqueId: asStr(r.unique_id),
          verdict,
          reported: isReportedFact,
          tone: rowTone,
          epochSec,
          relSec: 0,
          alertCount,
          orderIds,
          ttps: rowTtps,
          alerts: matchedAlerts,
          caller,
          reqSummary: setOffBy || (firstOrderCause && firstOrderCause.proto
            ? `${firstOrderCause.proto}${firstOrderCause.port ? `:${firstOrderCause.port}` : ''}`
            : ''),
          reqEpochSec: firstOrderCause && firstOrderCause.reqEpochSec > 0 ? firstOrderCause.reqEpochSec : epochSec,
          link: effectiveLink,
        });
      }
    }

    const facts = Array.from(factsMap.values());

    // Attach any alerts discovered via `eventsByOrder` and sort each fact's alerts newest-first
    for (const f of facts) {
      for (const oid of f.orderIds) {
        for (const ev of eventsByOrder.get(oid) || []) {
          if (!f.alerts.some((x) => x.id === ev.id)) {
            f.alerts.push(ev);
          }
        }
      }
      f.alerts.sort((a, b) => b.epochSec - a.epochSec);
      f.alertCount = Math.max(f.alertCount, f.alerts.length);
    }

    // Partition alerts that lead to no named fact into one folded bucket per pod (newest-first)
    const unprovenByPod: Record<string, IncidentEvent[]> = {};
    if (facts.length > 0 || incFactRows.length > 0 || incAlertRows.length > 0) {
      for (const ev of rawEvents) {
        const hasProof = ev.orderId && provenOrderIds.has(ev.orderId);
        if (!hasProof) {
          if (!unprovenByPod[ev.pod]) unprovenByPod[ev.pod] = [];
          unprovenByPod[ev.pod].push(ev);
        }
      }
      for (const p of Object.keys(unprovenByPod)) {
        unprovenByPod[p].sort((a, b) => b.epochSec - a.epochSec);
      }
    }

    // Compute incident epoch bounds from facts, alerts, causes, or summary row
    const allEpochs: number[] = [];
    for (const f of facts) {
      if (f.epochSec > 0) allEpochs.push(f.epochSec);
      if (f.reqEpochSec > 0) allEpochs.push(f.reqEpochSec);
    }
    for (const ev of rawEvents) {
      if (ev.epochSec > 0) allEpochs.push(ev.epochSec);
      if (ev.reqEpochSec > 0) allEpochs.push(ev.reqEpochSec);
    }
    for (const c of causes) {
      if (c.reqEpochSec > 0) allEpochs.push(c.reqEpochSec);
    }
    if (incSummary) {
      const fTs = toEpochSeconds(incSummary.first);
      const lTs = toEpochSeconds(incSummary.last);
      if (fTs > 0) allEpochs.push(fTs);
      if (lTs > 0) allEpochs.push(lTs);
    }

    if (facts.length === 0 && rawEvents.length === 0 && !incSummary) return;

    const minEpoch = allEpochs.length > 0 ? Math.min(...allEpochs) : 0;
    const maxEpoch = allEpochs.length > 0 ? Math.max(...allEpochs) : 0;
    const durationSec = Math.max(1, maxEpoch - minEpoch);

    rawEvents.sort((a, b) => a.epochSec - b.epochSec);
    for (const ev of rawEvents) {
      ev.relSec = Math.max(0, ev.epochSec - minEpoch);
    }
    facts.sort((a, b) => (a.epochSec - b.epochSec) || a.what.localeCompare(b.what));
    for (const f of facts) {
      f.relSec = Math.max(0, f.epochSec - minEpoch);
    }

    const ttpSet = new Set<string>();
    for (const f of facts) {
      for (const t of f.ttps) ttpSet.add(t);
    }
    for (const ev of rawEvents) {
      for (const t of ev.ttps) ttpSet.add(t);
    }
    for (const c of causes) {
      for (const t of c.ttps) ttpSet.add(t);
    }
    if (incSummary && incSummary.suspicions) {
      for (const t of parseCsvList(incSummary.suspicions)) ttpSet.add(t);
    }
    const ttps = Array.from(ttpSet);
    const rankSet = new Set<number>();
    for (const t of ttps) {
      const rk = catalog[t]?.phaseRank;
      if (rk !== undefined && rk >= 0) rankSet.add(rk);
    }
    if (incSummary && incSummary.phase_rank) {
      for (const rs of parseCsvList(incSummary.phase_rank)) {
        const rn = Number(rs);
        if (Number.isFinite(rn) && rn >= 0) rankSet.add(Math.floor(rn));
      }
    }
    const phaseRanks = Array.from(rankSet).sort((a, b) => a - b);
    const redRankSet = new Set<number>();
    for (const f of facts) {
      if (!f.reported) continue;
      if (f.checkId === 'RE1' && catalog.RE1 && catalog.RE1.phaseRank >= 0) {
        redRankSet.add(catalog.RE1.phaseRank);
      }
      for (const t of f.ttps) {
        const rk = catalog[t]?.phaseRank;
        if (rk !== undefined && rk >= 0) redRankSet.add(rk);
      }
    }
    for (const ev of rawEvents) {
      if (!ev.reported) continue;
      for (const t of ev.ttps) {
        const rk = catalog[t]?.phaseRank;
        if (rk !== undefined && rk >= 0) redRankSet.add(rk);
      }
    }
    if (
      redRankSet.size === 0
      && phaseRanks.length === 1
      && (reportedPodSet.size > 0 || (incSummary && parseReportedFlag(incSummary.reported, false)))
    ) {
      redRankSet.add(phaseRanks[0]);
    }
    const redPhaseRanks = Array.from(redRankSet).sort((a, b) => a - b);
    const phases = phaseRanks.length > 0
      ? phaseRanks.map((rk) => phaseOrder[rk] || `Phase ${rk + 1}`)
      : Array.from(new Set(ttps.map((t) => catalog[t]?.phase || t).filter(Boolean)));

    const summaryFacts = incSummary ? (Number(incSummary.facts) || 0) : 0;
    const summaryAlerts = incSummary ? (Number(incSummary.alerts ?? incSummary.edges) || 0) : 0;
    const summaryPods = incSummary ? (Number(incSummary.pods) || 0) : 0;

    records.push({
      incident: incKey,
      runId,
      pods: Array.from(podSet),
      reportedPods: Array.from(reportedPodSet),
      podCountSummary: Math.max(podSet.size, summaryPods, 1),
      podFullByShort,
      ttps,
      phases,
      phaseRanks,
      redPhaseRanks,
      facts,
      unprovenByPod,
      causes,
      events: rawEvents,
      factCountSummary: Math.max(facts.length, summaryFacts),
      alertCountSummary: Math.max(rawEvents.length, summaryAlerts),
      minEpochSec: minEpoch,
      maxEpochSec: maxEpoch,
      durationSec,
    });
  });

  return sortIncidents(records, 'newest');
}

export function buildIncidentCatalog(
  rows: Array<Record<string, any>>,
  catalog: Record<string, TtpMetadata>,
  phaseOrder: string[],
): IncidentRecord[] {
  return buildIncidentCatalogFromTables({ topologyRows: rows }, catalog, phaseOrder);
}

export function buildIncidentGraph(
  incident: IncidentRecord,
  allIncidents: IncidentRecord[],
  enabledKinds: Set<Exclude<IncidentEntityKind, 'workload'>>,
  showOtherIncidents: boolean,
  timeFraction: number,
  viewMode: IncidentViewMode = 'proven',
  cutoffEpochSec?: number,
): IncidentGraphLayout {
  const limitSec = Math.max(0, Math.min(1, timeFraction)) * incident.durationSec;
  const withinTime = (epochSec: number, relSec: number): boolean => (
    cutoffEpochSec !== undefined && epochSec > 0
      ? epochSec <= cutoffEpochSec + 1e-6
      : relSec <= limitSec + 1e-6
  );
  const nodeById: Record<string, IncidentGraphNode> = {};
  const edgeMap: Record<string, IncidentGraphEdge> = {};
  const reqTimestampsByEdge: Record<string, Set<string>> = {};

  const reportedPodLookup = new Set<string>(incident.reportedPods);
  const provenOrderLookup = new Set<string>(
    incident.facts.filter((f) => f.tone !== 'gap').flatMap((f) => f.orderIds),
  );
  const gapOrderLookup = new Set<string>(
    incident.facts.filter((f) => f.tone === 'gap').flatMap((f) => f.orderIds),
  );
  const redOrderLookup = new Set<string>(
    incident.facts.filter((f) => f.reported).flatMap((f) => f.orderIds),
  );

  const ensureNode = (
    id: string,
    kind: IncidentEntityKind,
    role: IncidentNodeRole,
    tone: IncidentTone,
    label: string,
    pod: string,
    podFull: string,
    off: boolean,
  ): IncidentGraphNode => {
    if (!nodeById[id]) {
      const isPodReported = kind === 'workload' && reportedPodLookup.has(pod);
      nodeById[id] = {
        id,
        kind,
        role,
        tone: isPodReported ? 'red' : tone,
        reported: isPodReported || tone === 'red',
        label,
        pod,
        podFull,
        off,
        badgeCount: 0,
        events: [],
        moreCount: 0,
        x: 0,
        y: 0,
        w: kind === 'workload' ? 215 : 320,
        h: 38,
      };
    }
    return nodeById[id];
  };

  const addCausalEdge = (
    caller: string,
    pod: string,
    link: CausalLinkState,
    reqEpochSec: number,
    reqSummary: string,
    ev?: IncidentEvent,
  ) => {
    if (!caller || caller === pod || link === 'none') return;
    const callerId = `p:${caller}`;
    const podId = `p:${pod}`;
    ensureNode(
      callerId, 'workload', 'workload', 'grey',
      caller, caller, incident.podFullByShort[caller] || caller, false,
    );
    ensureNode(
      podId, 'workload', 'workload', 'grey',
      pod, pod, incident.podFullByShort[pod] || pod, false,
    );
    const eKey = `${callerId}>${podId}`;
    if (!edgeMap[eKey]) {
      edgeMap[eKey] = {
        id: eKey,
        src: callerId,
        dst: podId,
        cause: true,
        tone: 'grey',
        off: false,
        hit: false,
        link,
        requestCount: 0,
        requests: [],
        events: [],
      };
      reqTimestampsByEdge[eKey] = new Set<string>();
    }
    const edge = edgeMap[eKey];
    if (ev && !edge.events.includes(ev)) {
      edge.events.push(ev);
    }
    edge.link = mergeCausalLink(edge.link, link);
    const reqKey = `${Math.round(reqEpochSec * 1000)}|${reqSummary}`;
    reqTimestampsByEdge[eKey].add(reqKey);
    edge.requestCount = reqTimestampsByEdge[eKey].size;
    if (reqSummary && !edge.requests.includes(reqSummary)) {
      edge.requests.push(reqSummary);
    }
  };

  // Explicit cause rows always establish caller -> pod edges within the time limit
  for (const c of incident.causes) {
    const cRelSec = Math.max(0, c.reqEpochSec - incident.minEpochSec);
    if (withinTime(c.reqEpochSec, cRelSec)) {
      const summary = c.setOffBy || (c.proto ? `${c.proto}${c.port ? `:${c.port}` : ''}` : '');
      addCausalEdge(c.caller, c.pod, c.link, c.reqEpochSec, summary);
    }
  }

  const useProvenMode = viewMode === 'proven'
    && (incident.facts.length > 0 || Object.keys(incident.unprovenByPod).length > 0);

  if (useProvenMode) {
    const addFact = (f: IncidentFact, off: boolean) => {
      if (!off && !withinTime(f.epochSec, f.relSec)) return;
      const visibleAlerts = off
        ? f.alerts
        : f.alerts.filter((al) => withinTime(al.epochSec, al.relSec));
      const podId = `p:${f.pod}`;
      const podNode = ensureNode(podId, 'workload', 'workload', 'grey', f.pod, f.pod, f.podFull || f.pod, false);
      if (!off) {
        for (const al of visibleAlerts) {
          if (!podNode.events.includes(al)) podNode.events.push(al);
        }
        const causeEv = cutoffEpochSec !== undefined
          ? visibleAlerts[0]
          : (visibleAlerts[0] || f.alerts[0]);
        addCausalEdge(f.caller, f.pod, f.link, f.reqEpochSec, f.reqSummary, causeEv);
      }

      if (!enabledKinds.has(f.kind)) return;
      const factNodeId = `${off ? 'of:' : 'f:'}${f.pod}|${f.checkId}|${f.what}`;
      const factNode = ensureNode(factNodeId, f.kind, 'fact', f.tone, f.what, f.pod, f.podFull || f.pod, off);
      factNode.fact = f;
      factNode.tone = f.tone;
      factNode.reported = f.reported;
      factNode.badgeCount = (!off && f.alerts.length > 0 && visibleAlerts.length < f.alerts.length)
        ? Math.max(1, visibleAlerts.length)
        : f.alertCount;
      factNode.events = visibleAlerts;

      const edgeKey = `${podId}>${factNodeId}${off ? '!' : ''}`;
      if (!edgeMap[edgeKey]) {
        edgeMap[edgeKey] = {
          id: edgeKey,
          src: podId,
          dst: factNodeId,
          cause: false,
          tone: f.tone,
          off,
          hit: !off,
          link: f.link,
          requestCount: 0,
          requests: [],
          events: [...visibleAlerts],
        };
      }
    };

    for (const f of incident.facts) {
      addFact(f, false);
    }

    // Folded per-pod node for alerts that lead to no named fact ('n alerts without a proof')
    for (const [pod, upList] of Object.entries(incident.unprovenByPod)) {
      const visible = upList.filter((ev) => withinTime(ev.epochSec, ev.relSec));
      if (visible.length === 0) continue;
      const podFull = visible[0].podFull || incident.podFullByShort[pod] || pod;
      const podId = `p:${pod}`;
      const podNode = ensureNode(podId, 'workload', 'workload', 'grey', pod, pod, podFull, false);
      for (const ev of visible) {
        if (!podNode.events.includes(ev)) podNode.events.push(ev);
        addCausalEdge(ev.caller, ev.pod, ev.link, ev.reqEpochSec, ev.reqSummary, ev);
      }

      if (!enabledKinds.has('other')) continue;
      const hasProvenTtp = visible.some((ev) => ev.ttps.length > 0 || ev.reported);
      const anyReported = visible.some((ev) => ev.reported);
      const foldTone: IncidentTone = hasProvenTtp ? (anyReported ? 'red' : 'yellow') : 'grey';
      const foldLabel = hasProvenTtp
        ? (visible.length === 1
          ? '1 proven alert (case evidence)'
          : `${visible.length} proven alerts (case evidence)`)
        : (visible.length === 1
          ? '1 alert without a proof'
          : `${visible.length} alerts without a proof`);
      const foldId = `u:${pod}`;
      const foldNode = ensureNode(foldId, 'other', 'unproven', foldTone, foldLabel, pod, podFull, false);
      foldNode.tone = foldTone;
      foldNode.reported = anyReported;
      foldNode.badgeCount = visible.length;
      foldNode.events = visible;

      const edgeKey = `${podId}>${foldId}`;
      edgeMap[edgeKey] = {
        id: edgeKey,
        src: podId,
        dst: foldId,
        cause: false,
        tone: foldTone,
        off: false,
        hit: hasProvenTtp,
        link: visible[0].link,
        requestCount: 0,
        requests: [],
        events: visible,
      };
    }

    if (showOtherIncidents) {
      const podLookup = new Set(incident.pods);
      for (const other of allIncidents) {
        if (other.incident === incident.incident) continue;
        if (incident.runId && other.runId && other.runId !== incident.runId) continue;
        for (const f of other.facts) {
          if (podLookup.has(f.pod)) {
            addFact({ ...f, fromIncident: other.incident }, true);
          }
        }
      }
    }
  } else {
    // 'Alerts' mode (today's form: one node per alerted entity)
    const addAlertEvent = (ev: IncidentEvent, off: boolean) => {
      if (!off && !withinTime(ev.epochSec, ev.relSec)) return;
      const podId = `p:${ev.pod}`;
      const podNode = ensureNode(podId, 'workload', 'workload', 'grey', ev.pod, ev.pod, ev.podFull || ev.pod, false);
      if (!off) {
        podNode.events.push(ev);
        addCausalEdge(ev.caller, ev.pod, ev.link, ev.reqEpochSec, ev.reqSummary, ev);
      }

      if (!enabledKinds.has(ev.kind)) return;
      const hasLinkedCause = Boolean(ev.caller || ev.reqSummary) && ev.link !== 'none';
      const keepExact = ev.ttps.length > 0 && hasLinkedCause && !off;
      const displayWhat = keepExact ? ev.what : collapseDirectoryLabel(ev.kind, ev.what);
      const isEvRed = ev.reported || redOrderLookup.has(ev.orderId);
      const isEvGap = !isEvRed && (
        ev.verdict === 'gap'
        || (gapOrderLookup.has(ev.orderId) && !provenOrderLookup.has(ev.orderId))
      );
      const evTone: IncidentTone = isEvRed
        ? 'red'
        : isEvGap
          ? 'gap'
          : (ev.ttps.length > 0 || ev.provenTtps.length > 0 || provenOrderLookup.has(ev.orderId) ? 'yellow' : 'grey');
      const artId = `${off ? 'o:' : 't:'}${ev.pod}|${ev.kind}|${displayWhat}`;
      const artNode = ensureNode(artId, ev.kind, 'alert', evTone, displayWhat, ev.pod, ev.podFull || ev.pod, off);
      artNode.events.push(ev);
      artNode.tone = mergeTone(artNode.tone, evTone);
      if (artNode.tone === 'red') {
        artNode.reported = true;
      }
      artNode.badgeCount = artNode.events.length;

      const artEdgeKey = `${podId}>${artId}${off ? '!' : ''}`;
      if (!edgeMap[artEdgeKey]) {
        edgeMap[artEdgeKey] = {
          id: artEdgeKey,
          src: podId,
          dst: artId,
          cause: false,
          tone: artNode.tone,
          off,
          hit: !off,
          link: ev.link,
          requestCount: 0,
          requests: [],
          events: [],
        };
      }
      edgeMap[artEdgeKey].tone = artNode.tone;
      edgeMap[artEdgeKey].events.push(ev);
    };

    for (const ev of incident.events) {
      addAlertEvent(ev, false);
    }

    if (showOtherIncidents) {
      const podLookup = new Set(incident.pods);
      for (const other of allIncidents) {
        if (other.incident === incident.incident) continue;
        if (incident.runId && other.runId && other.runId !== incident.runId) continue;
        for (const ev of other.events) {
          if (podLookup.has(ev.pod)) {
            addAlertEvent({ ...ev, fromIncident: other.incident }, true);
          }
        }
      }
    }

    // Sort each alert node's events newest-first for inspector consistency
    for (const n of Object.values(nodeById)) {
      if (n.role === 'alert') {
        n.events.sort((a, b) => b.epochSec - a.epochSec);
      }
    }
  }

  const pods = Object.values(nodeById).filter((n) => n.kind === 'workload');
  if (pods.length === 0) {
    return { nodes: [], nodeById: {}, edges: [], rootPodId: '' };
  }

  // Sort workload node events newest-first
  for (const p of pods) {
    p.events.sort((a, b) => b.epochSec - a.epochSec);
  }

  const incomingCause = new Set<string>();
  for (const e of Object.values(edgeMap)) {
    if (e.cause) incomingCause.add(e.dst);
  }
  const rootCandidates = pods.filter((p) => !incomingCause.has(p.id));
  const root = pods.find((p) => p.label === incident.incident)
    || rootCandidates[0]
    || pods[0];

  const depth: Record<string, number> = { [root.id]: 0 };
  for (let pass = 0; pass < 6; pass += 1) {
    for (const e of Object.values(edgeMap)) {
      if (e.cause && depth[e.src] !== undefined && depth[e.dst] === undefined) {
        depth[e.dst] = depth[e.src] + 1;
      }
    }
  }
  for (const p of pods) {
    if (depth[p.id] === undefined) depth[p.id] = 1;
  }

  const maxDepth = Math.max(0, ...Object.values(depth));
  const sortedPods = [...pods].sort((a, b) => depth[a.id] - depth[b.id]);
  let cursorY = 40;
  const maxShownPerPod = useProvenMode ? 32 : 48;

  for (const p of sortedPods) {
    const isPrimaryCall = (n: IncidentGraphNode): number => (
      n.role === 'fact' && n.fact?.checkId === 'RE1' ? 0 : 1
    );
    const kids = Object.values(nodeById)
      .filter((n) => n.kind !== 'workload' && `p:${n.pod}` === p.id)
      .sort((a, b) => (Number(a.off) - Number(b.off))
        || (Number(a.role === 'unproven') - Number(b.role === 'unproven'))
        || (isPrimaryCall(a) - isPrimaryCall(b))
        || ((a.fact?.relSec ?? a.events[a.events.length - 1]?.relSec ?? 0)
          - (b.fact?.relSec ?? b.events[b.events.length - 1]?.relSec ?? 0)));
    const shown = kids.slice(0, maxShownPerPod);
    for (const dropped of kids.slice(maxShownPerPod)) {
      delete nodeById[dropped.id];
    }
    p.moreCount = Math.max(0, kids.length - shown.length);
    const bandH = Math.max(1, shown.length) * 46;
    const bandTopY = cursorY;
    p.x = 40 + depth[p.id] * 260;
    p.y = bandTopY + bandH / 2 - 19;
    p.w = 210;
    for (let idx = 0; idx < shown.length; idx += 1) {
      const k = shown[idx];
      k.x = 40 + (maxDepth + 1) * 260 + 40;
      k.y = bandTopY + idx * 46;
      k.w = 320;
    }
    cursorY += bandH + 34;
  }

  const validEdges = Object.values(edgeMap).filter((e) => Boolean(nodeById[e.src] && nodeById[e.dst]));
  return {
    nodes: Object.values(nodeById),
    nodeById,
    edges: validEdges,
    rootPodId: root.id,
  };
}
