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

import {
  buildIncidentCatalog,
  buildIncidentCatalogFromTables,
  buildIncidentGraph,
  buildTtpCatalog,
  computeTimeWindowBounds,
  extractIncidentEntryCaller,
  formatCausalLinkLabel,
  formatEndTimeReadout,
  formatEventTimeDetail,
  formatHumanDuration,
  formatIncidentSpan,
  formatNodeTimeCompact,
  INCIDENT_TOGGLE_KINDS,
  inferArtifactKind,
  isIncidentTopologyRows,
  parseCausalLink,
  parseCheckRow,
  parseLookbackSeconds,
  partitionChecksForNode,
  relatedFactsForFact,
  sortIncidents,
  widenLookbackForCase,
} from './incident-topology-model';

describe('incident-topology-model', () => {
  const allKinds = new Set(INCIDENT_TOGGLE_KINDS.map((k) => k.kind));

  it('detects incident topology rows without matching standard sbob topology rows', () => {
    expect(isIncidentTopologyRows([
      { row_kind: 'observed', src_entity: 'ns/pod', dst_entity: 'ns/svc', protocol: 'HTTP', port: 80 },
    ])).toBe(false);

    expect(isIncidentTopologyRows([
      {
        row_kind: 'observed',
        src_entity: 'web-frontend',
        dst_entity: '/etc/crontab',
        protocol: 'FILE',
        port: 0,
        incident: 'web-frontend from edge-gateway',
      },
    ])).toBe(true);
  });

  it('sorts incidents newest first by default and supports most-phases-first switch', () => {
    const rows = [
      {
        row_kind: 'observed',
        src_entity: 'worker-a',
        dst_entity: '/tmp/job-a',
        protocol: 'FILE',
        port: 0,
        incident: 'worker-a',
        event_time: 5000000,
        suspicions: 'S1,S4',
        suspicion_text: 'Token read | Escalation step',
        phase: 'Access | Escalation',
        phase_rank: '1,4',
        rule: 'R0006',
        order_id: 'ord-1',
      },
      {
        row_kind: 'observed',
        src_entity: 'payments-api',
        dst_entity: '/var/run/secrets/token',
        protocol: 'FILE',
        port: 0,
        incident: 'payments-api from edge-gateway',
        event_time: 2000000,
        suspicions: 'S1,S2,S3',
        phase: 'Access | Execution | Movement',
        phase_rank: '1,2,5',
        rule: 'R0006',
        order_id: 'ord-2',
      },
    ];

    const { catalog, phaseOrder } = buildTtpCatalog(undefined, [rows]);
    expect(phaseOrder).toHaveLength(6); // 0..5 from highest phase_rank 5
    expect(catalog.S4.label).toBe('Escalation step');
    expect(catalog.S2.label).toBe('S2'); // missing suspicion_text falls back to code

    const list = buildIncidentCatalog(rows, catalog, phaseOrder);
    expect(list).toHaveLength(2);
    expect(list[0].incident).toBe('worker-a');
    expect(list[0].ttps).toContain('S4');
    expect(list[1].incident).toBe('payments-api from edge-gateway');

    const byPhases = sortIncidents(list, 'phases');
    expect(byPhases[0].incident).toBe('payments-api from edge-gateway');
    expect(byPhases[0].phases.length).toBe(3);
  });

  it('collapses multiple alerts onto one proven fact node, folds unproven alerts, and switches to alerts mode', () => {
    const incName = 'catalog-svc from shop-router';
    const topologyRows = [
      {
        row_kind: 'observed',
        src_entity: 'ns-app/shop-router-1',
        dst_entity: 'ns-app/catalog-svc-1',
        protocol: 'HTTP',
        port: 8080,
        src_kind: 'workload',
        dst_kind: 'workload',
        incident: incName,
        event_time: 1000000,
        link: 'one',
        set_off_by: 'POST /items',
        rule: 'cause',
        order_id: 'ord-1',
      },
    ];
    const factsRows = [
      {
        event_time: 2000000,
        src_entity: 'ns-app/catalog-svc-1',
        dst_entity: '/usr/bin/uname',
        protocol: 'EXEC',
        check_id: 'C05',
        alerts: 2,
        link: 'one',
        set_off_by: 'POST /items',
        witness_table: 'dx_process_forest',
        unique_id: 'row-u1',
        order_ids: 'ord-1,ord-2',
        incident: incName,
      },
      {
        event_time: 2500000,
        src_entity: 'ns-app/catalog-svc-1',
        dst_entity: '/var/run/secrets/token',
        protocol: 'FILE',
        check_id: 'RE1',
        check_text: 'new behaviour after a request',
        alerts: 1,
        link: 'one',
        set_off_by: 'POST /items',
        witness_table: 'kubescape_logs',
        unique_id: 'row-f1',
        order_ids: 'ord-2',
        incident: incName,
      },
    ];
    const alertsRows = [
      {
        event_time: 2100000,
        rule: 'R0001',
        src_entity: 'ns-app/catalog-svc-1',
        dst_entity: '/usr/bin/uname',
        protocol: 'EXEC',
        suspicions: 'D1',
        link: 'one',
        set_off_by: 'POST /items',
        uid: 'al-1',
        order_id: 'ord-1',
        text: 'Unexpected process launched: uname',
        incident: incName,
      },
      {
        event_time: 2600000,
        rule: 'R0002',
        src_entity: 'ns-app/catalog-svc-1',
        dst_entity: '/etc/hosts',
        protocol: 'FILE',
        suspicions: 'D1,C1',
        link: 'one',
        set_off_by: 'POST /items',
        uid: 'al-2',
        order_id: 'ord-2',
        text: 'Unexpected file read: /etc/hosts',
        incident: incName,
      },
      {
        event_time: 2900000,
        rule: 'R0002',
        src_entity: 'ns-app/catalog-svc-1',
        dst_entity: '/tmp/cache-entry',
        protocol: 'FILE',
        suspicions: '',
        link: 'none',
        set_off_by: '',
        uid: 'al-3',
        order_id: 'ord-unproven',
        text: 'Unexpected file read: /tmp/cache-entry',
        incident: incName,
      },
    ];

    const { catalog, phaseOrder } = buildTtpCatalog(undefined, [topologyRows, factsRows, alertsRows]);
    const [inc] = buildIncidentCatalogFromTables(
      { topologyRows, factsRows, alertsRows },
      catalog,
      phaseOrder,
    );
    expect(inc.facts).toHaveLength(2);
    expect(inc.unprovenByPod['ns-app/catalog-svc-1']).toHaveLength(1);

    // Alerts on the first fact are ordered newest first, and related facts share ord-2
    const unameFact = inc.facts.find((f) => f.checkId === 'C05');
    expect(unameFact).toBeDefined();
    if (!unameFact) return;
    expect(unameFact.alertCount).toBe(2);
    expect(unameFact.alerts[0].uid).toBe('al-2');
    expect(unameFact.alerts[1].uid).toBe('al-1');
    const siblings = relatedFactsForFact(unameFact, inc.facts);
    expect(siblings).toHaveLength(1);
    expect(siblings[0].checkId).toBe('RE1');

    // Proven mode: RE1 fact is red and placed first in its pod column; C05 is yellow; pod is marked reported
    const gProven = buildIncidentGraph(inc, [inc], allKinds, false, 1, 'proven');
    const factNodes = gProven.nodes.filter((n) => n.role === 'fact').sort((a, b) => a.y - b.y);
    const unprovenNodes = gProven.nodes.filter((n) => n.role === 'unproven');
    const catalogPod = gProven.nodes.find((n) => n.id === 'p:ns-app/catalog-svc-1');
    const routerPod = gProven.nodes.find((n) => n.id === 'p:ns-app/shop-router-1');
    expect(factNodes).toHaveLength(2);
    expect(factNodes[0].fact?.checkId).toBe('RE1');
    expect(factNodes[0].tone).toBe('red');
    expect(factNodes[1].fact?.checkId).toBe('C05');
    expect(factNodes[1].tone).toBe('yellow');
    expect(unprovenNodes[0].tone).toBe('grey');
    expect(catalogPod?.reported).toBe(true);
    expect(routerPod?.reported).toBe(false);
    expect(unprovenNodes).toHaveLength(1);
    expect(unprovenNodes[0].label).toBe('1 alert without a proof');

    // Alerts mode: 3 distinct alert nodes (one per alerted dst_entity)
    const gAlerts = buildIncidentGraph(inc, [inc], allKinds, false, 1, 'alerts');
    const alertNodes = gAlerts.nodes.filter((n) => n.role === 'alert');
    expect(alertNodes).toHaveLength(3);
  });

  it('partitions row-attributed checks from pod-wide checks', () => {
    const chkOwned = parseCheckRow({
      check_id: 'C1',
      answer: 'yes',
      question: 'reads token file',
      fields: JSON.stringify({ unique_ids: ['row-a'], witness_table: 'dentry_cache', row_ts: 1000 }),
    });
    const chkOther = parseCheckRow({
      check_id: 'C2',
      answer: 'yes',
      question: 'sends dns query',
      source_table: 'dns_events',
    });
    const { provenByThis, alsoTrueOfPod } = partitionChecksForNode([chkOwned, chkOther], new Set(['row-a']));
    expect(provenByThis).toHaveLength(1);
    expect(provenByThis[0].checkId).toBe('C1');
    expect(alsoTrueOfPod).toHaveLength(1);
    expect(alsoTrueOfPod[0].checkId).toBe('C2');
  });

  it('distinguishes one, several, before, none, and missing causal link states', () => {
    expect(parseCausalLink('one')).toBe('one');
    expect(parseCausalLink('several')).toBe('several');
    expect(parseCausalLink('before')).toBe('before');
    expect(parseCausalLink('none')).toBe('none');
    expect(parseCausalLink(undefined)).toBe('missing');
    expect(parseCausalLink('')).toBe('missing');

    expect(formatCausalLinkLabel('one')).toBe('one');
    expect(formatCausalLinkLabel('before')).toBe('before');
    expect(formatCausalLinkLabel('none')).toBe('no request found');
    expect(formatCausalLinkLabel('missing')).toBe('not recorded');

    const rowsWithMissingLink = [
      {
        row_kind: 'observed',
        src_entity: 'caller-svc',
        dst_entity: 'backend-svc',
        protocol: 'HTTP',
        port: 8080,
        src_kind: 'workload',
        dst_kind: 'workload',
        incident: 'backend-svc from caller-svc',
        event_time: 1000,
        suspicions: 'S1',
        rule: 'cause',
        order_id: 'ord-m',
      },
      {
        row_kind: 'observed',
        src_entity: 'backend-svc',
        dst_entity: '/var/run/secrets/kubernetes.io/serviceaccount/token',
        protocol: 'FILE',
        port: 0,
        src_kind: 'workload',
        dst_kind: 'external',
        incident: 'backend-svc from caller-svc',
        event_time: 2000,
        suspicions: 'S1',
        rule: 'R0006',
        order_id: 'ord-m',
      },
    ];
    const { catalog, phaseOrder } = buildTtpCatalog(undefined, [rowsWithMissingLink]);
    const [incMissing] = buildIncidentCatalog(rowsWithMissingLink, catalog, phaseOrder);
    const gMissing = buildIncidentGraph(incMissing, [incMissing], allKinds, false, 1, 'alerts');
    const causeEdge = gMissing.edges.find((e) => e.cause);
    expect(causeEdge).toBeDefined();
    expect(causeEdge?.link).toBe('missing');

    const rowsWithNoneLink = rowsWithMissingLink.map((r) => ({ ...r, link: 'none' }));
    const [incNone] = buildIncidentCatalog(rowsWithNoneLink, catalog, phaseOrder);
    const gNone = buildIncidentGraph(incNone, [incNone], allKinds, false, 1, 'alerts');
    expect(gNone.edges.find((e) => e.cause)).toBeUndefined();
  });

  it('assigns distinct gap tone for blind verdicts and recovers entry caller when topology is empty', () => {
    expect(extractIncidentEntryCaller('shop/api from 203.0.113.42', 'shop/api', 'one')).toBe('203.0.113.42');
    expect(extractIncidentEntryCaller('shop/api from kubernetes-admin', 'shop/api', 'before')).toBe('kubernetes-admin');
    expect(extractIncidentEntryCaller('shop/api from 203.0.113.42', 'shop/api', 'none')).toBe('');
    expect(extractIncidentEntryCaller('shop/api', 'shop/api', 'one')).toBe('');

    const factsRows = [
      {
        src_entity: 'shop/api',
        dst_entity: '/bin/sh',
        protocol: 'EXEC',
        dst_kind: 'external',
        incident: 'shop/api from kubernetes-admin',
        event_time: 1000,
        check_id: 'L01',
        check_text: 'exec session',
        alerts: 1,
        witness_table: 'process_events',
        unique_id: 'u-gap-1',
        link: 'one',
        set_off_by: 'exec: /bin/sh',
        order_ids: 'ord-gap',
        suspicions: 'EX1',
        verdict: 'gap',
        reported: 0,
      },
    ];
    const alertsRows = [
      {
        src_entity: 'shop/api',
        dst_entity: '/bin/sh',
        protocol: 'EXEC',
        port: 0,
        dst_kind: 'external',
        incident: 'shop/api from kubernetes-admin',
        event_time: 1000,
        suspicions: 'EX1',
        verdict: 'gap',
        reported: 0,
        rule: 'R0001',
        uid: 'u-gap-1',
        set_off_by: 'exec: /bin/sh',
        link: 'one',
        order_id: 'ord-gap',
        text: 'exec /bin/sh',
      },
    ];
    const incidentsRows = [
      {
        incident: 'shop/api from kubernetes-admin',
        first: 1000,
        last: 1000,
        pods: 1,
        alerts: 1,
        facts: 1,
        suspicions: 'EX1',
        reported: 0,
      },
    ];

    const { catalog, phaseOrder } = buildTtpCatalog(undefined, [factsRows, alertsRows, incidentsRows]);
    const [inc] = buildIncidentCatalogFromTables(
      { topologyRows: [], factsRows, alertsRows, incidentsRows },
      catalog,
      phaseOrder,
    );
    expect(inc.facts).toHaveLength(1);
    expect(inc.facts[0].tone).toBe('gap');
    expect(inc.facts[0].caller).toBe('kubernetes-admin');

    const gProven = buildIncidentGraph(inc, [inc], allKinds, false, 1, 'proven');
    const causeEdge = gProven.edges.find((e) => e.cause);
    expect(causeEdge).toBeDefined();
    expect(causeEdge?.src).toBe('p:kubernetes-admin');
    expect(causeEdge?.dst).toBe('p:shop/api');
    expect(causeEdge?.requests).toContain('exec: /bin/sh');

    const factNode = gProven.nodes.find((n) => n.role === 'fact');
    expect(factNode?.tone).toBe('gap');

    const gAlerts = buildIncidentGraph(inc, [inc], allKinds, false, 1, 'alerts');
    const alertNode = gAlerts.nodes.find((n) => n.role === 'alert');
    expect(alertNode?.tone).toBe('gap');
  });

  it('colors nodes red by reported flag (or RE1 fallback) rather than verdict=malicious', () => {
    const factsRows = [
      {
        src_entity: 'shop/counterpart',
        dst_entity: '/etc/hosts',
        protocol: 'FILE',
        dst_kind: 'external',
        incident: 'shop/counterpart',
        event_time: 1000,
        check_id: 'C05',
        check_text: 'file read',
        alerts: 1,
        witness_table: 'dentry_cache',
        unique_id: 'u-mal-unrep',
        link: 'none',
        set_off_by: '',
        order_ids: 'ord-mal-1',
        suspicions: 'D1',
        verdict: 'malicious',
        reported: 0,
      },
    ];
    const alertsRows = [
      {
        src_entity: 'shop/counterpart',
        dst_entity: '/etc/hosts',
        protocol: 'FILE',
        port: 0,
        dst_kind: 'external',
        incident: 'shop/counterpart',
        event_time: 1000,
        suspicions: 'D1',
        verdict: 'malicious',
        reported: 0,
        rule: 'R0002',
        uid: 'u-mal-unrep',
        set_off_by: '',
        link: 'none',
        order_id: 'ord-mal-1',
        text: 'read /etc/hosts',
      },
    ];
    const { catalog, phaseOrder } = buildTtpCatalog(undefined, [factsRows, alertsRows]);
    const [inc] = buildIncidentCatalogFromTables(
      { topologyRows: [], factsRows, alertsRows, incidentsRows: [] },
      catalog,
      phaseOrder,
    );
    expect(inc.reportedPods).toEqual([]);
    expect(inc.facts[0].reported).toBe(false);
    expect(inc.facts[0].tone).toBe('yellow');

    const gProven = buildIncidentGraph(inc, [inc], allKinds, false, 1, 'proven');
    const podNode = gProven.nodes.find((n) => n.id === 'p:shop/counterpart');
    const factNode = gProven.nodes.find((n) => n.role === 'fact');
    expect(podNode?.reported).toBe(false);
    expect(podNode?.tone).toBe('grey');
    expect(factNode?.tone).toBe('yellow');

    const gAlerts = buildIncidentGraph(inc, [inc], allKinds, false, 1, 'alerts');
    const alertNode = gAlerts.nodes.find((n) => n.role === 'alert');
    expect(alertNode?.tone).toBe('yellow');
  });

  it('merges multi-node incident summary rows, infers kinds from protocol, and picks temporal cause', () => {
    expect(inferArtifactKind('http', 'external')).toBe('address');
    expect(inferArtifactKind('execve', 'external')).toBe('program');
    expect(inferArtifactKind('openat2', 'external')).toBe('file');
    expect(inferArtifactKind('ptrace', 'external')).toBe('right');

    const topologyRows = [
      {
        src_entity: 'shop/late-caller',
        dst_entity: 'shop/api',
        protocol: 'HTTP',
        port: 8080,
        dst_kind: 'workload',
        incident: 'shop/api',
        event_time: 2000,
        rule: 'cause',
        link: 'one',
        order_id: 'ord-late',
      },
      {
        src_entity: 'shop/early-caller',
        dst_entity: 'shop/api',
        protocol: 'HTTP',
        port: 8080,
        dst_kind: 'workload',
        incident: 'shop/api',
        event_time: 900,
        rule: 'cause',
        link: 'one',
        order_id: 'ord-early',
      },
    ];
    const factsRows = [
      {
        src_entity: 'shop/api',
        dst_entity: '/etc/shadow',
        protocol: 'openat2',
        dst_kind: 'external',
        incident: 'shop/api',
        event_time: 1000,
        check_id: 'RE1',
        check_text: 'reported access',
        alerts: 2,
        order_ids: 'ord-f1',
        suspicions: 'S1',
        phase: 'Credential access',
        phase_rank: '3',
        reported: 1,
      },
    ];
    const alertsRows = [
      {
        src_entity: 'shop/api',
        dst_entity: '/etc/shadow',
        protocol: 'openat2',
        dst_kind: 'external',
        incident: 'shop/api',
        event_time: 1000,
        suspicions: 'S1',
        phase: 'Credential access',
        phase_rank: '3',
        reported: 1,
        rule: 'R0010',
        uid: 'u-1',
        order_id: 'ord-f1',
        text: 'read shadow',
      },
      {
        src_entity: 'shop/api',
        dst_entity: '10.0.0.5',
        protocol: 'http',
        dst_kind: 'external',
        incident: 'shop/api',
        event_time: 1100,
        suspicions: 'S2',
        phase: 'Exfiltration',
        phase_rank: '5',
        reported: 1,
        rule: 'R0011',
        uid: 'u-2',
        order_id: 'ord-ev2',
        text: 'http post',
      },
    ];
    const incidentsRows = [
      {
        incident: 'shop/api',
        hostname: 'worker-1',
        first: 900,
        last: 1100,
        pods: 2,
        alerts: 2,
        facts: 1,
        suspicions: 'S1',
        phase: 'Credential access',
        phase_rank: '3',
        reported: 0,
      },
      {
        incident: 'shop/api',
        hostname: 'worker-1',
        first: 950,
        last: 1100,
        pods: 2,
        alerts: 2,
        facts: 1,
        suspicions: 'S1',
        phase: 'Credential access',
        phase_rank: '3',
        reported: 0,
      },
      {
        incident: 'shop/api',
        hostname: 'worker-2',
        first: 1000,
        last: 2500,
        pods: 3,
        alerts: 4,
        facts: 2,
        suspicions: 'S2',
        phase: 'Exfiltration',
        phase_rank: '5',
        reported: 1,
      },
    ];

    const { catalog, phaseOrder } = buildTtpCatalog(undefined, [factsRows, alertsRows, incidentsRows]);
    const [inc] = buildIncidentCatalogFromTables(
      { topologyRows, factsRows, alertsRows, incidentsRows },
      catalog,
      phaseOrder,
    );
    expect(inc.factCountSummary).toBe(3);
    expect(inc.alertCountSummary).toBe(6);
    expect(inc.podCountSummary).toBe(3);
    expect(inc.minEpochSec).toBe(900);
    expect(inc.maxEpochSec).toBe(2500);
    expect(inc.ttps).toEqual(expect.arrayContaining(['S1', 'S2']));
    expect(inc.facts[0].kind).toBe('file');
    expect(inc.facts[0].caller).toBe('shop/early-caller');
    expect(inc.redPhaseRanks).toEqual([3, 5]);
  });

  it('parses lookbacks, computes start_time..now window bounds, and formats human durations', () => {
    expect(parseLookbackSeconds('-5m')).toBe(300);
    expect(parseLookbackSeconds('-2h')).toBe(7200);
    expect(parseLookbackSeconds('-5h')).toBe(18000);
    expect(parseLookbackSeconds('-1.5h')).toBe(5400);
    expect(parseLookbackSeconds('-7d')).toBe(604800);
    expect(parseLookbackSeconds('2026-12-27T20:00:00Z')).toBeNull();
    expect(parseLookbackSeconds('')).toBeNull();

    expect(formatHumanDuration(0)).toBe('0s');
    expect(formatHumanDuration(0.4)).toBe('<1s');
    expect(formatHumanDuration(42)).toBe('42s');
    expect(formatHumanDuration(59.6)).toBe('1m');
    expect(formatHumanDuration(515)).toBe('8m 35s');
    expect(formatHumanDuration(30913)).toBe('8h 35m');
    expect(formatHumanDuration(82973)).toBe('23h 2m');

    expect(widenLookbackForCase('-5h')).toBe('-24h');
    expect(widenLookbackForCase('-7d')).toBe('-7d');

    expect(formatIncidentSpan(1798408000, 1798408000)).toBe('<1s');
    expect(formatIncidentSpan(1798400000, 1798430913)).toBe('span 8h 35m');
    expect(formatIncidentSpan(1798400000, 1798482973)).toBe('span 23h 2m');

    const nowSec = 1798410000;
    const burstInc = {
      minEpochSec: nowSec - 600,
      maxEpochSec: nowSec - 600,
    } as any;
    const bounds2h = computeTimeWindowBounds('-2h', [burstInc], nowSec, false);
    expect(bounds2h.isWallClock).toBe(true);
    expect(bounds2h.spanSec).toBe(7200);
    expect(bounds2h.startEpochSec).toBe(nowSec - 7200);
    expect(bounds2h.endEpochSec).toBe(nowSec);

    const bounds5h = computeTimeWindowBounds('-5h', [burstInc], nowSec, false);
    expect(bounds5h.spanSec).toBe(18000);
    expect(bounds5h.startEpochSec).toBe(nowSec - 18000);

    const absBounds = computeTimeWindowBounds('2026-12-27T17:00:00Z', [burstInc], nowSec, false);
    expect(absBounds.startEpochSec).toBe(Date.parse('2026-12-27T17:00:00Z') / 1000);
    expect(absBounds.endEpochSec).toBe(nowSec);

    const synthInc = { minEpochSec: 1000, maxEpochSec: 2500 } as any;
    const synthBounds = computeTimeWindowBounds('-5h', [synthInc], nowSec, false);
    expect(synthBounds.isWallClock).toBe(false);
    expect(synthBounds.endEpochSec).toBe(2500);

    expect(formatEndTimeReadout(bounds2h.endEpochSec, bounds2h)).toMatch(/^now \(\d{2}:\d{2} UTC\)$/);
    expect(formatEndTimeReadout(bounds2h.endEpochSec - 3600, bounds2h)).toMatch(/^\d{2}:\d{2} UTC \(-1h\)$/);
    expect(formatEventTimeDetail(nowSec, 125)).toMatch(/^\d{2}:\d{2}:\d{2} UTC \(\+2m 5s\)$/);
    expect(formatNodeTimeCompact(nowSec, 0)).toMatch(/^\d{2}:\d{2}:\d{2}$/);
    expect(formatNodeTimeCompact(nowSec, 75)).toMatch(/^\d{2}:\d{2}:\d{2} \(\+1m 15s\)$/);
    expect(formatEventTimeDetail(100, 125)).toBe('+2m 5s');
    expect(formatNodeTimeCompact(100, 75)).toBe('+1m 15s');
  });

  it('filters facts, causes, alerts, and partial fact counts by cutoffEpochSec', () => {
    const base = 1798400000;
    const topologyRows = [
      {
        src_entity: 'ns/early-caller',
        dst_entity: 'ns/api',
        protocol: 'HTTP',
        port: 8080,
        dst_kind: 'workload',
        incident: 'ns/api',
        event_time: base + 100,
        rule: 'cause',
        link: 'one',
        order_id: 'ord-1',
      },
      {
        src_entity: 'ns/late-caller',
        dst_entity: 'ns/api',
        protocol: 'HTTP',
        port: 8080,
        dst_kind: 'workload',
        incident: 'ns/api',
        event_time: base + 3000,
        rule: 'cause',
        link: 'one',
        order_id: 'ord-2',
      },
    ];
    const factsRows = [
      {
        src_entity: 'ns/api',
        dst_entity: '/usr/bin/curl',
        protocol: 'EXEC',
        check_id: 'C05',
        alerts: 2,
        order_ids: 'ord-1,ord-2',
        incident: 'ns/api',
        event_time: base + 120,
        link: 'one',
      },
      {
        src_entity: 'ns/api',
        dst_entity: '/etc/shadow',
        protocol: 'FILE',
        check_id: 'RE1',
        alerts: 1,
        order_ids: 'ord-2',
        incident: 'ns/api',
        event_time: base + 3020,
        reported: 1,
        link: 'one',
      },
    ];
    const alertsRows = [
      {
        src_entity: 'ns/api',
        dst_entity: '/usr/bin/curl',
        protocol: 'EXEC',
        rule: 'R0001',
        uid: 'u1',
        order_id: 'ord-1',
        incident: 'ns/api',
        event_time: base + 120,
        text: 'curl early',
      },
      {
        src_entity: 'ns/api',
        dst_entity: '/usr/bin/curl',
        protocol: 'EXEC',
        rule: 'R0001',
        uid: 'u2',
        order_id: 'ord-2',
        incident: 'ns/api',
        event_time: base + 3020,
        text: 'curl late',
      },
    ];

    const { catalog, phaseOrder } = buildTtpCatalog(undefined, [topologyRows, factsRows, alertsRows]);
    const [inc] = buildIncidentCatalogFromTables(
      { topologyRows, factsRows, alertsRows },
      catalog,
      phaseOrder,
    );

    const gMid = buildIncidentGraph(inc, [inc], allKinds, false, 1, 'proven', base + 1000);
    const factNodes = gMid.nodes.filter((n) => n.role === 'fact');
    expect(factNodes).toHaveLength(1);
    expect(factNodes[0].label).toBe('/usr/bin/curl');
    expect(factNodes[0].badgeCount).toBe(1);
    expect(factNodes[0].events).toHaveLength(1);
    expect(gMid.edges.filter((e) => e.cause).map((e) => e.src)).toEqual(['p:ns/early-caller']);

    const gBefore = buildIncidentGraph(inc, [inc], allKinds, false, 1, 'proven', base + 10);
    expect(gBefore.nodes).toHaveLength(0);
  });

  it('distinguishes unproven alerts from proven case-evidence alerts when facts rows are absent', () => {
    const base = 1798400000;
    const alertsRows = [
      {
        src_entity: 'ns/unproven-pod',
        dst_entity: '/tmp/a',
        protocol: 'FILE',
        rule: 'R0002',
        uid: 'u-plain',
        order_id: 'ord-plain',
        suspicions: '',
        reported: 0,
        incident: 'ns/unproven-pod',
        event_time: base,
        text: 'read /tmp/a',
      },
      {
        src_entity: 'ns/proven-pod',
        dst_entity: '/var/run/secrets/token',
        protocol: 'FILE',
        rule: 'R0006',
        uid: 'u-prov',
        order_id: 'ord-prov',
        suspicions: 'S1',
        suspicion_text: 'Token read',
        phase: 'Credential access',
        phase_rank: '3',
        reported: 1,
        incident: 'ns/proven-pod',
        event_time: base,
        text: 'read token',
      },
    ];
    const { catalog, phaseOrder } = buildTtpCatalog(undefined, [alertsRows]);
    const list = buildIncidentCatalogFromTables({ alertsRows }, catalog, phaseOrder);
    const plainInc = list.find((i) => i.incident === 'ns/unproven-pod');
    const provInc = list.find((i) => i.incident === 'ns/proven-pod');
    expect(plainInc).toBeDefined();
    expect(provInc).toBeDefined();
    if (!plainInc || !provInc) return;

    const gPlain = buildIncidentGraph(plainInc, list, allKinds, false, 1, 'proven');
    const plainNode = gPlain.nodes.find((n) => n.role === 'unproven');
    expect(plainNode?.label).toBe('1 alert without a proof');
    expect(plainNode?.tone).toBe('grey');
    expect(plainNode?.reported).toBe(false);

    const gProv = buildIncidentGraph(provInc, list, allKinds, false, 1, 'proven');
    const provNode = gProv.nodes.find((n) => n.role === 'unproven');
    expect(provNode?.label).toBe('1 proven alert (case evidence)');
    expect(provNode?.tone).toBe('red');
    expect(provNode?.reported).toBe(true);
  });
});
