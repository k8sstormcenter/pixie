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

export type AppArmorAttachedMode = 'Complain' | 'Enforce' | 'Unattached';

export type AppArmorRawStatus = 'ALLOWED' | 'AUDIT' | 'DENIED' | 'UNKNOWN';

export type AppArmorNoteCategory = 'allowed_beyond' | 'not_expressed' | 'enforce_differences';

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
  complainProfile: string;
  enforceProfile: string;
  attachedProfile: string;
  attachedMode: AppArmorAttachedMode;
  attachedSpecChecksum: string;
  latestSpecChecksum: string;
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
  nodesLogReporting: number;
  ratelimitSuppressed: number;
  notExpressedCount: number;
  allowedBeyondCount: number;
  enforceDifferencesCount: number;
  allowedBeyondNotes: string[];
  notExpressedNotes: string[];
  enforceDifferencesNotes: string[];
  events: AppArmorKernelEvent[];
  eventTimeMs: number;
}

export interface AppArmorSwitchPlan {
  targetMode: 'Enforce' | 'Complain';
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
  if (m === 'enforce') return 'Enforce';
  if (m === 'complain') return 'Complain';
  if (m === 'none' || m === 'unattached' || m === '') {
    if (!attachedProfile) return 'Unattached';
    if (attachedProfile.endsWith('-e') || attachedProfile.includes('enforce')) return 'Enforce';
    if (attachedProfile.endsWith('-c') || attachedProfile.includes('complain')) return 'Complain';
    return 'Unattached';
  }
  return 'Unattached';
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
  if (u === 'DENIED') return 'DENIED';
  if (u === 'AUDIT') return 'AUDIT';
  if (u === 'ALLOWED') return 'ALLOWED';
  return 'UNKNOWN';
}

function normalizeNoteCategory(raw: string): AppArmorNoteCategory {
  const s = raw.toLowerCase();
  if (s === 'allowed_beyond' || s === 'allowedbeyond') return 'allowed_beyond';
  if (s === 'enforce_differences' || s === 'enforcedifferences') return 'enforce_differences';
  return 'not_expressed';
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
      // fall through to delimiter split
    }
  }
  return trimmed
    .split(/\n+|;\s+/)
    .map((s) => s.trim().replace(/\.$/, ''))
    .filter(Boolean);
}

export function buildAppArmorCatalog(
  profileRows: Array<Record<string, any>>,
  noteRows: Array<Record<string, any>> = [],
  eventRows: Array<Record<string, any>> = [],
): AppArmorContainerRecord[] {
  const latestByKey = new Map<string, AppArmorContainerRecord>();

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

    const notExpressedBase = asInt(r.not_expressed_count);
    const subtractUnexpressed = asInt(r.subtract_unexpressed_count);
    const subtractOverlapping = asInt(r.subtract_overlapping_allow_count);
    const overlapWarnings = parseNotesField(asStr(r.enforce_overlap_warnings));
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
      complainProfile: asStr(r.complain_profile),
      enforceProfile: asStr(r.enforce_profile),
      attachedProfile,
      attachedMode,
      attachedSpecChecksum: attachedSum,
      latestSpecChecksum: latestSum,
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
      allowedEvents: asInt(r.allowed_events),
      auditEvents: asInt(r.audit_events),
      deniedEvents: asInt(r.denied_events),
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

    for (const rec of records) {
      const matchWorkload = ns && wl && ct
        && rec.namespace === ns && rec.workloadName === wl && rec.container === ct;
      const matchProfile = rootProfile !== '' && (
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
  }

  return records.sort((a, b) => (
    Number(b.isUserAuthoredBound) - Number(a.isUserAuthoredBound)
    || a.namespace.localeCompare(b.namespace)
    || a.workloadName.localeCompare(b.workloadName)
    || a.container.localeCompare(b.container)
  ));
}

export function buildAppArmorSwitchPlan(
  rec: AppArmorContainerRecord,
  targetMode: 'Enforce' | 'Complain',
): AppArmorSwitchPlan {
  const targetProfile = targetMode === 'Enforce' ? rec.enforceProfile : rec.complainProfile;
  const rolloutNotices: string[] = [
    'Updating pod-template AppArmor securityContext triggers a pod restart for this workload.',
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
      'StatefulSet ordered rollout stalls at the updated ordinal if the container fails under Enforce.',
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
      `Kernel AppArmor logs reported from ${rec.nodesLogReporting}/${rec.nodesTotal} nodes.`,
    );
  }

  let canExecute = true;
  let blockReason = '';
  if (!rec.isUserAuthoredBound) {
    canExecute = false;
    blockReason = 'Only workloads governed by a user-authored bound SBoB (managed-by=user) can switch to Enforce.';
  } else if (!targetProfile) {
    canExecute = false;
    blockReason = `No staged ${targetMode} AppArmorProfile name recorded for this container.`;
  } else if (targetMode === 'Enforce' && !rec.enforceInstalledEverywhere) {
    canExecute = false;
    blockReason = `AppArmorProfile ${targetProfile} is loaded on `
      + `${rec.enforceInstalledNodes}/${rec.nodesTotal} nodes `
      + '(must reach all nodes first to avoid CreateContainerError).';
  } else if (targetMode === 'Complain' && !rec.complainInstalledEverywhere) {
    canExecute = false;
    blockReason = `AppArmorProfile ${targetProfile} is loaded on `
      + `${rec.complainInstalledNodes}/${rec.nodesTotal} nodes.`;
  }

  const operatorManifestYaml = [
    'apiVersion: sbob.k8sstormcenter.io/v1alpha1',
    'kind: AppArmorAttachment',
    'metadata:',
    `  name: ${rec.workloadName}-${rec.container}`,
    `  namespace: ${rec.namespace}`,
    'spec:',
    '  workloadRef:',
    `    kind: ${rec.workloadKind}`,
    `    name: ${rec.workloadName}`,
    `  container: ${rec.container}`,
    `  mode: ${targetMode}`,
    `  localhostProfile: ${targetProfile}`,
    `  expectedSpecChecksum: ${rec.latestSpecChecksum}`,
  ].join('\n');

  const patchJson = JSON.stringify({
    spec: {
      template: {
        spec: {
          containers: [
            {
              name: rec.container,
              securityContext: {
                appArmorProfile: {
                  type: 'Localhost',
                  localhostProfile: targetProfile,
                },
              },
            },
          ],
        },
      },
    },
  });

  const kindLower = rec.workloadKind.toLowerCase();
  const gitopsPatchCommand = `kubectl patch ${kindLower}/${rec.workloadName} `
    + `-n ${rec.namespace} --type=strategic -p '${patchJson}'`;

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
