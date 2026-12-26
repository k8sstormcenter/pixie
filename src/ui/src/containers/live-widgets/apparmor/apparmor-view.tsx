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

import { VizierTable } from 'app/api';
import { ResultsContext } from 'app/context/results-context';
import { dataFromProto } from 'app/utils/result-data-utils';

import {
  AppArmorAttachedMode,
  AppArmorContainerRecord,
  buildAppArmorCatalog,
  buildAppArmorSwitchPlan,
  formatObservationDuration,
} from './apparmor-model';

const useStyles = makeStyles(() => createStyles({
  root: {
    position: 'relative',
    display: 'flex',
    flexDirection: 'column',
    width: '100%',
    height: '100%',
    minHeight: 540,
    backgroundColor: '#12161c',
    color: '#e2e8f0',
    overflow: 'hidden',
    fontFamily: 'Roboto, system-ui, sans-serif',
    fontSize: 12.5,
    lineHeight: 1.45,
  },
  devBanner: {
    display: 'flex',
    alignItems: 'center',
    justifyContent: 'space-between',
    gap: 10,
    padding: '5px 14px',
    backgroundColor: '#1e293b',
    borderBottom: '1px solid #38bdf8',
    color: '#bae6fd',
    fontSize: 11.5,
  },
  noticeBanner: {
    display: 'flex',
    flexWrap: 'wrap',
    alignItems: 'center',
    justifyContent: 'space-between',
    gap: 10,
    padding: '8px 14px',
    backgroundColor: '#1c222d',
    borderBottom: '1px solid #334155',
    color: '#cbd5e1',
    fontSize: 12,
  },
  noticeStrong: {
    color: '#f8fafc',
    fontWeight: 600,
  },
  bar: {
    display: 'flex',
    flexWrap: 'wrap',
    gap: 8,
    alignItems: 'center',
    padding: '8px 14px',
    backgroundColor: '#181d25',
    borderBottom: '1px solid #262e3a',
    fontSize: 12,
  },
  chip: {
    display: 'inline-flex',
    alignItems: 'center',
    gap: 5,
    padding: '3px 10px',
    borderRadius: 12,
    border: '1px solid #303a49',
    backgroundColor: '#1e2530',
    color: '#cbd5e1',
    cursor: 'pointer',
    fontSize: 11.5,
    fontWeight: 500,
    fontFamily: 'Roboto, system-ui, sans-serif',
  },
  chipActive: {
    backgroundColor: '#253142',
    borderColor: '#7dd3fc',
    color: '#ffffff',
  },
  searchInput: {
    backgroundColor: '#12161c',
    border: '1px solid #303a49',
    borderRadius: 6,
    color: '#e2e8f0',
    padding: '4px 9px',
    fontSize: 12,
    minWidth: 200,
  },
  stats: {
    marginLeft: 'auto',
    color: '#94a3b8',
    fontSize: 11.5,
  },
  split: {
    flex: 1,
    display: 'grid',
    gridTemplateColumns: 'minmax(0, 1.68fr) minmax(390px, 1fr)',
    minHeight: 0,
  },
  tablePane: {
    overflow: 'auto',
    borderRight: '1px solid #262e3a',
  },
  detailPane: {
    display: 'flex',
    flexDirection: 'column',
    minHeight: 0,
    backgroundColor: '#151a22',
  },
  table: {
    width: '100%',
    borderCollapse: 'collapse',
    fontSize: 12,
  },
  th: {
    position: 'sticky',
    top: 0,
    backgroundColor: '#181d25',
    color: '#94a3b8',
    textAlign: 'left',
    fontWeight: 600,
    padding: '7px 8px',
    borderBottom: '1px solid #262e3a',
    whiteSpace: 'nowrap',
    zIndex: 1,
  },
  tr: {
    cursor: 'pointer',
    borderBottom: '1px solid #1e2530',
    '&:hover': {
      backgroundColor: '#1b222d',
    },
  },
  trSelected: {
    backgroundColor: '#1f2937',
  },
  td: {
    padding: '7px 8px',
    verticalAlign: 'top',
  },
  badge: {
    display: 'inline-block',
    padding: '2px 7px',
    borderRadius: 4,
    fontSize: 11,
    fontWeight: 600,
    border: '1px solid transparent',
    whiteSpace: 'nowrap',
  },
  modeComplain: {
    backgroundColor: '#1e293b',
    borderColor: '#38bdf8',
    color: '#7dd3fc',
  },
  modeEnforce: {
    backgroundColor: '#2e2214',
    borderColor: '#f59e0b',
    color: '#fcd34d',
  },
  modeUnattached: {
    backgroundColor: '#1e242d',
    borderColor: '#475569',
    color: '#94a3b8',
  },
  driftBadge: {
    display: 'inline-block',
    marginTop: 4,
    padding: '1px 6px',
    borderRadius: 4,
    backgroundColor: '#2d2138',
    border: '1px solid #a78bfa',
    color: '#ddd6fe',
    fontSize: 10.5,
  },
  statusAllowed: {
    backgroundColor: '#2b2212',
    borderColor: '#f59e0b',
    color: '#fcd34d',
  },
  statusAudit: {
    backgroundColor: '#1e293b',
    borderColor: '#60a5fa',
    color: '#bfdbfe',
  },
  statusDenied: {
    backgroundColor: '#35191d',
    borderColor: '#ef4444',
    color: '#fca5a5',
  },
  statusUnknown: {
    backgroundColor: '#1e242d',
    borderColor: '#64748b',
    color: '#cbd5e1',
  },
  actionBtnBlock: {
    padding: '4px 10px',
    borderRadius: 5,
    border: '1px solid #f59e0b',
    backgroundColor: '#291f12',
    color: '#fde68a',
    fontWeight: 600,
    fontSize: 11.5,
    cursor: 'pointer',
  },
  actionBtnStop: {
    padding: '4px 10px',
    borderRadius: 5,
    border: '1px solid #38bdf8',
    backgroundColor: '#172536',
    color: '#bae6fd',
    fontWeight: 600,
    fontSize: 11.5,
    cursor: 'pointer',
  },
  actionBtnDisabled: {
    padding: '4px 8px',
    borderRadius: 5,
    border: '1px solid #334155',
    backgroundColor: '#191f28',
    color: '#64748b',
    fontSize: 11,
    cursor: 'not-allowed',
  },
  detailHeader: {
    padding: '10px 14px',
    borderBottom: '1px solid #262e3a',
    backgroundColor: '#181d25',
  },
  tabs: {
    display: 'flex',
    gap: 6,
    padding: '7px 14px',
    borderBottom: '1px solid #262e3a',
    backgroundColor: '#161b23',
  },
  detailBody: {
    flex: 1,
    overflowY: 'auto',
    padding: '10px 14px',
  },
  noteSection: {
    marginBottom: 12,
    padding: '8px 10px',
    borderRadius: 6,
    backgroundColor: '#1a202b',
    border: '1px solid #2a3444',
  },
  noteHeading: {
    margin: '0 0 6px 0',
    fontSize: 12,
    fontWeight: 700,
    color: '#f1f5f9',
  },
  noteItem: {
    margin: '3px 0',
    color: '#cbd5e1',
    fontSize: 11.5,
  },
  backdrop: {
    position: 'absolute',
    inset: 0,
    backgroundColor: 'rgba(9, 12, 16, 0.78)',
    display: 'flex',
    alignItems: 'center',
    justifyContent: 'center',
    padding: 18,
    zIndex: 20,
  },
  modal: {
    width: '100%',
    maxWidth: 670,
    maxHeight: '92%',
    overflowY: 'auto',
    backgroundColor: '#171c24',
    border: '1px solid #475569',
    borderRadius: 8,
    padding: '16px 18px',
    boxShadow: '0 18px 48px rgba(0, 0, 0, 0.65)',
  },
  codeBox: {
    margin: '6px 0 0 0',
    padding: '8px 10px',
    borderRadius: 5,
    backgroundColor: '#0e1217',
    border: '1px solid #2a3444',
    color: '#bae6fd',
    fontFamily: 'ui-monospace, SFMono-Regular, Menlo, monospace',
    fontSize: 11,
    whiteSpace: 'pre-wrap',
    wordBreak: 'break-all',
  },
}), { name: 'AppArmorView' });

function readTableRows(tables: Map<string, VizierTable> | undefined, name: string): Array<Record<string, any>> {
  if (!tables) return [];
  const tbl = tables.get(name);
  if (!tbl) return [];
  if (Array.isArray(tbl.rows) && tbl.rows.length > 0) return tbl.rows;
  if (tbl.relation && Array.isArray(tbl.batches) && tbl.batches.length > 0) {
    return dataFromProto(tbl.relation, tbl.batches);
  }
  return [];
}

export interface AppArmorViewProps {
  data: Array<Record<string, any>>;
  propagatedArgs?: Record<string, any>;
  noteRowsOverride?: Array<Record<string, any>>;
  eventRowsOverride?: Array<Record<string, any>>;
  devPreviewLabel?: string;
  initialDetailTab?: 'events' | 'deltas';
  initialModalTargetKey?: string;
  initialModalMode?: 'Enforce' | 'Complain';
  onOperatorSwitch?: (
    rec: AppArmorContainerRecord,
    targetMode: 'Enforce' | 'Complain',
  ) => Promise<string | void> | string | void;
}

export const AppArmorView: React.FC<AppArmorViewProps> = React.memo(({
  data,
  noteRowsOverride,
  eventRowsOverride,
  devPreviewLabel,
  initialDetailTab,
  initialModalTargetKey,
  initialModalMode,
  onOperatorSwitch,
}) => {
  const classes = useStyles();
  const resultsCtx = React.useContext(ResultsContext);

  const noteRows = React.useMemo(
    () => noteRowsOverride ?? readTableRows(resultsCtx?.tables, 'g_notes'),
    [noteRowsOverride, resultsCtx?.tables],
  );
  const eventRows = React.useMemo(
    () => eventRowsOverride ?? readTableRows(resultsCtx?.tables, 'g_events'),
    [eventRowsOverride, resultsCtx?.tables],
  );

  const records = React.useMemo(
    () => buildAppArmorCatalog(data || [], noteRows, eventRows),
    [data, noteRows, eventRows],
  );

  const [modeFilter, setModeFilter] = React.useState<'ALL' | AppArmorAttachedMode>('ALL');
  const [query, setQuery] = React.useState<string>('');
  const [selectedKey, setSelectedKey] = React.useState<string>('');
  const [detailTab, setDetailTab] = React.useState<'events' | 'deltas'>(initialDetailTab || 'events');
  const [modalState, setModalState] = React.useState<{
    key: string;
    targetMode: 'Enforce' | 'Complain';
  } | null>(() => (
    initialModalTargetKey && initialModalMode
      ? { key: initialModalTargetKey, targetMode: initialModalMode }
      : null
  ));
  const [ackChecked, setAckChecked] = React.useState<boolean>(false);
  const [showGitopsCli, setShowGitopsCli] = React.useState<boolean>(false);
  const [submitting, setSubmitting] = React.useState<boolean>(false);
  const [submitError, setSubmitError] = React.useState<string>('');
  const [appliedToast, setAppliedToast] = React.useState<string>('');
  const hasOperatorChannel = typeof onOperatorSwitch === 'function';

  const filtered = React.useMemo(() => {
    const q = query.trim().toLowerCase();
    return records.filter((r) => {
      if (modeFilter !== 'ALL' && r.attachedMode !== modeFilter) return false;
      if (!q) return true;
      return `${r.namespace}/${r.workloadName}/${r.container} ${r.sourceProfile} ${r.attachedProfile}`
        .toLowerCase()
        .includes(q);
    });
  }, [records, modeFilter, query]);

  const activeRec: AppArmorContainerRecord | null = React.useMemo(() => {
    if (filtered.length === 0) return null;
    return filtered.find((r) => r.key === selectedKey) || filtered[0];
  }, [filtered, selectedKey]);

  const modalRec = React.useMemo(
    () => (modalState ? records.find((r) => r.key === modalState.key) || null : null),
    [modalState, records],
  );

  const modalPlan = React.useMemo(
    () => (modalRec && modalState ? buildAppArmorSwitchPlan(modalRec, modalState.targetMode) : null),
    [modalRec, modalState],
  );

  const totalBound = records.filter((r) => r.isUserAuthoredBound).length;
  const totalEnforcing = records.filter((r) => r.attachedMode === 'Enforce').length;
  const totalRatelimit = records.reduce((acc, r) => Math.max(acc, r.ratelimitSuppressed), 0);

  const renderModeBadge = (mode: AppArmorAttachedMode) => {
    const cls = mode === 'Enforce'
      ? classes.modeEnforce
      : mode === 'Complain'
        ? classes.modeComplain
        : classes.modeUnattached;
    const label = mode === 'Enforce'
      ? 'Enforce (blocking)'
      : mode === 'Complain'
        ? 'Complain (logging)'
        : 'Unattached';
    return <span className={`${classes.badge} ${cls}`}>{label}</span>;
  };

  return (
    <div className={classes.root}>
      {devPreviewLabel && (
        <div className={classes.devBanner} role='status'>
          <span><strong>DEVELOPMENT PREVIEW</strong> — {devPreviewLabel}</span>
          <span>Kubernetes Security Profiles Operator (SPO)</span>
        </div>
      )}

      <div className={classes.noticeBanner}>
        <span>
          <span className={classes.noticeStrong}>Observation scope:</span>{' '}
          Telemetry reflects observed executions only; unexercised code paths can still be denied in Enforce mode.{' '}
          <span className={classes.noticeStrong}>You can try blocking in a non-production environment.</span>
        </span>
        {appliedToast && (
          <span style={{ color: '#7dd3fc', fontWeight: 600 }}>{appliedToast}</span>
        )}
      </div>

      <div className={classes.bar}>
        {(['ALL', 'Complain', 'Enforce', 'Unattached'] as const).map((m) => (
          <button
            key={m}
            type='button'
            className={`${classes.chip} ${modeFilter === m ? classes.chipActive : ''}`}
            onClick={() => setModeFilter(m)}
          >
            {m === 'ALL' ? 'All containers' : m}
          </button>
        ))}

        <input
          type='search'
          placeholder='Filter namespace / workload / SBoB…'
          value={query}
          onChange={(e) => setQuery(e.target.value)}
          className={classes.searchInput}
        />

        <span className={classes.stats}>
          {records.length} containers · {totalBound} bound SBoBs · {totalEnforcing} enforcing
          {totalRatelimit > 0 ? ` · ${totalRatelimit} kernel audit callbacks suppressed` : ''}
        </span>
      </div>

      <div className={classes.split}>
        <div className={classes.tablePane}>
          <table className={classes.table}>
            <thead>
              <tr>
                <th className={classes.th}>Workload / Container</th>
                <th className={classes.th}>SBoB Source</th>
                <th className={classes.th}>Mode &amp; Profile</th>
                <th className={classes.th}>SPO Nodes</th>
                <th className={classes.th}>Observed Telemetry</th>
                <th className={classes.th}>Policy Deltas</th>
                <th className={classes.th}>Switch</th>
              </tr>
            </thead>
            <tbody>
              {filtered.map((rec) => {
                const isSel = activeRec?.key === rec.key;
                return (
                  <tr
                    key={rec.key}
                    className={`${classes.tr} ${isSel ? classes.trSelected : ''}`}
                    onClick={() => setSelectedKey(rec.key)}
                  >
                    <td className={classes.td}>
                      <div style={{ fontWeight: 700, color: '#f8fafc' }}>
                        {rec.namespace}/{rec.workloadName}
                      </div>
                      <div style={{ color: '#94a3b8', fontSize: 11 }}>
                        {rec.workloadKind} · container: {rec.container} · replicas={rec.replicas}{' '}
                        ({rec.workloadStrategy})
                      </div>
                    </td>
                    <td className={classes.td}>
                      <div style={{ color: '#e2e8f0' }}>{rec.sourceProfile || '—'}</div>
                      <div style={{ color: '#94a3b8', fontSize: 11 }}>
                        {rec.isUserAuthoredBound ? 'bound SBoB (managed-by=user)' : 'learned shadow (not bound)'}
                      </div>
                    </td>
                    <td className={classes.td}>
                      {renderModeBadge(rec.attachedMode)}
                      <div style={{ color: '#94a3b8', fontSize: 11, marginTop: 3 }}>
                        {rec.attachedProfile || 'RuntimeDefault'}
                      </div>
                      {rec.newerProfileAvailable && (
                        <div className={classes.driftBadge}>
                          Newer SBoB staged ({rec.latestSpecChecksum.slice(0, 8)} vs{' '}
                          {rec.attachedSpecChecksum.slice(0, 8)}) — pods not auto-restarted
                        </div>
                      )}
                    </td>
                    <td className={classes.td}>
                      <div>
                        {rec.spoStatus || '—'} ({rec.enforceInstalledNodes}/{rec.nodesTotal} nodes)
                      </div>
                      <div style={{ color: '#94a3b8', fontSize: 11 }}>
                        pods attached: {rec.podsAttached}/{rec.podsTotal} · SPO {rec.spoVersion || 'unknown'}
                      </div>
                      {rec.nodeErrorMessage && (
                        <div style={{ color: '#fca5a5', fontSize: 11 }}>{rec.nodeErrorMessage}</div>
                      )}
                    </td>
                    <td className={classes.td}>
                      <div>
                        <span style={{ color: rec.allowedEvents > 0 ? '#fcd34d' : '#cbd5e1', fontWeight: 600 }}>
                          {rec.allowedEvents} ALLOWED
                        </span>
                        {' · '}
                        <span>{rec.auditEvents} AUDIT</span>
                        {' · '}
                        <span style={{ color: rec.deniedEvents > 0 ? '#fca5a5' : '#cbd5e1', fontWeight: 600 }}>
                          {rec.deniedEvents} DENIED
                        </span>
                      </div>
                      <div style={{ color: '#94a3b8', fontSize: 11 }}>
                        observed {formatObservationDuration(rec.observationSeconds)} · starts={rec.startsUnderProfile}
                        {' · '}restarts={rec.restartsUnderProfile} · log nodes {rec.nodesLogReporting}/{rec.nodesTotal}
                      </div>
                    </td>
                    <td className={classes.td}>
                      <div style={{ fontSize: 11.5 }}>
                        {rec.allowedBeyondCount} beyond SBoB · {rec.notExpressedCount} unexpressed
                      </div>
                      <div style={{ color: '#94a3b8', fontSize: 11 }}>
                        {rec.enforceDifferencesCount} Enforce-only rule set(s)
                      </div>
                    </td>
                    <td
                      className={classes.td}
                      style={{ whiteSpace: 'nowrap' }}
                      onClick={(e) => e.stopPropagation()}
                    >
                      {!rec.isUserAuthoredBound ? (
                        <button type='button' disabled className={classes.actionBtnDisabled}>
                          Bind SBoB first
                        </button>
                      ) : rec.attachedMode === 'Enforce' ? (
                        <button
                          type='button'
                          className={classes.actionBtnStop}
                          onClick={() => {
                            setAckChecked(false);
                            setSubmitError('');
                            setShowGitopsCli(!hasOperatorChannel);
                            setModalState({ key: rec.key, targetMode: 'Complain' });
                          }}
                        >
                          Stop blocking…
                        </button>
                      ) : (
                        <button
                          type='button'
                          className={classes.actionBtnBlock}
                          onClick={() => {
                            setAckChecked(false);
                            setSubmitError('');
                            setShowGitopsCli(!hasOperatorChannel);
                            setModalState({ key: rec.key, targetMode: 'Enforce' });
                          }}
                        >
                          Block…
                        </button>
                      )}
                    </td>
                  </tr>
                );
              })}
            </tbody>
          </table>
        </div>

        <div className={classes.detailPane}>
          {activeRec ? (
            <>
              <div className={classes.detailHeader}>
                <div style={{ fontWeight: 700, fontSize: 13.5, color: '#f8fafc' }}>
                  {activeRec.namespace}/{activeRec.workloadName} ({activeRec.container})
                </div>
                <div style={{ color: '#94a3b8', fontSize: 11.5, marginTop: 2 }}>
                  Complain CR: <code>{activeRec.complainProfile || '—'}</code> · Enforce CR:{' '}
                  <code>{activeRec.enforceProfile || '—'}</code>
                </div>
              </div>

              <div className={classes.tabs}>
                <button
                  type='button'
                  className={`${classes.chip} ${detailTab === 'events' ? classes.chipActive : ''}`}
                  onClick={() => setDetailTab('events')}
                >
                  Kernel AppArmor Events ({activeRec.events.length})
                </button>
                <button
                  type='button'
                  className={`${classes.chip} ${detailTab === 'deltas' ? classes.chipActive : ''}`}
                  onClick={() => setDetailTab('deltas')}
                >
                  SBoB ↔ SPO Policy Deltas (
                  {activeRec.allowedBeyondCount + activeRec.notExpressedCount + activeRec.enforceDifferencesCount}
                  )
                </button>
              </div>

              <div className={classes.detailBody}>
                {detailTab === 'events' ? (
                  <>
                    <div style={{ color: '#94a3b8', fontSize: 11.5, marginBottom: 8 }}>
                      Raw kernel <code>apparmor=</code> statuses are shown without folding:{' '}
                      <code>ALLOWED</code> in Complain mode means the operation lacked an allow rule (and would be{' '}
                      <code>DENIED</code> in Enforce mode).
                    </div>
                    <table className={classes.table}>
                      <thead>
                        <tr>
                          <th className={classes.th}>Raw Status</th>
                          <th className={classes.th}>Op / Comm</th>
                          <th className={classes.th}>Target &amp; Mask</th>
                          <th className={classes.th}>Count</th>
                        </tr>
                      </thead>
                      <tbody>
                        {activeRec.events.slice(0, 18).map((ev) => {
                          const sCls = ev.status === 'DENIED'
                            ? classes.statusDenied
                            : ev.status === 'AUDIT'
                              ? classes.statusAudit
                              : ev.status === 'ALLOWED'
                                ? classes.statusAllowed
                                : classes.statusUnknown;
                          return (
                            <tr key={ev.key} className={classes.tr}>
                              <td className={classes.td}>
                                <span className={`${classes.badge} ${sCls}`}>{ev.status}</span>
                                <div style={{ color: '#94a3b8', fontSize: 10.5, marginTop: 2 }}>
                                  in {ev.modeAtObservation}
                                </div>
                              </td>
                              <td className={classes.td}>
                                <div style={{ fontWeight: 600 }}>{ev.operation}</div>
                                <div style={{ color: '#94a3b8', fontSize: 11 }}>
                                  comm={ev.comm}{ev.hatChild ? ` (hat: ${ev.hatChild})` : ''}
                                </div>
                              </td>
                              <td className={classes.td}>
                                <div style={{ wordBreak: 'break-all' }}>{ev.target}</div>
                                <div style={{ color: '#94a3b8', fontSize: 11 }}>
                                  req={ev.requestedMask || '—'} denied={ev.deniedMask || '—'} · last {ev.lastSeen}
                                </div>
                              </td>
                              <td className={classes.td} style={{ fontWeight: 700 }}>
                                {ev.count}
                              </td>
                            </tr>
                          );
                        })}
                      </tbody>
                    </table>
                  </>
                ) : (
                  <>
                    <div className={classes.noteSection}>
                      <h4 className={classes.noteHeading}>
                        Allowed beyond SBoB ({activeRec.allowedBeyondNotes.length})
                      </h4>
                      {activeRec.allowedBeyondNotes.map((n) => (
                        <div key={n} className={classes.noteItem}>• {n}</div>
                      ))}
                    </div>

                    <div className={classes.noteSection}>
                      <h4 className={classes.noteHeading}>
                        Different in Enforce mode ({activeRec.enforceDifferencesNotes.length})
                      </h4>
                      {activeRec.enforceDifferencesNotes.map((n) => (
                        <div key={n} className={classes.noteItem}>• {n}</div>
                      ))}
                    </div>

                    <div className={classes.noteSection}>
                      <h4 className={classes.noteHeading}>
                        Not expressed in SPO AppArmor ({activeRec.notExpressedNotes.length})
                      </h4>
                      {activeRec.notExpressedNotes.slice(0, 14).map((n) => (
                        <div key={n} className={classes.noteItem}>• {n}</div>
                      ))}
                      {activeRec.notExpressedNotes.length > 14 && (
                        <div style={{ color: '#94a3b8', fontSize: 11, marginTop: 4 }}>
                          + {activeRec.notExpressedNotes.length - 14} additional path-overlap entries from
                          {' '}bobctl convert
                        </div>
                      )}
                    </div>
                  </>
                )}
              </div>
            </>
          ) : (
            <div style={{ padding: 20, color: '#94a3b8' }}>No containers match the current filter.</div>
          )}
        </div>
      </div>

      {modalRec && modalPlan && (
        <div className={classes.backdrop} role='dialog' aria-modal='true'>
          <div className={classes.modal}>
            <div style={{ display: 'flex', justifyContent: 'space-between', alignItems: 'flex-start' }}>
              <div>
                <div style={{ fontSize: 15, fontWeight: 700, color: '#f8fafc' }}>
                  {modalPlan.targetMode === 'Enforce'
                    ? `Switch ${modalRec.namespace}/${modalRec.workloadName} `
                      + `(${modalRec.container}) to Enforce (blocking)`
                    : `Stop blocking ${modalRec.namespace}/${modalRec.workloadName} `
                      + `(${modalRec.container}) → Complain`}
                </div>
                <div style={{ color: '#94a3b8', fontSize: 12, marginTop: 2 }}>
                  In-cluster operator action (Option 4A) · Target SPO profile: <code>{modalPlan.targetProfile}</code>
                </div>
              </div>
              <button
                type='button'
                className={classes.chip}
                onClick={() => setModalState(null)}
              >
                Cancel
              </button>
            </div>

            <div className={classes.noteSection} style={{ marginTop: 12 }}>
              <h4 className={classes.noteHeading}>Factual pre-switch summary (not a guarantee)</h4>
              <div className={classes.noteItem}>
                • SPO node installation:{' '}
                <strong>{modalRec.enforceInstalledNodes}/{modalRec.nodesTotal}</strong> nodes{' '}
                <code>{modalRec.spoStatus}</code> (SPO {modalRec.spoVersion || 'unknown'})
              </div>
              <div className={classes.noteItem}>
                • Observed telemetry over {formatObservationDuration(modalRec.observationSeconds)}:{' '}
                <strong>{modalRec.allowedEvents} ALLOWED</strong> (complain violations that Enforce will deny),{' '}
                <strong>{modalRec.auditEvents} AUDIT</strong>, <strong>{modalRec.deniedEvents} DENIED</strong>,{' '}
                starts={modalRec.startsUnderProfile}, restarts={modalRec.restartsUnderProfile}
              </div>
              <div className={classes.noteItem}>
                • Policy translation deltas: <strong>{modalRec.allowedBeyondCount}</strong> allowed beyond SBoB,{' '}
                <strong>{modalRec.notExpressedCount}</strong> SBoB entries not expressed in SPO AppArmor,{' '}
                <strong>{modalRec.enforceDifferencesCount}</strong> Enforce-only rule difference(s)
              </div>
              {modalPlan.rolloutNotices.map((rn) => (
                <div key={rn} className={classes.noteItem} style={{ color: '#fde68a' }}>
                  • {rn}
                </div>
              ))}
              {!modalPlan.canExecuteOperatorSwitch && (
                <div className={classes.noteItem} style={{ color: '#fca5a5', fontWeight: 600 }}>
                  • Blocked: {modalPlan.blockReason}
                </div>
              )}
              {!hasOperatorChannel && (
                <div className={classes.noteItem} style={{ color: '#94a3b8' }}>
                  • In-cluster operator mutation channel is not connected in this preview; inspect the declarative{' '}
                  <code>AppArmorAttachment</code> CR below.
                </div>
              )}
              {submitError && (
                <div className={classes.noteItem} style={{ color: '#fca5a5', fontWeight: 600 }}>
                  • Operator submission failed: {submitError}
                </div>
              )}
            </div>

            {modalPlan.targetMode === 'Enforce' && (
              <label
                style={{
                  display: 'flex',
                  gap: 9,
                  alignItems: 'flex-start',
                  padding: '9px 11px',
                  borderRadius: 6,
                  backgroundColor: '#241c14',
                  border: '1px solid #f59e0b',
                  cursor: 'pointer',
                  fontSize: 12,
                  color: '#fef3c7',
                }}
              >
                <input
                  type='checkbox'
                  checked={ackChecked}
                  onChange={(e) => setAckChecked(e.target.checked)}
                  style={{ marginTop: 3 }}
                />
                <span>
                  I understand that zero or low complain-mode events do not guarantee unexercised code paths will
                  succeed, that switching to Enforce triggers a pod rollout, and that I assume responsibility for
                  testing in a non-production environment first (no liability / no warranty).
                </span>
              </label>
            )}

            <div style={{ marginTop: 12 }}>
              <button
                type='button'
                className={classes.chip}
                onClick={() => setShowGitopsCli((v) => !v)}
              >
                {showGitopsCli
                  ? 'Hide declarative CR & GitOps CLI fallback'
                  : 'Show declarative CR & GitOps CLI fallback'}
              </button>
              {showGitopsCli && (
                <>
                  <pre className={classes.codeBox}>{modalPlan.operatorManifestYaml}</pre>
                  <pre className={classes.codeBox}>{modalPlan.gitopsPatchCommand}</pre>
                </>
              )}
            </div>

            <div style={{ display: 'flex', justifyContent: 'flex-end', gap: 10, marginTop: 14 }}>
              <button
                type='button'
                className={classes.chip}
                onClick={() => setModalState(null)}
              >
                Close
              </button>
              <button
                type='button'
                disabled={
                  !hasOperatorChannel
                  || submitting
                  || !modalPlan.canExecuteOperatorSwitch
                  || (modalPlan.targetMode === 'Enforce' && !ackChecked)
                }
                className={
                  (!hasOperatorChannel
                    || submitting
                    || !modalPlan.canExecuteOperatorSwitch
                    || (modalPlan.targetMode === 'Enforce' && !ackChecked))
                    ? classes.actionBtnDisabled
                    : (modalPlan.targetMode === 'Enforce' ? classes.actionBtnBlock : classes.actionBtnStop)
                }
                onClick={async () => {
                  if (!onOperatorSwitch) return;
                  setSubmitting(true);
                  setSubmitError('');
                  try {
                    const msg = await onOperatorSwitch(modalRec, modalPlan.targetMode);
                    setAppliedToast(
                      msg || (
                        `Submitted AppArmorAttachment → ${modalPlan.targetMode} `
                        + `(${modalPlan.targetProfile}) to in-cluster operator`
                      ),
                    );
                    setModalState(null);
                  } catch (err: any) {
                    setSubmitError(err?.message ? String(err.message) : 'operator request failed');
                  } finally {
                    setSubmitting(false);
                  }
                }}
              >
                {!hasOperatorChannel
                  ? 'Operator channel not connected (preview only)'
                  : submitting
                    ? 'Submitting to Operator…'
                    : modalPlan.targetMode === 'Enforce'
                      ? 'Switch to Enforce (via Operator)'
                      : 'Revert to Complain (via Operator)'}
              </button>
            </div>
          </div>
        </div>
      )}
    </div>
  );
});

AppArmorView.displayName = 'AppArmorView';
