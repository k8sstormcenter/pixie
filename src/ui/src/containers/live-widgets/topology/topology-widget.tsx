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

import { Theme } from '@mui/material/styles';
import { makeStyles, createStyles } from '@mui/styles';

import { LiveRouteContext } from 'app/containers/App/live-routing';
import { ResultsContext } from 'app/context/results-context';

import { isIncidentTopologyRows } from './incident-topology-model';
import { IncidentTopologyView } from './incident-topology-view';
import {
  buildTopologyModel, COVERAGE_META, CoverageState, ENTITY_META, EntityKind,
  PROTOCOL_COLORS, PROTOCOL_SYMBOLS, TopologyEdge, TopologyNode,
} from './topology-model';

const useStyles = makeStyles((theme: Theme) => createStyles({
  root: {
    position: 'relative',
    display: 'flex',
    flexDirection: 'column',
    width: '100%',
    height: '100%',
    minHeight: 420,
    backgroundColor: '#12161c',
    color: theme.palette.text.primary,
    overflow: 'hidden',
    fontFamily: 'Roboto, sans-serif',
  },
  toolbar: {
    display: 'flex',
    flexWrap: 'wrap',
    alignItems: 'center',
    gap: 6,
    padding: '8px 12px',
    backgroundColor: '#181d25',
    borderBottom: '1px solid #262e3a',
    fontSize: 12,
    zIndex: 3,
  },
  group: {
    display: 'flex',
    alignItems: 'center',
    gap: 4,
    flexWrap: 'wrap',
    paddingRight: 8,
    borderRight: '1px solid #262e3a',
  },
  chip: {
    display: 'inline-flex',
    alignItems: 'center',
    gap: 5,
    padding: '3px 8px',
    borderRadius: 12,
    border: '1px solid #303a49',
    backgroundColor: '#1e2530',
    color: '#cbd5e1',
    cursor: 'pointer',
    fontSize: 11,
    fontWeight: 500,
    lineHeight: 1.4,
    userSelect: 'none',
    '&:hover': {
      borderColor: '#64748b',
    },
  },
  chipActive: {
    color: '#ffffff',
    backgroundColor: '#253142',
    borderColor: '#64748b',
  },
  dot: {
    width: 7,
    height: 7,
    borderRadius: '50%',
    display: 'inline-block',
  },
  search: {
    backgroundColor: '#12161c',
    color: '#e2e8f0',
    border: '1px solid #303a49',
    borderRadius: 6,
    padding: '3px 8px',
    fontSize: 11,
    width: 170,
    outline: 'none',
    '&:focus': {
      borderColor: '#38bdf8',
    },
  },
  stage: {
    position: 'relative',
    flex: 1,
    minHeight: 320,
    overflow: 'hidden',
  },
  canvas: {
    display: 'block',
    width: '100%',
    height: '100%',
    cursor: 'grab',
    '&:active': {
      cursor: 'grabbing',
    },
  },
  legend: {
    position: 'absolute',
    left: 12,
    bottom: 10,
    display: 'flex',
    alignItems: 'center',
    gap: 10,
    padding: '5px 10px',
    borderRadius: 6,
    backgroundColor: 'rgba(18, 22, 28, 0.9)',
    border: '1px solid #262e3a',
    fontSize: 11,
    color: '#94a3b8',
    pointerEvents: 'none',
  },
  inspector: {
    position: 'absolute',
    top: 10,
    right: 10,
    bottom: 10,
    width: 310,
    backgroundColor: 'rgba(22, 27, 35, 0.96)',
    border: '1px solid #303a49',
    borderRadius: 8,
    padding: 12,
    overflowY: 'auto',
    fontSize: 12,
    zIndex: 4,
    boxShadow: '0 8px 24px rgba(0,0,0,0.45)',
  },
  inspectorHeader: {
    display: 'flex',
    justifyContent: 'space-between',
    alignItems: 'center',
    marginBottom: 8,
  },
  kv: {
    display: 'grid',
    gridTemplateColumns: '92px 1fr',
    gap: '4px 8px',
    fontSize: 11,
    marginBottom: 10,
  },
  kvKey: {
    color: '#94a3b8',
  },
  kvVal: {
    color: '#e2e8f0',
    wordBreak: 'break-all',
  },
  codeBox: {
    backgroundColor: '#0e1217',
    border: '1px solid #262e3a',
    borderRadius: 4,
    padding: '6px 8px',
    fontFamily: 'Roboto Mono, monospace',
    fontSize: 11,
    color: '#e2e8f0',
    wordBreak: 'break-all',
    marginBottom: 8,
  },
  linkBtn: {
    display: 'inline-block',
    marginRight: 6,
    marginBottom: 6,
    padding: '3px 8px',
    borderRadius: 4,
    backgroundColor: '#1e293b',
    border: '1px solid #38bdf8',
    color: '#38bdf8',
    fontSize: 11,
    textDecoration: 'none',
  },
  statsBar: {
    marginLeft: 'auto',
    color: '#94a3b8',
    fontSize: 11,
    whiteSpace: 'nowrap',
  },
}));

const PROTO_SCRIPT_MAP: Record<string, string> = {
  HTTP: 'px/http_data',
  HTTP2: 'px/http_data',
  PGSQL: 'px/pgsql_data',
  MYSQL: 'px/mysql_data',
  DNS: 'px/dns_data',
  KAFKA: 'px/kafka_data',
  AMQP: 'px/amqp_data',
  CQL: 'px/cql_data',
  REDIS: 'px/redis_data',
  MUX: 'px/mux_data',
};

function fmtBytes(n: number): string {
  if (n < 1024) return `${Math.round(n)} B`;
  if (n < 1024 * 1024) return `${(n / 1024).toFixed(1)} KB`;
  return `${(n / (1024 * 1024)).toFixed(2)} MB`;
}

function pointToQuadDist(
  px: number, py: number,
  x0: number, y0: number,
  cx: number, cy: number,
  x1: number, y1: number,
): number {
  let minD = Infinity;
  for (let i = 0; i <= 12; i += 1) {
    const t = i / 12;
    const u = 1 - t;
    const qx = u * u * x0 + 2 * u * t * cx + t * t * x1;
    const qy = u * u * y0 + 2 * u * t * cy + t * t * y1;
    const d = Math.hypot(px - qx, py - qy);
    if (d < minD) minD = d;
  }
  return minD;
}

export interface TopologyWidgetProps {
  data: Array<Record<string, any>>;
  propagatedArgs?: Record<string, any>;
}

const SbobTopologyWidget: React.FC<TopologyWidgetProps> = React.memo(({ data, propagatedArgs }) => {
  const classes = useStyles();
  const routeCtx = React.useContext(LiveRouteContext);
  const clusterName = routeCtx?.clusterName || '';
  const startTime = (propagatedArgs?.start_time as string) || '-15m';
  const dsn = (propagatedArgs?.clickhouse_dsn as string) || '';

  const model = React.useMemo(() => buildTopologyModel(data || []), [data]);

  const [coverageFilter, setCoverageFilter] = React.useState<'all' | CoverageState>('all');
  const [pqFilter, setPqFilter] = React.useState<'all' | 'pq' | 'mixed' | 'classic'>('all');
  const [selectedProtos, setSelectedProtos] = React.useState<Set<string>>(() => new Set());
  const [enabledKinds, setEnabledKinds] = React.useState<Set<EntityKind>>(
    () => new Set<EntityKind>(['workload', 'job', 'node', 'external', 'sbob']),
  );
  const [showLabels, setShowLabels] = React.useState(true);
  const [showDeclared, setShowDeclared] = React.useState(true);
  const [query, setQuery] = React.useState('');
  const [selectedNodeId, setSelectedNodeId] = React.useState<string | null>(null);
  const [selectedEdgeId, setSelectedEdgeId] = React.useState<string | null>(null);
  const [renderTick, setRenderTick] = React.useState(0);

  const canvasRef = React.useRef<HTMLCanvasElement | null>(null);
  const stageRef = React.useRef<HTMLDivElement | null>(null);
  const cameraRef = React.useRef({ x: 0, y: 0, zoom: 1 });
  const dragRef = React.useRef<{
    mode: 'pan' | 'node' | null;
    nodeId: string | null;
    startX: number;
    startY: number;
    camX: number;
    camY: number;
    moved: boolean;
  }>({ mode: null, nodeId: null, startX: 0, startY: 0, camX: 0, camY: 0, moved: false });
  const nodeHitRef = React.useRef<Array<{ id: string; x: number; y: number; w: number; h: number }>>([]);
  const edgeHitRef = React.useRef<Array<{
    id: string; x0: number; y0: number; cx: number; cy: number; x1: number; y1: number;
  }>>([]);

  const visible = React.useMemo(() => {
    const q = query.trim().toLowerCase();
    const nodeById = new Map<string, TopologyNode>();
    for (const nd of model.nodes) nodeById.set(nd.id, nd);
    // Edge line style encodes CoverageState (see topology-model.ts):
    //   bound         -> SOLID  #22c55e (green): observed flow matched a declared rule
    //   uncovered     -> SOLID  #ef4444 (red)  : observed flow matched no declared rule
    //   declared_only -> DASHED #38bdf8 (sky)  : declared allowlist rule, 0 observed flows this
    //                                            window (normal/idle; NOT a capture gap)
    // DASHED = declared-but-not-observed; SOLID = observed. 'Declared' hides declared_only:
    const edges = model.edges.filter((e) => {
      if (!showDeclared && e.coverage === 'declared_only') return false;
      if (coverageFilter !== 'all' && e.coverage !== coverageFilter) return false;
      if (pqFilter === 'pq' && e.pqState !== 'pq') return false;
      if (pqFilter === 'mixed' && e.pqState !== 'mixed') return false;
      if (pqFilter === 'classic' && e.pqState !== 'classic') return false;
      if (selectedProtos.size > 0 && !selectedProtos.has(e.protocol)) return false;
      const s = nodeById.get(e.src);
      const d = nodeById.get(e.dst);
      if (!s || !d) return false;
      if (!enabledKinds.has(s.kind) || !enabledKinds.has(d.kind)) return false;
      if (q) {
        const hay = `${e.src} ${e.dst} ${e.protocol} ${e.port} ${e.sbobName} `
          + `${e.matchedRule} ${s.namespace} ${d.namespace}`;
        if (!hay.toLowerCase().includes(q)) return false;
      }
      return true;
    });
    const usedIds = new Set<string>();
    for (const e of edges) {
      usedIds.add(e.src);
      usedIds.add(e.dst);
    }
    const nodes = model.nodes.filter((nd) => usedIds.has(nd.id));
    return { nodes, edges, nodeById };
  }, [model, coverageFilter, pqFilter, selectedProtos, enabledKinds, showDeclared, query]);

  const fitView = React.useCallback(() => {
    const el = stageRef.current;
    if (!el || visible.nodes.length === 0) return;
    const rect = el.getBoundingClientRect();
    let minX = Infinity;
    let maxX = -Infinity;
    let minY = Infinity;
    let maxY = -Infinity;
    for (const nd of visible.nodes) {
      minX = Math.min(minX, nd.x - 130);
      maxX = Math.max(maxX, nd.x + 130);
      minY = Math.min(minY, nd.y - 52);
      maxY = Math.max(maxY, nd.y + 62);
    }
    const spanX = Math.max(240, maxX - minX);
    const spanY = Math.max(220, maxY - minY);
    const z = Math.max(0.28, Math.min(1.25, Math.min((rect.width - 70) / spanX, (rect.height - 90) / spanY)));
    cameraRef.current = {
      x: -(minX + maxX) / 2,
      y: -(minY + maxY) / 2,
      zoom: z,
    };
    setRenderTick((t) => t + 1);
  }, [visible.nodes]);

  React.useEffect(() => {
    fitView();
    const el = stageRef.current;
    if (!el || typeof ResizeObserver === 'undefined') return undefined;
    const ro = new ResizeObserver(() => {
      fitView();
    });
    ro.observe(el);
    return () => ro.disconnect();
  }, [model, fitView]);

  React.useEffect(() => {
    const canvas = canvasRef.current;
    const stage = stageRef.current;
    if (!canvas || !stage) return;
    const rect = stage.getBoundingClientRect();
    const dpr = window.devicePixelRatio || 1;
    const w = Math.max(200, Math.floor(rect.width));
    const h = Math.max(200, Math.floor(rect.height));
    if (canvas.width !== Math.floor(w * dpr) || canvas.height !== Math.floor(h * dpr)) {
      canvas.width = Math.floor(w * dpr);
      canvas.height = Math.floor(h * dpr);
    }
    const ctx = canvas.getContext('2d');
    if (!ctx) return;
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.fillStyle = '#12161c';
    ctx.fillRect(0, 0, w, h);

    ctx.strokeStyle = 'rgba(148, 163, 184, 0.05)';
    ctx.lineWidth = 1;
    const step = 40;
    for (let gx = 0; gx < w; gx += step) {
      ctx.beginPath();
      ctx.moveTo(gx, 0);
      ctx.lineTo(gx, h);
      ctx.stroke();
    }
    for (let gy = 0; gy < h; gy += step) {
      ctx.beginPath();
      ctx.moveTo(0, gy);
      ctx.lineTo(w, gy);
      ctx.stroke();
    }

    const cam = cameraRef.current;
    const toScreen = (wx: number, wy: number) => ({
      sx: w / 2 + (wx + cam.x) * cam.zoom,
      sy: h / 2 + (wy + cam.y) * cam.zoom,
    });

    const pairGroups = new Map<string, TopologyEdge[]>();
    for (const e of visible.edges) {
      const k = e.src < e.dst ? `${e.src}||${e.dst}` : `${e.dst}||${e.src}`;
      const arr = pairGroups.get(k) || [];
      arr.push(e);
      pairGroups.set(k, arr);
    }

    const edgeHits: typeof edgeHitRef.current = [];
    for (const group of pairGroups.values()) {
      const gLen = group.length;
      group.forEach((e, idx) => {
        const sNode = visible.nodeById.get(e.src);
        const dNode = visible.nodeById.get(e.dst);
        if (!sNode || !dNode) return;
        const p0 = toScreen(sNode.x, sNode.y);
        const p1 = toScreen(dNode.x, dNode.y);
        const dx = p1.sx - p0.sx;
        const dy = p1.sy - p0.sy;
        const dist = Math.hypot(dx, dy) || 1;
        const nx = -dy / dist;
        const ny = dx / dist;
        const offsetIdx = idx - (gLen - 1) / 2;
        const curve = (gLen === 1 ? 16 : offsetIdx * 28 + (offsetIdx === 0 ? 14 : 0)) * Math.max(0.55, cam.zoom);
        const cx = (p0.sx + p1.sx) / 2 + nx * curve;
        const cy = (p0.sy + p1.sy) / 2 + ny * curve;
        const isSel = selectedEdgeId === e.id;
        const touchesSelNode = selectedNodeId !== null && (e.src === selectedNodeId || e.dst === selectedNodeId);
        const dimmed = (selectedNodeId !== null && !touchesSelNode) || (selectedEdgeId !== null && !isSel);
        const { color } = COVERAGE_META[e.coverage];
        const vol = e.bytesSent + e.bytesRecv;
        const lw = isSel ? 3.2 : Math.max(1.2, Math.min(4.2, 1.1 + Math.log10(vol + 1) * 0.4));

        ctx.save();
        ctx.globalAlpha = dimmed ? 0.14 : isSel ? 1 : 0.78;
        ctx.strokeStyle = color;
        ctx.lineWidth = lw;
        if (e.coverage === 'declared_only') {
          ctx.setLineDash([6, 5]);
        }
        ctx.beginPath();
        if (e.src === e.dst) {
          ctx.arc(p0.sx + 28, p0.sy - 20, 22, 0, Math.PI * 2);
        } else {
          ctx.moveTo(p0.sx, p0.sy);
          ctx.quadraticCurveTo(cx, cy, p1.sx, p1.sy);
        }
        ctx.stroke();
        ctx.setLineDash([]);

        if (e.src !== e.dst) {
          const tArrow = 0.74;
          const u = 1 - tArrow;
          const ax = u * u * p0.sx + 2 * u * tArrow * cx + tArrow * tArrow * p1.sx;
          const ay = u * u * p0.sy + 2 * u * tArrow * cy + tArrow * tArrow * p1.sy;
          const tx = 2 * u * (cx - p0.sx) + 2 * tArrow * (p1.sx - cx);
          const ty = 2 * u * (cy - p0.sy) + 2 * tArrow * (p1.sy - cy);
          const ang = Math.atan2(ty, tx);
          const sz = isSel ? 8 : 6;
          ctx.fillStyle = color;
          ctx.beginPath();
          ctx.moveTo(ax, ay);
          ctx.lineTo(ax - sz * Math.cos(ang - 0.45), ay - sz * Math.sin(ang - 0.45));
          ctx.lineTo(ax - sz * Math.cos(ang + 0.45), ay - sz * Math.sin(ang + 0.45));
          ctx.closePath();
          ctx.fill();
        }

        if ((showLabels && cam.zoom >= 0.45 && !dimmed) || isSel) {
          const mx = 0.25 * p0.sx + 0.5 * cx + 0.25 * p1.sx;
          const my = 0.25 * p0.sy + 0.5 * cy + 0.25 * p1.sy;
          const sym = e.pqState === 'pq'
            ? '★'
            : e.pqState === 'mixed'
              ? '◐'
              : e.pqState === 'classic'
                ? '○'
                : (PROTOCOL_SYMBOLS[e.protocol] || '·');
          const pqTag = e.pqState === 'pq'
            ? ' PQ'
            : e.pqState === 'mixed'
              ? ' mix'
              : e.pqState === 'classic'
                ? ' cls'
                : '';
          const lbl = e.port > 0 ? `${sym} ${e.protocol}:${e.port}${pqTag}` : `${sym} ${e.protocol}${pqTag}`;
          ctx.font = '600 9.5px Roboto, sans-serif';
          const tw = ctx.measureText(lbl).width + 12;
          const th = 16;
          ctx.fillStyle = '#0e1217';
          ctx.strokeStyle = e.pqState === 'pq'
            ? '#34d399'
            : e.pqState === 'mixed'
              ? '#f59e0b'
              : e.pqState === 'classic'
                ? '#c2854b'
                : (PROTOCOL_COLORS[e.protocol] || color);
          ctx.lineWidth = 1.4;
          ctx.beginPath();
          ctx.roundRect(mx - tw / 2, my - th / 2, tw, th, th / 2);
          ctx.fill();
          ctx.stroke();
          ctx.fillStyle = '#f8fafc';
          ctx.textAlign = 'center';
          ctx.textBaseline = 'middle';
          ctx.fillText(lbl, mx, my + 0.5);
        }
        ctx.restore();
        edgeHits.push({ id: e.id, x0: p0.sx, y0: p0.sy, cx, cy, x1: p1.sx, y1: p1.sy });
      });
    }
    edgeHitRef.current = edgeHits;

    const nodeHits: typeof nodeHitRef.current = [];
    for (const nd of visible.nodes) {
      const { sx, sy } = toScreen(nd.x, nd.y);
      const isSel = selectedNodeId === nd.id;
      const connected = selectedNodeId === null || isSel || visible.edges.some(
        (e) => (e.src === selectedNodeId && e.dst === nd.id) || (e.dst === selectedNodeId && e.src === nd.id),
      );
      const fontSize = Math.max(9.5, Math.min(12, 11 * cam.zoom));
      ctx.font = `${isSel ? '700' : '500'} ${fontSize}px Roboto, sans-serif`;
      const tw = ctx.measureText(nd.label).width;
      const bw = Math.max(72, tw + 26);
      const bh = 26;
      const rx = sx - bw / 2;
      const ry = sy - bh / 2;
      const borderCol = isSel
        ? '#f8fafc'
        : nd.sbobName
          ? '#22c55e'
          : nd.uncoveredCount > 0 && nd.kind !== 'external'
            ? '#ef4444'
            : ENTITY_META[nd.kind].color;

      ctx.save();
      ctx.globalAlpha = connected ? 1 : 0.25;
      ctx.fillStyle = isSel ? '#243041' : '#1b222c';
      ctx.strokeStyle = borderCol;
      ctx.lineWidth = isSel ? 2.4 : 1.5;
      ctx.beginPath();
      ctx.roundRect(rx, ry, bw, bh, 6);
      ctx.fill();
      ctx.stroke();

      ctx.fillStyle = ENTITY_META[nd.kind].color;
      ctx.beginPath();
      ctx.arc(rx + 10, sy, 3.6, 0, Math.PI * 2);
      ctx.fill();

      ctx.fillStyle = '#f1f5f9';
      ctx.textAlign = 'left';
      ctx.textBaseline = 'middle';
      ctx.fillText(nd.label, rx + 18, sy + 0.5);
      ctx.restore();
      nodeHits.push({ id: nd.id, x: rx, y: ry, w: bw, h: bh });
    }
    nodeHitRef.current = nodeHits;
  }, [visible, selectedNodeId, selectedEdgeId, showLabels, renderTick]);

  const toggleProto = (p: string) => {
    setSelectedProtos((prev) => {
      const next = new Set(prev);
      if (next.has(p)) next.delete(p);
      else next.add(p);
      return next;
    });
  };

  const toggleKind = (k: EntityKind) => {
    setEnabledKinds((prev) => {
      const next = new Set(prev);
      if (next.has(k)) next.delete(k);
      else next.add(k);
      return next;
    });
  };

  const buildUrl = (script: string, params: Record<string, string>) => {
    const q = new URLSearchParams({ script, start_time: startTime, ...params });
    if (dsn && script.startsWith('dx/')) q.set('clickhouse_dsn', dsn);
    return `/live/clusters/${encodeURIComponent(clusterName)}?${q.toString()}`;
  };

  const onMouseDown = (e: React.MouseEvent<HTMLCanvasElement>) => {
    const rect = e.currentTarget.getBoundingClientRect();
    const mx = e.clientX - rect.left;
    const my = e.clientY - rect.top;
    const hitNode = [...nodeHitRef.current].reverse().find(
      (n) => mx >= n.x && mx <= n.x + n.w && my >= n.y && my <= n.y + n.h,
    );
    if (hitNode) {
      dragRef.current = {
        mode: 'node',
        nodeId: hitNode.id,
        startX: mx,
        startY: my,
        camX: cameraRef.current.x,
        camY: cameraRef.current.y,
        moved: false,
      };
      return;
    }
    dragRef.current = {
      mode: 'pan',
      nodeId: null,
      startX: mx,
      startY: my,
      camX: cameraRef.current.x,
      camY: cameraRef.current.y,
      moved: false,
    };
  };

  const onMouseMove = (e: React.MouseEvent<HTMLCanvasElement>) => {
    const d = dragRef.current;
    if (!d.mode) return;
    const rect = e.currentTarget.getBoundingClientRect();
    const mx = e.clientX - rect.left;
    const my = e.clientY - rect.top;
    const dx = mx - d.startX;
    const dy = my - d.startY;
    if (Math.hypot(dx, dy) > 4) d.moved = true;
    const cam = cameraRef.current;
    if (d.mode === 'pan') {
      cam.x = d.camX + dx / cam.zoom;
      cam.y = d.camY + dy / cam.zoom;
      setRenderTick((t) => t + 1);
    } else if (d.mode === 'node' && d.nodeId) {
      const nd = visible.nodeById.get(d.nodeId);
      if (nd) {
        nd.x += dx / cam.zoom;
        nd.y += dy / cam.zoom;
        d.startX = mx;
        d.startY = my;
        setRenderTick((t) => t + 1);
      }
    }
  };

  const onMouseUp = (e: React.MouseEvent<HTMLCanvasElement>) => {
    const d = dragRef.current;
    dragRef.current = { mode: null, nodeId: null, startX: 0, startY: 0, camX: 0, camY: 0, moved: false };
    if (d.moved) return;
    const rect = e.currentTarget.getBoundingClientRect();
    const mx = e.clientX - rect.left;
    const my = e.clientY - rect.top;
    const hitNode = [...nodeHitRef.current].reverse().find(
      (n) => mx >= n.x && mx <= n.x + n.w && my >= n.y && my <= n.y + n.h,
    );
    if (hitNode) {
      setSelectedNodeId(hitNode.id);
      setSelectedEdgeId(null);
      return;
    }
    const hitEdge = edgeHitRef.current.find(
      (eg) => pointToQuadDist(mx, my, eg.x0, eg.y0, eg.cx, eg.cy, eg.x1, eg.y1) < 10,
    );
    if (hitEdge) {
      setSelectedEdgeId(hitEdge.id);
      setSelectedNodeId(null);
      return;
    }
    setSelectedNodeId(null);
    setSelectedEdgeId(null);
  };

  const onWheel = (e: React.WheelEvent<HTMLCanvasElement>) => {
    e.preventDefault();
    const factor = e.deltaY < 0 ? 1.12 : 0.89;
    cameraRef.current.zoom = Math.max(0.2, Math.min(3.5, cameraRef.current.zoom * factor));
    setRenderTick((t) => t + 1);
  };

  const selNode = selectedNodeId ? visible.nodeById.get(selectedNodeId) || null : null;
  const selEdge = selectedEdgeId ? visible.edges.find((e) => e.id === selectedEdgeId) || null : null;

  return (
    <div className={classes.root}>
      <div className={classes.toolbar}>
        <div className={classes.group}>
          <button
            type='button'
            className={`${classes.chip} ${coverageFilter === 'all' ? classes.chipActive : ''}`}
            onClick={() => setCoverageFilter('all')}
          >
            All ({model.counts.total})
          </button>
          {(['bound', 'uncovered', 'declared_only'] as CoverageState[]).map((st) => (
            <button
              key={st}
              type='button'
              className={`${classes.chip} ${coverageFilter === st ? classes.chipActive : ''}`}
              onClick={() => setCoverageFilter(coverageFilter === st ? 'all' : st)}
            >
              <span className={classes.dot} style={{ backgroundColor: COVERAGE_META[st].color }} />
              {COVERAGE_META[st].short} ({model.counts[st]})
            </button>
          ))}
        </div>

        <div className={classes.group}>
          {model.protocols.map((p) => (
            <button
              key={p}
              type='button'
              className={`${classes.chip} ${selectedProtos.has(p) ? classes.chipActive : ''}`}
              onClick={() => toggleProto(p)}
            >
              <span style={{ color: PROTOCOL_COLORS[p] || '#94a3b8', fontSize: 12, lineHeight: 1 }}>
                {PROTOCOL_SYMBOLS[p] || '·'}
              </span>
              {p}
            </button>
          ))}
        </div>

        {(model.counts.pq_ready > 0 || model.counts.pq_mixed > 0 || model.counts.pq_classical > 0) && (
          <div className={classes.group}>
            <button
              type='button'
              className={`${classes.chip} ${pqFilter === 'pq' ? classes.chipActive : ''}`}
              onClick={() => setPqFilter(pqFilter === 'pq' ? 'all' : 'pq')}
            >
              <span style={{ color: '#34d399' }}>★</span>
              PQ ({model.counts.pq_ready})
            </button>
            <button
              type='button'
              className={`${classes.chip} ${pqFilter === 'mixed' ? classes.chipActive : ''}`}
              onClick={() => setPqFilter(pqFilter === 'mixed' ? 'all' : 'mixed')}
            >
              <span style={{ color: '#f59e0b' }}>◐</span>
              Mixed ({model.counts.pq_mixed})
            </button>
            <button
              type='button'
              className={`${classes.chip} ${pqFilter === 'classic' ? classes.chipActive : ''}`}
              onClick={() => setPqFilter(pqFilter === 'classic' ? 'all' : 'classic')}
            >
              <span style={{ color: '#c2854b' }}>○</span>
              Classical ({model.counts.pq_classical})
            </button>
          </div>
        )}

        <div className={classes.group}>
          {(['workload', 'job', 'node', 'external'] as EntityKind[]).map((k) => (
            <button
              key={k}
              type='button'
              className={`${classes.chip} ${enabledKinds.has(k) ? classes.chipActive : ''}`}
              onClick={() => toggleKind(k)}
            >
              <span className={classes.dot} style={{ backgroundColor: ENTITY_META[k].color }} />
              {ENTITY_META[k].label}
            </button>
          ))}
        </div>

        <input
          type='text'
          className={classes.search}
          placeholder='Filter entity, proto, rule...'
          value={query}
          onChange={(e) => setQuery(e.target.value)}
        />
        <button
          type='button'
          className={`${classes.chip} ${showDeclared ? classes.chipActive : ''}`}
          onClick={() => setShowDeclared((v) => !v)}
        >
          Declared
        </button>
        <button
          type='button'
          className={`${classes.chip} ${showLabels ? classes.chipActive : ''}`}
          onClick={() => setShowLabels((v) => !v)}
        >
          Labels
        </button>
        <button type='button' className={classes.chip} onClick={fitView}>Fit</button>
        <div className={classes.statsBar}>
          {visible.nodes.length} entities · {visible.edges.length} edges · {model.sbobCount} SBoBs
        </div>
      </div>

      <div className={classes.stage} ref={stageRef}>
        <canvas
          ref={canvasRef}
          className={classes.canvas}
          onMouseDown={onMouseDown}
          onMouseMove={onMouseMove}
          onMouseUp={onMouseUp}
          onWheel={onWheel}
        />

        <div className={classes.legend}>
          {(['workload', 'job', 'node', 'external'] as EntityKind[]).map((k) => (
            <span key={k} style={{ display: 'inline-flex', alignItems: 'center', gap: 4 }}>
              <span className={classes.dot} style={{ backgroundColor: ENTITY_META[k].color }} />
              {ENTITY_META[k].label}
            </span>
          ))}
          <span style={{ color: '#475569' }}>|</span>
          <span style={{ color: '#22c55e' }}>— bound</span>
          <span style={{ color: '#ef4444' }}>— uncovered</span>
          <span style={{ color: '#38bdf8' }}>-- declared</span>
        </div>

        {(selNode || selEdge) && (
          <div className={classes.inspector}>
            <div className={classes.inspectorHeader}>
              <strong style={{ color: '#f8fafc' }}>
                {selNode ? selNode.label : `${selEdge.protocol}:${selEdge.port}`}
              </strong>
              <button
                type='button'
                className={classes.chip}
                onClick={() => { setSelectedNodeId(null); setSelectedEdgeId(null); }}
              >
                ×
              </button>
            </div>

            {selNode && (
              <>
                <div className={classes.kv}>
                  <span className={classes.kvKey}>Entity</span>
                  <span className={classes.kvVal}>{selNode.id}</span>
                  <span className={classes.kvKey}>Kind</span>
                  <span className={classes.kvVal}>
                    {selNode.kind}{selNode.workloadKind ? ` (${selNode.workloadKind})` : ''}
                  </span>
                  <span className={classes.kvKey}>Namespace</span>
                  <span className={classes.kvVal}>{selNode.namespace || '—'}</span>
                  <span className={classes.kvKey}>Fragment</span>
                  <span className={classes.kvVal}>{selNode.fragmentName || '—'}</span>
                  <span className={classes.kvKey}>Bound SBoB</span>
                  <span className={classes.kvVal} style={{ color: selNode.sbobName ? '#22c55e' : '#94a3b8' }}>
                    {selNode.sbobName || 'none'}
                  </span>
                  <span className={classes.kvKey}>Edges</span>
                  <span className={classes.kvVal}>
                    {selNode.coveredCount} covered · {selNode.uncoveredCount} uncovered
                    {' · '}{selNode.declaredOnlyCount} declared
                  </span>
                  <span className={classes.kvKey}>Traffic</span>
                  <span className={classes.kvVal}>{fmtBytes(selNode.bytesTotal)}</span>
                </div>
                <div>
                  {selNode.fragmentName && (
                    <a
                      className={classes.linkBtn}
                      href={buildUrl('dx/fragment_detail', { fragment_name: selNode.fragmentName })}
                    >
                      fragment_detail
                    </a>
                  )}
                  {selNode.sbobName && (
                    <a
                      className={classes.linkBtn}
                      href={buildUrl('dx/fragment_detail', { fragment_name: selNode.sbobName })}
                    >
                      sbob_detail
                    </a>
                  )}
                  {selNode.kind === 'node' && (
                    <a
                      className={classes.linkBtn}
                      href={buildUrl('px/node', { node: selNode.id.replace(/^node:/, '') })}
                    >
                      px/node
                    </a>
                  )}
                  {selNode.kind === 'workload' && selNode.namespace
                    && selNode.id.includes('/') && !selNode.sbobName && (
                    <a className={classes.linkBtn} href={buildUrl('px/pod', { pod: selNode.id })}>
                      px/pod
                    </a>
                  )}
                  {selNode.namespace && (
                    <a
                      className={classes.linkBtn}
                      href={buildUrl('dx/shadow_sbob', {
                        namespace: selNode.namespace,
                        container: selNode.container,
                      })}
                    >
                      shadow_sbob
                    </a>
                  )}
                </div>
              </>
            )}

            {selEdge && (
              <>
                <div style={{ marginBottom: 8 }}>
                  <span
                    className={classes.chip}
                    style={{
                      borderColor: COVERAGE_META[selEdge.coverage].color,
                      color: COVERAGE_META[selEdge.coverage].color,
                    }}
                  >
                    {COVERAGE_META[selEdge.coverage].label}
                  </span>
                </div>
                <div className={classes.kv}>
                  <span className={classes.kvKey}>Source</span>
                  <span className={classes.kvVal}>{selEdge.src}</span>
                  <span className={classes.kvKey}>Destination</span>
                  <span className={classes.kvVal}>{selEdge.dst}</span>
                  <span className={classes.kvKey}>Protocol</span>
                  <span className={classes.kvVal}>
                    {selEdge.protocol} (port {selEdge.port || 'any'}{selEdge.ssl ? ', TLS' : ''})
                  </span>
                  <span className={classes.kvKey}>Direction</span>
                  <span className={classes.kvVal}>{selEdge.direction}</span>
                  <span className={classes.kvKey}>Connections</span>
                  <span className={classes.kvVal}>{selEdge.connCount}</span>
                  <span className={classes.kvKey}>Bytes</span>
                  <span className={classes.kvVal}>
                    {fmtBytes(selEdge.bytesSent)} sent · {fmtBytes(selEdge.bytesRecv)} recv
                  </span>
                  <span className={classes.kvKey}>SBoB</span>
                  <span className={classes.kvVal}>{selEdge.sbobName || '—'}</span>
                  <span className={classes.kvKey}>Reason</span>
                  <span className={classes.kvVal}>{selEdge.matchReason}</span>
                  {selEdge.pqState !== 'none' && (
                    <>
                      <span className={classes.kvKey}>Quantum Ready</span>
                      <span
                        className={classes.kvVal}
                        style={{
                          color: selEdge.pqState === 'pq'
                            ? '#34d399'
                            : selEdge.pqState === 'mixed'
                              ? '#f59e0b'
                              : '#c2854b',
                          fontWeight: 600,
                        }}
                      >
                        {selEdge.pqState === 'pq'
                          ? `YES (all ${selEdge.pqCount} PQ hybrid)`
                          : selEdge.pqState === 'mixed'
                            ? `MIXED (${selEdge.pqCount} PQ / ${selEdge.classicCount} classical)`
                            : `NO (all ${selEdge.classicCount} classical)`}
                      </span>
                      <span className={classes.kvKey}>TLS Version</span>
                      <span className={classes.kvVal}>{selEdge.tlsVersion || '—'}</span>
                      <span className={classes.kvKey}>Cipher Suite</span>
                      <span className={classes.kvVal}>{selEdge.tlsCipher || '—'}</span>
                      <span className={classes.kvKey}>Key Exchange</span>
                      <span className={classes.kvVal}>{selEdge.tlsGroup || 'none'}</span>
                    </>
                  )}
                </div>
                {selEdge.matchedRule && (
                  <div className={classes.codeBox}>{selEdge.matchedRule}</div>
                )}
                <div>
                  {selEdge.sbobName && (
                    <a
                      className={classes.linkBtn}
                      href={buildUrl('dx/fragment_detail', { fragment_name: selEdge.sbobName })}
                    >
                      sbob_detail
                    </a>
                  )}
                  {selEdge.pqReady >= 0 && (
                    <a className={classes.linkBtn} href={buildUrl('dx/tls_handshakes', {})}>
                      dx/tls_handshakes
                    </a>
                  )}
                  {PROTO_SCRIPT_MAP[selEdge.protocol] && (
                    <a className={classes.linkBtn} href={buildUrl(PROTO_SCRIPT_MAP[selEdge.protocol], {})}>
                      {PROTO_SCRIPT_MAP[selEdge.protocol]}
                    </a>
                  )}
                </div>
              </>
            )}
          </div>
        )}
      </div>
    </div>
  );
});

SbobTopologyWidget.displayName = 'SbobTopologyWidget';

export const TopologyWidget: React.FC<TopologyWidgetProps> = React.memo(({ data, propagatedArgs }) => {
  const resultsCtx = React.useContext(ResultsContext);
  const isIncidentMode = React.useMemo(
    () => isIncidentTopologyRows(data || [])
      || Boolean(resultsCtx?.tables?.has('facts'))
      || Boolean(resultsCtx?.tables?.has('incidents'))
      || Boolean(resultsCtx?.tables?.has('all_edges')),
    [data, resultsCtx?.tables],
  );
  if (isIncidentMode) {
    return <IncidentTopologyView data={data || []} propagatedArgs={propagatedArgs} />;
  }
  return <SbobTopologyWidget data={data} propagatedArgs={propagatedArgs} />;
});
TopologyWidget.displayName = 'TopologyWidget';
