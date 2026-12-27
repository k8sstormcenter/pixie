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

import * as React from 'react';

import { createStyles, makeStyles } from '@mui/styles';
import { Link } from 'react-router-dom';

import { PixieAPIContext, VizierQueryFunc, VizierTable } from 'app/api';
import { useClusterConfig } from 'app/common/cluster-context';
import { LiveRouteContext, push as pushLiveRoute } from 'app/containers/App/live-routing';
import { ScriptsContext } from 'app/containers/App/scripts-context';
import { ResultsContext } from 'app/context/results-context';
import { dataFromProto } from 'app/utils/result-data-utils';

import {
  buildIncidentCatalogFromTables,
  buildIncidentGraph,
  buildTtpCatalog,
  cleanAlertCaption,
  computeTimeWindowBounds,
  formatCausalLinkLabel,
  formatEndTimeReadout,
  formatEventTimeDetail,
  formatHumanDuration,
  formatIncidentSpan,
  formatNodeTimeCompact,
  formatUtcTimestamp,
  INCIDENT_KIND_COLORS,
  INCIDENT_TOGGLE_KINDS,
  IncidentCheckItem,
  IncidentEntityKind,
  IncidentEvent,
  IncidentGraphEdge,
  IncidentGraphNode,
  IncidentRecord,
  IncidentSortMode,
  IncidentViewMode,
  parseCheckRow,
  partitionChecksForNode,
  relatedFactsForFact,
  shortWorkloadName,
  sortIncidents,
  widenLookbackForCase,
} from './incident-topology-model';

const useStyles = makeStyles(() => createStyles({
  root: {
    position: 'relative',
    display: 'flex',
    flexDirection: 'column',
    width: '100%',
    height: '100%',
    minHeight: 460,
    backgroundColor: '#12161c',
    color: '#e2e8f0',
    overflow: 'hidden',
    fontFamily: 'Roboto, system-ui, sans-serif',
    fontSize: 13,
    lineHeight: 1.45,
  },
  bar: {
    display: 'flex',
    flexWrap: 'wrap',
    gap: 6,
    alignItems: 'center',
    padding: '8px 12px',
    backgroundColor: '#181d25',
    borderBottom: '1px solid #262e3a',
    fontSize: 12,
    zIndex: 3,
  },
  grp: {
    display: 'flex',
    flexWrap: 'wrap',
    gap: 4,
    alignItems: 'center',
    paddingRight: 8,
    borderRight: '1px solid #262e3a',
  },
  modeSwitch: {
    display: 'inline-flex',
    borderRadius: 12,
    border: '1px solid #303a49',
    backgroundColor: '#12161c',
    padding: 2,
    gap: 2,
  },
  modeBtn: {
    border: 0,
    borderRadius: 10,
    padding: '3px 10px',
    backgroundColor: 'transparent',
    color: '#94a3b8',
    cursor: 'pointer',
    fontSize: 11.5,
    fontWeight: 600,
    fontFamily: 'Roboto, system-ui, sans-serif',
    userSelect: 'none',
    '&:hover': {
      color: '#e2e8f0',
    },
  },
  modeBtnActive: {
    backgroundColor: '#253142',
    color: '#ffffff',
    boxShadow: 'inset 0 0 0 1px #7dd3fc',
  },
  chip: {
    display: 'inline-flex',
    alignItems: 'center',
    gap: 5,
    padding: '3px 9px',
    borderRadius: 12,
    border: '1px solid #303a49',
    backgroundColor: '#1e2530',
    color: '#cbd5e1',
    cursor: 'pointer',
    fontSize: 11,
    fontWeight: 500,
    fontFamily: 'Roboto, system-ui, sans-serif',
    userSelect: 'none',
    '&:hover': {
      borderColor: '#64748b',
    },
  },
  chipActive: {
    backgroundColor: '#253142',
    borderColor: '#7dd3fc',
    color: '#ffffff',
  },
  dot: {
    width: 7,
    height: 7,
    borderRadius: '50%',
    display: 'inline-block',
  },
  stats: {
    marginLeft: 'auto',
    color: '#94a3b8',
    fontSize: 11,
    whiteSpace: 'nowrap',
  },
  rangeInput: {
    width: 140,
    accentColor: '#38bdf8',
    cursor: 'pointer',
  },
  main: {
    flex: 1,
    display: 'grid',
    gridTemplateColumns: '262px minmax(0, 1fr)',
    minHeight: 0,
    '@media (max-width: 900px)': {
      gridTemplateColumns: '1fr',
      gridTemplateRows: '170px 1fr',
    },
  },
  list: {
    overflowY: 'auto',
    borderRight: '1px solid #262e3a',
    backgroundColor: '#151a21',
  },
  listHeaderRow: {
    display: 'flex',
    alignItems: 'center',
    justifyContent: 'space-between',
    gap: 6,
    margin: '8px 10px 6px 12px',
  },
  listHeading: {
    fontSize: 11,
    fontWeight: 600,
    color: '#94a3b8',
    margin: 0,
  },
  sectionHeading: {
    fontSize: 11,
    fontWeight: 600,
    color: '#cbd5e1',
    margin: '8px 0 4px',
    paddingTop: 6,
    borderTop: '1px solid #262e3a',
  },
  incBtn: {
    display: 'block',
    width: '100%',
    textAlign: 'left',
    border: 0,
    borderLeft: '3px solid transparent',
    background: 'none',
    color: 'inherit',
    font: 'inherit',
    padding: '7px 12px',
    cursor: 'pointer',
    '&:hover': {
      backgroundColor: '#1b222c',
    },
  },
  incBtnActive: {
    backgroundColor: '#1f2937',
    borderLeftColor: '#38bdf8',
  },
  incTitle: {
    display: 'block',
    fontSize: 13,
    fontWeight: 700,
    overflow: 'hidden',
    textOverflow: 'ellipsis',
    whiteSpace: 'nowrap',
    color: '#f1f5f9',
  },
  incSub: {
    color: '#94a3b8',
    fontSize: 11,
  },
  phaseBar: {
    display: 'flex',
    gap: 2,
    marginTop: 4,
  },
  phasePip: {
    flex: 1,
    height: 4,
    borderRadius: 1,
    backgroundColor: '#2b3442',
  },
  phasePipOn: {
    backgroundColor: '#eab308',
  },
  phasePipRed: {
    backgroundColor: '#ef4444',
  },
  stage: {
    position: 'relative',
    overflow: 'hidden',
    minWidth: 0,
    backgroundColor: '#12161c',
  },
  svg: {
    width: '100%',
    height: '100%',
    display: 'block',
    cursor: 'grab',
    '&:active': {
      cursor: 'grabbing',
    },
  },
  legend: {
    position: 'absolute',
    left: 10,
    bottom: 8,
    display: 'flex',
    flexWrap: 'wrap',
    gap: '4px 14px',
    fontSize: 11,
    color: '#94a3b8',
    backgroundColor: 'rgba(18, 22, 28, 0.88)',
    border: '1px solid #262e3a',
    padding: '4px 10px',
    borderRadius: 6,
    pointerEvents: 'none',
  },
  inspector: {
    position: 'absolute',
    top: 10,
    right: 10,
    width: 315,
    maxHeight: 'calc(100% - 20px)',
    overflowY: 'auto',
    backgroundColor: 'rgba(22, 27, 35, 0.97)',
    border: '1px solid #303a49',
    borderRadius: 8,
    padding: 12,
    fontSize: 12,
    boxShadow: '0 8px 24px rgba(0, 0, 0, 0.48)',
    zIndex: 8,
  },
  inspHeader: {
    display: 'flex',
    justifyContent: 'space-between',
    alignItems: 'flex-start',
    gap: 8,
    marginBottom: 8,
  },
  inspTitle: {
    fontSize: 13,
    fontWeight: 700,
    color: '#f8fafc',
    overflowWrap: 'anywhere',
  },
  closeBtn: {
    border: 0,
    background: 'none',
    color: '#94a3b8',
    fontSize: 16,
    lineHeight: 1,
    cursor: 'pointer',
    padding: '2px 5px',
    '&:hover': {
      color: '#ffffff',
    },
  },
  kv: {
    display: 'grid',
    gridTemplateColumns: '90px 1fr',
    gap: '4px 8px',
    marginBottom: 8,
    fontSize: 11.5,
  },
  kvKey: {
    color: '#94a3b8',
  },
  kvVal: {
    color: '#e2e8f0',
    overflowWrap: 'anywhere',
  },
  previewBtn: {
    display: 'inline-block',
    margin: '0 6px 6px 0',
    padding: '4px 9px',
    borderRadius: 4,
    backgroundColor: '#1e293b',
    border: '1px solid #38bdf8',
    color: '#7dd3fc',
    fontSize: 11,
    fontWeight: 500,
    fontFamily: 'Roboto, system-ui, sans-serif',
    cursor: 'pointer',
    '&:hover': {
      backgroundColor: '#243b57',
    },
  },
  evRow: {
    borderTop: '1px solid #262e3a',
    padding: '6px 0',
    fontSize: 11.5,
    overflowWrap: 'anywhere',
  },
  whyBtn: {
    border: 0,
    background: 'none',
    color: '#7dd3fc',
    font: 'inherit',
    padding: 0,
    marginTop: 2,
    cursor: 'pointer',
    textAlign: 'left',
    '&:hover': {
      textDecoration: 'underline',
    },
  },
  popup: {
    position: 'absolute',
    width: 430,
    maxHeight: 340,
    minWidth: 280,
    minHeight: 140,
    backgroundColor: '#161b23',
    border: '1px solid #475569',
    borderRadius: 8,
    boxShadow: '0 14px 40px rgba(0, 0, 0, 0.65)',
    fontSize: 12,
    display: 'flex',
    flexDirection: 'column',
    resize: 'both',
    overflow: 'hidden',
  },
  popupBar: {
    display: 'flex',
    alignItems: 'center',
    gap: 8,
    padding: '7px 10px',
    backgroundColor: '#1e2530',
    cursor: 'move',
    borderBottom: '1px solid #303a49',
    userSelect: 'none',
    touchAction: 'none',
  },
  popupTitle: {
    flex: 1,
    fontWeight: 700,
    color: '#f1f5f9',
    whiteSpace: 'nowrap',
    overflow: 'hidden',
    textOverflow: 'ellipsis',
  },
  popupFullLink: {
    color: '#7dd3fc',
    fontSize: 11,
    whiteSpace: 'nowrap',
    textDecoration: 'none',
    '&:hover': {
      textDecoration: 'underline',
    },
  },
  popupBody: {
    flex: 1,
    overflow: 'auto',
    padding: '8px 10px',
  },
  table: {
    borderCollapse: 'collapse',
    width: '100%',
    fontSize: 11.5,
  },
  th: {
    textAlign: 'left',
    padding: '3px 8px 3px 0',
    borderBottom: '1px solid #222a35',
    color: '#94a3b8',
    fontWeight: 500,
    verticalAlign: 'top',
  },
  td: {
    textAlign: 'left',
    padding: '3px 8px 3px 0',
    borderBottom: '1px solid #222a35',
    color: '#e2e8f0',
    verticalAlign: 'top',
    overflowWrap: 'anywhere',
  },
  ansYes: {
    color: '#fca5a5',
    fontWeight: 600,
  },
  ansBlind: {
    color: '#fcd34d',
  },
}), { name: 'IncidentTopologyView' });

type SelectionState =
  | { type: 'node'; nodeId: string }
  | { type: 'edge'; edgeId: string }
  | null;

type PreviewKind = 'time' | 'chk' | 'tree' | 'req' | 'pod';

interface PreviewPopupItem {
  id: number;
  kind: PreviewKind;
  arg: string;
  nodeFactId?: string;
  nodeUids?: string[];
  title: string;
  incidentIdx: number;
  fullScript: string;
  fullArgs: Record<string, string>;
  x: number;
  y: number;
  z: number;
}

function cutStr(s: string, maxLen: number): string {
  return s.length > maxLen ? `${s.slice(0, maxLen - 1)}…` : s;
}

function readVizierTableRows(tables: Map<string, VizierTable> | undefined, name: string): Array<Record<string, any>> {
  if (!tables) return [];
  const tbl = tables.get(name);
  if (!tbl) return [];
  if (Array.isArray(tbl.rows) && tbl.rows.length > 0) {
    return tbl.rows;
  }
  if (tbl.relation && Array.isArray(tbl.batches) && tbl.batches.length > 0) {
    return dataFromProto(tbl.relation, tbl.batches);
  }
  return [];
}

function readInitialMode(): IncidentViewMode {
  const hashParams = new URLSearchParams((window.location.hash || '').replace(/^#/, ''));
  const searchParams = new URLSearchParams(window.location.search || '');
  const raw = (hashParams.get('mode') || searchParams.get('mode') || '').toLowerCase();
  return raw === 'alerts' ? 'alerts' : 'proven';
}

interface LiveScriptFallbackProps {
  scriptId: string;
  funcName?: string;
  args: Record<string, string>;
  startTime: string;
  dsn: string;
  preferredCols?: string[];
  emptyMessage?: string;
  recordedExample: boolean;
  classes: ReturnType<typeof useStyles>;
}

const LiveScriptFallback: React.FC<LiveScriptFallbackProps> = React.memo(({
  scriptId, funcName, args, startTime, dsn, preferredCols, emptyMessage, recordedExample, classes,
}) => {
  const apiClient = React.useContext(PixieAPIContext);
  const scriptsCtx = React.useContext(ScriptsContext);
  const clusterConfig = useClusterConfig();
  const [state, setState] = React.useState<{
    loading: boolean;
    error: string;
    rows: Array<Record<string, any>>;
    cols: string[];
  }>({ loading: !recordedExample, error: '', rows: [], cols: [] });

  const argsJson = JSON.stringify(args);
  const prefColsJson = JSON.stringify(preferredCols || []);

  React.useEffect(() => {
    if (recordedExample) {
      setState({ loading: false, error: 'Recorded example, no live data.', rows: [], cols: [] });
      return undefined;
    }
    const scriptObj = scriptsCtx?.scripts?.get(scriptId);
    if (!apiClient || !clusterConfig || !scriptObj) {
      setState({ loading: false, error: 'No live data available for this preview.', rows: [], cols: [] });
      return undefined;
    }

    const parsedArgs: Record<string, string> = JSON.parse(argsJson);
    const wantedCols: string[] = JSON.parse(prefColsJson);
    if (startTime && !parsedArgs.start_time) {
      parsedArgs.start_time = startTime;
    }
    if (dsn && (dsn.includes('@') || dsn.includes(':')) && !parsedArgs.clickhouse_dsn) {
      parsedArgs.clickhouse_dsn = dsn;
    }
    const varDefaults = new Map<string, string>();
    for (const v of scriptObj.vis?.variables || []) {
      varDefaults.set(v.name, String(v.defaultValue ?? ''));
    }
    const widgetFuncs = (scriptObj.vis?.widgets || [])
      .filter((w) => Boolean(w?.func))
      .map((w) => ({
        func: w.func,
        outputName: w.name || w.func.name,
      }));
    const allCandidates = [...(scriptObj.vis?.globalFuncs || []), ...widgetFuncs];
    const selected = funcName
      ? allCandidates.filter((gf) => gf.func.name === funcName).slice(0, 1)
      : allCandidates.slice(0, 1);
    const funcs: VizierQueryFunc[] = selected.map((gf) => ({
      name: gf.func.name,
      outputTablePrefix: gf.outputName,
      args: (gf.func.args || []).map((a) => ({
        name: a.name,
        value: parsedArgs[a.variable || a.name]
          ?? (a.variable ? varDefaults.get(a.variable) : undefined)
          ?? String(a.value ?? ''),
      })),
    }));
    if (funcs.length === 0) {
      setState({ loading: false, error: 'No query function available for this preview.', rows: [], cols: [] });
      return undefined;
    }

    setState({ loading: true, error: '', rows: [], cols: [] });
    const sub = apiClient
      .executeScript(clusterConfig, scriptObj.code, { enableE2EEncryption: true }, funcs, scriptId)
      .subscribe({
        next: (upd) => {
          if (upd.completionReason === 'error') {
            setState({ loading: false, error: 'No live data available for this preview.', rows: [], cols: [] });
            return;
          }
          if (upd.completionReason === 'complete') {
            const firstTbl = upd.results?.tables?.[0];
            if (!firstTbl) {
              setState({ loading: false, error: '', rows: [], cols: [] });
              return;
            }
            const rawCols = firstTbl.relation
              ? firstTbl.relation.getColumnsList().map((c) => c.getColumnName())
              : [];
            const matchedCols = wantedCols.length > 0
              ? wantedCols.filter((c) => rawCols.includes(c))
              : [];
            const cols = matchedCols.length > 0 ? matchedCols : rawCols.slice(0, 5);
            const parsed = firstTbl.relation && firstTbl.batches
              ? dataFromProto(firstTbl.relation, firstTbl.batches).slice(0, 40)
              : [];
            setState({ loading: false, error: '', rows: parsed, cols });
          }
        },
        error: () => {
          setState({ loading: false, error: 'No live data available for this preview.', rows: [], cols: [] });
        },
      });
    return () => sub.unsubscribe();
  }, [apiClient, clusterConfig, scriptsCtx?.scripts, scriptId, funcName, argsJson, prefColsJson, startTime, dsn,
    recordedExample]);

  if (state.loading) {
    return <div style={{ color: '#94a3b8' }}>Loading preview from {scriptId}…</div>;
  }
  if (state.error) {
    return <div style={{ color: '#94a3b8' }}>{state.error}</div>;
  }
  if (state.rows.length === 0) {
    return <div style={{ color: '#94a3b8' }}>{emptyMessage || 'No rows returned in current window.'}</div>;
  }
  return (
    <table className={classes.table}>
      <thead>
        <tr>
          {state.cols.map((c) => <th key={c} className={classes.th}>{c}</th>)}
        </tr>
      </thead>
      <tbody>
        {state.rows.map((r, rIdx) => (
          <tr key={rIdx}>
            {state.cols.map((c) => (
              <td key={c} className={classes.td}>{cutStr(String(r[c] ?? ''), 80)}</td>
            ))}
          </tr>
        ))}
      </tbody>
    </table>
  );
});
LiveScriptFallback.displayName = 'LiveScriptFallback';

const TONE_BORDER_COLORS: Record<string, string> = {
  red: '#ef4444',
  yellow: '#eab308',
  gap: '#f97316',
  grey: '#64748b',
};

const PROVEN_CHECKS_COLS = ['check', 'check_in_words', 'what', 'surface', 'answer'];
const CASES_COLS = ['class', 'suspicion', 'verdict', 'evidence'];

const TONE_STATUS_LABELS: Record<string, string> = {
  red: 'reported',
  yellow: 'proven / suspicious',
  gap: 'gap (blind check)',
  grey: 'alerts without proof',
};

function processForestArgsForTarget(podFull: string): Record<string, string> {
  if (!podFull) return {};
  const slashIdx = podFull.indexOf('/');
  if (slashIdx >= 0) {
    return {
      namespace: podFull.slice(0, slashIdx),
      pod: podFull.slice(slashIdx + 1),
    };
  }
  return { scope: 'all', pod: podFull };
}

function podAlertCount(inc: IncidentRecord, pod: string, fallbackEventsLen: number): number {
  const seenIds = new Set<string>();
  let unexpandedFactAlerts = 0;
  for (const f of inc.facts) {
    if (f.pod !== pod) continue;
    if (f.alerts.length > 0) {
      for (const a of f.alerts) {
        seenIds.add(a.uid || a.orderId || a.id);
      }
    } else {
      unexpandedFactAlerts += f.alertCount;
    }
  }
  for (const ev of inc.unprovenByPod[pod] || []) {
    seenIds.add(ev.uid || ev.orderId || ev.id);
  }
  return Math.max(fallbackEventsLen, seenIds.size + unexpandedFactAlerts);
}

export interface IncidentTopologyViewProps {
  data: Array<Record<string, any>>;
  propagatedArgs?: Record<string, any>;
}

export const IncidentTopologyView: React.FC<IncidentTopologyViewProps> = React.memo(({ data, propagatedArgs }) => {
  const classes = useStyles();
  const routeCtx = React.useContext(LiveRouteContext);
  const resultsCtx = React.useContext(ResultsContext);

  const clusterName = routeCtx?.clusterName || '';
  const startTime = String(propagatedArgs?.start_time || routeCtx?.args?.start_time || '-1h');
  const dsn = String(propagatedArgs?.clickhouse_dsn || routeCtx?.args?.clickhouse_dsn || '');
  const argIncident = String(propagatedArgs?.incident || routeCtx?.args?.incident || '').trim();

  // Bind to the script's four outputs: `topology` (or legacy `all_edges`), `facts`, `alerts`, `incidents`
  const topologyRows = React.useMemo(() => {
    const allEdges = readVizierTableRows(resultsCtx?.tables, 'all_edges');
    if (allEdges.length > 0) return allEdges;
    const topo = readVizierTableRows(resultsCtx?.tables, 'topology');
    return topo.length > 0 ? topo : data;
  }, [resultsCtx?.tables, data]);

  const factsRows = React.useMemo(
    () => readVizierTableRows(resultsCtx?.tables, 'facts'),
    [resultsCtx?.tables],
  );
  const alertsRows = React.useMemo(
    () => readVizierTableRows(resultsCtx?.tables, 'alerts'),
    [resultsCtx?.tables],
  );
  const incidentsRows = React.useMemo(
    () => readVizierTableRows(resultsCtx?.tables, 'incidents'),
    [resultsCtx?.tables],
  );
  const isRecordedExample = React.useMemo(
    () => incidentsRows.some((r) => String(r?.recorded || '') === '1'),
    [incidentsRows],
  );
  const isTruncated = topologyRows.length >= 2000
    || factsRows.length >= 2000
    || alertsRows.length >= 2000
    || incidentsRows.length >= 500;

  const ttpCatalogRows = React.useMemo(
    () => readVizierTableRows(resultsCtx?.tables, 'ttp_catalog'),
    [resultsCtx?.tables],
  );
  const checksRows = React.useMemo(
    () => readVizierTableRows(resultsCtx?.tables, 'incident_checks'),
    [resultsCtx?.tables],
  );
  const processRows = React.useMemo(
    () => readVizierTableRows(resultsCtx?.tables, 'incident_processes'),
    [resultsCtx?.tables],
  );
  const requestRows = React.useMemo(
    () => readVizierTableRows(resultsCtx?.tables, 'incident_requests'),
    [resultsCtx?.tables],
  );

  const { catalog: ttpCatalog, phaseOrder } = React.useMemo(
    () => buildTtpCatalog(ttpCatalogRows, [factsRows, alertsRows, topologyRows, incidentsRows]),
    [ttpCatalogRows, factsRows, alertsRows, topologyRows, incidentsRows],
  );

  const [viewMode, setViewMode] = React.useState<IncidentViewMode>(readInitialMode);
  const [sortMode, setSortMode] = React.useState<IncidentSortMode>('newest');

  const baseIncidents = React.useMemo(
    () => buildIncidentCatalogFromTables(
      { topologyRows, factsRows, alertsRows, incidentsRows },
      ttpCatalog,
      phaseOrder,
    ),
    [topologyRows, factsRows, alertsRows, incidentsRows, ttpCatalog, phaseOrder],
  );

  const incidents = React.useMemo(
    () => sortIncidents(baseIncidents, sortMode),
    [baseIncidents, sortMode],
  );

  const checksByOrder = React.useMemo(() => {
    const map = new Map<string, IncidentCheckItem[]>();
    for (const r of checksRows) {
      const oid = String(r.order_id || '').trim();
      if (!oid) continue;
      const arr = map.get(oid) || [];
      arr.push(parseCheckRow(r));
      map.set(oid, arr);
    }
    return map;
  }, [checksRows]);

  const processesByPod = React.useMemo(() => {
    const map = new Map<string, Array<[string, string, number]>>();
    for (const r of processRows) {
      const pod = String(r.pod || '').trim();
      if (!pod) continue;
      const arr = map.get(pod) || [];
      arr.push([
        String(r.parent_comm || ''),
        String(r.child_comm || ''),
        Number(r.count) || 1,
      ]);
      map.set(pod, arr);
    }
    return map;
  }, [processRows]);

  const requestsByPod = React.useMemo(() => {
    const map = new Map<string, Array<[string, string, string, string, number]>>();
    for (const r of requestRows) {
      const pod = String(r.pod || '').trim();
      if (!pod) continue;
      const arr = map.get(pod) || [];
      arr.push([
        String(r.protocol || 'http'),
        String(r.request || ''),
        String(r.caller || ''),
        String(r.status || ''),
        Number(r.count) || 1,
      ]);
      map.set(pod, arr);
    }
    return map;
  }, [requestRows]);

  const initialIncidentKey = React.useMemo(() => {
    if (incidents.length === 0) return '';
    const hashParams = new URLSearchParams((window.location.hash || '').replace(/^#/, ''));
    const searchParams = new URLSearchParams(window.location.search || '');
    const isDemo = hashParams.get('demo') === '1' || searchParams.get('demo') === '1';
    const demoFallback = isDemo ? (incidents.find((x) => x.pods.length > 1)?.incident || '') : '';
    const target = hashParams.get('inc') || searchParams.get('inc') || argIncident || demoFallback;
    if (target) {
      const exact = incidents.find((x) => x.incident === target);
      if (exact) return exact.incident;
      const sub = incidents.find((x) => x.incident.includes(target));
      if (sub) return sub.incident;
    }
    const withData = incidents.find((x) => x.facts.length > 0 || x.events.length > 0);
    return (withData || incidents[0]).incident;
  }, [incidents, argIncident]);

  const [activeIncidentKey, setActiveIncidentKey] = React.useState<string>(initialIncidentKey);
  const activeIdx = React.useMemo(() => {
    if (incidents.length === 0) return 0;
    const idx = incidents.findIndex((x) => x.incident === activeIncidentKey);
    return idx >= 0 ? idx : 0;
  }, [incidents, activeIncidentKey]);
  const [enabledKinds, setEnabledKinds] = React.useState<Set<Exclude<IncidentEntityKind, 'workload'>>>(
    () => new Set(INCIDENT_TOGGLE_KINDS.map((k) => k.kind)),
  );
  const [showOther, setShowOther] = React.useState<boolean>(() => {
    const hp = new URLSearchParams((window.location.hash || '').replace(/^#/, ''));
    return hp.get('other') === '1';
  });
  const [endPermille, setEndPermille] = React.useState<number>(1000);
  const [selection, setSelection] = React.useState<SelectionState>(null);
  const [popups, setPopups] = React.useState<PreviewPopupItem[]>([]);
  const seqRef = React.useRef<number>(1);
  const demoAppliedRef = React.useRef<boolean>(false);

  React.useEffect(() => {
    if (!activeIncidentKey && initialIncidentKey) {
      setActiveIncidentKey(initialIncidentKey);
    }
  }, [activeIncidentKey, initialIncidentKey]);

  const activeIncident: IncidentRecord | null = incidents[activeIdx] || incidents[0] || null;

  const queryNowSec = React.useMemo(
    () => Math.floor(Date.now() / 1000),
    // Anchor `now` per query result / start_time change so re-renders do not jitter the slider readout.
    // eslint-disable-next-line react-hooks/exhaustive-deps
    [topologyRows, factsRows, alertsRows, incidentsRows, startTime],
  );
  const windowBounds = React.useMemo(
    () => computeTimeWindowBounds(startTime, incidents, queryNowSec, isRecordedExample),
    [startTime, incidents, queryNowSec, isRecordedExample],
  );
  const cutoffEpochSec = windowBounds.startEpochSec + (endPermille / 1000) * windowBounds.spanSec;

  // When the script filters `topology`, `facts`, and `alerts` by `incident == $incident` (default ""),
  // `incidents` still lists every incident (`factCountSummary > 0` or `alertCountSummary > 0`).
  // Auto-populate the `incident` script variable so first open and sidebar clicks fetch that incident's rows.
  React.useEffect(() => {
    if (!activeIncident || !routeCtx?.clusterName || !routeCtx?.scriptId) return;
    const hasLoadedDetail = activeIncident.facts.length > 0 || activeIncident.events.length > 0;
    const expectsDetail = activeIncident.factCountSummary > 0 || activeIncident.alertCountSummary > 0;
    const shouldFetchSelected = (!isRecordedExample && incidentsRows.length > 0 && expectsDetail)
      || (!hasLoadedDetail && expectsDetail);
    if (shouldFetchSelected && argIncident !== activeIncident.incident) {
      pushLiveRoute(
        routeCtx.clusterName,
        routeCtx.scriptId,
        { ...routeCtx.args, incident: activeIncident.incident },
        routeCtx.embedState,
      );
    }
  }, [activeIncident, argIncident, isRecordedExample, incidentsRows.length, routeCtx]);

  const graph = React.useMemo(() => {
    if (!activeIncident) {
      return { nodes: [], nodeById: {}, edges: [], rootPodId: '' };
    }
    return buildIncidentGraph(
      activeIncident,
      incidents,
      enabledKinds,
      showOther,
      endPermille / 1000,
      viewMode,
      endPermille < 1000 ? cutoffEpochSec : undefined,
    );
  }, [activeIncident, incidents, enabledKinds, showOther, endPermille, viewMode, cutoffEpochSec]);

  const stageRef = React.useRef<HTMLDivElement | null>(null);
  const svgRef = React.useRef<SVGSVGElement | null>(null);
  const [cam, setCam] = React.useState<{ x: number; y: number; z: number }>({ x: 8, y: 6, z: 1 });
  const panRef = React.useRef<{ active: boolean; startX: number; startY: number }>({
    active: false,
    startX: 0,
    startY: 0,
  });

  const hasSelection = selection !== null;

  const fitGraph = React.useCallback(() => {
    const el = stageRef.current;
    if (!el || graph.nodes.length === 0) return;
    const rect = el.getBoundingClientRect();
    if (rect.width <= 0 || rect.height <= 0) return;
    const availW = hasSelection ? Math.max(320, rect.width - 335) : rect.width;
    const maxX = Math.max(...graph.nodes.map((n) => n.x + n.w)) + 24;
    const maxY = Math.max(...graph.nodes.map((n) => n.y + n.h)) + 44;
    const z = Math.max(0.42, Math.min(1.15, availW / maxX, rect.height / maxY));
    setCam({ x: 8, y: 6, z });
  }, [graph.nodes, hasSelection]);

  React.useEffect(() => {
    fitGraph();
    const el = stageRef.current;
    if (!el || typeof ResizeObserver === 'undefined') return undefined;
    const ro = new ResizeObserver(() => fitGraph());
    ro.observe(el);
    return () => ro.disconnect();
  }, [activeIdx, viewMode, fitGraph]);

  const buildFullUrl = React.useCallback((script: string, extraArgs: Record<string, string>) => {
    const q = new URLSearchParams({ script, start_time: startTime, ...extraArgs });
    if (dsn && (dsn.includes('@') || dsn.includes(':')) && script.startsWith('dx/')) {
      q.set('clickhouse_dsn', dsn);
    }
    return `/live/clusters/${encodeURIComponent(clusterName)}?${q.toString()}`;
  }, [clusterName, startTime, dsn]);

  const openPopup = React.useCallback((
    kind: PreviewKind,
    arg: string,
    title: string,
    fullScript: string,
    fullArgs: Record<string, string>,
    posOverride?: { x: number; y: number },
    nodeUids?: string[],
    nodeFactId?: string,
  ) => {
    setPopups((prev) => {
      const existing = prev.find(
        (p) => p.kind === kind && p.arg === arg && (kind !== 'time' || p.incidentIdx === activeIdx),
      );
      seqRef.current += 1;
      const nextZ = seqRef.current;
      if (existing) {
        return prev.map((p) => (
          p.id === existing.id
            ? { ...p, z: nextZ, nodeUids: nodeUids ?? p.nodeUids, nodeFactId: nodeFactId ?? p.nodeFactId }
            : p
        ));
      }
      const n = prev.length;
      const x = posOverride ? posOverride.x : 24 + (n % 3) * 36 + (n % 2) * 380;
      const y = posOverride ? posOverride.y : 60 + (n % 4) * 70;
      return [
        ...prev,
        {
          id: nextZ,
          kind,
          arg,
          nodeFactId,
          nodeUids,
          title,
          incidentIdx: activeIdx,
          fullScript,
          fullArgs,
          x,
          y,
          z: nextZ,
        },
      ];
    });
  }, [activeIdx]);

  const applyDemoIfRequested = React.useCallback(() => {
    if (demoAppliedRef.current || !activeIncident || graph.nodes.length === 0) return;
    const hashParams = new URLSearchParams((window.location.hash || '').replace(/^#/, ''));
    const searchParams = new URLSearchParams(window.location.search || '');
    const selectFirst = hashParams.get('select') === '1' || searchParams.get('select') === '1';
    const isDemo = hashParams.get('demo') === '1' || searchParams.get('demo') === '1';
    if (!isDemo && !selectFirst) return;
    demoAppliedRef.current = true;
    const targetNode = graph.nodes.find((n) => n.role === 'fact' && n.tone === 'red')
      || graph.nodes.find((n) => n.role === 'fact' && n.badgeCount > 1)
      || graph.nodes.find((n) => n.kind !== 'workload' && n.role !== 'unproven')
      || graph.nodes[0];
    if (!targetNode) return;
    setSelection({ type: 'node', nodeId: targetNode.id });
    if (!isDemo) return;
    const ev = targetNode.events[0];
    if (ev) {
      const targetUids = targetNode.fact?.uniqueId
        ? [targetNode.fact.uniqueId]
        : targetNode.events.map((x) => x.uid).filter(Boolean);
      const canLinkKpiCase = Boolean(ev.podFull && ev.uid);
      openPopup(
        'chk',
        ev.orderId || ev.id,
        `Checks: ${targetNode.label}`,
        canLinkKpiCase ? 'dx/kpi_case' : '',
        canLinkKpiCase ? { pod: ev.podFull, alert_uid: ev.uid } : {},
        { x: 12, y: 310 },
        targetUids,
        targetNode.fact?.id,
      );
      openPopup(
        'time',
        activeIncident.incident,
        `Timeline of ${activeIncident.incident}`,
        '',
        {},
        { x: 460, y: 360 },
      );
      openPopup(
        'tree',
        ev.podFull,
        `Processes of ${shortWorkloadName(ev.pod)}`,
        ev.podFull ? 'dx/process_forest' : '',
        processForestArgsForTarget(ev.podFull),
        { x: 300, y: 18 },
      );
    }
  }, [activeIncident, graph.nodes, openPopup]);

  React.useEffect(() => {
    applyDemoIfRequested();
    window.addEventListener('hashchange', applyDemoIfRequested);
    return () => window.removeEventListener('hashchange', applyDemoIfRequested);
  }, [applyDemoIfRequested]);

  const toggleKind = (k: Exclude<IncidentEntityKind, 'workload'>) => {
    setEnabledKinds((prev) => {
      const next = new Set(prev);
      if (next.has(k)) next.delete(k);
      else next.add(k);
      return next;
    });
  };

  const onSvgWheel = (e: React.WheelEvent<SVGSVGElement>) => {
    e.preventDefault();
    const rect = e.currentTarget.getBoundingClientRect();
    const factor = e.deltaY < 0 ? 1.12 : 0.89;
    setCam((prev) => {
      const nextZ = Math.max(0.3, Math.min(2.5, prev.z * factor));
      const mx = e.clientX - rect.left;
      const my = e.clientY - rect.top;
      return {
        x: mx - ((mx - prev.x) * nextZ) / prev.z,
        y: my - ((my - prev.y) * nextZ) / prev.z,
        z: nextZ,
      };
    });
  };

  const onSvgPointerDown = (e: React.PointerEvent<SVGSVGElement>) => {
    if (e.target !== e.currentTarget) return;
    panRef.current = { active: true, startX: e.clientX - cam.x, startY: e.clientY - cam.y };
    e.currentTarget.setPointerCapture(e.pointerId);
  };

  const onSvgPointerMove = (e: React.PointerEvent<SVGSVGElement>) => {
    if (!panRef.current.active) return;
    setCam((prev) => ({
      ...prev,
      x: e.clientX - panRef.current.startX,
      y: e.clientY - panRef.current.startY,
    }));
  };

  const onSvgPointerUp = () => {
    panRef.current.active = false;
  };

  const selNode: IncidentGraphNode | null = selection?.type === 'node'
    ? (graph.nodeById[selection.nodeId] || null)
    : null;
  const selEdge: IncidentGraphEdge | null = selection?.type === 'edge'
    ? (graph.edges.find((e) => e.id === selection.edgeId) || null)
    : null;

  const renderPopupBody = (p: PreviewPopupItem) => {
    if (p.kind === 'chk') {
      const rows = checksByOrder.get(p.arg);
      if (!rows || rows.length === 0) {
        const orderFacts = (activeIncident?.facts || []).filter((f) => (
          f.orderIds.includes(p.arg)
          || Boolean(p.nodeFactId && f.id === p.nodeFactId)
          || f.id === p.arg
        ));
        if (orderFacts.length === 0) {
          const matchingEvents = (activeIncident?.events || []).filter((ev) => (
            ev.orderId === p.arg
            || ev.id === p.arg
            || (p.nodeUids && p.nodeUids.includes(ev.uid))
          ));
          const evTtps = Array.from(new Set(matchingEvents.flatMap((ev) => ev.ttps)));
          const ttpSummary = evTtps
            .map((code) => ttpCatalog[code]?.label || code)
            .join(', ');
          const evRules = Array.from(new Set(matchingEvents.map((ev) => ev.rule).filter(Boolean))).join(', ');
          const canQueryCase = !isRecordedExample && (
            p.fullScript === 'dx/kpi_case'
            || Boolean(p.fullArgs.pod && p.fullArgs.alert_uid)
          );
          if (!canQueryCase && evTtps.length === 0) {
            return <div style={{ color: '#94a3b8' }}>No check proved a named row fact for this alert.</div>;
          }
          const caseStartTime = widenLookbackForCase(startTime);
          return (
            <div>
              {evTtps.length > 0 && (
                <div style={{ marginBottom: 8, fontSize: 11.5, color: '#e2e8f0' }}>
                  <span style={{ color: '#94a3b8' }}>Suspicions on alert: </span>
                  {ttpSummary}
                  {evRules ? <span style={{ color: '#94a3b8' }}> ({evRules})</span> : null}
                </div>
              )}
              {canQueryCase && (
                <>
                  <div className={classes.sectionHeading} style={{ borderTop: 0, marginTop: 0, paddingTop: 0 }}>
                    Proven check rows (dx/kpi_case)
                  </div>
                  <LiveScriptFallback
                    scriptId='dx/kpi_case'
                    funcName='proven_checks'
                    args={p.fullArgs}
                    startTime={caseStartTime}
                    dsn={dsn}
                    preferredCols={PROVEN_CHECKS_COLS}
                    emptyMessage='No row-level check atoms (see case evidence below).'
                    recordedExample={isRecordedExample}
                    classes={classes}
                  />
                  <div className={classes.sectionHeading}>
                    Case verdict &amp; evidence (dx/kpi_case)
                  </div>
                  <LiveScriptFallback
                    scriptId='dx/kpi_case'
                    funcName='cases'
                    args={p.fullArgs}
                    startTime={caseStartTime}
                    dsn={dsn}
                    preferredCols={CASES_COLS}
                    recordedExample={isRecordedExample}
                    classes={classes}
                  />
                </>
              )}
            </div>
          );
        }
        const uidSet = new Set(p.nodeUids || []);
        const ownedFacts = orderFacts.filter((f) => (
          (p.nodeFactId && f.id === p.nodeFactId)
          || (f.uniqueId && uidSet.has(f.uniqueId))
        ));
        const otherFacts = orderFacts.filter((f) => !ownedFacts.includes(f));
        const renderFactCheckTable = (items: typeof orderFacts) => (
          <table className={classes.table}>
            <thead>
              <tr>
                <th className={classes.th}>Check</th>
                <th className={classes.th}>Proven finding</th>
                <th className={classes.th}>Table</th>
              </tr>
            </thead>
            <tbody>
              {items.map((f) => (
                <tr key={f.id}>
                  <td
                    className={classes.td}
                    style={{ color: f.reported ? '#fca5a5' : '#fde047', fontWeight: 600 }}
                  >
                    {f.checkId}
                  </td>
                  <td className={classes.td}>
                    {f.checkLabel ? `${f.checkLabel} — ${f.what}` : f.what}
                  </td>
                  <td className={classes.td}>{f.witnessTable || '—'}</td>
                </tr>
              ))}
            </tbody>
          </table>
        );
        return (
          <div>
            {ownedFacts.length > 0 && (
              <>
                <div className={classes.sectionHeading} style={{ borderTop: 0, marginTop: 0, paddingTop: 0 }}>
                  Proven by this
                </div>
                {renderFactCheckTable(ownedFacts)}
              </>
            )}
            {otherFacts.length > 0 && (
              <>
                <div
                  className={classes.sectionHeading}
                  style={ownedFacts.length === 0 ? { borderTop: 0, marginTop: 0, paddingTop: 0 } : undefined}
                >
                  Also true of the pod at that time
                </div>
                {renderFactCheckTable(otherFacts)}
              </>
            )}
          </div>
        );
      }
      const { provenByThis, alsoTrueOfPod } = partitionChecksForNode(rows, new Set(p.nodeUids || []));
      const renderChkTable = (items: IncidentCheckItem[]) => (
        <table className={classes.table}>
          <thead>
            <tr>
              <th className={classes.th}>Answer</th>
              <th className={classes.th}>Question to the data</th>
              <th className={classes.th}>Table</th>
            </tr>
          </thead>
          <tbody>
            {items.map((r, idx) => (
              <tr key={`${r.checkId}-${idx}`}>
                <td
                  className={`${classes.td} ${
                    r.answer === 'yes' ? classes.ansYes : r.answer === 'blind' ? classes.ansBlind : ''
                  }`}
                >
                  {r.answer === 'blind' ? 'could not look' : r.answer}
                </td>
                <td className={classes.td}>{r.question}</td>
                <td className={classes.td}>{r.table}</td>
              </tr>
            ))}
          </tbody>
        </table>
      );
      return (
        <div>
          {provenByThis.length > 0 && (
            <>
              <div className={classes.sectionHeading} style={{ borderTop: 0, marginTop: 0, paddingTop: 0 }}>
                Proven by this
              </div>
              {renderChkTable(provenByThis)}
            </>
          )}
          {alsoTrueOfPod.length > 0 && (
            <>
              <div
                className={classes.sectionHeading}
                style={provenByThis.length === 0 ? { borderTop: 0, marginTop: 0, paddingTop: 0 } : undefined}
              >
                Also true of the pod at that time
              </div>
              {renderChkTable(alsoTrueOfPod)}
            </>
          )}
        </div>
      );
    }

    if (p.kind === 'req') {
      const rows = requestsByPod.get(p.arg);
      if (!rows || rows.length === 0) {
        return (
          <LiveScriptFallback
            scriptId={p.fullScript || 'px/http_data'}
            args={p.fullArgs}
            startTime={startTime}
            dsn={dsn}
            recordedExample={isRecordedExample}
            classes={classes}
          />
        );
      }
      return (
        <table className={classes.table}>
          <thead>
            <tr>
              {['Protocol', 'Request', 'From', 'Status', 'Times'].map((h) => (
                <th key={h} className={classes.th}>{h}</th>
              ))}
            </tr>
          </thead>
          <tbody>
            {rows.map((r, idx) => (
              <tr key={idx}>
                {r.map((cell, cIdx) => (
                  <td key={cIdx} className={classes.td}>{String(cell)}</td>
                ))}
              </tr>
            ))}
          </tbody>
        </table>
      );
    }

    if (p.kind === 'tree') {
      const pairs = processesByPod.get(p.arg);
      if (!pairs || pairs.length === 0) {
        return (
          <LiveScriptFallback
            scriptId={p.fullScript || 'dx/process_forest'}
            args={p.fullArgs}
            startTime={startTime}
            dsn={dsn}
            recordedExample={isRecordedExample}
            classes={classes}
          />
        );
      }
      const kids: Record<string, Array<[string, number]>> = {};
      const childrenSet = new Set(pairs.map((x) => x[1]));
      for (const [parent, child, count] of pairs) {
        if (parent !== child) {
          if (!kids[parent]) kids[parent] = [];
          kids[parent].push([child, count]);
        }
      }
      const treeLines: Array<{ name: string; depth: number; count: number; y: number }> = [];
      const seen = new Set<string>();
      let y = 16;
      const walk = (name: string, depth: number, count: number) => {
        treeLines.push({ name, depth, count, y });
        y += 20;
        if (seen.has(name) || depth > 7) return;
        seen.add(name);
        for (const [child, cnt] of kids[name] || []) {
          walk(child, depth + 1, cnt);
        }
      };
      const roots = Array.from(new Set(pairs.map((x) => x[0]))).filter((a) => !childrenSet.has(a));
      if (roots.length === 0 && pairs.length > 0) roots.push(pairs[0][0]);
      for (const r of roots) walk(r, 0, 1);

      return (
        <svg width={400} height={y + 6}>
          <g>
            {treeLines.map((ln, idx) => (
              <React.Fragment key={`${ln.name}-${idx}`}>
                {ln.depth > 0 && (
                  <path
                    d={`M${-8 + ln.depth * 26} ${ln.y - 16}V${ln.y - 4}H${4 + ln.depth * 26}`}
                    fill='none'
                    stroke='#475569'
                  />
                )}
                <text x={8 + ln.depth * 26} y={ln.y} fill='#f1f5f9' fontSize={12}>
                  {ln.name}{ln.count > 1 ? ` ×${ln.count}` : ''}
                </text>
              </React.Fragment>
            ))}
          </g>
        </svg>
      );
    }

    if (p.kind === 'pod') {
      return (
        <LiveScriptFallback
          scriptId={p.fullScript || 'px/pod'}
          args={p.fullArgs}
          startTime={startTime}
          dsn={dsn}
          recordedExample={isRecordedExample}
          classes={classes}
        />
      );
    }

    const targetInc = incidents[p.incidentIdx] || activeIncident;
    if (!targetInc) return null;
    const W = 400;
    const coveredOrderIds = new Set(targetInc.events.map((ev) => ev.orderId).filter(Boolean));
    interface TimelinePoint {
      id: string;
      relSec: number;
      epochSec: number;
      ttps: string[];
      reported: boolean;
      verdict: string;
      pod: string;
      podFull: string;
      what: string;
      uid: string;
      orderId: string;
      factId?: string;
      link: IncidentEvent['link'];
    }
    const timelinePoints: TimelinePoint[] = targetInc.events.map((ev) => ({
      id: ev.id,
      relSec: ev.relSec,
      epochSec: ev.epochSec,
      ttps: ev.ttps,
      reported: ev.reported,
      verdict: ev.verdict,
      pod: ev.pod,
      podFull: ev.podFull,
      what: ev.what,
      uid: ev.uid,
      orderId: ev.orderId,
      link: ev.link,
    }));
    for (const f of targetInc.facts) {
      if (f.orderIds.some((oid) => coveredOrderIds.has(oid))) continue;
      timelinePoints.push({
        id: f.id,
        relSec: f.relSec,
        epochSec: f.epochSec,
        ttps: f.ttps,
        reported: f.reported,
        verdict: f.verdict,
        pod: f.pod,
        podFull: f.podFull,
        what: f.what,
        uid: f.uniqueId,
        orderId: f.orderIds[0] || '',
        factId: f.id,
        link: f.link,
      });
    }
    const axisMinRel = timelinePoints.length > 0
      ? Math.min(...timelinePoints.map((pt) => pt.relSec))
      : 0;
    const axisMaxRel = timelinePoints.length > 0
      ? Math.max(...timelinePoints.map((pt) => pt.relSec))
      : Math.max(1, targetInc.maxEpochSec - targetInc.minEpochSec);
    const axisSpan = Math.max(1, axisMaxRel - axisMinRel);
    const xAt = (relSec: number) => 96 + ((relSec - axisMinRel) / axisSpan) * (W - 108);
    const activePhases = phaseOrder.filter((ph, rk) => (
      targetInc.phaseRanks.length > 0 ? targetInc.phaseRanks.includes(rk) : targetInc.phases.includes(ph)
    ));
    const redOrderSet = new Set(
      targetInc.facts.filter((f) => f.reported).flatMap((f) => f.orderIds),
    );
    const missingCount = targetInc.alertCountSummary > targetInc.events.length;
    return (
      <div>
        {missingCount && (
          <div style={{ color: '#94a3b8', fontSize: 11, marginBottom: 6 }}>
            Loaded {targetInc.events.length} of {targetInc.alertCountSummary} alerts in {startTime}{' '}
            (widen start_time for earlier activity)
          </div>
        )}
        <svg width={W} height={28 + Math.max(1, activePhases.length) * 26}>
          {activePhases.map((ph, idx) => {
            const rowY = 18 + idx * 26;
            const phasePoints = timelinePoints.filter((pt) => pt.ttps.some((t) => ttpCatalog[t]?.phase === ph));
            return (
              <g key={ph}>
                <text x={0} y={rowY + 4} fill='#94a3b8' fontSize={10.5}>
                  {cutStr(ph, 16)}
                </text>
                <line x1={96} x2={W - 8} y1={rowY} y2={rowY} stroke='#262e3a' />
                {phasePoints.length === 0 && (
                  <text x={102} y={rowY - 4} fill='#64748b' fontSize={9.5}>
                    {`(earlier than ${startTime})`}
                  </text>
                )}
                {phasePoints.map((pt) => {
                  const isRedDot = pt.reported || (pt.orderId !== '' && redOrderSet.has(pt.orderId));
                  const dotColor = isRedDot ? '#ef4444' : (pt.verdict === 'gap' ? '#f97316' : '#eab308');
                  const canLinkCase = Boolean(pt.podFull && pt.uid);
                  return (
                    <circle
                      key={pt.id}
                      cx={xAt(pt.relSec)}
                      cy={rowY}
                      r={4.5}
                      fill={dotColor}
                      stroke='#161b23'
                      style={{ cursor: 'pointer' }}
                      onClick={() => openPopup(
                        'chk',
                        pt.orderId || pt.id,
                        `Checks: ${pt.what}`,
                        canLinkCase ? 'dx/kpi_case' : '',
                        canLinkCase ? { pod: pt.podFull, alert_uid: pt.uid } : {},
                        undefined,
                        pt.uid ? [pt.uid] : undefined,
                        pt.factId,
                      )}
                    >
                      <title>
                        {`${formatEventTimeDetail(pt.epochSec, pt.relSec)} ${pt.pod}: ${pt.what} `
                          + `(link: ${formatCausalLinkLabel(pt.link)})`}
                      </title>
                    </circle>
                  );
                })}
              </g>
            );
          })}
          {[0, 0.5, 1].map((frac) => {
            const tickRel = axisMinRel + frac * axisSpan;
            return (
              <text
                key={frac}
                x={xAt(tickRel)}
                y={20 + Math.max(1, activePhases.length) * 26}
                fill='#94a3b8'
                fontSize={10.5}
                textAnchor={frac === 1 ? 'end' : frac === 0.5 ? 'middle' : 'start'}
              >
                {tickRel === 0 ? '+0s' : `+${formatHumanDuration(tickRel)}`}
              </text>
            );
          })}
        </svg>
      </div>
    );
  };

  if (!activeIncident) {
    return (
      <div className={classes.root} style={{ alignItems: 'center', justifyContent: 'center' }}>
        No incidents in selected window.
      </div>
    );
  }

  const formatCausalSetOff = (link: IncidentEvent['link'], reqSummary: string, caller: string): string => {
    if (link === 'none' || (!reqSummary && !caller)) {
      return formatCausalLinkLabel(link);
    }
    const alreadyHasCaller = Boolean(caller && reqSummary.includes(`from ${caller}`));
    const base = caller && !alreadyHasCaller
      ? `${reqSummary || 'request'} from ${caller}`
      : reqSummary;
    return `${base} (${formatCausalLinkLabel(link)})`;
  };

  const renderInspector = () => {
    if (!selNode && !selEdge) return null;
    const isNode = Boolean(selNode);
    const evList: IncidentEvent[] = isNode ? selNode.events : selEdge.events;
    const firstEv = evList[0];
    const podFull = isNode
      ? (selNode.kind === 'workload' ? selNode.podFull : (selNode.fact?.podFull || firstEv?.podFull || selNode.podFull))
      : (firstEv?.podFull || '');
    const podShort = shortWorkloadName(
      isNode
        ? (selNode.kind === 'workload' ? selNode.label : (selNode.fact?.pod || firstEv?.pod || selNode.pod))
        : (firstEv?.pod || ''),
    );

    const titleText = isNode
      ? selNode.label
      : `${shortWorkloadName(graph.nodeById[selEdge.src]?.label || selEdge.src)} → `
        + `${shortWorkloadName(graph.nodeById[selEdge.dst]?.label || selEdge.dst)}`;

    const phasesFromCodes = (codes: string[]): string[] => Array.from(
      new Set(codes.map((c) => ttpCatalog[c]?.phase).filter((p): p is string => Boolean(p))),
    );

    const kvPairs: Array<[string, string]> = [];
    if (isNode && selNode.kind === 'workload') {
      const podFacts = activeIncident.facts.filter((f) => f.pod === selNode.pod);
      const podUnproven = activeIncident.unprovenByPod[selNode.pod] || [];
      const podPhases = phasesFromCodes([
        ...podFacts.flatMap((f) => f.ttps),
        ...selNode.events.flatMap((ev) => ev.ttps),
      ]);
      kvPairs.push(['Pod', selNode.podFull || selNode.label]);
      kvPairs.push(['Span', formatIncidentSpan(activeIncident.minEpochSec, activeIncident.maxEpochSec)]);
      if (selNode.reported) {
        kvPairs.push(['Status', 'reported']);
      }
      if (podPhases.length > 0) {
        kvPairs.push(['Phases', podPhases.join(', ')]);
      }
      if (podFacts.length > 0) {
        kvPairs.push(['Proven facts', String(podFacts.length)]);
      }
      kvPairs.push(['Alerts', String(podAlertCount(activeIncident, selNode.pod, selNode.events.length))]);
      if (podUnproven.length > 0) {
        kvPairs.push(['Without proof', String(podUnproven.length)]);
      }
    } else if (isNode && selNode.role === 'fact' && selNode.fact) {
      const f = selNode.fact;
      const kindLabel = INCIDENT_TOGGLE_KINDS.find((k) => k.kind === selNode.kind)?.label || selNode.kind;
      const checkDesc = f.checkLabel
        ? `${f.checkLabel} (${f.checkId})`
        : f.witnessTable
          ? `${f.checkId} (${f.witnessTable})`
          : f.checkId;
      const siblingFacts = relatedFactsForFact(f, activeIncident.facts);
      const formatSuspList = (codes: string[]) => codes
        .map((c) => {
          const meta = ttpCatalog[c];
          return meta && meta.label && meta.label !== c ? meta.label : c;
        })
        .join(', ');
      const factPhases = phasesFromCodes(f.ttps);

      kvPairs.push(['Kind', kindLabel]);
      kvPairs.push(['Pod', podFull || podShort]);
      kvPairs.push(['Time', formatEventTimeDetail(f.epochSec, f.relSec)]);
      kvPairs.push(['Status', TONE_STATUS_LABELS[f.tone] || 'proven / suspicious']);
      if (factPhases.length > 0) {
        kvPairs.push(['Phases', factPhases.join(', ')]);
      }
      kvPairs.push(['Alerts', String(f.alertCount)]);
      kvPairs.push(['Proven by this', `${checkDesc} — ${f.what}`]);
      if (f.ttps.length > 0) {
        kvPairs.push(['Suspicions', formatSuspList(f.ttps)]);
      }
      if (siblingFacts.length > 0) {
        kvPairs.push([
          'Also true of the pod at that time',
          siblingFacts.map((sf) => `${sf.checkLabel || sf.checkId}: ${sf.what}`).join(' · '),
        ]);
      }
      kvPairs.push(['Set off by', formatCausalSetOff(f.link, f.reqSummary, f.caller)]);
      kvPairs.push(['Link', formatCausalLinkLabel(f.link)]);
      if (selNode.off && f.fromIncident) {
        kvPairs.push(['Belongs to', f.fromIncident]);
      }
    } else if (isNode && selNode.role === 'unproven') {
      const provenEvs = selNode.events.filter((ev) => ev.ttps.length > 0 || ev.reported);
      const hasProven = provenEvs.length > 0;
      const evTtpLabels = Array.from(new Set(provenEvs.flatMap((ev) => ev.ttps)))
        .map((c) => ttpCatalog[c]?.label || c);
      kvPairs.push(['Pod', podFull || podShort]);
      const unprovenStatus = hasProven
        ? (selNode.reported ? 'reported' : 'proven / suspicious')
        : 'alerts without proof';
      kvPairs.push(['Status', unprovenStatus]);
      if (evTtpLabels.length > 0) {
        kvPairs.push(['Suspicions', evTtpLabels.join(', ')]);
      }
      kvPairs.push(['Alerts', String(selNode.events.length)]);
      kvPairs.push([
        'Proven by this',
        hasProven
          ? 'case suspicion (click Why? Inspect checks for dx/kpi_case)'
          : 'none (no named row fact)',
      ]);
    } else if (isNode && firstEv) {
      const kindLabel = INCIDENT_TOGGLE_KINDS.find((k) => k.kind === selNode.kind)?.label || selNode.kind;
      const nodeUidSet = new Set(selNode.events.map((ev) => ev.uid).filter(Boolean));
      const allOrderChecks = Array.from(new Set(selNode.events.map((ev) => ev.orderId)))
        .flatMap((oid) => checksByOrder.get(oid) || []);
      const { provenByThis } = partitionChecksForNode(allOrderChecks, nodeUidSet);
      const provenTtpCodes = Array.from(new Set(selNode.events.flatMap((ev) => ev.provenTtps)));
      const allTtpCodes = Array.from(new Set(selNode.events.flatMap((ev) => ev.ttps)));
      const alertPhases = phasesFromCodes(allTtpCodes);
      const formatTtpList = (codes: string[]) => codes
        .map((t) => {
          const meta = ttpCatalog[t];
          if (!meta || !meta.label || meta.label === t) return t;
          return meta.mitre ? `${meta.label} (${meta.mitre})` : meta.label;
        })
        .join(', ');

      kvPairs.push(['Kind', kindLabel]);
      kvPairs.push(['Pod', podFull || podShort]);
      kvPairs.push(['Time', formatEventTimeDetail(firstEv.epochSec, firstEv.relSec)]);
      const statusText = TONE_STATUS_LABELS[selNode.tone] || 'alerts without proof';
      kvPairs.push(['Status', statusText]);
      if (alertPhases.length > 0) {
        kvPairs.push(['Phases', alertPhases.join(', ')]);
      }
      if (provenTtpCodes.length > 0) {
        kvPairs.push(['Proven by this', formatTtpList(provenTtpCodes)]);
      } else if (provenByThis.length > 0) {
        kvPairs.push(['Proven by this', `${provenByThis.filter((c) => c.answer === 'yes').length} checks on this row`]);
      }
      const otherTtps = allTtpCodes.filter((t) => !provenTtpCodes.includes(t));
      if (otherTtps.length > 0) {
        kvPairs.push(['Also true of the pod at that time', formatTtpList(otherTtps)]);
      }
      kvPairs.push(['Set off by', formatCausalSetOff(firstEv.link, firstEv.reqSummary, firstEv.caller)]);
      kvPairs.push(['Link', formatCausalLinkLabel(firstEv.link)]);
      if (selNode.off && firstEv.fromIncident) {
        kvPairs.push(['Belongs to', firstEv.fromIncident]);
      }
    } else if (selEdge) {
      kvPairs.push(['Requests', selEdge.requests.slice(0, 6).join(' | ') || `${selEdge.requestCount} recorded`]);
      kvPairs.push(['Link', formatCausalLinkLabel(selEdge.link)]);
      kvPairs.push(['Led to', `${selEdge.events.length} alerts`]);
    }

    const hasLoadedProcs = Boolean(podFull && processesByPod.has(podFull));
    const hasLoadedReqs = Boolean(podFull && requestsByPod.has(podFull));

    return (
      <div className={classes.inspector}>
        <div className={classes.inspHeader}>
          <strong className={classes.inspTitle}>{titleText}</strong>
          <button
            type='button'
            className={classes.closeBtn}
            aria-label='Close'
            onClick={() => setSelection(null)}
          >
            ×
          </button>
        </div>

        <div className={classes.kv}>
          {kvPairs.map(([k, v]) => (
            <React.Fragment key={k}>
              <span className={classes.kvKey}>{k}</span>
              <span className={classes.kvVal}>{v}</span>
            </React.Fragment>
          ))}
        </div>

        <div>
          <button
            type='button'
            className={classes.previewBtn}
            onClick={() => openPopup(
              'time',
              activeIncident.incident,
              `Timeline of ${activeIncident.incident}`,
              '',
              {},
            )}
          >
            Timeline
          </button>
          {(hasLoadedProcs || Boolean(podFull)) && (
            <button
              type='button'
              className={classes.previewBtn}
              onClick={() => openPopup(
                'tree',
                podFull,
                `Processes of ${podShort}`,
                podFull ? 'dx/process_forest' : '',
                processForestArgsForTarget(podFull),
              )}
            >
              Processes
            </button>
          )}
          {(hasLoadedReqs || Boolean(podFull)) && (
            <button
              type='button'
              className={classes.previewBtn}
              onClick={() => openPopup(
                'req',
                podFull,
                `Requests to ${podShort}`,
                podFull && podFull.includes('/') ? 'px/http_data' : '',
                podFull && podFull.includes('/') ? { destination_filter: podFull } : {},
              )}
            >
              Requests
            </button>
          )}
          {podFull && podFull.includes('/') && (
            <button
              type='button'
              className={classes.previewBtn}
              onClick={() => openPopup(
                'pod',
                podFull,
                `Pod ${podFull}`,
                'px/pod',
                { pod: podFull },
              )}
            >
              px/pod
            </button>
          )}
        </div>

        {evList.length > 0 && (
          <div className={classes.sectionHeading}>
            Alerts ({evList.length}, newest first)
          </div>
        )}
        {evList.slice(0, 20).map((ev) => {
          const chkList = checksByOrder.get(ev.orderId) || [];
          const factHits = activeIncident.facts.filter((f) => f.orderIds.includes(ev.orderId));
          const yesCount = chkList.length > 0 ? chkList.filter((c) => c.answer === 'yes').length : factHits.length;
          const canLinkKpi = Boolean(ev.podFull && ev.uid);
          return (
            <div key={ev.id} className={classes.evRow}>
              <div>
                {formatEventTimeDetail(ev.epochSec, ev.relSec)} {ev.rule}{'  '}
                {cutStr(cleanAlertCaption(ev.text, ev.rule), 140)}
              </div>
              {ev.orderId && (
                <button
                  type='button'
                  className={classes.whyBtn}
                  onClick={() => openPopup(
                    'chk',
                    ev.orderId,
                    `Checks: ${ev.what}`,
                    canLinkKpi ? 'dx/kpi_case' : '',
                    canLinkKpi ? { pod: ev.podFull, alert_uid: ev.uid } : {},
                    undefined,
                    isNode && selNode.fact?.uniqueId
                      ? [selNode.fact.uniqueId]
                      : [ev.uid],
                    isNode ? selNode.fact?.id : undefined,
                  )}
                >
                  {yesCount > 0 ? `Why? ${yesCount} proven fact${yesCount !== 1 ? 's' : ''}` : 'Why? Inspect checks'}
                </button>
              )}
            </div>
          );
        })}
        {evList.length > 20 && (
          <div className={classes.evRow}>{evList.length - 20} more</div>
        )}
      </div>
    );
  };

  const nonWorkloadNodes = graph.nodes.filter((n) => n.kind !== 'workload');

  return (
    <div className={classes.root}>
      <div className={classes.bar}>
        <span className={classes.grp}>
          <div className={classes.modeSwitch} role='group' aria-label='Node view mode'>
            <button
              type='button'
              aria-pressed={viewMode === 'proven'}
              className={`${classes.modeBtn} ${viewMode === 'proven' ? classes.modeBtnActive : ''}`}
              onClick={() => {
                setViewMode('proven');
                setSelection(null);
              }}
            >
              Proven
            </button>
            <button
              type='button'
              aria-pressed={viewMode === 'alerts'}
              className={`${classes.modeBtn} ${viewMode === 'alerts' ? classes.modeBtnActive : ''}`}
              onClick={() => {
                setViewMode('alerts');
                setSelection(null);
              }}
            >
              Alerts
            </button>
          </div>
        </span>

        <span className={classes.grp}>
          {INCIDENT_TOGGLE_KINDS.map(({ kind, label }) => {
            const on = enabledKinds.has(kind);
            return (
              <button
                key={kind}
                type='button'
                aria-pressed={on}
                className={`${classes.chip} ${on ? classes.chipActive : ''}`}
                onClick={() => toggleKind(kind)}
              >
                <span className={classes.dot} style={{ backgroundColor: INCIDENT_KIND_COLORS[kind] }} />
                {label}
              </button>
            );
          })}
        </span>

        <span className={classes.grp}>
          <button
            type='button'
            aria-pressed={showOther}
            className={`${classes.chip} ${showOther ? classes.chipActive : ''}`}
            onClick={() => setShowOther((v) => !v)}
          >
            Other incidents on these pods
          </button>
        </span>

        <span
          className={classes.grp}
          title={`Fixed start ${startTime}; drag slider to adjust end time (double-click to reset)`}
        >
          <span style={{ color: '#94a3b8' }}>Start {startTime} →</span>
          <label htmlFor='incident-time-slider' style={{ color: '#cbd5e1' }}>End</label>
          <input
            id='incident-time-slider'
            type='range'
            min={0}
            max={1000}
            value={endPermille}
            className={classes.rangeInput}
            aria-valuetext={formatEndTimeReadout(cutoffEpochSec, windowBounds)}
            onChange={(e) => setEndPermille(Number(e.target.value))}
            onDoubleClick={() => setEndPermille(1000)}
          />
          <output style={{ color: '#cbd5e1', minWidth: 112 }}>
            {formatEndTimeReadout(cutoffEpochSec, windowBounds)}
          </output>
          {endPermille < 1000 && (
            <button type='button' className={classes.chip} onClick={() => setEndPermille(1000)}>
              Now
            </button>
          )}
        </span>

        <button type='button' className={classes.chip} onClick={fitGraph}>
          Fit
        </button>

        <span className={classes.stats}>
          {incidents.length} incidents · {nonWorkloadNodes.length}{' '}
          {viewMode === 'proven' ? 'proven nodes' : 'alert nodes'} · {activeIncident.alertCountSummary} alerts
          {isTruncated ? ' · capped at 2,000 rows (narrow window or select incident)' : ''}
        </span>
      </div>

      <div className={classes.main}>
        <nav className={classes.list} aria-label='Incidents'>
          <div className={classes.listHeaderRow}>
            <h2 className={classes.listHeading}>
              {sortMode === 'newest'
                ? 'What belongs together, newest first'
                : 'What belongs together, most phases first'}
            </h2>
            <button
              type='button'
              aria-pressed={sortMode === 'phases'}
              className={`${classes.chip} ${sortMode === 'phases' ? classes.chipActive : ''}`}
              onClick={() => setSortMode((m) => (m === 'newest' ? 'phases' : 'newest'))}
            >
              Most phases first
            </button>
          </div>
          {incidents.map((inc, idx) => {
            const active = idx === activeIdx;
            const afterEndTime = endPermille < 1000
              && inc.minEpochSec > 0
              && inc.minEpochSec > cutoffEpochSec + 1e-6;
            return (
              <button
                key={inc.incident}
                type='button'
                aria-pressed={active}
                className={`${classes.incBtn} ${active ? classes.incBtnActive : ''}`}
                style={afterEndTime ? { opacity: 0.5 } : undefined}
                onClick={() => {
                  setActiveIncidentKey(inc.incident);
                  setSelection(null);
                  const hasDetail = inc.facts.length > 0 || inc.events.length > 0;
                  const needsFetch = !hasDetail || (!isRecordedExample && incidentsRows.length > 0);
                  if (needsFetch && routeCtx?.clusterName && routeCtx?.scriptId && argIncident !== inc.incident) {
                    pushLiveRoute(
                      routeCtx.clusterName,
                      routeCtx.scriptId,
                      { ...routeCtx.args, incident: inc.incident },
                      routeCtx.embedState,
                    );
                  }
                }}
              >
                <b className={classes.incTitle} title={inc.incident}>{inc.incident}</b>
                <span className={classes.incSub}>
                  {inc.factCountSummary > 0 ? `${inc.factCountSummary} proven · ` : ''}
                  {inc.alertCountSummary} alert{inc.alertCountSummary !== 1 ? 's' : ''}
                  {' · '}{inc.podCountSummary} pod{inc.podCountSummary !== 1 ? 's' : ''}
                  {' · '}{formatIncidentSpan(inc.minEpochSec, inc.maxEpochSec)}
                  {afterEndTime ? ' · after end time' : ''}
                </span>
                {phaseOrder.length > 0 && inc.phases.length > 0 && (
                  <div className={classes.phaseBar} title={`Phases: ${inc.phases.join(' · ')}`}>
                    {phaseOrder.map((ph, rk) => {
                      const lit = inc.phaseRanks.length > 0
                        ? inc.phaseRanks.includes(rk)
                        : inc.phases.includes(ph);
                      const isRed = lit && inc.redPhaseRanks.includes(rk);
                      const pipTitle = lit
                        ? `${ph}${isRed ? ' (reported)' : ' (proven / suspicious)'}`
                        : ph;
                      return (
                        <i
                          key={`${ph}-${rk}`}
                          title={pipTitle}
                          className={`${classes.phasePip} ${
                            isRed ? classes.phasePipRed : (lit ? classes.phasePipOn : '')
                          }`}
                        />
                      );
                    })}
                  </div>
                )}
              </button>
            );
          })}
        </nav>

        <div className={classes.stage} ref={stageRef}>
          <svg
            ref={svgRef}
            className={classes.svg}
            onWheel={onSvgWheel}
            onPointerDown={onSvgPointerDown}
            onPointerMove={onSvgPointerMove}
            onPointerUp={onSvgPointerUp}
          >
            <g transform={`translate(${cam.x} ${cam.y}) scale(${cam.z})`}>
              {graph.edges.map((e) => {
                const a = graph.nodeById[e.src];
                const b = graph.nodeById[e.dst];
                if (!a || !b) return null;
                const back = b.x < a.x;
                const x1 = back ? a.x + a.w / 2 : a.x + a.w;
                const y1 = back ? a.y + 38 : a.y + 19;
                const x2 = back ? b.x + b.w / 2 : b.x;
                const y2 = back ? b.y + 38 : b.y + 19;
                const mx = (x1 + x2) / 2;
                const my = (y1 + y2) / 2;
                const pathD = e.cause && a.x === b.x
                  ? `M${x1} ${y1}C${x1 + 60} ${y1} ${x1 + 60} ${y2} ${b.x + b.w} ${y2}`
                  : back
                    ? `M${x1} ${y1}C${x1} ${y1 + 60} ${x2} ${y2 + 60} ${x2} ${y2}`
                    : `M${x1} ${y1}C${mx} ${y1} ${mx} ${y2} ${x2} ${y2}`;

                let stroke = '#eab308';
                let dash: string | undefined;
                if (e.off) {
                  stroke = '#38bdf8';
                  dash = '6 5';
                } else if (e.cause) {
                  if (e.link === 'one') {
                    stroke = '#94a3b8';
                  } else if (e.link === 'several' || e.link === 'before') {
                    stroke = '#94a3b8';
                    dash = '6 4';
                  } else {
                    stroke = '#64748b';
                    dash = '2 4';
                  }
                } else if (e.tone === 'red') {
                  stroke = '#ef4444';
                } else if (e.tone === 'gap') {
                  stroke = '#f97316';
                  dash = '6 3';
                } else if (e.tone === 'grey' || b.role === 'unproven') {
                  stroke = '#64748b';
                  dash = b.role === 'unproven' ? '4 4' : undefined;
                }

                const isSelected = selEdge?.id === e.id;
                const reqLabel = `${e.requestCount} ${e.requestCount === 1 ? 'request' : 'requests'}`;
                const tipText = e.cause
                  ? `${a.label} → ${b.label}: ${reqLabel} · link: ${formatCausalLinkLabel(e.link)}`
                  : `${a.label} → ${b.label} · link: ${formatCausalLinkLabel(e.link)}`;

                return (
                  <g
                    key={e.id}
                    style={{ cursor: 'pointer', opacity: e.off ? 0.45 : 1 }}
                    onClick={() => setSelection({ type: 'edge', edgeId: e.id })}
                  >
                    <title>{tipText}</title>
                    <path
                      d={pathD}
                      fill='none'
                      stroke={isSelected ? '#38bdf8' : stroke}
                      strokeWidth={isSelected ? 2.4 : 1.5}
                      strokeDasharray={dash}
                    />
                    <path d={pathD} fill='none' stroke='transparent' strokeWidth={14} />
                    {e.cause && (
                      <>
                        <rect
                          x={mx - 40}
                          y={my - 9}
                          width={80}
                          height={18}
                          rx={9}
                          fill='#0e1217'
                          stroke={isSelected ? '#38bdf8' : '#303a49'}
                        />
                        <text
                          x={mx}
                          y={my + 4}
                          textAnchor='middle'
                          fill='#f8fafc'
                          fontSize={10.5}
                          fontWeight={600}
                        >
                          {reqLabel}
                        </text>
                      </>
                    )}
                  </g>
                );
              })}

              {graph.nodes.map((n) => {
                const isSel = selNode?.id === n.id;
                const isUnproven = n.role === 'unproven';
                const borderCol = isSel
                  ? '#38bdf8'
                  : n.off
                    ? '#475569'
                    : (TONE_BORDER_COLORS[n.tone] || '#64748b');
                const borderW = isSel ? 2.4 : (!n.off && n.tone !== 'grey' ? 1.7 : 1.2);
                const borderDash = !isSel && (isUnproven || n.tone === 'gap')
                  ? (isUnproven ? '5 3' : '6 3')
                  : undefined;
                const showPodReported = n.kind === 'workload' && n.reported;
                const showBadge = n.kind !== 'workload' && n.badgeCount > 0;
                const maxPrimaryChars = n.kind === 'workload'
                  ? (showPodReported ? 20 : 27)
                  : (showBadge ? 35 : 41);
                const dotColor = n.kind === 'workload'
                  ? (n.reported ? '#ef4444' : '#94a3b8')
                  : (n.tone === 'red' ? '#ef4444' : INCIDENT_KIND_COLORS[n.kind]);
                const rawDisplayLabel = n.kind === 'workload' ? shortWorkloadName(n.label) : n.label;
                let primaryLabel = cutStr(rawDisplayLabel, maxPrimaryChars);
                if (n.kind === 'file' && rawDisplayLabel.length > maxPrimaryChars) {
                  primaryLabel = `…${rawDisplayLabel.slice(-(maxPrimaryChars - 1))}`;
                } else if (n.kind === 'name' && rawDisplayLabel.length > maxPrimaryChars) {
                  primaryLabel = `${rawDisplayLabel.slice(0, 13)}…${rawDisplayLabel.slice(-(maxPrimaryChars - 14))}`;
                }

                const firstEv = n.events[0];
                let subText = '';
                const podTotalAlerts = n.kind === 'workload'
                  ? podAlertCount(activeIncident, n.pod, n.events.length)
                  : n.events.length;
                if (n.kind === 'workload') {
                  subText = `${n.id === graph.rootPodId
                    ? `start of the incident · ${podTotalAlerts} alerts`
                    : `${podTotalAlerts} alerts`}${
                    n.moreCount > 0 ? ` · ${n.moreCount} more` : ''
                  }`;
                } else if (n.role === 'fact' && n.fact) {
                  const f = n.fact;
                  const fDesc = n.off
                    ? `other incident: ${f.fromIncident || ''}`
                    : f.checkLabel
                      ? `${f.checkId} · ${f.checkLabel}`
                      : `${f.checkId}${f.witnessTable ? ` · ${f.witnessTable}` : ''}`;
                  subText = `${formatNodeTimeCompact(f.epochSec, f.relSec)}  ${cutStr(fDesc, 44)}`;
                } else if (n.role === 'unproven') {
                  const rules = Array.from(new Set(n.events.map((ev) => ev.rule).filter(Boolean))).join(', ');
                  subText = rules ? `rules: ${cutStr(rules, 40)}` : 'pod alerts with no row proof';
                } else {
                  const distinctCaptions = Array.from(
                    new Set(n.events.map((ev) => cleanAlertCaption(ev.text, ev.rule)).filter(Boolean)),
                  );
                  const nodeCaption = n.off
                    ? `other incident: ${firstEv?.fromIncident || ''}`
                    : distinctCaptions.join(' · ');
                  subText = `${formatNodeTimeCompact(firstEv?.epochSec ?? 0, firstEv?.relSec ?? 0)}${
                    n.events.length > 1 ? ` ×${n.events.length}` : ''
                  }  ${cutStr(nodeCaption, 42)}`;
                }

                const nodeTooltip = n.kind === 'workload'
                  ? `${n.podFull || n.label} (${podTotalAlerts} alerts)`
                  : n.role === 'fact' && n.fact
                    ? `${n.label}\ncheck: ${n.fact.checkId} (${n.fact.witnessTable || 'row'})\n`
                      + `alerts: ${n.badgeCount} · link: ${formatCausalLinkLabel(n.fact.link)}`
                    : `${n.label}\nlink: ${formatCausalLinkLabel(firstEv?.link ?? 'missing')}`;

                const badgeStr = String(n.badgeCount);
                const badgeW = Math.max(20, 10 + badgeStr.length * 6.5);

                return (
                  <g
                    key={n.id}
                    transform={`translate(${n.x} ${n.y})`}
                    role='button'
                    tabIndex={0}
                    aria-label={n.label}
                    style={{ cursor: 'pointer', opacity: n.off ? 0.45 : 1 }}
                    onClick={() => setSelection({ type: 'node', nodeId: n.id })}
                    onKeyDown={(ke) => {
                      if (ke.key === 'Enter') setSelection({ type: 'node', nodeId: n.id });
                    }}
                  >
                    <title>{nodeTooltip}</title>
                    <rect
                      width={n.w}
                      height={38}
                      rx={7}
                      fill={isSel ? '#243041' : (isUnproven ? '#161b23' : '#1b222c')}
                      stroke={borderCol}
                      strokeWidth={borderW}
                      strokeDasharray={borderDash}
                    />
                    <circle cx={14} cy={14} r={4} fill={dotColor} />
                    <text x={25} y={17} fill='#f1f5f9' fontSize={12}>
                      {primaryLabel}
                    </text>
                    {showPodReported && (
                      <>
                        <rect
                          x={n.w - 60}
                          y={5}
                          width={53}
                          height={16}
                          rx={8}
                          fill='#7f1d1d'
                          stroke='#ef4444'
                        />
                        <text
                          x={n.w - 33.5}
                          y={16}
                          textAnchor='middle'
                          fill='#fecaca'
                          fontSize={9.5}
                          fontWeight={700}
                        >
                          reported
                        </text>
                      </>
                    )}
                    {showBadge && (
                      <>
                        <rect
                          x={n.w - badgeW - 7}
                          y={5}
                          width={badgeW}
                          height={16}
                          rx={8}
                          fill='#0e1217'
                          stroke='#334155'
                        />
                        <text
                          x={n.w - badgeW / 2 - 7}
                          y={16}
                          textAnchor='middle'
                          fill='#cbd5e1'
                          fontSize={10}
                          fontWeight={600}
                        >
                          {badgeStr}
                        </text>
                      </>
                    )}
                    <text x={25} y={31} fill='#94a3b8' fontSize={10.5}>
                      {subText}
                    </text>
                  </g>
                );
              })}
            </g>
          </svg>

          {graph.nodes.length === 0
            && endPermille < 1000
            && (activeIncident.facts.length > 0 || activeIncident.events.length > 0) && (
            <div
              style={{
                position: 'absolute',
                inset: 0,
                display: 'flex',
                flexDirection: 'column',
                alignItems: 'center',
                justifyContent: 'center',
                gap: 8,
                color: '#cbd5e1',
                pointerEvents: 'none',
              }}
            >
              <div>
                No events in <strong>{activeIncident.incident}</strong> before{' '}
                {formatEndTimeReadout(cutoffEpochSec, windowBounds)}.
              </div>
              {activeIncident.minEpochSec > 0 && (
                <div style={{ color: '#94a3b8', fontSize: 12 }}>
                  First event at {formatUtcTimestamp(activeIncident.minEpochSec, true, false)}
                </div>
              )}
              <button
                type='button'
                className={classes.chip}
                style={{ pointerEvents: 'auto' }}
                onClick={() => setEndPermille(1000)}
              >
                Reset End to now
              </button>
            </div>
          )}

          <div className={classes.legend}>
            <span style={{ color: '#ef4444', fontWeight: 600 }}>● red: reported</span>
            <span style={{ color: '#eab308', fontWeight: 600 }}>● yellow: proven / suspicious</span>
            <span style={{ color: '#f97316', fontWeight: 600 }}>● orange (dashed): gap (blind check)</span>
            <span style={{ color: '#94a3b8', fontWeight: 600 }}>● grey: alerts without proof, pods, requests</span>
            <span style={{ color: '#475569' }}>|</span>
            <span style={{ color: '#94a3b8' }}>— request (one)</span>
            <span style={{ color: '#94a3b8' }}>-- request (several / before)</span>
            <span style={{ color: '#64748b' }}>·· link not recorded</span>
          </div>

          {renderInspector()}

          <div>
            {popups.map((p) => {
              const fullHref = buildFullUrl(p.fullScript, p.fullArgs);
              return (
                <div
                  key={p.id}
                  role='dialog'
                  aria-label={p.title}
                  className={classes.popup}
                  style={{ left: p.x, top: p.y, zIndex: 20 + p.z }}
                  onPointerDown={() => {
                    seqRef.current += 1;
                    const nextZ = seqRef.current;
                    setPopups((prev) => prev.map((item) => (item.id === p.id ? { ...item, z: nextZ } : item)));
                  }}
                >
                  <div
                    className={classes.popupBar}
                    onPointerDown={(pe) => {
                      if ((pe.target as HTMLElement).closest('button,a')) return;
                      const offsetX = pe.clientX - p.x;
                      const offsetY = pe.clientY - p.y;
                      const barEl = pe.currentTarget;
                      barEl.setPointerCapture(pe.pointerId);
                      const onMove = (me: PointerEvent) => {
                        const nx = Math.max(0, me.clientX - offsetX);
                        const ny = Math.max(0, me.clientY - offsetY);
                        setPopups((prev) => prev.map((item) => (
                          item.id === p.id ? { ...item, x: nx, y: ny } : item
                        )));
                      };
                      const onUp = () => {
                        barEl.removeEventListener('pointermove', onMove);
                        barEl.removeEventListener('pointerup', onUp);
                      };
                      barEl.addEventListener('pointermove', onMove);
                      barEl.addEventListener('pointerup', onUp);
                    }}
                  >
                    <b className={classes.popupTitle} title={p.title}>{p.title}</b>
                    {p.fullScript && (
                      <Link
                        to={fullHref}
                        className={classes.popupFullLink}
                        title='Opens the full view for this item'
                      >
                        {p.fullScript} ↗
                      </Link>
                    )}
                    <button
                      type='button'
                      className={classes.closeBtn}
                      aria-label='Close'
                      onClick={() => setPopups((prev) => prev.filter((item) => item.id !== p.id))}
                    >
                      ×
                    </button>
                  </div>
                  <div className={classes.popupBody}>
                    {renderPopupBody(p)}
                  </div>
                </div>
              );
            })}
          </div>
        </div>
      </div>
    </div>
  );
});
IncidentTopologyView.displayName = 'IncidentTopologyView';
