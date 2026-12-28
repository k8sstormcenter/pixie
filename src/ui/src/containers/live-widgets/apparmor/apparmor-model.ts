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

export type AppArmorAttachedMode = 'Complain' | 'Enforce' | 'Off';

export type LSMEngineKind = 'apparmor' | 'selinux';

export type AppArmorRawStatus = 'ALLOWED' | 'AUDIT' | 'DENIED' | 'SBOB_ALERT' | 'UNKNOWN';

export type AppArmorNoteCategory = 'allowed_beyond' | 'not_expressed' | 'enforce_differences';

export type ProfileRuleDimension = 'exec' | 'file' | 'cap' | 'port' | 'base' | 'other';

export interface LSMProfileLine {
  id: string;
  dimension: ProfileRuleDimension;
  inSbob: boolean;
  origInSbob: boolean;
  declaredSubtract?: boolean;
  sbobSyntax: string;
  apparmorSyntax: string;
  selinuxSyntax: string;
  apparmorConvertible: boolean;
  selinuxConvertible: boolean;
  apparmorMapNote: string;
  selinuxMapNote: string;
  sbobAlertHits: number;
  complainHits: number;
  blockedHits: number;
}

export interface AppArmorKernelEvent {
  key: string;
  namespace: string;
  workloadName: string;
  container: string;
  node: string;
  profile: string;
  rootProfile: string;
  hatChild: string;
  status: AppArmorRawStatus;
  modeAtObservation: string;
  operation: string;
  objectClass: string;
  comm: string;
  target: string;
  requestedMask: string;
  deniedMask: string;
  count: number;
  firstSeen: string;
  lastSeen: string;
  ratelimitSuppressed: number;
}

export interface AppArmorContainerRecord {
  key: string;
  namespace: string;
  workloadKind: string;
  workloadName: string;
  container: string;
  workloadStrategy: string;
  replicas: number;
  sourceProfile: string;
  managedBy: string;
  isUserAuthoredBound: boolean;
  defaultEngine: LSMEngineKind;
  complainProfile: string;
  enforceProfile: string;
  attachedProfile: string;
  attachedMode: AppArmorAttachedMode;
  attachedSpecChecksum: string;
  latestSpecChecksum: string;
  imageDigest: string;
  attachmentPhase: string;
  attachmentMessage: string;
  newerProfileAvailable: boolean;
  spoVersion: string;
  spoStatus: string;
  complainInstalledNodes: number;
  enforceInstalledNodes: number;
  nodesTotal: number;
  enforceInstalledEverywhere: boolean;
  complainInstalledEverywhere: boolean;
  podsAttached: number;
  podsTotal: number;
  nodeErrorMessage: string;
  observationSeconds: number;
  startsUnderProfile: number;
  restartsUnderProfile: number;
  allowedEvents: number;
  auditEvents: number;
  deniedEvents: number;
  windowComplainEvents: number;
  windowBlockedEvents: number;
  windowSbobAlerts: number;
  windowTotalAlerts: number;
  hasEventWindowSource: boolean;
  nodesLogReporting: number;
  ratelimitSuppressed: number;
  notExpressedCount: number;
  allowedBeyondCount: number;
  enforceDifferencesCount: number;
  allowedBeyondNotes: string[];
  notExpressedNotes: string[];
  enforceDifferencesNotes: string[];
  events: AppArmorKernelEvent[];
  lines: LSMProfileLine[];
  eventTimeMs: number;
}

export interface AppArmorSwitchPlan {
  targetMode: 'Enforce' | 'Complain' | 'Off';
  targetProfile: string;
  canExecuteOperatorSwitch: boolean;
  blockReason: string;
  rolloutNotices: string[];
  operatorManifestYaml: string;
  gitopsPatchCommand: string;
}

function asStr(v: unknown): string {
  if (v === null || v === undefined) return '';
  return String(v).trim();
}

export function canonicalImageDigest(raw: string): string {
  const s = asStr(raw);
  if (!s) return '';
  const m = s.match(/sha256:([0-9a-f]{64})/i);
  return m ? `sha256:${m[1].toLowerCase()}` : '';
}

export function sanitizeAttachmentMessage(raw: string): string {
  const s = asStr(raw);
  if (!s) return '';
  return s
    .replace(/\bSPO\b/g, 'LSM')
    .replace(/\btelemetry\b/gi, 'kernel logs')
    .replace(/\blooking safe\b/gi, 'verified')
    .replace(/\bsafe\b/gi, 'verified')
    .replace(/\bready=/gi, 'available=')
    .replace(/\bready\b/gi, 'available');
}

function asInt(v: unknown): number {
  const n = Number(v);
  return Number.isFinite(n) ? Math.max(0, Math.floor(n)) : 0;
}

function toMillis(v: unknown): number {
  if (typeof v === 'number' && Number.isFinite(v)) {
    return v > 1e14 ? Math.floor(v / 1e6) : v;
  }
  const s = asStr(v);
  if (!s) return 0;
  const parsed = Date.parse(s);
  if (Number.isFinite(parsed) && parsed > 0) return parsed;
  const num = Number(s);
  return Number.isFinite(num) ? (num > 1e14 ? Math.floor(num / 1e6) : num) : 0;
}

export function isAppArmorProfileColumns(colNames: string[]): boolean {
  if (!Array.isArray(colNames) || colNames.length === 0) return false;
  const set = new Set(colNames);
  return set.has('complain_profile')
    && set.has('enforce_profile')
    && (set.has('attached_mode') || set.has('active_mode'))
    && set.has('spo_status');
}

export function normalizeAttachedMode(rawMode: string, attachedProfile: string): AppArmorAttachedMode {
  const m = rawMode.toLowerCase();
  if (m === 'enforce' || m === 'enforcing' || m === 'block') return 'Enforce';
  if (m === 'complain' || m === 'permissive') return 'Complain';
  if (m === 'none' || m === 'unattached' || m === 'unconfined' || m === 'off' || m === '') {
    if (!attachedProfile) return 'Off';
    if (attachedProfile.endsWith('-e') || attachedProfile.includes('enforce')) return 'Enforce';
    if (attachedProfile.endsWith('-c') || attachedProfile.includes('complain')) return 'Complain';
    return 'Off';
  }
  return 'Off';
}

export function detectDefaultEngine(
  hostname: string,
  complainProfile: string,
  enforceProfile: string,
  attachedProfile: string,
): LSMEngineKind {
  const combined = `${hostname} ${complainProfile} ${enforceProfile} ${attachedProfile}`.toLowerCase();
  if (combined.includes('selinux') || combined.includes('.process') || combined.includes('rocky')) {
    return 'selinux';
  }
  return 'apparmor';
}

export function splitAppArmorNullHat(profile: string): { rootProfile: string; hatChild: string } {
  const idx = profile.indexOf('//null-');
  if (idx < 0) {
    return { rootProfile: profile, hatChild: '' };
  }
  return {
    rootProfile: profile.slice(0, idx),
    hatChild: profile.slice(idx + '//null-'.length),
  };
}

export function formatObservationDuration(seconds: number): string {
  const sec = Math.max(0, Math.floor(seconds));
  if (sec < 60) return `${sec}s`;
  const mins = Math.floor(sec / 60);
  if (mins < 60) return `${mins}m ${sec % 60}s`;
  const hours = Math.floor(mins / 60);
  return `${hours}h ${mins % 60}m`;
}

function normalizeRawStatus(raw: string): AppArmorRawStatus {
  const u = raw.toUpperCase();
  if (u === 'DENIED' || u === 'BLOCKED') return 'DENIED';
  if (u === 'AUDIT') return 'AUDIT';
  if (u === 'ALLOWED' || u === 'COMPLAIN') return 'ALLOWED';
  if (u === 'SBOB_ALERT' || u === 'SHADOW') return 'SBOB_ALERT';
  return 'UNKNOWN';
}

function normalizeNoteCategory(raw: string): AppArmorNoteCategory {
  const s = raw.toLowerCase();
  if (s === 'allowed_beyond' || s === 'allowedbeyond') return 'allowed_beyond';
  if (s === 'enforce_differences' || s === 'enforcedifferences') return 'enforce_differences';
  return 'not_expressed';
}

interface ParsedOverlapPayload {
  legacyWarnings: string[];
  structuredLines: LSMProfileLine[];
}

function isSubtractedMapNote(note: string): boolean {
  return note.toLowerCase().includes('subtract');
}

function hydrateStructuredLine(raw: any, idx: number): LSMProfileLine | null {
  if (!raw || typeof raw !== 'object') return null;
  const dimRaw = asStr(raw.dimension || raw.kind || 'file').toLowerCase();
  const dimension: ProfileRuleDimension = (
    dimRaw === 'exec' || dimRaw === 'file' || dimRaw === 'cap' || dimRaw === 'port' || dimRaw === 'base'
  ) ? dimRaw : 'other';
  const id = asStr(raw.id);
  const sbobSyntax = asStr(raw.sbob_syntax || raw.sbobSyntax || '—');
  const apparmorSyntax = asStr(raw.apparmor_syntax || raw.apparmorSyntax || '—');
  const selinuxSyntax = asStr(raw.selinux_syntax || raw.selinuxSyntax || '—');
  const apparmorMapNote = asStr(raw.apparmor_map_note || raw.apparmorMapNote || '= Match');
  const selinuxMapNote = asStr(raw.selinux_map_note || raw.selinuxMapNote || '= Match');
  const inSbob = Boolean(raw.in_sbob ?? raw.inSbob);
  const isDeclaredSubtract = !inSbob && (
    id.startsWith('sub-')
    || isSubtractedMapNote(apparmorMapNote)
    || isSubtractedMapNote(selinuxMapNote)
  );
  const origInSbob = raw.orig_in_sbob !== undefined
    ? Boolean(raw.orig_in_sbob)
    : (raw.origInSbob !== undefined ? Boolean(raw.origInSbob) : inSbob);
  const defaultAaConv = dimension === 'exec' || dimension === 'file' || dimension === 'cap';
  const aaConv = raw.apparmor_convertible !== undefined
    ? Boolean(raw.apparmor_convertible)
    : (raw.apparmorConvertible !== undefined ? Boolean(raw.apparmorConvertible) : defaultAaConv);
  const defaultSeConv = dimension === 'port' || dimension === 'cap';
  const seConv = raw.selinux_convertible !== undefined
    ? Boolean(raw.selinux_convertible)
    : (raw.selinuxConvertible !== undefined ? Boolean(raw.selinuxConvertible) : defaultSeConv);
  return {
    id: id || `line-${idx}-${sbobSyntax}-${apparmorSyntax}`,
    dimension,
    inSbob,
    origInSbob,
    declaredSubtract: isDeclaredSubtract,
    sbobSyntax,
    apparmorSyntax,
    selinuxSyntax,
    apparmorConvertible: aaConv,
    selinuxConvertible: seConv,
    apparmorMapNote,
    selinuxMapNote,
    sbobAlertHits: asInt(raw.sbob_alert_hits ?? raw.sbobAlertHits),
    complainHits: asInt(raw.complain_hits ?? raw.complainHits),
    blockedHits: asInt(raw.blocked_hits ?? raw.blockedHits),
  };
}

function isNonNullLine(x: LSMProfileLine | null): x is LSMProfileLine {
  return Boolean(x);
}

function parseOverlapAndStructuredLines(raw: string): ParsedOverlapPayload {
  const trimmed = raw.trim();
  if (!trimmed || trimmed === '[]' || trimmed === 'null') {
    return { legacyWarnings: [], structuredLines: [] };
  }
  if (trimmed.startsWith('{') || trimmed.startsWith('[')) {
    try {
      const parsed = JSON.parse(trimmed);
      if (parsed && typeof parsed === 'object' && !Array.isArray(parsed) && Array.isArray(parsed.lines)) {
        return {
          legacyWarnings: Array.isArray(parsed.warnings)
            ? parsed.warnings.map((x: unknown) => asStr(x)).filter(Boolean)
            : [],
          structuredLines: parsed.lines.map(hydrateStructuredLine).filter(isNonNullLine),
        };
      }
      if (Array.isArray(parsed)) {
        if (parsed.length > 0 && typeof parsed[0] === 'object' && parsed[0] !== null) {
          return {
            legacyWarnings: [],
            structuredLines: parsed.map(hydrateStructuredLine).filter(isNonNullLine),
          };
        }
        return {
          legacyWarnings: parsed.map((x) => asStr(x)).filter(Boolean),
          structuredLines: [],
        };
      }
    } catch {
      // fall through to plain text split
    }
  }
  return {
    legacyWarnings: trimmed
      .split(/\n+|;\s+/)
      .map((s) => s.trim().replace(/\.$/, ''))
      .filter(Boolean),
    structuredLines: [],
  };
}

function parseNotesField(raw: string): string[] {
  const trimmed = raw.trim();
  if (!trimmed || trimmed === '[]' || trimmed === 'null') return [];
  if (trimmed.startsWith('[')) {
    try {
      const parsed = JSON.parse(trimmed);
      if (Array.isArray(parsed)) {
        return parsed.map((x) => asStr(x)).filter(Boolean);
      }
    } catch {
      // fall through
    }
  }
  return trimmed
    .split(/\n+|;\s+/)
    .map((s) => s.trim().replace(/\.$/, ''))
    .filter(Boolean);
}

export function deriveLineFromKernelEvent(ev: AppArmorKernelEvent): LSMProfileLine {
  const op = ev.operation.toLowerCase();
  const target = ev.target || ev.comm || 'unknown';
  const mask = (ev.deniedMask || ev.requestedMask || 'r').toLowerCase();
  const complainHits = (ev.status === 'ALLOWED' || ev.status === 'AUDIT') ? ev.count : 0;
  const blockedHits = ev.status === 'DENIED' ? ev.count : 0;
  const sbobAlertHits = ev.count;

  const isSelinuxPortEvent = op.startsWith('selinux:tcp_socket')
    || op.startsWith('selinux:udp_socket')
    || target.startsWith('tcp:')
    || target.startsWith('udp:');
  if (isSelinuxPortEvent) {
    const portMatch = target.match(/(\d+)/);
    const port = portMatch ? portMatch[1] : target;
    const proto = op.includes('udp') || target.startsWith('udp:') ? 'udp' : 'tcp';
    const portType = port === '22' ? 'ssh_port_t' : (port === '6379' ? 'redis_port_t' : `port_${port}_t`);
    const perm = mask || 'name_bind';
    return {
      id: `ev-port-${proto}-${port}-${perm}`,
      dimension: 'port',
      inSbob: false,
      origInSbob: false,
      sbobSyntax: `port: ${proto} ${perm.includes('connect') ? 'connect' : 'listen'} :${port}`,
      apparmorSyntax: '—',
      selinuxSyntax: `(allow process ${portType} (${proto}_socket (${perm})))`,
      apparmorConvertible: false,
      selinuxConvertible: true,
      apparmorMapNote: 'SBoB only (no ports in AA)',
      selinuxMapNote: '≠ Not in SBoB',
      sbobAlertHits,
      complainHits,
      blockedHits,
    };
  }

  if (op === 'capable' || op === 'selinux:capability' || op === 'selinux:cap_userns') {
    const capName = (target || mask || 'net_admin').toLowerCase();
    return {
      id: `ev-cap-${capName}`,
      dimension: 'cap',
      inSbob: false,
      origInSbob: false,
      sbobSyntax: `cap: [${capName}]`,
      apparmorSyntax: `capability ${capName}`,
      selinuxSyntax: `(allow process self (capability (${capName})))`,
      apparmorConvertible: true,
      selinuxConvertible: true,
      apparmorMapNote: '≠ Not in SBoB',
      selinuxMapNote: '≠ Not in SBoB',
      sbobAlertHits,
      complainHits,
      blockedHits,
    };
  }

  if (op === 'exec' || (ev.hatChild !== '' && ev.hatChild === target)) {
    const execPath = ev.hatChild || target;
    return {
      id: `ev-exec-${execPath}`,
      dimension: 'exec',
      inSbob: false,
      origInSbob: false,
      sbobSyntax: `exec: ${execPath}`,
      apparmorSyntax: `${execPath} ixr`,
      selinuxSyntax: '—',
      apparmorConvertible: true,
      selinuxConvertible: false,
      apparmorMapNote: '≠ Not in SBoB',
      selinuxMapNote: 'SBoB only (no paths in CIL)',
      sbobAlertHits,
      complainHits,
      blockedHits,
    };
  }

  const cleanMask = mask.includes('w') ? (mask.includes('r') ? 'rw' : 'w') : 'r';
  const aaMask = cleanMask === 'rw' ? 'rwk' : (cleanMask === 'w' ? 'wk' : (op === 'file_mmap' ? 'mr' : 'r'));
  return {
    id: `ev-file-${target}-${cleanMask}`,
    dimension: 'file',
    inSbob: false,
    origInSbob: false,
    sbobSyntax: `file: ${target} [${cleanMask}]`,
    apparmorSyntax: `${target} ${aaMask}`,
    selinuxSyntax: '—',
    apparmorConvertible: target.startsWith('/'),
    selinuxConvertible: false,
    apparmorMapNote: target.startsWith('/') ? '≠ Not in SBoB' : 'Kernel object (non-path)',
    selinuxMapNote: 'SBoB only (no paths in CIL)',
    sbobAlertHits,
    complainHits,
    blockedHits,
  };
}

function ensureBaseBoilerplateLines(lines: LSMProfileLine[]): LSMProfileLine[] {
  const out = [...lines];
  if (!out.some((l) => l.apparmorSyntax.includes('abstractions/base'))) {
    out.push({
      id: 'base-apparmor-abstractions',
      dimension: 'base',
      inSbob: false,
      origInSbob: false,
      sbobSyntax: '— (loader base)',
      apparmorSyntax: '#include <abstractions/base>',
      selinuxSyntax: '—',
      apparmorConvertible: false,
      selinuxConvertible: false,
      apparmorMapNote: 'Mandatory AppArmor base (always on)',
      selinuxMapNote: 'AppArmor-only loader base',
      sbobAlertHits: 0,
      complainHits: 0,
      blockedHits: 0,
    });
  }
  if (!out.some((l) => l.selinuxSyntax.includes('blockinherit'))) {
    out.push({
      id: 'base-selinux-domain',
      dimension: 'base',
      inSbob: false,
      origInSbob: false,
      sbobSyntax: '— (loader base)',
      apparmorSyntax: '—',
      selinuxSyntax: '(blockinherit container_net_domain)',
      apparmorConvertible: false,
      selinuxConvertible: false,
      apparmorMapNote: 'SELinux-only loader base',
      selinuxMapNote: 'Mandatory base domain (always on)',
      sbobAlertHits: 0,
      complainHits: 0,
      blockedHits: 0,
    });
  }
  return out;
}

export function buildAppArmorCatalog(
  profileRows: Array<Record<string, any>>,
  noteRows: Array<Record<string, any>> = [],
  eventRows: Array<Record<string, any>> | undefined = undefined,
): AppArmorContainerRecord[] {
  const latestByKey = new Map<string, AppArmorContainerRecord>();
  const hasEventWindowSource = Array.isArray(eventRows);

  for (const r of profileRows || []) {
    const namespace = asStr(r.namespace);
    const workloadKind = asStr(r.workload_kind || 'Deployment');
    const workloadName = asStr(r.workload_name || r.workload);
    const container = asStr(r.container);
    if (!namespace || !workloadName || !container) continue;

    const key = `${namespace}/${workloadKind.toLowerCase()}/${workloadName}/${container}`;
    const eventTimeMs = toMillis(r.event_time);
    const prev = latestByKey.get(key);
    if (prev && prev.eventTimeMs > eventTimeMs) continue;

    const complainProfile = asStr(r.complain_profile);
    const enforceProfile = asStr(r.enforce_profile);
    const attachedProfile = asStr(r.attached_profile || r.active_profile);
    const attachedMode = normalizeAttachedMode(asStr(r.attached_mode || r.active_mode), attachedProfile);
    const sourceProfile = asStr(r.source_profile || r.sbob_name);
    const managedBy = asStr(r.managed_by);
    const isUserAuthoredBound = managedBy
      ? managedBy.toLowerCase() === 'user'
      : Boolean(sourceProfile);
    const attachedSum = asStr(r.attached_spec_checksum);
    const latestSum = asStr(r.latest_spec_checksum || r.spec_checksum);
    const nodesTotal = asInt(r.nodes_total);
    const complainNodes = asInt(r.complain_installed_nodes ?? r.nodes_installed);
    const enforceNodes = asInt(r.enforce_installed_nodes ?? r.nodes_installed);
    const spoStatus = asStr(r.spo_status || 'Pending');
    const hostname = asStr(r.hostname);

    const notExpressedBase = asInt(r.not_expressed_count);
    const subtractUnexpressed = asInt(r.subtract_unexpressed_count);
    const subtractOverlapping = asInt(r.subtract_overlapping_allow_count);
    const parsedOverlap = parseOverlapAndStructuredLines(asStr(r.enforce_overlap_warnings));
    const overlapWarnings = parsedOverlap.legacyWarnings;
    const diffSummaries = parseNotesField(asStr(r.enforce_differences_summary));
    const notExpressedNotes: string[] = [];
    if (notExpressedBase > 0) {
      notExpressedNotes.push(`${notExpressedBase} SBoB entries not expressible in AppArmor`);
    }
    if (subtractUnexpressed > 0) {
      notExpressedNotes.push(`${subtractUnexpressed} SBoB subtract entries not expressed`);
    }
    const allowedBeyondNotes = [...overlapWarnings];
    if (allowedBeyondNotes.length === 0 && subtractOverlapping > 0) {
      allowedBeyondNotes.push(`${subtractOverlapping} SBoB subtract rules overlap broader AppArmor allow rules`);
    }

    const allowedEvents = asInt(r.allowed_events);
    const auditEvents = asInt(r.audit_events);
    const deniedEvents = asInt(r.denied_events);

    latestByKey.set(key, {
      key,
      namespace,
      workloadKind,
      workloadName,
      container,
      workloadStrategy: asStr(r.workload_strategy || 'RollingUpdate'),
      replicas: Math.max(1, asInt(r.replicas || r.pods_total || 1)),
      sourceProfile,
      managedBy,
      isUserAuthoredBound,
      defaultEngine: detectDefaultEngine(hostname, complainProfile, enforceProfile, attachedProfile),
      complainProfile,
      enforceProfile,
      attachedProfile,
      attachedMode,
      attachedSpecChecksum: attachedSum,
      latestSpecChecksum: latestSum,
      imageDigest: canonicalImageDigest(asStr(r.image_digest)),
      attachmentPhase: asStr(r.attachment_phase),
      attachmentMessage: sanitizeAttachmentMessage(asStr(r.attachment_message)),
      newerProfileAvailable: Boolean(
        attachedSum && latestSum && attachedSum !== latestSum,
      ),
      spoVersion: asStr(r.spo_version),
      spoStatus,
      complainInstalledNodes: complainNodes,
      enforceInstalledNodes: enforceNodes,
      nodesTotal,
      complainInstalledEverywhere: nodesTotal > 0 && complainNodes >= nodesTotal && spoStatus === 'Installed',
      enforceInstalledEverywhere: nodesTotal > 0 && enforceNodes >= nodesTotal && spoStatus === 'Installed',
      podsAttached: asInt(r.pods_attached),
      podsTotal: asInt(r.pods_total),
      nodeErrorMessage: asStr(r.node_error_message),
      observationSeconds: asInt(r.observation_seconds),
      startsUnderProfile: asInt(r.starts_under_profile),
      restartsUnderProfile: asInt(r.restarts_under_profile),
      allowedEvents,
      auditEvents,
      deniedEvents,
      windowComplainEvents: 0,
      windowBlockedEvents: 0,
      windowSbobAlerts: 0,
      windowTotalAlerts: hasEventWindowSource ? 0 : (allowedEvents + auditEvents + deniedEvents),
      hasEventWindowSource,
      nodesLogReporting: asInt(r.nodes_log_reporting),
      ratelimitSuppressed: asInt(r.ratelimit_suppressed),
      notExpressedCount: notExpressedBase + subtractUnexpressed,
      allowedBeyondCount: r.allowed_beyond_count !== undefined
        ? asInt(r.allowed_beyond_count)
        : subtractOverlapping,
      enforceDifferencesCount: r.enforce_differences_count !== undefined
        ? asInt(r.enforce_differences_count)
        : diffSummaries.length,
      allowedBeyondNotes,
      notExpressedNotes,
      enforceDifferencesNotes: [...diffSummaries],
      events: [],
      lines: [...parsedOverlap.structuredLines],
      eventTimeMs,
    });
  }

  for (const nr of noteRows || []) {
    const ns = asStr(nr.namespace);
    const kind = asStr(nr.workload_kind || 'Deployment').toLowerCase();
    const wl = asStr(nr.workload_name || nr.workload);
    const ct = asStr(nr.container);
    const text = asStr(nr.note_text);
    if (!ns || !wl || !ct || !text) continue;
    const rec = latestByKey.get(`${ns}/${kind}/${wl}/${ct}`);
    if (!rec) continue;
    const cat = normalizeNoteCategory(asStr(nr.category));
    if (cat === 'allowed_beyond' && !rec.allowedBeyondNotes.includes(text)) {
      rec.allowedBeyondNotes.push(text);
    } else if (cat === 'enforce_differences' && !rec.enforceDifferencesNotes.includes(text)) {
      rec.enforceDifferencesNotes.push(text);
    } else if (cat === 'not_expressed' && !rec.notExpressedNotes.includes(text)) {
      rec.notExpressedNotes.push(text);
    }
  }

  const records = Array.from(latestByKey.values());
  for (const rec of records) {
    rec.allowedBeyondCount = Math.max(rec.allowedBeyondCount, rec.allowedBeyondNotes.length);
    rec.notExpressedCount = Math.max(rec.notExpressedCount, rec.notExpressedNotes.length);
    rec.enforceDifferencesCount = Math.max(rec.enforceDifferencesCount, rec.enforceDifferencesNotes.length);
  }

  for (const er of eventRows || []) {
    const ns = asStr(er.namespace);
    const wl = asStr(er.workload_name || er.workload);
    const ct = asStr(er.container);
    const rawProf = asStr(er.profile);
    const { rootProfile, hatChild } = splitAppArmorNullHat(rawProf);
    const status = normalizeRawStatus(asStr(er.status || er.action));
    const ev: AppArmorKernelEvent = {
      key: `${rawProf}|${status}|${asStr(er.operation)}|${asStr(er.comm)}|${asStr(er.target || er.name)}`,
      namespace: ns,
      workloadName: wl,
      container: ct,
      node: asStr(er.node || er.hostname),
      profile: rawProf,
      rootProfile,
      hatChild,
      status,
      modeAtObservation: asStr(er.mode_at_observation)
        || (rootProfile.endsWith('-e') || rootProfile.includes('enforce') ? 'Enforce' : 'Complain'),
      operation: asStr(er.operation),
      objectClass: asStr(er.class),
      comm: asStr(er.comm),
      target: asStr(er.target || er.name),
      requestedMask: asStr(er.requested_mask),
      deniedMask: asStr(er.denied_mask),
      count: Math.max(1, asInt(er.count || 1)),
      firstSeen: asStr(er.first_seen),
      lastSeen: asStr(er.last_seen),
      ratelimitSuppressed: asInt(er.ratelimit_suppressed),
    };

    const hasWorkloadAttribution = Boolean(ns && wl && ct);
    for (const rec of records) {
      const matchWorkload = hasWorkloadAttribution
        && rec.namespace === ns && rec.workloadName === wl && rec.container === ct;
      const matchProfile = !hasWorkloadAttribution && rootProfile !== '' && (
        rootProfile === rec.complainProfile
        || rootProfile === rec.enforceProfile
        || rootProfile === rec.attachedProfile
      );
      if (matchWorkload || matchProfile) {
        const existing = rec.events.find((x) => x.key === ev.key);
        if (existing) {
          existing.count += ev.count;
          if (ev.lastSeen && (!existing.lastSeen || ev.lastSeen > existing.lastSeen)) {
            existing.lastSeen = ev.lastSeen;
          }
        } else {
          rec.events.push({ ...ev });
        }
      }
    }
  }

  for (const rec of records) {
    rec.events.sort((a, b) => b.count - a.count || a.target.localeCompare(b.target));

    let winComplain = 0;
    let winBlocked = 0;
    let winSbob = 0;

    for (const ev of rec.events) {
      if (ev.status === 'DENIED') {
        winBlocked += ev.count;
      } else if (ev.status === 'ALLOWED' || ev.status === 'AUDIT') {
        winComplain += ev.count;
      } else if (ev.status === 'SBOB_ALERT') {
        winSbob += ev.count;
      }

      const derived = deriveLineFromKernelEvent(ev);
      const matchLine = rec.lines.find((l) => (
        l.sbobSyntax === derived.sbobSyntax
        || (derived.apparmorSyntax !== '—' && l.apparmorSyntax === derived.apparmorSyntax)
        || (derived.selinuxSyntax !== '—' && l.selinuxSyntax === derived.selinuxSyntax)
      ));
      if (matchLine) {
        matchLine.complainHits += derived.complainHits;
        matchLine.blockedHits += derived.blockedHits;
        const deltaSbob = ev.status === 'SBOB_ALERT'
          ? ev.count
          : (derived.complainHits + derived.blockedHits);
        matchLine.sbobAlertHits += deltaSbob;
      } else {
        rec.lines.push(derived);
      }
    }

    rec.windowComplainEvents = winComplain;
    rec.windowBlockedEvents = winBlocked;
    rec.windowSbobAlerts = winSbob;
    if (rec.hasEventWindowSource) {
      rec.windowTotalAlerts = winComplain + winBlocked + winSbob;
    }

    if (rec.isUserAuthoredBound) {
      rec.lines = ensureBaseBoilerplateLines(rec.lines);
    }
  }

  return records.sort((a, b) => (
    Number(b.isUserAuthoredBound) - Number(a.isUserAuthoredBound)
    || a.namespace.localeCompare(b.namespace)
    || a.workloadName.localeCompare(b.workloadName)
    || a.container.localeCompare(b.container)
  ));
}

export function buildSBoBOverlayPatchYaml(
  rec: AppArmorContainerRecord,
  lines: LSMProfileLine[],
): { yaml: string; addedCount: number; subtractedCount: number } {
  const addedExecs: string[] = [];
  const addedFiles: Array<{ path: string; caps: string[] }> = [];
  const addedCaps: string[] = [];
  const addedPorts: string[] = [];
  const subExecs: string[] = [];
  const subFiles: string[] = [];
  const subCaps: string[] = [];
  const subPorts: string[] = [];

  for (const l of lines) {
    if (l.inSbob === l.origInSbob) continue;
    if (l.inSbob && !l.origInSbob) {
      if (l.dimension === 'exec') {
        addedExecs.push(l.sbobSyntax.replace(/^exec:\s*/, '').trim());
      } else if (l.dimension === 'file') {
        const m = l.sbobSyntax.match(/^file:\s*(\S+)\s*\[([^\]]+)\]/);
        if (m) {
          const caps = m[2].includes('w') ? (m[2].includes('r') ? ['read', 'write'] : ['write']) : ['read'];
          addedFiles.push({ path: m[1], caps });
        }
      } else if (l.dimension === 'cap') {
        addedCaps.push(l.sbobSyntax.replace(/^cap:\s*\[|\]$/g, '').trim());
      } else if (l.dimension === 'port') {
        addedPorts.push(l.sbobSyntax.replace(/^port:\s*/, '').trim());
      }
    } else if (!l.inSbob && l.origInSbob) {
      if (l.dimension === 'exec') {
        subExecs.push(l.sbobSyntax.replace(/^exec:\s*/, '').trim());
      } else if (l.dimension === 'file') {
        const m = l.sbobSyntax.match(/^file:\s*(\S+)/);
        if (m) subFiles.push(m[1]);
      } else if (l.dimension === 'cap') {
        subCaps.push(l.sbobSyntax.replace(/^cap:\s*\[|\]$/g, '').trim());
      } else if (l.dimension === 'port') {
        subPorts.push(l.sbobSyntax.replace(/^port:\s*/, '').trim());
      }
    }
  }

  const addedCount = addedExecs.length + addedFiles.length + addedCaps.length + addedPorts.length;
  const subtractedCount = subExecs.length + subFiles.length + subCaps.length + subPorts.length;
  const overlayName = `${rec.workloadName}-${rec.container}-lsm-overlay`;

  const out: string[] = [
    'apiVersion: profiles.sbob/v1beta1',
    'kind: RuntimeProfile',
    'metadata:',
    `  name: ${overlayName}`,
    `  namespace: ${rec.namespace}`,
    '  annotations:',
    '    sbob/managed-by: user',
    'spec:',
  ];
  if (addedExecs.length > 0) {
    out.push('  execs:');
    addedExecs.forEach((p) => out.push(`    - path: ${p}`));
  }
  if (addedFiles.length > 0) {
    out.push('  files:');
    addedFiles.forEach((f) => out.push(`    - path: ${f.path}`, `      capabilities: [${f.caps.join(', ')}]`));
  }
  if (addedCaps.length > 0) {
    out.push(`  capabilities: [${addedCaps.join(', ')}]`);
  }
  if (addedPorts.length > 0) {
    out.push('  ports:');
    addedPorts.forEach((p) => out.push(`    - ${p}`));
  }
  if (subtractedCount > 0) {
    out.push('  subtract:');
    if (subExecs.length > 0) {
      out.push('    execs:');
      subExecs.forEach((p) => out.push(`      - path: ${p}`));
    }
    if (subFiles.length > 0) {
      out.push('    files:');
      subFiles.forEach((p) => out.push(`      - path: ${p}`));
    }
    if (subCaps.length > 0) {
      out.push(`    capabilities: [${subCaps.join(', ')}]`);
    }
    if (subPorts.length > 0) {
      out.push('    ports:');
      subPorts.forEach((p) => out.push(`      - ${p}`));
    }
  }

  return { yaml: out.join('\n'), addedCount, subtractedCount };
}

export function buildAppArmorSwitchPlan(
  rec: AppArmorContainerRecord,
  targetMode: 'Enforce' | 'Complain' | 'Off',
  engine: LSMEngineKind = rec.defaultEngine,
): AppArmorSwitchPlan {
  const targetProfile = targetMode === 'Enforce'
    ? rec.enforceProfile
    : targetMode === 'Complain'
      ? rec.complainProfile
      : '';
  const rolloutNotices: string[] = [
    'Updating pod-template LSM securityContext triggers a pod restart for this workload.',
  ];
  if (rec.workloadStrategy.toLowerCase() === 'recreate') {
    rolloutNotices.push(
      'Workload uses strategy=Recreate: existing pods terminate before replacement pods start (downtime window).',
    );
  } else if (rec.replicas <= 1) {
    rolloutNotices.push(
      'Workload runs with replicas=1: restarting the single replica may briefly interrupt traffic if maxUnavailable>0.',
    );
  }
  if (rec.workloadKind.toLowerCase() === 'statefulset') {
    rolloutNotices.push(
      'StatefulSet ordered rollout stalls at the updated ordinal if the container fails under Block mode.',
    );
  }
  if (rec.ratelimitSuppressed > 0) {
    rolloutNotices.push(
      `Kernel audit ratelimiter suppressed ${rec.ratelimitSuppressed} messages during observation; `
      + 'some complain-mode operations may not have been logged.',
    );
  }
  if (rec.nodesTotal > 0 && rec.nodesLogReporting < rec.nodesTotal) {
    rolloutNotices.push(
      `Kernel LSM logs reported from ${rec.nodesLogReporting}/${rec.nodesTotal} nodes.`,
    );
  }

  let canExecute = true;
  let blockReason = '';
  if (!rec.isUserAuthoredBound) {
    canExecute = false;
    blockReason = 'Only workloads governed by a user-authored bound SBoB (managed-by=user) can attach an LSM profile.';
  } else if (targetMode !== 'Off' && !targetProfile) {
    canExecute = false;
    blockReason = `No staged ${targetMode} profile name recorded for this container.`;
  } else if (targetMode === 'Enforce' && !rec.enforceInstalledEverywhere) {
    canExecute = false;
    blockReason = `Profile ${targetProfile} is loaded on `
      + `${rec.enforceInstalledNodes}/${rec.nodesTotal} nodes `
      + '(must reach all nodes first to avoid CreateContainerError).';
  } else if (targetMode === 'Complain' && !rec.complainInstalledEverywhere) {
    canExecute = false;
    blockReason = `Profile ${targetProfile} is loaded on `
      + `${rec.complainInstalledNodes}/${rec.nodesTotal} nodes.`;
  }

  const kindLower = rec.workloadKind.toLowerCase();
  const containerSecurityContext = engine === 'selinux'
    ? (targetMode === 'Off'
      ? { seLinuxOptions: null }
      : { seLinuxOptions: { type: targetProfile } })
    : (targetMode === 'Off'
      ? { appArmorProfile: null }
      : {
        appArmorProfile: {
          type: 'Localhost',
          localhostProfile: targetProfile,
        },
      });
  const patchJson = JSON.stringify({
    spec: {
      template: {
        spec: {
          containers: [
            {
              name: rec.container,
              securityContext: containerSecurityContext,
            },
          ],
        },
      },
    },
  });

  const gitopsPatchCommand = `kubectl patch ${kindLower}/${rec.workloadName} `
    + `-n ${rec.namespace} --type=strategic -p '${patchJson}'`;

  const attName = `${rec.workloadName}-${rec.container}`;
  const manifestLines = [
    'apiVersion: sbob.k8sstormcenter.io/v1alpha1',
    'kind: AppArmorAttachment',
    'metadata:',
    `  name: ${attName}`,
    `  namespace: ${rec.namespace}`,
    'spec:',
    '  workloadRef:',
    `    kind: ${rec.workloadKind}`,
    `    name: ${rec.workloadName}`,
    `  container: ${rec.container}`,
    `  mode: ${targetMode}`,
    `  localhostProfile: ${targetProfile}`,
  ];
  if (rec.latestSpecChecksum) {
    manifestLines.push(`  expectedSpecChecksum: ${rec.latestSpecChecksum}`);
  }
  if (rec.imageDigest) {
    manifestLines.push(`  expectedImageDigest: ${rec.imageDigest}`);
  }
  const operatorManifestYaml = targetMode === 'Off'
    ? `kubectl delete apparmorattachment -n ${rec.namespace} ${attName} --ignore-not-found`
    : manifestLines.join('\n');

  return {
    targetMode,
    targetProfile,
    canExecuteOperatorSwitch: canExecute,
    blockReason,
    rolloutNotices,
    operatorManifestYaml,
    gitopsPatchCommand,
  };
}

export const DEFAULT_LSM_OPERATOR_ENDPOINT = 'bob-operator.honey.svc:4002';

export function escapePxlString(val: string): string {
  const s = String(val ?? '');
  return `'${s
    .replace(/\\/g, '\\\\')
    .replace(/'/g, "\\'")
    .replace(/\n/g, '\\n')
    .replace(/\r/g, '\\r')
    .replace(/\t/g, '\\t')}'`;
}

export function buildLSMOrderScript(
  attrs: Record<string, string>,
  endpointUrl: string = DEFAULT_LSM_OPERATOR_ENDPOINT,
): string {
  const attrLines = Object.entries(attrs)
    .filter(([, v]) => v !== undefined && v !== null)
    .map(([k, v]) => `                    ${escapePxlString(k)}: ${escapePxlString(v)},`);
  return [
    'import px',
    '',
    "df = px.DataFrame('process_stats', start_time='-24h').agg(val=('upid', px.count), time_=('time_', px.max))",
    'px.export(',
    '    df,',
    '    px.otel.Data(',
    "        resource={'service.name': 'bob-lsm-ui'},",
    '        data=[',
    '            px.otel.metric.Gauge(',
    "                name='sbob.lsm.order',",
    '                value=df.val,',
    '                attributes={',
    ...attrLines,
    '                },',
    '            ),',
    '        ],',
    '        endpoint=px.otel.Endpoint(',
    `            url=${escapePxlString(endpointUrl)},`,
    "            headers={'x-sbob-lsm-client': 'pixie-carnot-otel'},",
    '            insecure=True,',
    '            timeout=10,',
    '        ),',
    '    ),',
    ')',
  ].join('\n');
}

export function buildSwitchModeOrderScript(
  rec: AppArmorContainerRecord,
  plan: AppArmorSwitchPlan,
  endpointUrl: string = DEFAULT_LSM_OPERATOR_ENDPOINT,
): string {
  return buildLSMOrderScript(
    {
      op: 'switch_mode',
      namespace: rec.namespace,
      workload_kind: rec.workloadKind,
      workload_name: rec.workloadName,
      container: rec.container,
      mode: plan.targetMode,
      localhost_profile: plan.targetProfile,
      expected_spec_checksum: rec.latestSpecChecksum,
      expected_image_digest: rec.imageDigest,
    },
    endpointUrl,
  );
}

export function buildApplyOverlayOrderScript(
  rec: AppArmorContainerRecord,
  overlayYaml: string,
  endpointUrl: string = DEFAULT_LSM_OPERATOR_ENDPOINT,
): string {
  return buildLSMOrderScript(
    {
      op: 'apply_overlay',
      namespace: rec.namespace,
      workload_kind: rec.workloadKind,
      workload_name: rec.workloadName,
      container: rec.container,
      expected_image_digest: rec.imageDigest,
      overlay_yaml: overlayYaml,
    },
    endpointUrl,
  );
}

export function cleanOperatorErrorMessage(raw: string): string {
  const s = asStr(raw);
  if (!s) return 'Operator request failed';
  const stripped = s.replace(
    /^OTel export\s*\([^)]*\)\s*failed with error\s*'[^']*'\.\s*Details:\s*/i,
    '',
  ).trim();
  return sanitizeAttachmentMessage(stripped || s);
}
