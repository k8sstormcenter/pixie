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
  AppArmorRawStatus,
  buildAppArmorCatalog,
  buildAppArmorSwitchPlan,
  formatObservationDuration,
} from './apparmor-model';

const MODE_DOT_COLORS: Record<AppArmorAttachedMode, string> = {
  Complain: '#38bdf8',
  Enforce: '#eab308',
  Unattached: '#64748b',
};

const STATUS_DOT_COLORS: Record<AppArmorRawStatus, string> = {
  ALLOWED: '#eab308',
  AUDIT: '#38bdf8',
  DENIED: '#ef4444',
  UNKNOWN: '#64748b',
};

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
    fontSize: 12.5,
    lineHeight: 1.4,
  },
  sampleBar: {
    display: 'flex',
    alignItems: 'center',
    justifyContent: 'space-between',
    padding: '4px 12px',
    backgroundColor: '#181d25',
    borderBottom: '1px solid #262e3a',
    color: '#94a3b8',
    fontSize: 11,
  },
  toolbar: {
    display: 'flex',
    flexWrap: 'wrap',
    gap: 6,
    alignItems: 'center',
    padding: '8px 12px',
    backgroundColor: '#181d25',
    borderBottom: '1px solid #262e3a',
    fontSize: 12,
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
    fontWeight: 500,
    fontFamily: 'Roboto, system-ui, sans-serif',
    '&:hover': {
      color: '#e2e8f0',
    },
  },
  modeBtnActive: {
    backgroundColor: '#253142',
    color: '#ffffff',
  },
  search: {
    backgroundColor: '#12161c',
    color: '#e2e8f0',
    border: '1px solid #303a49',
    borderRadius: 6,
    padding: '3px 8px',
    fontSize: 11.5,
    width: 190,
    outline: 'none',
    '&:focus': {
      borderColor: '#38bdf8',
    },
  },
  stats: {
    marginLeft: 'auto',
    color: '#94a3b8',
    fontSize: 11.5,
  },
  main: {
    flex: 1,
    display: 'grid',
    gridTemplateColumns: 'minmax(0, 1.45fr) 410px',
    minHeight: 0,
  },
  tableWrap: {
    overflow: 'auto',
    borderRight: '1px solid #262e3a',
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
    fontWeight: 500,
    fontSize: 11.5,
    padding: '7px 10px',
    borderBottom: '1px solid #262e3a',
    whiteSpace: 'nowrap',
    zIndex: 1,
  },
  tr: {
    cursor: 'pointer',
    borderBottom: '1px solid #1c232e',
    '&:hover': {
      backgroundColor: '#181e27',
    },
  },
  trActive: {
    backgroundColor: '#1e2633',
  },
  td: {
    padding: '8px 10px',
    verticalAlign: 'middle',
    whiteSpace: 'nowrap',
  },
  muted: {
    color: '#94a3b8',
  },
  dotRow: {
    display: 'inline-flex',
    alignItems: 'center',
    gap: 6,
  },
  dot: {
    width: 7,
    height: 7,
    borderRadius: '50%',
    display: 'inline-block',
    flexShrink: 0,
  },
  btn: {
    padding: '3px 9px',
    borderRadius: 4,
    border: '1px solid #303a49',
    backgroundColor: '#1e2530',
    color: '#e2e8f0',
    fontSize: 11.5,
    fontWeight: 500,
    fontFamily: 'Roboto, system-ui, sans-serif',
    cursor: 'pointer',
    '&:hover': {
      borderColor: '#64748b',
    },
  },
  btnPrimary: {
    borderColor: '#38bdf8',
    backgroundColor: '#1e293b',
    color: '#e2e8f0',
  },
  btnDisabled: {
    color: '#64748b',
    borderColor: '#262e3a',
    backgroundColor: '#161b22',
    cursor: 'not-allowed',
  },
  inspector: {
    display: 'flex',
    flexDirection: 'column',
    minHeight: 0,
    backgroundColor: '#151a21',
  },
  inspHead: {
    padding: '10px 14px',
    borderBottom: '1px solid #262e3a',
  },
  inspTitle: {
    fontSize: 13,
    fontWeight: 600,
    color: '#f1f5f9',
  },
  kv: {
    display: 'grid',
    gridTemplateColumns: '88px 1fr',
    gap: '4px 10px',
    marginTop: 8,
    fontSize: 11.5,
  },
  kvKey: {
    color: '#94a3b8',
  },
  kvVal: {
    color: '#e2e8f0',
    overflowWrap: 'anywhere',
  },
  tabs: {
    display: 'flex',
    gap: 4,
    padding: '6px 12px',
    borderBottom: '1px solid #262e3a',
    backgroundColor: '#181d25',
  },
  inspBody: {
    flex: 1,
    overflowY: 'auto',
    padding: '10px 14px',
  },
  groupTitle: {
    fontSize: 11.5,
    fontWeight: 600,
    color: '#cbd5e1',
    margin: '10px 0 4px 0',
    '&:first-child': {
      marginTop: 0,
    },
  },
  deltaLine: {
    padding: '3px 0',
    color: '#94a3b8',
    fontSize: 11.5,
    overflowWrap: 'anywhere',
  },
  backdrop: {
    position: 'absolute',
    inset: 0,
    backgroundColor: 'rgba(11, 14, 19, 0.76)',
    display: 'flex',
    alignItems: 'center',
    justifyContent: 'center',
    padding: 16,
    zIndex: 20,
  },
  modal: {
    width: '100%',
    maxWidth: 400,
    backgroundColor: '#161b23',
    border: '1px solid #303a49',
    borderRadius: 8,
    padding: '14px 16px',
    boxShadow: '0 14px 40px rgba(0, 0, 0, 0.6)',
  },
  evidenceLink: {
    display: 'inline-block',
    marginTop: 8,
    border: 0,
    padding: 0,
    background: 'none',
    color: '#38bdf8',
    fontSize: 12,
    fontFamily: 'Roboto, system-ui, sans-serif',
    cursor: 'pointer',
    textDecoration: 'none',
    '&:hover': {
      textDecoration: 'underline',
    },
  },
  checkLabel: {
    display: 'flex',
    gap: 8,
    alignItems: 'flex-start',
    marginTop: 12,
    cursor: 'pointer',
    fontSize: 12,
    color: '#e2e8f0',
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

function shortSBoBName(src: string): string {
  const idx = src.indexOf('/');
  return idx >= 0 ? src.slice(idx + 1) : src;
}

function formatAlertState(status: AppArmorRawStatus, modeAtObs: string): string {
  if (status === 'DENIED') return 'Blocked';
  if (status === 'AUDIT') return 'Audit';
  if (status === 'ALLOWED') {
    return modeAtObs === 'Complain' ? 'Complain' : 'Allowed';
  }
  return 'Unknown';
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
  const [submitting, setSubmitting] = React.useState<boolean>(false);
  const [submitError, setSubmitError] = React.useState<string>('');
  const [appliedToast, setAppliedToast] = React.useState<string>('');
  const hasOperatorChannel = typeof onOperatorSwitch === 'function';

  const filtered = React.useMemo(() => {
    const q = query.trim().toLowerCase();
    return records.filter((r) => {
      if (modeFilter !== 'ALL' && r.attachedMode !== modeFilter) return false;
      if (!q) return true;
      return `${r.namespace}/${r.workloadName}/${r.container} ${r.sourceProfile}`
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

  const boundCount = records.filter((r) => r.isUserAuthoredBound).length;
  const enforcingCount = records.filter((r) => r.attachedMode === 'Enforce').length;

  return (
    <div className={classes.root}>
      {devPreviewLabel && (
        <div className={classes.sampleBar} role='status'>
          <span>Preview data: {devPreviewLabel}</span>
          {appliedToast && <span style={{ color: '#38bdf8' }}>{appliedToast}</span>}
        </div>
      )}

      <div className={classes.toolbar}>
        <div className={classes.modeSwitch} role='group' aria-label='Mode filter'>
          {(['ALL', 'Complain', 'Enforce', 'Unattached'] as const).map((m) => (
            <button
              key={m}
              type='button'
              className={`${classes.modeBtn} ${modeFilter === m ? classes.modeBtnActive : ''}`}
              onClick={() => setModeFilter(m)}
            >
              {m === 'ALL' ? 'All' : m}
            </button>
          ))}
        </div>

        <input
          type='search'
          placeholder='Filter workloads…'
          value={query}
          onChange={(e) => setQuery(e.target.value)}
          className={classes.search}
        />

        <span className={classes.stats}>
          {records.length} containers · {boundCount} bound · {enforcingCount} enforcing
        </span>
      </div>

      <div className={classes.main}>
        <div className={classes.tableWrap}>
          <table className={classes.table}>
            <thead>
              <tr>
                <th className={classes.th}>Workload</th>
                <th className={classes.th}>SBoB</th>
                <th className={classes.th}>Mode</th>
                <th className={classes.th}>Nodes</th>
                <th className={classes.th}>Alerts</th>
                <th className={classes.th}>Delta: SBoB · Behavior · LSM</th>
                <th className={classes.th} aria-label='Action' />
              </tr>
            </thead>
            <tbody>
              {filtered.map((rec) => {
                const active = activeRec?.key === rec.key;
                const alertSum = rec.allowedEvents + rec.auditEvents + rec.deniedEvents;
                const deltaSum = rec.allowedBeyondCount + rec.notExpressedCount + rec.enforceDifferencesCount;
                const alertColor = rec.deniedEvents > 0
                  ? '#ef4444'
                  : alertSum > 0
                    ? '#eab308'
                    : '#64748b';
                return (
                  <tr
                    key={rec.key}
                    className={`${classes.tr} ${active ? classes.trActive : ''}`}
                    onClick={() => setSelectedKey(rec.key)}
                  >
                    <td className={classes.td}>
                      <span>{rec.namespace}/{rec.workloadName}</span>
                      <span className={classes.muted}> · {rec.container}</span>
                    </td>
                    <td className={classes.td}>
                      {rec.isUserAuthoredBound ? (
                        <span>{shortSBoBName(rec.sourceProfile)}</span>
                      ) : (
                        <span className={classes.muted}>—</span>
                      )}
                    </td>
                    <td className={classes.td}>
                      <span className={classes.dotRow}>
                        <i
                          className={classes.dot}
                          style={{ backgroundColor: MODE_DOT_COLORS[rec.attachedMode] }}
                        />
                        <span className={rec.attachedMode === 'Unattached' ? classes.muted : undefined}>
                          {rec.attachedMode}
                        </span>
                      </span>
                    </td>
                    <td className={classes.td}>
                      {rec.isUserAuthoredBound && rec.nodesTotal > 0 ? (
                        <span>{rec.enforceInstalledNodes} / {rec.nodesTotal}</span>
                      ) : (
                        <span className={classes.muted}>—</span>
                      )}
                    </td>
                    <td className={classes.td}>
                      <span style={{ color: alertColor, fontWeight: alertSum > 0 ? 600 : 400 }}>
                        {alertSum}
                      </span>
                    </td>
                    <td className={classes.td}>
                      {deltaSum > 0 ? (
                        <span>{deltaSum}</span>
                      ) : (
                        <span className={classes.muted}>—</span>
                      )}
                    </td>
                    <td
                      className={classes.td}
                      style={{ textAlign: 'right' }}
                      onClick={(e) => e.stopPropagation()}
                    >
                      {!rec.isUserAuthoredBound ? (
                        <span className={classes.muted}>—</span>
                      ) : rec.attachedMode === 'Enforce' ? (
                        <button
                          type='button'
                          className={classes.btn}
                          onClick={() => {
                            setAckChecked(false);
                            setSubmitError('');
                            setModalState({ key: rec.key, targetMode: 'Complain' });
                          }}
                        >
                          Stop blocking
                        </button>
                      ) : (
                        <button
                          type='button'
                          className={classes.btn}
                          onClick={() => {
                            setAckChecked(false);
                            setSubmitError('');
                            setModalState({ key: rec.key, targetMode: 'Enforce' });
                          }}
                        >
                          Block
                        </button>
                      )}
                    </td>
                  </tr>
                );
              })}
            </tbody>
          </table>
        </div>

        <aside className={classes.inspector}>
          {activeRec ? (
            <>
              <div className={classes.inspHead}>
                <div className={classes.inspTitle}>
                  {activeRec.namespace}/{activeRec.workloadName}
                  <span className={classes.muted}> · {activeRec.container}</span>
                </div>
                <div className={classes.kv}>
                  <span className={classes.kvKey}>SBoB</span>
                  <span className={classes.kvVal}>
                    {activeRec.isUserAuthoredBound ? activeRec.sourceProfile : 'None bound'}
                  </span>

                  <span className={classes.kvKey}>LSM profile</span>
                  <span className={classes.kvVal}>{activeRec.attachedProfile || 'RuntimeDefault'}</span>

                  <span className={classes.kvKey}>Nodes</span>
                  <span className={classes.kvVal}>
                    {activeRec.isUserAuthoredBound
                      ? `${activeRec.enforceInstalledNodes} / ${activeRec.nodesTotal} loaded`
                      : '—'}
                  </span>

                  <span className={classes.kvKey}>Observed</span>
                  <span className={classes.kvVal}>
                    {formatObservationDuration(activeRec.observationSeconds)}
                    {activeRec.ratelimitSuppressed > 0
                      ? ` · ${activeRec.ratelimitSuppressed} rate-limited`
                      : ''}
                  </span>

                  {activeRec.newerProfileAvailable && (
                    <>
                      <span className={classes.kvKey}>Update</span>
                      <span className={classes.kvVal} style={{ color: '#eab308' }}>
                        Newer SBoB staged (running pods unchanged)
                      </span>
                    </>
                  )}
                </div>
              </div>

              <div className={classes.tabs}>
                <button
                  type='button'
                  className={`${classes.modeBtn} ${detailTab === 'events' ? classes.modeBtnActive : ''}`}
                  onClick={() => setDetailTab('events')}
                >
                  Alerts ({activeRec.events.length})
                </button>
                <button
                  type='button'
                  className={`${classes.modeBtn} ${detailTab === 'deltas' ? classes.modeBtnActive : ''}`}
                  onClick={() => setDetailTab('deltas')}
                >
                  Delta: SBoB · Behavior · LSM
                </button>
              </div>

              <div className={classes.inspBody}>
                {detailTab === 'events' ? (
                  activeRec.events.length === 0 ? (
                    <div className={classes.muted}>No alerts in selected window.</div>
                  ) : (
                    <table className={classes.table}>
                      <thead>
                        <tr>
                          <th className={classes.th}>State</th>
                          <th className={classes.th}>Process</th>
                          <th className={classes.th}>Target</th>
                          <th className={classes.th} style={{ textAlign: 'right' }}>Count</th>
                        </tr>
                      </thead>
                      <tbody>
                        {activeRec.events.slice(0, 20).map((ev) => (
                          <tr key={ev.key} className={classes.tr}>
                            <td className={classes.td}>
                              <span className={classes.dotRow}>
                                <i
                                  className={classes.dot}
                                  style={{ backgroundColor: STATUS_DOT_COLORS[ev.status] }}
                                />
                                <span>{formatAlertState(ev.status, ev.modeAtObservation)}</span>
                              </span>
                            </td>
                            <td className={classes.td}>
                              <div>{ev.comm}</div>
                              <div className={classes.muted} style={{ fontSize: 11 }}>{ev.operation}</div>
                            </td>
                            <td className={classes.td} style={{ whiteSpace: 'normal', wordBreak: 'break-all' }}>
                              {ev.target}
                            </td>
                            <td className={classes.td} style={{ textAlign: 'right' }}>
                              {ev.count}
                            </td>
                          </tr>
                        ))}
                      </tbody>
                    </table>
                  )
                ) : (
                  <>
                    <div className={classes.groupTitle}>
                      Behavior vs LSM ({activeRec.allowedEvents + activeRec.deniedEvents} alerts)
                    </div>
                    <div className={classes.deltaLine}>
                      {activeRec.allowedEvents} in Complain (blocked if enforced) · {activeRec.deniedEvents} blocked
                    </div>

                    <div className={classes.groupTitle}>
                      LSM allows beyond SBoB ({activeRec.allowedBeyondNotes.length})
                    </div>
                    {activeRec.allowedBeyondNotes.length === 0 ? (
                      <div className={classes.deltaLine}>None</div>
                    ) : (
                      activeRec.allowedBeyondNotes.map((n) => (
                        <div key={n} className={classes.deltaLine}>• {n}</div>
                      ))
                    )}

                    <div className={classes.groupTitle}>
                      Different in Enforce ({activeRec.enforceDifferencesNotes.length})
                    </div>
                    {activeRec.enforceDifferencesNotes.length === 0 ? (
                      <div className={classes.deltaLine}>None</div>
                    ) : (
                      activeRec.enforceDifferencesNotes.map((n) => (
                        <div key={n} className={classes.deltaLine}>• {n}</div>
                      ))
                    )}

                    <div className={classes.groupTitle}>
                      SBoB not expressed in LSM ({activeRec.notExpressedNotes.length})
                    </div>
                    {activeRec.notExpressedNotes.slice(0, 12).map((n) => (
                      <div key={n} className={classes.deltaLine}>• {n}</div>
                    ))}
                    {activeRec.notExpressedNotes.length > 12 && (
                      <div className={classes.deltaLine}>
                        + {activeRec.notExpressedNotes.length - 12} more path-overlap entries
                      </div>
                    )}
                  </>
                )}
              </div>
            </>
          ) : (
            <div style={{ padding: 16 }} className={classes.muted}>
              No matching containers.
            </div>
          )}
        </aside>
      </div>

      {modalRec && modalPlan && (
        <div className={classes.backdrop} role='dialog' aria-modal='true'>
          <div className={classes.modal}>
            <div style={{ fontSize: 13.5, fontWeight: 600, color: '#f8fafc' }}>
              {modalPlan.targetMode === 'Enforce'
                ? `Block: ${modalRec.namespace}/${modalRec.workloadName} (${modalRec.container})`
                : `Stop blocking: ${modalRec.namespace}/${modalRec.workloadName} (${modalRec.container})`}
            </div>

            <button
              type='button'
              className={classes.evidenceLink}
              onClick={() => {
                setSelectedKey(modalRec.key);
                setDetailTab('events');
                setModalState(null);
              }}
            >
              View observed evidence (
              {modalRec.allowedEvents + modalRec.auditEvents + modalRec.deniedEvents} alerts,{' '}
              {formatObservationDuration(modalRec.observationSeconds)}) →
            </button>

            {!modalPlan.canExecuteOperatorSwitch && (
              <div style={{ color: '#ef4444', fontSize: 11.5, marginTop: 10 }}>
                {modalPlan.blockReason}
              </div>
            )}

            {submitError && (
              <div style={{ color: '#ef4444', fontSize: 11.5, marginTop: 8 }}>
                {submitError}
              </div>
            )}

            {modalPlan.targetMode === 'Enforce' && (
              <label className={classes.checkLabel}>
                <input
                  type='checkbox'
                  checked={ackChecked}
                  onChange={(e) => setAckChecked(e.target.checked)}
                  style={{ marginTop: 2 }}
                />
                <span>
                  I understand this comes with no guarantees and enforcing may break the workload.
                </span>
              </label>
            )}

            <div style={{ display: 'flex', justifyContent: 'flex-end', gap: 8, marginTop: 16 }}>
              <button
                type='button'
                className={classes.btn}
                onClick={() => setModalState(null)}
              >
                Cancel
              </button>
              <button
                type='button'
                disabled={
                  !hasOperatorChannel
                  || submitting
                  || !modalPlan.canExecuteOperatorSwitch
                  || (modalPlan.targetMode === 'Enforce' && !ackChecked)
                }
                className={`${classes.btn} ${
                  (!hasOperatorChannel
                    || submitting
                    || !modalPlan.canExecuteOperatorSwitch
                    || (modalPlan.targetMode === 'Enforce' && !ackChecked))
                    ? classes.btnDisabled
                    : classes.btnPrimary
                }`}
                onClick={async () => {
                  if (!onOperatorSwitch) return;
                  setSubmitting(true);
                  setSubmitError('');
                  try {
                    const msg = await onOperatorSwitch(modalRec, modalPlan.targetMode);
                    setAppliedToast(msg || `Requested ${modalPlan.targetMode} (${modalPlan.targetProfile})`);
                    setModalState(null);
                  } catch (err: any) {
                    setSubmitError(err?.message ? String(err.message) : 'Request failed');
                  } finally {
                    setSubmitting(false);
                  }
                }}
              >
                {!hasOperatorChannel
                  ? 'Preview only'
                  : submitting
                    ? 'Applying…'
                    : modalPlan.targetMode === 'Enforce'
                      ? 'Block'
                      : 'Stop blocking'}
              </button>
            </div>
          </div>
        </div>
      )}
    </div>
  );
});

AppArmorView.displayName = 'AppArmorView';
