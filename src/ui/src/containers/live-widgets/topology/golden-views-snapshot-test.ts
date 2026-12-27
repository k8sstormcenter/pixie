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
  buildAppArmorCatalog,
  buildAppArmorSwitchPlan,
  buildSBoBOverlayPatchYaml,
} from '../apparmor/apparmor-model';
import goldenAppArmorCatalog from '../apparmor/testdata/golden-apparmor-catalog.json';

import {
  buildIncidentCatalogFromTables,
  buildIncidentGraph,
  buildTtpCatalog,
  extractIncidentEntryCaller,
  formatCausalLinkLabel,
  INCIDENT_TOGGLE_KINDS,
  IncidentGraphLayout,
  relatedFactsForFact,
  sortIncidents,
} from './incident-topology-model';
import goldenChExport from './testdata/golden-ch-export.json';
import goldenIncidentTopology from './testdata/golden-incident-topology.json';
import { buildTopologyModel } from './topology-model';

function normalizeIncidentGraph(graph: IncidentGraphLayout) {
  return {
    rootPodId: graph.rootPodId,
    nodes: graph.nodes
      .map((n) => ({
        id: n.id,
        kind: n.kind,
        role: n.role,
        tone: n.tone,
        reported: n.reported,
        label: n.label,
        pod: n.pod,
        badgeCount: n.badgeCount,
        moreCount: n.moreCount,
      }))
      .sort((a, b) => a.id.localeCompare(b.id)),
    edges: graph.edges
      .map((e) => ({
        id: e.id,
        src: e.src,
        dst: e.dst,
        cause: e.cause,
        tone: e.tone,
        link: e.link,
        requestCount: e.requestCount,
        requests: [...e.requests].sort(),
      }))
      .sort((a, b) => a.id.localeCompare(b.id)),
  };
}

describe('golden-views-snapshot', () => {
  it('matches deterministic sbob_topology snapshot for nodes, edges, counts, and badges', () => {
    const model = buildTopologyModel(goldenChExport);

    expect(model.sbobCount).toBe(3);
    expect(model.counts).toEqual({
      total: 14,
      bound: 4,
      uncovered: 2,
      declared_only: 8,
      pq_ready: 1,
      pq_mixed: 0,
      pq_classical: 0,
    });
    expect(model.nodes.filter((n) => n.id.endsWith('-admission'))).toHaveLength(0);

    const nodes = model.nodes
      .map((n) => ({
        id: n.id,
        kind: n.kind,
        label: n.label,
        signed: n.signed,
        edgeCount: n.edgeCount,
        coveredCount: n.coveredCount,
        uncoveredCount: n.uncoveredCount,
        declaredOnlyCount: n.declaredOnlyCount,
        bytesTotal: n.bytesTotal,
      }))
      .sort((a, b) => a.id.localeCompare(b.id));

    expect(nodes).toHaveLength(15);
    expect(nodes.find((n) => n.id === 'sim-nginx/nginx')).toEqual({
      id: 'sim-nginx/nginx',
      kind: 'workload',
      label: 'sim-nginx/nginx',
      signed: true,
      edgeCount: 5,
      coveredCount: 1,
      uncoveredCount: 0,
      declaredOnlyCount: 4,
      bytesTotal: 3072,
    });
    expect(nodes.find((n) => n.id === 'sim-nginx/traffic-6b96688bfd-jvzz9')).toEqual({
      id: 'sim-nginx/traffic-6b96688bfd-jvzz9',
      kind: 'workload',
      label: 'sim-nginx/traffic-6b96688bfd-jvzz9',
      signed: false,
      edgeCount: 4,
      coveredCount: 3,
      uncoveredCount: 0,
      declaredOnlyCount: 1,
      bytesTotal: 4608,
    });
    expect(nodes.find((n) => n.id === 'honey/honey-daemon-1')).toEqual({
      id: 'honey/honey-daemon-1',
      kind: 'workload',
      label: 'honey/honey-daemon-1',
      signed: true,
      edgeCount: 4,
      coveredCount: 0,
      uncoveredCount: 1,
      declaredOnlyCount: 3,
      bytesTotal: 640,
    });

    const edges = model.edges
      .map((e) => ({
        src: e.src,
        dst: e.dst,
        protocol: e.protocol,
        port: e.port,
        direction: e.direction,
        coverage: e.coverage,
        rowKind: e.rowKind,
        pqState: e.pqState,
      }))
      .sort((a, b) => (
        `${a.src}->${a.dst}:${a.protocol}:${a.port}:${a.coverage}`.localeCompare(
          `${b.src}->${b.dst}:${b.protocol}:${b.port}:${b.coverage}`,
        )
      ));

    expect(edges).toHaveLength(14);
    expect(edges.find((e) => e.protocol === 'TLS')).toEqual({
      src: 'sim-nginx/traffic-6b96688bfd-jvzz9',
      dst: 'sim-nginx/nginx-78fc8c4b9c-nm9fr',
      protocol: 'TLS',
      port: 443,
      direction: 'ingress',
      coverage: 'bound',
      rowKind: 'observed',
      pqState: 'pq',
    });
    expect(edges.find((e) => e.dst === '198.51.100.42')).toEqual({
      src: 'sim-nginx/nginx-78fc8c4b9c-nm9fr',
      dst: '198.51.100.42',
      protocol: 'TCP',
      port: 4444,
      direction: 'egress',
      coverage: 'uncovered',
      rowKind: 'observed',
      pqState: 'none',
    });
    expect(edges.find((e) => e.dst === 'unused.example.com')).toEqual({
      src: 'sim-nginx/traffic-6b96688bfd-jvzz9',
      dst: 'unused.example.com',
      protocol: 'HTTP',
      port: 8443,
      direction: 'declared',
      coverage: 'declared_only',
      rowKind: 'declared',
      pqState: 'none',
    });
  });

  it('matches deterministic incident_topology snapshot for incidents, graphs, badges, and drill-downs', () => {
    const { tables, expected } = goldenIncidentTopology;
    const { catalog, phaseOrder } = buildTtpCatalog(undefined, [
      tables.g_edges,
      tables.g_facts,
      tables.g_timeline,
      tables.g_incidents,
    ]);
    const incidents = buildIncidentCatalogFromTables(
      {
        topologyRows: tables.g_edges,
        factsRows: tables.g_facts,
        alertsRows: tables.g_timeline,
        incidentsRows: tables.g_incidents,
      },
      catalog,
      phaseOrder,
    );

    expect(incidents).toHaveLength(expected.incidentCount);
    expect(phaseOrder).toEqual(expected.phaseOrder);
    expect(incidents.map((i) => i.incident)).toEqual(expected.newestOrder);
    expect(sortIncidents(incidents, 'phases').map((i) => i.incident)).toEqual(expected.phasesOrder);

    const normalizedIncidents = incidents.map((i) => ({
      incident: i.incident,
      pods: [...i.pods].sort(),
      reportedPods: [...i.reportedPods].sort(),
      ttps: [...i.ttps].sort(),
      phases: i.phases,
      phaseRanks: i.phaseRanks,
      redPhaseRanks: i.redPhaseRanks,
      factCount: i.facts.length,
      facts: i.facts.map((f) => ({
        checkId: f.checkId,
        what: f.what,
        tone: f.tone,
        reported: f.reported,
        alertCount: f.alertCount,
        link: f.link,
        caller: f.caller,
      })),
      unprovenCounts: Object.fromEntries(
        Object.entries(i.unprovenByPod)
          .sort(([a], [b]) => a.localeCompare(b))
          .map(([k, v]) => [k, v.length]),
      ),
    }));
    expect(normalizedIncidents).toEqual(expected.incidents);

    const allKinds = new Set(INCIDENT_TOGGLE_KINDS.map((k) => k.kind));
    const primaryInc = incidents.find((i) => i.incident === 'catalog-svc from shop-router');
    const gapInc = incidents.find((i) => i.incident === 'shop/api from kubernetes-admin');
    expect(primaryInc).toBeDefined();
    expect(gapInc).toBeDefined();
    if (!primaryInc || !gapInc) return;

    const provenGraph = buildIncidentGraph(primaryInc, incidents, allKinds, false, 1, 'proven');
    const alertsGraph = buildIncidentGraph(primaryInc, incidents, allKinds, false, 1, 'alerts');
    const gapProvenGraph = buildIncidentGraph(gapInc, incidents, allKinds, false, 1, 'proven');

    expect(normalizeIncidentGraph(provenGraph)).toEqual(expected.provenGraph);
    expect(normalizeIncidentGraph(alertsGraph)).toEqual(expected.alertsGraph);
    expect(normalizeIncidentGraph(gapProvenGraph)).toEqual(expected.gapProvenGraph);

    const unameFact = primaryInc.facts.find((f) => f.checkId === 'C05');
    expect(unameFact).toBeDefined();
    if (!unameFact) return;

    expect({
      relatedToC05: relatedFactsForFact(unameFact, primaryInc.facts).map((f) => f.checkId).sort(),
      linkLabels: {
        one: formatCausalLinkLabel('one'),
        before: formatCausalLinkLabel('before'),
        none: formatCausalLinkLabel('none'),
        missing: formatCausalLinkLabel('missing'),
      },
      entryCallerRecovered: extractIncidentEntryCaller(
        'shop/api from kubernetes-admin',
        'shop/api',
        'one',
      ),
    }).toEqual(expected.causalDrilldown);
  });

  it('matches deterministic apparmor catalog snapshot for workloads, counts, badges, and plans', () => {
    const { tables, expected } = goldenAppArmorCatalog;
    const catalog = buildAppArmorCatalog(tables.g_profiles, [], tables.g_events);

    expect(catalog).toHaveLength(expected.workloadCount);

    const workloads = catalog
      .map((c) => ({
        namespace: c.namespace,
        workloadName: c.workloadName,
        container: c.container,
        defaultEngine: c.defaultEngine,
        attachedMode: c.attachedMode,
        spoStatus: c.spoStatus,
        windowComplainEvents: c.windowComplainEvents,
        windowBlockedEvents: c.windowBlockedEvents,
        windowTotalAlerts: c.windowTotalAlerts,
        eventCount: c.events.length,
        lines: c.lines
          .map((l) => ({
            id: l.id,
            dimension: l.dimension,
            inSbob: l.inSbob,
            sbobSyntax: l.sbobSyntax,
            apparmorSyntax: l.apparmorSyntax,
            selinuxSyntax: l.selinuxSyntax,
            apparmorConvertible: l.apparmorConvertible,
            selinuxConvertible: l.selinuxConvertible,
            sbobAlertHits: l.sbobAlertHits,
            complainHits: l.complainHits,
            blockedHits: l.blockedHits,
          }))
          .sort((a, b) => a.sbobSyntax.localeCompare(b.sbobSyntax)),
      }))
      .sort((a, b) => (
        `${a.namespace}/${a.workloadName}`.localeCompare(`${b.namespace}/${b.workloadName}`)
      ));

    expect(workloads).toEqual(expected.workloads);

    const redisRec = catalog.find((c) => c.workloadName === 'sim-redis');
    const seRec = catalog.find((c) => c.workloadName === 'demo-selinux-enforcing');
    expect(redisRec).toBeDefined();
    expect(seRec).toBeDefined();
    if (!redisRec || !seRec) return;

    const enforcePlan = buildAppArmorSwitchPlan(redisRec, 'Enforce');
    const offPlan = buildAppArmorSwitchPlan(redisRec, 'Off');
    const sePlan = buildAppArmorSwitchPlan(seRec, 'Enforce', 'selinux');

    expect({
      redisEnforce: {
        targetMode: enforcePlan.targetMode,
        targetProfile: enforcePlan.targetProfile,
        canExecuteOperatorSwitch: enforcePlan.canExecuteOperatorSwitch,
        blockReason: enforcePlan.blockReason,
        operatorManifestYaml: enforcePlan.operatorManifestYaml,
      },
      redisOff: {
        targetMode: offPlan.targetMode,
        targetProfile: offPlan.targetProfile,
        canExecuteOperatorSwitch: offPlan.canExecuteOperatorSwitch,
        blockReason: offPlan.blockReason,
        operatorManifestYaml: offPlan.operatorManifestYaml,
      },
      selinuxEnforce: {
        targetMode: sePlan.targetMode,
        targetProfile: sePlan.targetProfile,
        canExecuteOperatorSwitch: sePlan.canExecuteOperatorSwitch,
        blockReason: sePlan.blockReason,
        operatorManifestYaml: sePlan.operatorManifestYaml,
      },
    }).toEqual(expected.switchPlans);

    const unameLine = redisRec.lines.find((l) => l.sbobSyntax === 'exec: /usr/bin/uname');
    expect(unameLine).toBeDefined();
    if (!unameLine) return;

    const editedLines = redisRec.lines.map((l) => {
      if (l.id === unameLine.id) return { ...l, inSbob: true };
      if (l.id === 'r1') return { ...l, inSbob: false };
      return l;
    });
    const patch = buildSBoBOverlayPatchYaml(redisRec, editedLines);
    expect({
      addedCount: patch.addedCount,
      subtractedCount: patch.subtractedCount,
      yaml: patch.yaml,
    }).toEqual(expected.overlayPatch);
  });
});
