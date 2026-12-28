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

import { ClusterConfig, PixieAPIContext, VizierTable } from 'app/api';
import { ClusterContext } from 'app/common/cluster-context';
import { PASSTHROUGH_PROXY_PORT } from 'app/containers/constants';
import { ResultsContext } from 'app/context/results-context';
import { ScriptContext } from 'app/context/script-context';
import { dataFromProto } from 'app/utils/result-data-utils';

import {
  AppArmorAttachedMode,
  AppArmorContainerRecord,
  buildApplyOverlayOrderScript,
  buildAppArmorCatalog,
  buildAppArmorSwitchPlan,
  buildSBoBOverlayPatchYaml,
  buildSwitchModeOrderScript,
  cleanOperatorErrorMessage,
  formatObservationDuration,
  LSMEngineKind,
  LSMProfileLine,
  sanitizeAttachmentMessage,
} from './apparmor-model';

const COLOR_ORANGE = '#f97316';
const COLOR_RED = '#ef4444';
const COLOR_VIOLET = '#a78bfa';
const COLOR_SKY = '#38bdf8';
const COLOR_MUTED = '#94a3b8';
const SPLIT_STORAGE_KEY = 'px-lsm-split-pct';
const SPLIT_DEFAULT_PCT = 38;
const SPLIT_MIN_PCT = 18;
const SPLIT_MAX_PCT = 82;

function clampSplitPct(pct: number): number {
  return Math.max(SPLIT_MIN_PCT, Math.min(SPLIT_MAX_PCT, pct));
}

function readStoredSplitPct(): number {
  try {
    const raw = window.localStorage.getItem(SPLIT_STORAGE_KEY);
    if (raw === null) return SPLIT_DEFAULT_PCT;
    const parsed = Number(raw);
    if (!Number.isFinite(parsed)) return SPLIT_DEFAULT_PCT;
    return clampSplitPct(parsed);
  } catch {
    return SPLIT_DEFAULT_PCT;
  }
}

function writeStoredSplitPct(pct: number): void {
  try {
    window.localStorage.setItem(SPLIT_STORAGE_KEY, String(Math.round(pct * 10) / 10));
  } catch {
    // Ignore storage errors in restricted browsing contexts.
  }
}

const useStyles = makeStyles(() => createStyles({
  root: {
    position: 'relative',
    display: 'flex',
    flexDirection: 'column',
    width: '100%',
    height: '100%',
    minHeight: 360,
    backgroundColor: '#12161c',
    color: '#e2e8f0',
    overflow: 'hidden',
    fontFamily: 'Roboto, system-ui, sans-serif',
    fontSize: 12.5,
    lineHeight: 1.3,
  },
  sampleBar: {
    display: 'flex',
    alignItems: 'center',
    justifyContent: 'space-between',
    padding: '4px 12px',
    backgroundColor: '#181d25',
    borderBottom: '1px solid #262e3a',
    color: COLOR_MUTED,
    fontSize: 11,
  },
  toolbar: {
    display: 'flex',
    flexWrap: 'wrap',
    gap: 6,
    alignItems: 'center',
    padding: '4px 10px',
    backgroundColor: '#181d25',
    borderBottom: '1px solid #262e3a',
    fontSize: 12,
  },
  segmented: {
    display: 'inline-flex',
    borderRadius: 6,
    border: '1px solid #303a49',
    backgroundColor: '#12161c',
    padding: 2,
    gap: 2,
  },
  segBtn: {
    border: 0,
    borderRadius: 4,
    padding: '2px 8px',
    backgroundColor: 'transparent',
    color: COLOR_MUTED,
    cursor: 'pointer',
    fontSize: 11,
    fontWeight: 500,
    fontFamily: 'Roboto, system-ui, sans-serif',
    whiteSpace: 'nowrap',
    '&:hover': {
      color: '#e2e8f0',
    },
  },
  segBtnActive: {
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
      borderColor: COLOR_SKY,
    },
  },
  stats: {
    marginLeft: 'auto',
    color: COLOR_MUTED,
    fontSize: 11.5,
  },
  main: {
    flex: 1,
    display: 'grid',
    minHeight: 0,
    '@media (max-width: 980px)': {
      gridTemplateColumns: '1fr !important',
    },
  },
  splitter: {
    position: 'relative',
    display: 'flex',
    alignItems: 'center',
    justifyContent: 'center',
    cursor: 'col-resize',
    touchAction: 'none',
    userSelect: 'none',
    backgroundColor: '#181d25',
    borderLeft: '1px solid #262e3a',
    borderRight: '1px solid #262e3a',
    outline: 'none',
    '&:hover > $splitterGrip, &:focus-visible > $splitterGrip': {
      backgroundColor: COLOR_SKY,
    },
    '@media (max-width: 980px)': {
      display: 'none',
    },
  },
  splitterActive: {
    '& > $splitterGrip': {
      backgroundColor: COLOR_SKY,
    },
  },
  splitterGrip: {
    width: 2,
    height: 28,
    borderRadius: 2,
    backgroundColor: '#475569',
    transition: 'background-color 120ms ease',
  },
  tableWrap: {
    overflow: 'auto',
    minWidth: 0,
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
    color: COLOR_MUTED,
    textAlign: 'left',
    fontWeight: 500,
    fontSize: 11,
    padding: '4px 7px',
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
    padding: '3px 7px',
    lineHeight: 1.25,
    verticalAlign: 'middle',
    whiteSpace: 'nowrap',
  },
  mono: {
    fontFamily: 'ui-monospace, SFMono-Regular, Menlo, Monaco, Consolas, monospace',
    fontSize: 11.5,
  },
  muted: {
    color: COLOR_MUTED,
  },
  inspector: {
    display: 'flex',
    flexDirection: 'column',
    minHeight: 0,
    minWidth: 0,
    backgroundColor: '#151a21',
  },
  inspTitleBar: {
    display: 'flex',
    flexWrap: 'nowrap',
    alignItems: 'center',
    justifyContent: 'space-between',
    gap: 6,
    padding: '5px 10px',
    borderBottom: '1px solid #262e3a',
    backgroundColor: '#181d25',
    '@media (max-width: 720px)': {
      flexWrap: 'wrap',
    },
  },
  inspIdentity: {
    flex: '1 1 auto',
    minWidth: 0,
    display: 'flex',
    flexWrap: 'nowrap',
    alignItems: 'baseline',
    overflow: 'hidden',
    gap: '4px 10px',
  },
  inspTitleText: {
    fontSize: 12.5,
    fontWeight: 600,
    color: '#f1f5f9',
    overflow: 'hidden',
    textOverflow: 'ellipsis',
    whiteSpace: 'nowrap',
  },
  inspMetaText: {
    fontSize: 11,
    color: COLOR_MUTED,
    overflow: 'hidden',
    textOverflow: 'ellipsis',
    whiteSpace: 'nowrap',
  },
  inspSwitches: {
    flexShrink: 0,
    display: 'flex',
    alignItems: 'center',
    gap: 6,
  },
  inspBody: {
    flex: 1,
    overflow: 'auto',
    padding: '2px 10px 4px',
  },
  inspFooter: {
    display: 'flex',
    flexWrap: 'wrap',
    alignItems: 'center',
    justifyContent: 'space-between',
    gap: 6,
    padding: '4px 10px',
    borderTop: '1px solid #262e3a',
    backgroundColor: '#181d25',
    fontSize: 10.5,
    color: COLOR_MUTED,
  },
  legendGroup: {
    display: 'flex',
    flexWrap: 'wrap',
    alignItems: 'center',
    gap: 8,
  },
  pill: {
    display: 'inline-block',
    padding: '1px 6px',
    borderRadius: 4,
    fontFamily: 'ui-monospace, SFMono-Regular, Menlo, Monaco, Consolas, monospace',
    fontSize: 11,
    fontWeight: 500,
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
  btnDanger: {
    borderColor: COLOR_RED,
    backgroundColor: COLOR_RED,
    color: '#ffffff',
    '&:hover': {
      borderColor: '#dc2626',
    },
  },
  btnDisabled: {
    color: '#64748b',
    borderColor: '#262e3a',
    backgroundColor: '#161b22',
    cursor: 'not-allowed',
    opacity: 0.45,
  },
  disclosureBtn: {
    border: 0,
    background: 'none',
    padding: '4px 0',
    color: COLOR_MUTED,
    fontSize: 11.5,
    fontFamily: 'Roboto, system-ui, sans-serif',
    cursor: 'pointer',
    display: 'inline-flex',
    alignItems: 'center',
    gap: 6,
    '&:hover': {
      color: '#e2e8f0',
    },
  },
  backdrop: {
    position: 'fixed',
    inset: 0,
    backgroundColor: 'rgba(11, 14, 19, 0.78)',
    display: 'flex',
    alignItems: 'flex-start',
    justifyContent: 'center',
    padding: '72px 16px 16px',
    zIndex: 1400,
  },
  modal: {
    width: '100%',
    maxWidth: 440,
    backgroundColor: '#161b23',
    border: '1px solid #303a49',
    borderRadius: 8,
    padding: '14px 16px',
    boxShadow: '0 16px 44px rgba(0, 0, 0, 0.65)',
  },
  codeBox: {
    marginTop: 8,
    padding: '8px 10px',
    borderRadius: 6,
    backgroundColor: '#0f1319',
    border: '1px solid #262e3a',
    color: '#cbd5e1',
    fontFamily: 'ui-monospace, SFMono-Regular, Menlo, Monaco, Consolas, monospace',
    fontSize: 11,
    whiteSpace: 'pre-wrap',
    wordBreak: 'break-all',
    maxHeight: 160,
    overflowY: 'auto',
  },
  checkLabel: {
    display: 'flex',
    gap: 8,
    alignItems: 'flex-start',
    marginTop: 10,
    cursor: 'pointer',
    fontSize: 12,
    color: '#e2e8f0',
  },
}), { name: 'AppArmorView' });

function readTableRows(
  tables: Map<string, VizierTable> | undefined,
  name: string,
): Array<Record<string, any>> | undefined {
  if (!tables || !tables.has(name)) return undefined;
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

function renderModeLabel(mode: AppArmorAttachedMode): React.ReactNode {
  if (mode === 'Enforce') {
    return <span style={{ color: COLOR_RED, fontWeight: 600 }}>⛔ Block</span>;
  }
  if (mode === 'Complain') {
    return <span style={{ color: COLOR_ORANGE, fontWeight: 500 }}>▲ Complain</span>;
  }
  return <span style={{ color: COLOR_MUTED }}>LSM Off</span>;
}

export interface AppArmorViewProps {
  data: Array<Record<string, any>>;
  propagatedArgs?: Record<string, any>;
  noteRowsOverride?: Array<Record<string, any>>;
  eventRowsOverride?: Array<Record<string, any>>;
  devPreviewLabel?: string;
  initialModalTargetKey?: string;
  initialModalMode?: 'Enforce' | 'Complain' | 'Off';
  onOperatorSwitch?: (
    rec: AppArmorContainerRecord,
    targetMode: 'Enforce' | 'Complain' | 'Off',
  ) => Promise<string | void> | string | void;
  onOverlayApply?: (
    rec: AppArmorContainerRecord,
    overlayYaml: string,
  ) => Promise<string | void> | string | void;
}

export const AppArmorView: React.FC<AppArmorViewProps> = React.memo(({
  data,
  propagatedArgs,
  noteRowsOverride,
  eventRowsOverride,
  devPreviewLabel,
  initialModalTargetKey,
  initialModalMode,
  onOperatorSwitch,
  onOverlayApply,
}) => {
  const classes = useStyles();
  const resultsCtx = React.useContext(ResultsContext);
  const apiClient = React.useContext(PixieAPIContext);
  const clusterCtx = React.useContext(ClusterContext);
  const scriptCtx = React.useContext(ScriptContext);
  const operatorEndpoint = React.useMemo(() => {
    const raw = propagatedArgs?.operator_endpoint;
    return typeof raw === 'string' && raw.trim().length > 0 ? raw.trim() : undefined;
  }, [propagatedArgs]);
  const clusterConfig = React.useMemo<ClusterConfig | null>(() => {
    if (!clusterCtx || clusterCtx.loading || !clusterCtx.selectedClusterID) return null;
    const passthroughClusterAddress = PASSTHROUGH_PROXY_PORT
      ? `${window.location.protocol}//${window.location.hostname}:${PASSTHROUGH_PROXY_PORT}`
      : window.location.origin;
    return {
      id: clusterCtx.selectedClusterID,
      passthroughClusterAddress,
    };
  }, [clusterCtx]);

  const noteRows = React.useMemo(
    () => noteRowsOverride ?? readTableRows(resultsCtx?.tables, 'g_notes') ?? [],
    [noteRowsOverride, resultsCtx?.tables],
  );
  const eventRows = React.useMemo(
    () => (eventRowsOverride !== undefined ? eventRowsOverride : readTableRows(resultsCtx?.tables, 'g_events')),
    [eventRowsOverride, resultsCtx?.tables],
  );

  const records = React.useMemo(
    () => buildAppArmorCatalog(data || [], noteRows, eventRows),
    [data, noteRows, eventRows],
  );

  const [modeFilter, setModeFilter] = React.useState<'ALL' | AppArmorAttachedMode>('ALL');
  const [query, setQuery] = React.useState<string>('');
  const [selectedKey, setSelectedKey] = React.useState<string>('');
  const [engineByKey, setEngineByKey] = React.useState<Record<string, LSMEngineKind>>({});
  const [lineOverrides, setLineOverrides] = React.useState<Record<string, Record<string, boolean>>>({});
  const [showReadonly, setShowReadonly] = React.useState<boolean>(false);
  const [showSubtracted, setShowSubtracted] = React.useState<boolean>(false);
  const [statusMessage, setStatusMessage] = React.useState<string>('');
  const [overlayModalOpen, setOverlayModalOpen] = React.useState<boolean>(false);
  const [splitPct, setSplitPct] = React.useState<number>(readStoredSplitPct);
  const [isDraggingSplit, setIsDraggingSplit] = React.useState<boolean>(false);
  const mainRef = React.useRef<HTMLDivElement | null>(null);
  const splitPctRef = React.useRef<number>(splitPct);
  splitPctRef.current = splitPct;

  const updateSplitFromClientX = React.useCallback((clientX: number): number | null => {
    if (!Number.isFinite(clientX)) return null;
    const el = mainRef.current;
    if (!el) return null;
    const rect = el.getBoundingClientRect();
    if (rect.width <= 0) return null;
    const next = clampSplitPct(((clientX - rect.left) / rect.width) * 100);
    setSplitPct(next);
    splitPctRef.current = next;
    return next;
  }, []);

  const handleSplitterPointerDown = React.useCallback((e: React.PointerEvent<HTMLDivElement>) => {
    e.preventDefault();
    const target = e.currentTarget;
    if (typeof target.setPointerCapture === 'function') {
      try {
        target.setPointerCapture(e.pointerId);
      } catch {
        // Synthetic pointer events in tests may not register an active pointer id.
      }
    }
    setIsDraggingSplit(true);
    const onMove = (me: PointerEvent) => {
      updateSplitFromClientX(me.clientX);
    };
    const onUp = (ue: PointerEvent) => {
      const finalPct = updateSplitFromClientX(ue.clientX) ?? splitPctRef.current;
      writeStoredSplitPct(finalPct);
      setIsDraggingSplit(false);
      window.removeEventListener('pointermove', onMove);
      window.removeEventListener('pointerup', onUp);
      window.removeEventListener('pointercancel', onUp);
    };
    window.addEventListener('pointermove', onMove);
    window.addEventListener('pointerup', onUp);
    window.addEventListener('pointercancel', onUp);
  }, [updateSplitFromClientX]);

  const handleSplitterKeyDown = React.useCallback((e: React.KeyboardEvent<HTMLDivElement>) => {
    let next: number | null = null;
    if (e.key === 'ArrowLeft') {
      next = clampSplitPct(splitPctRef.current - 3);
    } else if (e.key === 'ArrowRight') {
      next = clampSplitPct(splitPctRef.current + 3);
    } else if (e.key === 'Home') {
      next = SPLIT_MIN_PCT;
    } else if (e.key === 'End') {
      next = SPLIT_MAX_PCT;
    }
    if (next === null) return;
    e.preventDefault();
    setSplitPct(next);
    splitPctRef.current = next;
    writeStoredSplitPct(next);
  }, []);

  const handleSplitterDoubleClick = React.useCallback(() => {
    setSplitPct(SPLIT_DEFAULT_PCT);
    splitPctRef.current = SPLIT_DEFAULT_PCT;
    writeStoredSplitPct(SPLIT_DEFAULT_PCT);
  }, []);

  const [modalState, setModalState] = React.useState<{
    key: string;
    targetMode: 'Enforce' | 'Complain' | 'Off';
  } | null>(() => (
    initialModalTargetKey && initialModalMode
      ? { key: initialModalTargetKey, targetMode: initialModalMode }
      : null
  ));
  const [ackChecked, setAckChecked] = React.useState<boolean>(false);
  const [submitting, setSubmitting] = React.useState<boolean>(false);
  const [submitError, setSubmitError] = React.useState<string>('');
  const [overlaySubmitting, setOverlaySubmitting] = React.useState<boolean>(false);
  const [overlayError, setOverlayError] = React.useState<string>('');

  const executeOrderPxl = React.useCallback((pxl: string): Promise<void> => {
    if (!apiClient || !clusterConfig) {
      return Promise.reject(new Error('Cluster connection is not initialized.'));
    }
    return new Promise<void>((resolve, reject) => {
      let capturedErr = '';
      let finished = false;
      let sub: { unsubscribe: () => void } | null = null;
      const cleanup = () => {
        finished = true;
        sub?.unsubscribe();
      };
      sub = apiClient
        .executeScript(clusterConfig, pxl, { enableE2EEncryption: true }, [], 'dx/lsm_order')
        .subscribe({
          next: (upd) => {
            if (upd.event?.type === 'error' && upd.event.error?.message) {
              capturedErr = upd.event.error.message;
            }
            if (upd.completionReason === 'error') {
              cleanup();
              const resErr = (upd.results as { error?: { message?: string } } | undefined)?.error?.message;
              const msg = capturedErr || resErr || 'Operator request failed';
              reject(new Error(cleanOperatorErrorMessage(msg)));
            } else if (upd.completionReason === 'cancelled') {
              cleanup();
              reject(new Error('Operator request cancelled'));
            } else if (upd.completionReason === 'complete') {
              cleanup();
              setTimeout(() => {
                scriptCtx?.execute?.();
              }, 1200);
              resolve();
            }
          },
          error: (err: any) => {
            cleanup();
            reject(new Error(cleanOperatorErrorMessage(err?.message || 'Operator request failed')));
          },
          complete: () => {
            if (!finished) {
              cleanup();
              reject(new Error('Operator request closed before completion'));
            }
          },
        });
      if (finished) {
        sub.unsubscribe();
      }
    });
  }, [apiClient, clusterConfig, scriptCtx]);

  const liveSwitchChannel = Boolean(apiClient && clusterConfig);
  const hasOperatorChannel = typeof onOperatorSwitch === 'function' || liveSwitchChannel;
  const hasOverlayChannel = typeof onOverlayApply === 'function' || liveSwitchChannel;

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

  const activeEngine: LSMEngineKind = activeRec
    ? (engineByKey[activeRec.key] || activeRec.defaultEngine)
    : 'apparmor';

  const effectiveLines: LSMProfileLine[] = React.useMemo(() => {
    if (!activeRec) return [];
    const overrides = lineOverrides[activeRec.key] || {};
    return activeRec.lines.map((l) => (
      overrides[l.id] !== undefined ? { ...l, inSbob: overrides[l.id] } : l
    ));
  }, [activeRec, lineOverrides]);

  const { editableLines, subtractedLines, readonlyLines } = React.useMemo(() => {
    const editable: LSMProfileLine[] = [];
    const subtracted: LSMProfileLine[] = [];
    const readonly: LSMProfileLine[] = [];
    for (const l of effectiveLines) {
      const conv = activeEngine === 'apparmor' ? l.apparmorConvertible : l.selinuxConvertible;
      const lsmSyn = activeEngine === 'apparmor' ? l.apparmorSyntax : l.selinuxSyntax;
      const sbobSyn = l.sbobSyntax;
      if (!conv && lsmSyn === '—' && sbobSyn.includes('loader base')) {
        continue;
      }
      if (!conv) {
        readonly.push(l);
      } else if (
        !l.inSbob
        && Boolean(l.declaredSubtract)
        && !l.id.startsWith('ev-')
        && l.sbobAlertHits === 0
        && l.complainHits === 0
        && l.blockedHits === 0
      ) {
        subtracted.push(l);
      } else {
        editable.push(l);
      }
    }
    return { editableLines: editable, subtractedLines: subtracted, readonlyLines: readonly };
  }, [effectiveLines, activeEngine]);

  const overlayPatch = React.useMemo(() => {
    if (!activeRec) return { yaml: '', addedCount: 0, subtractedCount: 0 };
    return buildSBoBOverlayPatchYaml(activeRec, effectiveLines);
  }, [activeRec, effectiveLines]);

  const modalRec = React.useMemo(
    () => (modalState ? records.find((r) => r.key === modalState.key) || null : null),
    [modalState, records],
  );

  const modalEngine: LSMEngineKind = modalRec
    ? (engineByKey[modalRec.key] || modalRec.defaultEngine)
    : 'apparmor';

  const modalPlan = React.useMemo(
    () => (modalRec && modalState ? buildAppArmorSwitchPlan(modalRec, modalState.targetMode, modalEngine) : null),
    [modalRec, modalState, modalEngine],
  );

  const boundCount = records.filter((r) => r.isUserAuthoredBound).length;
  const complainCount = records.filter((r) => r.attachedMode === 'Complain').length;
  const enforcingCount = records.filter((r) => r.attachedMode === 'Enforce').length;

  const handleToggleLine = React.useCallback((recKey: string, line: LSMProfileLine) => {
    const nextVal = !line.inSbob;
    setLineOverrides((prev) => ({
      ...prev,
      [recKey]: {
        ...(prev[recKey] || {}),
        [line.id]: nextVal,
      },
    }));
    setStatusMessage(
      nextVal
        ? 'SBoB overlay +allow staged -> included in LSM'
        : 'SBoB overlay +subtract staged -> excluded from LSM',
    );
  }, []);

  const handleRequestMode = React.useCallback(
    (rec: AppArmorContainerRecord, targetMode: 'Enforce' | 'Complain' | 'Off') => {
      if (!rec.isUserAuthoredBound || rec.attachedMode === targetMode) return;
      setAckChecked(false);
      setSubmitError('');
      setModalState({ key: rec.key, targetMode });
    },
    [],
  );

  const copyText = React.useCallback((text: string, label: string) => {
    if (navigator?.clipboard?.writeText) {
      navigator.clipboard.writeText(text).then(() => {
        setStatusMessage(`Copied ${label}`);
      }).catch(() => {
        setStatusMessage(`Prepared ${label}`);
      });
    } else {
      setStatusMessage(`Prepared ${label}`);
    }
  }, []);

  const dash = <span className={classes.muted} style={{ opacity: 0.4 }}>—</span>;

  return (
    <div className={classes.root}>
      {devPreviewLabel && (
        <div className={classes.sampleBar} role='status'>
          <span>Preview data: {devPreviewLabel}</span>
          {statusMessage && <span style={{ color: COLOR_SKY }}>{statusMessage}</span>}
        </div>
      )}

      <div className={classes.toolbar}>
        <div className={classes.segmented} role='group' aria-label='LSM mode filter'>
          {([
            { id: 'ALL', label: 'All' },
            { id: 'Off', label: 'LSM Off' },
            { id: 'Complain', label: '▲ Complain' },
            { id: 'Enforce', label: '⛔ Block' },
          ] as const).map((m) => (
            <button
              key={m.id}
              type='button'
              className={`${classes.segBtn} ${modeFilter === m.id ? classes.segBtnActive : ''}`}
              onClick={() => setModeFilter(m.id)}
            >
              {m.label}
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
          {boundCount} bound · {complainCount} complain · {enforcingCount} blocking
        </span>
      </div>

      <div
        ref={mainRef}
        className={classes.main}
        style={{ gridTemplateColumns: `${splitPct}% 7px minmax(0, 1fr)` }}
      >
        <div className={classes.tableWrap}>
          <table className={classes.table}>
            <thead>
              <tr>
                <th className={classes.th}>Workload</th>
                <th className={classes.th}>Bound SBoB</th>
                <th className={classes.th}>Mode</th>
                <th className={classes.th}>Nodes</th>
                <th className={classes.th} style={{ textAlign: 'right' }}>Alerts</th>
              </tr>
            </thead>
            <tbody>
              {filtered.map((rec) => {
                const active = activeRec?.key === rec.key;
                const alertSum = rec.windowTotalAlerts;
                const alertColor = rec.windowBlockedEvents > 0
                  ? COLOR_RED
                  : rec.windowComplainEvents > 0
                    ? COLOR_ORANGE
                    : rec.windowSbobAlerts > 0
                      ? COLOR_VIOLET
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
                        <span className={classes.mono}>{shortSBoBName(rec.sourceProfile)}</span>
                      ) : (
                        <span className={classes.muted}>—</span>
                      )}
                    </td>
                    <td className={classes.td}>
                      {rec.isUserAuthoredBound ? (
                        <span style={{ display: 'inline-flex', alignItems: 'center', gap: 5 }}>
                          {renderModeLabel(rec.attachedMode)}
                          {(rec.attachmentPhase === 'Blocked' || rec.attachmentPhase === 'Error') && (
                            <span
                              className={classes.pill}
                              title={rec.attachmentMessage || `Attachment ${rec.attachmentPhase}`}
                              style={{
                                backgroundColor: 'rgba(239, 68, 68, 0.18)',
                                color: COLOR_RED,
                              }}
                            >
                              ! {rec.attachmentPhase}
                            </span>
                          )}
                        </span>
                      ) : <span className={classes.muted}>—</span>}
                    </td>
                    <td className={classes.td}>
                      {rec.isUserAuthoredBound && rec.nodesTotal > 0 ? (
                        <span>{rec.enforceInstalledNodes} / {rec.nodesTotal}</span>
                      ) : (
                        <span className={classes.muted}>—</span>
                      )}
                    </td>
                    <td className={classes.td} style={{ textAlign: 'right' }}>
                      <span style={{ color: alertColor, fontWeight: alertSum > 0 ? 600 : 400 }}>
                        {alertSum}
                      </span>
                    </td>
                  </tr>
                );
              })}
            </tbody>
          </table>
        </div>

        <div
          role='separator'
          tabIndex={0}
          aria-label='Resize workload and profile panels'
          aria-orientation='vertical'
          aria-valuemin={SPLIT_MIN_PCT}
          aria-valuemax={SPLIT_MAX_PCT}
          aria-valuenow={Math.round(splitPct)}
          title='Drag to resize panels (double-click to reset)'
          className={`${classes.splitter} ${isDraggingSplit ? classes.splitterActive : ''}`}
          onPointerDown={handleSplitterPointerDown}
          onKeyDown={handleSplitterKeyDown}
          onDoubleClick={handleSplitterDoubleClick}
        >
          <span className={classes.splitterGrip} />
        </div>

        <aside className={classes.inspector}>
          {activeRec ? (
            !activeRec.isUserAuthoredBound ? (
              <div style={{ padding: 16 }} className={classes.muted}>
                <div style={{ fontWeight: 600, color: '#e2e8f0', marginBottom: 6 }}>
                  {activeRec.namespace}/{activeRec.workloadName} · {activeRec.container}
                </div>
                <div>
                  No bound SBoB yet — LSM profiles are derived strictly from a bound SBoB (`bob-auto-sbob`).
                </div>
              </div>
            ) : (
              <>
                {/* Consistent Title Line: plain text identity on left, real segmented switches on right */}
                <div className={classes.inspTitleBar}>
                  <div className={classes.inspIdentity}>
                    <span className={classes.inspTitleText}>
                      {activeRec.namespace}/{activeRec.workloadName} · {activeRec.container}
                    </span>
                    <span className={classes.inspMetaText}>
                      bound SBoB: <span className={classes.mono}>{shortSBoBName(activeRec.sourceProfile)}</span>
                      {' · '}
                      Nodes: {activeRec.enforceInstalledNodes}/{activeRec.nodesTotal}
                      {activeRec.observationSeconds > 0
                        ? ` · ${formatObservationDuration(activeRec.observationSeconds)}`
                        : ''}
                      {activeRec.imageDigest
                        ? ` · img:${activeRec.imageDigest.slice(0, 15)}`
                        : ''}
                      {activeRec.attachmentPhase === 'Applied'
                        ? ' · Applied'
                        : ''}
                    </span>
                  </div>

                  <div className={classes.inspSwitches}>
                    <div className={classes.segmented} role='group' aria-label='LSM engine syntax'>
                      <button
                        type='button'
                        className={`${classes.segBtn} ${activeEngine === 'apparmor' ? classes.segBtnActive : ''}`}
                        onClick={() => setEngineByKey((p) => ({ ...p, [activeRec.key]: 'apparmor' }))}
                      >
                        AppArmor
                      </button>
                      <button
                        type='button'
                        className={`${classes.segBtn} ${activeEngine === 'selinux' ? classes.segBtnActive : ''}`}
                        onClick={() => setEngineByKey((p) => ({ ...p, [activeRec.key]: 'selinux' }))}
                      >
                        SELinux
                      </button>
                    </div>

                    <div className={classes.segmented} role='group' aria-label='LSM enforcement mode'>
                      <button
                        type='button'
                        className={`${classes.segBtn} ${activeRec.attachedMode === 'Off' ? classes.segBtnActive : ''}`}
                        onClick={() => handleRequestMode(activeRec, 'Off')}
                      >
                        LSM Off
                      </button>
                      <button
                        type='button'
                        className={classes.segBtn}
                        style={activeRec.attachedMode === 'Complain' ? {
                          backgroundColor: 'rgba(249, 115, 22, 0.2)',
                          color: COLOR_ORANGE,
                        } : undefined}
                        onClick={() => handleRequestMode(activeRec, 'Complain')}
                      >
                        ▲ Complain
                      </button>
                      <button
                        type='button'
                        className={classes.segBtn}
                        style={activeRec.attachedMode === 'Enforce' ? {
                          backgroundColor: 'rgba(239, 68, 68, 0.22)',
                          color: COLOR_RED,
                        } : undefined}
                        onClick={() => handleRequestMode(activeRec, 'Enforce')}
                      >
                        ⛔ Block
                      </button>
                    </div>
                  </div>
                </div>

                {(activeRec.attachmentPhase === 'Blocked' || activeRec.attachmentPhase === 'Error') && (
                  <div
                    role='alert'
                    style={{
                      padding: '5px 12px',
                      backgroundColor: 'rgba(239, 68, 68, 0.14)',
                      borderBottom: '1px solid rgba(239, 68, 68, 0.35)',
                      color: '#fecaca',
                      fontSize: 11.5,
                    }}
                  >
                    <strong style={{ color: COLOR_RED }}>Attachment {activeRec.attachmentPhase}:</strong>{' '}
                    {activeRec.attachmentMessage || 'Verification check blocked workload update.'}
                  </div>
                )}

                {/* Exact LSM + SBoB Profile Syntax & 3 Event Status Columns */}
                <div className={classes.inspBody}>
                  <table className={classes.table}>
                    <thead>
                      <tr>
                        <th
                          className={classes.th}
                          title='Checked = Allowed in Bound SBoB & LSM; Unchecked = Subtracted from SBoB'
                        >
                          Allow
                        </th>
                        <th className={classes.th}>LSM Syntax</th>
                        <th className={classes.th}>SBoB Syntax</th>
                        <th className={classes.th}>Map</th>
                        <th className={classes.th} style={{ textAlign: 'center' }}>SBoB Alert</th>
                        <th className={classes.th} style={{ textAlign: 'center', color: COLOR_ORANGE }}>Complain</th>
                        <th className={classes.th} style={{ textAlign: 'center', color: COLOR_RED }}>Block</th>
                      </tr>
                    </thead>
                    <tbody>
                      {editableLines.length === 0 && (
                        <tr>
                          <td colSpan={7} className={`${classes.td} ${classes.muted}`}>
                            No convertible rules recorded for{' '}
                            {activeEngine === 'apparmor' ? 'AppArmor' : 'SELinux'} yet.
                          </td>
                        </tr>
                      )}
                      {editableLines.map((line) => {
                        const rawLsm = activeEngine === 'apparmor' ? line.apparmorSyntax : line.selinuxSyntax;
                        const rawNote = activeEngine === 'apparmor' ? line.apparmorMapNote : line.selinuxMapNote;
                        const isSubtractedOrigin = Boolean(line.origInSbob || line.declaredSubtract);
                        const isSubtractNote = rawNote.toLowerCase().includes('subtract');
                        const mapText = line.inSbob
                          ? (
                            rawNote.startsWith('≠')
                            && !rawNote.includes('Not in SBoB')
                            && !isSubtractNote
                              ? rawNote
                              : '= Match'
                          )
                          : (isSubtractedOrigin
                            ? (Boolean(line.declaredSubtract) || isSubtractNote
                              ? '≠ Subtracted (omitted in profile spec)'
                              : '≠ Subtracted')
                            : (rawNote && !rawNote.startsWith('=') ? rawNote : '≠ Not in SBoB'));
                        const isMatch = mapText === '= Match';

                        const sbobAlertCell = (!line.inSbob && line.sbobAlertHits > 0) ? (
                          <span
                            className={classes.pill}
                            style={{ backgroundColor: 'rgba(167, 139, 250, 0.16)', color: COLOR_VIOLET }}
                          >
                            ◆ {line.sbobAlertHits}x
                          </span>
                        ) : dash;

                        const complainCell = (
                          activeRec.attachedMode === 'Complain' && !line.inSbob && line.complainHits > 0
                        )
                          ? (
                            <span
                              className={classes.pill}
                              style={{ backgroundColor: 'rgba(249, 115, 22, 0.18)', color: COLOR_ORANGE }}
                            >
                              ▲ {line.complainHits}x
                            </span>
                          )
                          : dash;

                        const blockCell = (
                          activeRec.attachedMode === 'Enforce' && !line.inSbob && line.blockedHits > 0
                        )
                          ? (
                            <span
                              className={classes.pill}
                              style={{ backgroundColor: 'rgba(239, 68, 68, 0.2)', color: COLOR_RED, fontWeight: 600 }}
                            >
                              ⛔ {line.blockedHits}x
                            </span>
                          )
                          : dash;

                        return (
                          <tr key={line.id} className={classes.tr}>
                            <td className={classes.td}>
                              <input
                                type='checkbox'
                                checked={line.inSbob}
                                onChange={() => handleToggleLine(activeRec.key, line)}
                                style={{ cursor: 'pointer' }}
                                aria-label={`Allow ${line.sbobSyntax}`}
                              />
                            </td>
                            <td className={`${classes.td} ${classes.mono}`}>
                              {line.inSbob ? rawLsm : <span className={classes.muted}>—</span>}
                            </td>
                            <td
                              className={`${classes.td} ${classes.mono} ${line.inSbob ? '' : classes.muted}`}
                            >
                              {line.sbobSyntax}
                            </td>
                            <td className={`${classes.td} ${classes.mono}`}>
                              <span style={{ color: isMatch ? COLOR_MUTED : COLOR_SKY }}>
                                {mapText}
                              </span>
                            </td>
                            <td className={classes.td} style={{ textAlign: 'center' }}>{sbobAlertCell}</td>
                            <td className={classes.td} style={{ textAlign: 'center' }}>{complainCell}</td>
                            <td className={classes.td} style={{ textAlign: 'center' }}>{blockCell}</td>
                          </tr>
                        );
                      })}

                      {subtractedLines.length > 0 && (
                        <tr>
                          <td colSpan={7} className={classes.td}>
                            <button
                              type='button'
                              className={classes.disclosureBtn}
                              onClick={() => setShowSubtracted((s) => !s)}
                            >
                              <span>{showSubtracted ? '▾' : '▸'}</span>
                              <span>
                                ⊖ {subtractedLines.length} subtracted rule(s)
                                {' (default-deny; omitted in profile spec)'}
                              </span>
                            </button>
                          </td>
                        </tr>
                      )}

                      {showSubtracted && subtractedLines.map((line) => (
                        <tr key={line.id} className={classes.tr} style={{ opacity: 0.82 }}>
                          <td className={classes.td}>
                            <input
                              type='checkbox'
                              checked={line.inSbob}
                              onChange={() => handleToggleLine(activeRec.key, line)}
                              style={{ cursor: 'pointer' }}
                              aria-label={`Allow ${line.sbobSyntax}`}
                            />
                          </td>
                          <td className={`${classes.td} ${classes.mono} ${classes.muted}`}>
                            omitted (default-deny)
                          </td>
                          <td className={`${classes.td} ${classes.mono} ${classes.muted}`}>
                            {line.sbobSyntax}
                          </td>
                          <td className={`${classes.td} ${classes.mono}`} style={{ color: COLOR_SKY }}>
                            ≠ Subtracted (omitted in profile spec)
                          </td>
                          <td className={classes.td} style={{ textAlign: 'center' }}>{dash}</td>
                          <td className={classes.td} style={{ textAlign: 'center' }}>{dash}</td>
                          <td className={classes.td} style={{ textAlign: 'center' }}>{dash}</td>
                        </tr>
                      ))}

                      {readonlyLines.length > 0 && (
                        <tr>
                          <td colSpan={7} className={classes.td}>
                            <button
                              type='button'
                              className={classes.disclosureBtn}
                              onClick={() => setShowReadonly((s) => !s)}
                            >
                              <span>{showReadonly ? '▾' : '▸'}</span>
                              <span>
                                🔒 {readonlyLines.length} read-only item(s)
                                {' (mandatory LSM base & non-convertible SBoB rules)'}
                              </span>
                            </button>
                          </td>
                        </tr>
                      )}

                      {showReadonly && readonlyLines.map((line) => {
                        const rawLsm = activeEngine === 'apparmor' ? line.apparmorSyntax : line.selinuxSyntax;
                        const rawNote = activeEngine === 'apparmor' ? line.apparmorMapNote : line.selinuxMapNote;
                        return (
                          <tr key={line.id} style={{ opacity: 0.78, borderBottom: '1px solid #1c232e' }}>
                            <td className={classes.td} title='Read-only: cannot be toggled in this LSM'>🔒</td>
                            <td className={`${classes.td} ${classes.mono} ${classes.muted}`}>{rawLsm}</td>
                            <td className={`${classes.td} ${classes.mono} ${classes.muted}`}>{line.sbobSyntax}</td>
                            <td className={`${classes.td} ${classes.mono}`} style={{ color: COLOR_SKY }}>
                              {rawNote}
                            </td>
                            <td className={classes.td} style={{ textAlign: 'center' }}>{dash}</td>
                            <td className={classes.td} style={{ textAlign: 'center' }}>{dash}</td>
                            <td className={classes.td} style={{ textAlign: 'center' }}>{dash}</td>
                          </tr>
                        );
                      })}
                    </tbody>
                  </table>
                </div>

                {/* Legend + Overlay Edit Action Bar */}
                <div className={classes.inspFooter}>
                  <div className={classes.legendGroup}>
                    <span><strong>☑</strong> in SBoB + LSM</span>
                    <span><strong>☐</strong> subtracted (default-deny)</span>
                    <span><strong>🔒</strong> fixed / non-convertible</span>
                    <span><strong style={{ color: COLOR_VIOLET }}>◆</strong> SBoB alert</span>
                    <span><strong style={{ color: COLOR_ORANGE }}>▲</strong> complain</span>
                    <span><strong style={{ color: COLOR_RED }}>⛔</strong> blocked</span>
                  </div>

                  <div style={{ display: 'flex', alignItems: 'center', gap: 8 }}>
                    {statusMessage && (
                      <span className={classes.mono} style={{ color: '#e2e8f0' }}>{statusMessage}</span>
                    )}
                    {(overlayPatch.addedCount > 0 || overlayPatch.subtractedCount > 0) && (
                      <button
                        type='button'
                        className={classes.btn}
                        onClick={() => {
                          setOverlayError('');
                          setOverlayModalOpen(true);
                        }}
                      >
                        SBoB Overlay ({overlayPatch.addedCount + overlayPatch.subtractedCount})
                      </button>
                    )}
                  </div>
                </div>
              </>
            )
          ) : (
            <div style={{ padding: 16 }} className={classes.muted}>
              No matching containers.
            </div>
          )}
        </aside>
      </div>

      {/* Top-pinned Mode Switch Popup (never off-screen on laptop viewports) */}
      {modalRec && modalPlan && (
        <div className={classes.backdrop} role='dialog' aria-modal='true'>
          <div className={classes.modal}>
            <div style={{ display: 'flex', alignItems: 'center', justifyContent: 'space-between', gap: 8 }}>
              <span style={{ fontSize: 13.5, fontWeight: 600, color: '#f8fafc' }}>
                {modalPlan.targetMode === 'Enforce'
                  ? `Switch LSM to Block: ${modalRec.namespace}/${modalRec.workloadName}`
                  : modalPlan.targetMode === 'Complain'
                    ? `Switch LSM to Complain: ${modalRec.namespace}/${modalRec.workloadName}`
                    : `Turn LSM Off: ${modalRec.namespace}/${modalRec.workloadName}`}
              </span>
              <span
                className={classes.pill}
                style={modalPlan.targetMode === 'Enforce'
                  ? { backgroundColor: 'rgba(239, 68, 68, 0.18)', color: COLOR_RED }
                  : modalPlan.targetMode === 'Complain'
                    ? { backgroundColor: 'rgba(249, 115, 22, 0.18)', color: COLOR_ORANGE }
                    : { backgroundColor: 'rgba(100, 116, 139, 0.2)', color: COLOR_MUTED }}
              >
                {modalPlan.targetMode === 'Enforce'
                  ? '⛔ Block'
                  : modalPlan.targetMode === 'Complain'
                    ? '▲ Complain'
                    : 'LSM Off'}
              </span>
            </div>

            <div style={{ marginTop: 6, fontSize: 11.5, color: COLOR_MUTED }}>
              Nodes loaded: {modalRec.enforceInstalledNodes}/{modalRec.nodesTotal}
              {' · '}
              Alerts in window: {modalRec.windowTotalAlerts}
              {modalRec.imageDigest ? ` · ${modalRec.imageDigest.slice(0, 19)}…` : ''}
            </div>

            {modalPlan.rolloutNotices.length > 0 && (
              <ul style={{ margin: '8px 0 0 16px', padding: 0, fontSize: 11, color: COLOR_MUTED }}>
                {modalPlan.rolloutNotices.map((notice) => (
                  <li key={notice} style={{ marginBottom: 2 }}>
                    {sanitizeAttachmentMessage(notice)}
                  </li>
                ))}
              </ul>
            )}

            {modalPlan.targetMode === 'Enforce' && modalRec.enforceDifferencesNotes.length > 0 && (
              <div
                style={{
                  marginTop: 8,
                  padding: '6px 8px',
                  borderRadius: 4,
                  backgroundColor: 'rgba(249, 115, 22, 0.12)',
                  border: '1px solid rgba(249, 115, 22, 0.35)',
                  color: '#fed7aa',
                  fontSize: 11,
                }}
              >
                {modalRec.enforceDifferencesNotes.map((note) => (
                  <div key={note}>{sanitizeAttachmentMessage(note)}</div>
                ))}
              </div>
            )}

            {!modalPlan.canExecuteOperatorSwitch && (
              <div style={{ color: COLOR_RED, fontSize: 11.5, marginTop: 8 }}>
                {sanitizeAttachmentMessage(modalPlan.blockReason)}
              </div>
            )}

            {!hasOperatorChannel && modalPlan.canExecuteOperatorSwitch && (
              <div className={classes.codeBox}>
                {modalPlan.operatorManifestYaml}
              </div>
            )}

            {submitError && (
              <div style={{ color: COLOR_RED, fontSize: 11.5, marginTop: 8 }} role='alert'>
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
                  I understand unchecked (☐) rules will be denied by the kernel and pods will roll.
                </span>
              </label>
            )}

            <div style={{ display: 'flex', justifyContent: 'flex-end', gap: 8, marginTop: 14 }}>
              <button
                type='button'
                className={classes.btn}
                onClick={() => setModalState(null)}
              >
                Cancel
              </button>
              {hasOperatorChannel && modalPlan.canExecuteOperatorSwitch && (
                <button
                  type='button'
                  className={classes.btn}
                  onClick={() => {
                    const isRawCmd = modalPlan.targetMode === 'Off';
                    const cmd = isRawCmd
                      ? modalPlan.operatorManifestYaml
                      : `cat <<'EOF' | kubectl apply -f -\n${modalPlan.operatorManifestYaml}\nEOF`;
                    copyText(cmd, 'operator manifest command');
                  }}
                >
                  Copy YAML
                </button>
              )}
              {!hasOperatorChannel ? (
                <button
                  type='button'
                  disabled={!modalPlan.canExecuteOperatorSwitch || (modalPlan.targetMode === 'Enforce' && !ackChecked)}
                  className={`${classes.btn} ${
                    (!modalPlan.canExecuteOperatorSwitch || (modalPlan.targetMode === 'Enforce' && !ackChecked))
                      ? classes.btnDisabled
                      : (modalPlan.targetMode === 'Enforce' ? classes.btnDanger : '')
                  }`}
                  onClick={() => {
                    const isRawCmd = modalPlan.targetMode === 'Off';
                    const cmd = isRawCmd
                      ? modalPlan.operatorManifestYaml
                      : `cat <<'EOF' | kubectl apply -f -\n${modalPlan.operatorManifestYaml}\nEOF`;
                    copyText(cmd, 'operator manifest command');
                    setModalState(null);
                  }}
                >
                  Copy Operator Command
                </button>
              ) : (
                <button
                  type='button'
                  disabled={
                    submitting
                    || !modalPlan.canExecuteOperatorSwitch
                    || (modalPlan.targetMode === 'Enforce' && !ackChecked)
                  }
                  className={`${classes.btn} ${
                    (submitting
                      || !modalPlan.canExecuteOperatorSwitch
                      || (modalPlan.targetMode === 'Enforce' && !ackChecked))
                      ? classes.btnDisabled
                      : (modalPlan.targetMode === 'Enforce' ? classes.btnDanger : '')
                  }`}
                  onClick={async () => {
                    setSubmitting(true);
                    setSubmitError('');
                    try {
                      let msg: string | void;
                      if (onOperatorSwitch) {
                        msg = await onOperatorSwitch(modalRec, modalPlan.targetMode);
                      } else {
                        const pxl = buildSwitchModeOrderScript(modalRec, modalPlan, operatorEndpoint);
                        await executeOrderPxl(pxl);
                        msg = modalPlan.targetMode === 'Enforce'
                          ? `Switched ${modalRec.workloadName} to Block`
                          : modalPlan.targetMode === 'Complain'
                            ? `Switched ${modalRec.workloadName} to Complain`
                            : `Detached LSM from ${modalRec.workloadName}`;
                      }
                      setStatusMessage(msg || `Requested ${modalPlan.targetMode}`);
                      setModalState(null);
                    } catch (err: any) {
                      setSubmitError(
                        err?.message ? cleanOperatorErrorMessage(String(err.message)) : 'Request failed',
                      );
                    } finally {
                      setSubmitting(false);
                    }
                  }}
                >
                  {submitting
                    ? 'Applying…'
                    : modalPlan.targetMode === 'Enforce'
                      ? 'Block'
                      : modalPlan.targetMode === 'Complain'
                        ? 'Switch to Complain'
                        : 'Turn LSM Off'}
                </button>
              )}
            </div>
          </div>
        </div>
      )}

      {/* Top-pinned SBoB Overlay Patch Modal */}
      {overlayModalOpen && activeRec && (
        <div className={classes.backdrop} role='dialog' aria-modal='true'>
          <div className={classes.modal}>
            <div style={{ fontSize: 13.5, fontWeight: 600, color: '#f8fafc' }}>
              SBoB Overlay Update: {activeRec.namespace}/{activeRec.workloadName}
            </div>
            <div style={{ marginTop: 4, fontSize: 11.5, color: COLOR_MUTED }}>
              +{overlayPatch.addedCount} allowed · -{overlayPatch.subtractedCount} subtracted (re-stages -c and -e)
            </div>
            <div className={classes.codeBox}>
              {overlayPatch.yaml}
            </div>
            {overlayError && (
              <div style={{ color: COLOR_RED, fontSize: 11.5, marginTop: 8 }} role='alert'>
                {overlayError}
              </div>
            )}
            <div style={{ display: 'flex', justifyContent: 'flex-end', gap: 8, marginTop: 12 }}>
              <button
                type='button'
                className={classes.btn}
                onClick={() => setOverlayModalOpen(false)}
              >
                Close
              </button>
              <button
                type='button'
                className={classes.btn}
                onClick={() => {
                  copyText(`cat <<'EOF' | kubectl apply -f -\n${overlayPatch.yaml}\nEOF`, 'SBoB overlay manifest');
                  if (!hasOverlayChannel) {
                    setOverlayModalOpen(false);
                  }
                }}
              >
                Copy Overlay Command
              </button>
              {hasOverlayChannel && (
                <button
                  type='button'
                  disabled={overlaySubmitting}
                  className={`${classes.btn} ${overlaySubmitting ? classes.btnDisabled : ''}`}
                  onClick={async () => {
                    setOverlaySubmitting(true);
                    setOverlayError('');
                    try {
                      let msg: string | void;
                      if (onOverlayApply) {
                        msg = await onOverlayApply(activeRec, overlayPatch.yaml);
                      } else {
                        const pxl = buildApplyOverlayOrderScript(activeRec, overlayPatch.yaml, operatorEndpoint);
                        await executeOrderPxl(pxl);
                        msg = `Applied SBoB overlay on ${activeRec.workloadName}`;
                      }
                      setLineOverrides((prev) => {
                        const next = { ...prev };
                        delete next[activeRec.key];
                        return next;
                      });
                      setStatusMessage(msg || 'Applied SBoB overlay');
                      setOverlayModalOpen(false);
                    } catch (err: any) {
                      setOverlayError(
                        err?.message ? cleanOperatorErrorMessage(String(err.message)) : 'Overlay apply failed',
                      );
                    } finally {
                      setOverlaySubmitting(false);
                    }
                  }}
                >
                  {overlaySubmitting ? 'Applying…' : 'Apply Overlay'}
                </button>
              )}
            </div>
          </div>
        </div>
      )}
    </div>
  );
});

AppArmorView.displayName = 'AppArmorView';
