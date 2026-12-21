import * as React from 'react';

import { makeStyles, createStyles } from '@mui/styles';
import { Theme } from '@mui/material/styles';

import { LiveRouteContext } from 'app/containers/App/live-routing';
import { GraphDisplay } from 'app/containers/live-widgets/graph/graph';

const useStyles = makeStyles((theme: Theme) => createStyles({
  root: {
    position: 'relative',
    display: 'flex',
    flexDirection: 'column',
    width: '100%',
    height: '100%',
    minHeight: 280,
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
    padding: '7px 10px',
    backgroundColor: '#181d25',
    borderBottom: '1px solid #262e3a',
    fontSize: 11,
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
    padding: '2px 8px',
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
    padding: '2px 8px',
    fontSize: 11,
    width: 140,
    outline: 'none',
    '&:focus': {
      borderColor: '#38bdf8',
    },
  },
  stage: {
    position: 'relative',
    flex: 1,
    minHeight: 220,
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
  statsBar: {
    marginLeft: 'auto',
    color: '#94a3b8',
    fontSize: 11,
    whiteSpace: 'nowrap',
  },
  inspector: {
    position: 'absolute',
    top: 8,
    right: 8,
    bottom: 8,
    width: 280,
    backgroundColor: 'rgba(22, 27, 35, 0.96)',
    border: '1px solid #303a49',
    borderRadius: 8,
    padding: 10,
    overflowY: 'auto',
    fontSize: 11,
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
    gridTemplateColumns: '84px 1fr',
    gap: '4px 8px',
    marginBottom: 8,
  },
  kvKey: {
    color: '#94a3b8',
  },
  kvVal: {
    color: '#e2e8f0',
    wordBreak: 'break-all',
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
  emptyOverlay: {
    position: 'absolute',
    inset: 0,
    display: 'flex',
    flexDirection: 'column',
    alignItems: 'center',
    justifyContent: 'center',
    gap: 6,
    color: '#cbd5e1',
    pointerEvents: 'none',
    textAlign: 'center',
    padding: 16,
  },
  emptyTitle: {
    fontSize: 14,
    fontWeight: 600,
    color: '#e2e8f0',
  },
  emptySub: {
    fontSize: 12,
    color: '#94a3b8',
  },
}));

interface RelNode {
  id: string;
  label: string;
  color: string;
  depth: number;
  x: number;
  y: number;
  inDeg: number;
  outDeg: number;
  weight: number;
  extra: Record<string, any>;
}

interface RelEdge {
  id: string;
  from: string;
  to: string;
  label: string;
  relation: string;
  weight: number;
  color: string;
  raw: Record<string, any>;
}

const RELATION_PALETTE = [
  '#38bdf8', '#22c55e', '#a78bfa', '#f59e0b', '#ec4899',
  '#2dd4bf', '#f97316', '#818cf8', '#fde047', '#ef4444',
];

function semanticColor(text: string, fallbackIdx = 0): string {
  const s = text.toLowerCase();
  if (!s) return RELATION_PALETTE[fallbackIdx % RELATION_PALETTE.length];
  if (s === 'r0001') return '#f97316';
  if (s === 'r0002') return '#fde047';
  if (s === 'r0004') return '#7c3aed';
  if (s === 'r0005') return '#14b8a6';
  if (s === 'r0006') return '#818cf8';
  if (s === 'r0007') return '#64748b';
  if (s === 'r0011') return '#2563eb';
  if (s === 'r0012') return '#06b6d4';
  if (s === 'r0040') return '#c084fc';
  if (s === 'r1017') return '#ef4444';
  if (s === 'r1018') return '#a3e635';
  if (s === 'r1019') return '#d6d3d1';
  if (s === 'r1032') return '#ec4899';
  if (s.includes('bound_sbob') || s.startsWith('sbob:') || s === 'bound' || s === 'covered') return '#22c55e';
  if (s.includes('uncovered') || s === 'residual' || s.includes('alert:rogue') || s.includes('rogue') || s === 'flagged') return '#ef4444';
  if (s.startsWith('alert:') || s === 'alert') return '#f59e0b';
  if (s.includes('sql') || s.includes('pg')) return '#818cf8';
  if (s.includes('conn')) return '#2dd4bf';
  if (s.includes('runtime')) return '#a78bfa';
  if (s.includes('learned')) return '#22d3ee';
  if (s.includes('dns') || s.includes('domain') || s.includes('external') || s === 'resolves') return '#38bdf8';
  if (s.includes('exec') || s.includes('process')) return '#f97316';
  if (s.includes('open') || s.includes('file')) return '#fde047';
  if (s.includes('ingress')) return '#06b6d4';
  if (s.includes('egress') || s.includes('net')) return '#3b82f6';
  if (s.includes('capabilit')) return '#c084fc';
  if (s.includes('syscall')) return '#e879f9';
  return '#2dd4bf';
}

function asStr(v: unknown): string {
  if (v === null || v === undefined) return '';
  return String(v).trim();
}

function asNum(v: unknown): number {
  const n = Number(v);
  return Number.isFinite(n) ? n : 0;
}

function shortLabel(s: string): string {
  const t = s.trim();
  if (t.startsWith('{') && t.includes('"queries"')) {
    try {
      const parsed = JSON.parse(t);
      const q0 = parsed?.queries?.[0]?.name;
      if (q0) {
        const clean = String(q0).replace(/\.+$/, '');
        return clean.length > 34 ? `dns:${clean.slice(0, 31)}...` : `dns:${clean}`;
      }
    } catch {
      const m = t.match(/"name":"([^"]+)"/);
      if (m && m[1]) {
        const clean = m[1].replace(/\.+$/, '');
        return clean.length > 34 ? `dns:${clean.slice(0, 31)}...` : `dns:${clean}`;
      }
    }
  }
  if (t.length > 36) return `${t.slice(0, 33)}...`;
  return t;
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

function buildRelGraph(data: Array<Record<string, any>>, display: GraphDisplay) {
  const fromCol = display.adjacencyList?.fromColumn || 'from_entity';
  const toCol = display.adjacencyList?.toColumn || 'to_entity';
  const weightCol = display.edgeWeightColumn || '';
  const labelCol = display.edgeLabelColumn || '';

  const nodeMap = new Map<string, RelNode>();
  const edges: RelEdge[] = [];
  const relSet = new Map<string, number>();

  const upsert = (id: string, relHint: string) => {
    const ex = nodeMap.get(id);
    if (ex) return ex;
    const nd: RelNode = {
      id,
      label: shortLabel(id),
      color: semanticColor(id.includes(':') ? id : relHint || id),
      depth: 0,
      x: 0,
      y: 0,
      inDeg: 0,
      outDeg: 0,
      weight: 0,
      extra: {},
    };
    nodeMap.set(id, nd);
    return nd;
  };

  data.forEach((row, idx) => {
    const from = asStr(row[fromCol]);
    const to = asStr(row[toCol]);
    if (!from || !to) return;
    const rawRel = labelCol ? asStr(row[labelCol]) : '';
    const rel = rawRel || 'edge';
    const w = weightCol ? Math.max(0, asNum(row[weightCol])) : 1;
    const color = labelCol ? semanticColor(rawRel, idx) : semanticColor(to, idx);
    const fn = upsert(from, '');
    const tn = upsert(to, rawRel);
    fn.outDeg += 1;
    tn.inDeg += 1;
    fn.weight += w;
    tn.weight += w;
    const edgeLabel = labelCol && weightCol
      ? (w > 0 ? `${rel} (${w})` : rel)
      : (labelCol ? rel : (weightCol && w > 0 ? String(w) : ''));
    edges.push({
      id: `re_${idx}`,
      from,
      to,
      label: edgeLabel,
      relation: rel,
      weight: w,
      color,
      raw: row,
    });
    relSet.set(rel, (relSet.get(rel) || 0) + 1);
  });

  const nodes = Array.from(nodeMap.values());
  const adj = new Map<string, string[]>();
  for (const e of edges) {
    const arr = adj.get(e.from) || [];
    arr.push(e.to);
    adj.set(e.from, arr);
  }
  const roots = nodes.filter((n) => n.inDeg === 0).sort((a, b) => b.outDeg - a.outDeg);
  const visited = new Set<string>();
  const queue: Array<{ id: string; d: number }> = [];
  for (const r of roots) {
    r.depth = 0;
    visited.add(r.id);
    queue.push({ id: r.id, d: 0 });
  }
  let head = 0;
  while (head < queue.length) {
    const cur = queue[head];
    head += 1;
    for (const nxt of (adj.get(cur.id) || [])) {
      if (!visited.has(nxt)) {
        visited.add(nxt);
        const nd = nodeMap.get(nxt);
        if (nd) nd.depth = Math.min(8, cur.d + 1);
        queue.push({ id: nxt, d: cur.d + 1 });
      }
    }
  }
  const byDepth = new Map<number, RelNode[]>();
  let maxDepth = 0;
  for (const nd of nodes) {
    maxDepth = Math.max(maxDepth, nd.depth);
    const list = byDepth.get(nd.depth) || [];
    list.push(nd);
    byDepth.set(nd.depth, list);
  }
  const maxPerCol = Math.max(1, ...Array.from(byDepth.values()).map((l) => l.length));
  const rowSpacing = maxPerCol > 24 ? 32 : maxPerCol > 12 ? 40 : 50;
  let xCursor = 0;
  for (let d = 0; d <= maxDepth; d += 1) {
    const list = byDepth.get(d);
    if (!list || list.length === 0) continue;
    list.sort((a, b) => {
      if (a.color !== b.color) return a.color.localeCompare(b.color);
      if (b.weight !== a.weight) return b.weight - a.weight;
      return a.id.localeCompare(b.id);
    });
    const subCols = list.length > 18 ? Math.min(5, Math.ceil(list.length / 16)) : 1;
    const perSub = Math.ceil(list.length / subCols);
    const subW = 240;
    const colH = (perSub - 1) * rowSpacing;
    list.forEach((nd, i) => {
      const sc = Math.floor(i / perSub);
      const sr = i % perSub;
      nd.x = xCursor + sc * subW;
      nd.y = sr * rowSpacing - colH / 2;
    });
    xCursor += subCols * subW + (subCols > 1 ? 140 : 120);
  }
  const midOffset = (xCursor - 120) / 2;
  for (const nd of nodes) {
    nd.x -= midOffset;
  }

  return {
    nodes,
    edges,
    relations: Array.from(relSet.entries()).sort((a, b) => b[1] - a[1]),
  };
}

export interface RelationGraphWidgetProps {
  data: Array<Record<string, any>>;
  display: GraphDisplay;
  propagatedArgs?: Record<string, any>;
}

export const RelationGraphWidget: React.FC<RelationGraphWidgetProps> = React.memo(({
  data, display, propagatedArgs,
}) => {
  const classes = useStyles();
  const routeCtx = React.useContext(LiveRouteContext);
  const clusterName = routeCtx?.clusterName || '';
  const startTime = (propagatedArgs?.start_time as string) || '-6h';
  const dsn = (propagatedArgs?.clickhouse_dsn as string) || '';

  const graph = React.useMemo(() => buildRelGraph(data || [], display), [data, display]);
  const [relFilter, setRelFilter] = React.useState<string>('all');
  const [query, setQuery] = React.useState('');
  const [showLabels, setShowLabels] = React.useState(true);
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
  const edgeHitRef = React.useRef<Array<{ id: string; x0: number; y0: number; cx: number; cy: number; x1: number; y1: number }>>([]);

  const visible = React.useMemo(() => {
    const q = query.trim().toLowerCase();
    const nodeById = new Map<string, RelNode>();
    for (const nd of graph.nodes) nodeById.set(nd.id, nd);
    const edges = graph.edges.filter((e) => {
      if (relFilter !== 'all' && e.relation !== relFilter) return false;
      if (q) {
        const hay = `${e.from} ${e.to} ${e.relation} ${e.label}`.toLowerCase();
        if (!hay.includes(q)) return false;
      }
      return true;
    });
    const used = new Set<string>();
    for (const e of edges) {
      used.add(e.from);
      used.add(e.to);
    }
    const nodes = graph.nodes.filter((nd) => used.has(nd.id));
    return { nodes, edges, nodeById };
  }, [graph, relFilter, query]);

  const fitView = React.useCallback(() => {
    const el = stageRef.current;
    if (!el || visible.nodes.length === 0) return;
    const rect = el.getBoundingClientRect();
    let minX = Infinity;
    let maxX = -Infinity;
    let minY = Infinity;
    let maxY = -Infinity;
    for (const nd of visible.nodes) {
      minX = Math.min(minX, nd.x - 140);
      maxX = Math.max(maxX, nd.x + 140);
      minY = Math.min(minY, nd.y - 30);
      maxY = Math.max(maxY, nd.y + 30);
    }
    const spanX = Math.max(240, maxX - minX);
    const spanY = Math.max(180, maxY - minY);
    const z = Math.max(0.22, Math.min(1.15, Math.min((rect.width - 50) / spanX, (rect.height - 44) / spanY)));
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
    const ro = new ResizeObserver(() => fitView());
    ro.observe(el);
    return () => ro.disconnect();
  }, [graph, fitView]);

  React.useEffect(() => {
    const canvas = canvasRef.current;
    const stage = stageRef.current;
    if (!canvas || !stage) return;
    const rect = stage.getBoundingClientRect();
    const dpr = window.devicePixelRatio || 1;
    const w = Math.max(180, Math.floor(rect.width));
    const h = Math.max(180, Math.floor(rect.height));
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
    for (let gx = 0; gx < w; gx += 40) {
      ctx.beginPath();
      ctx.moveTo(gx, 0);
      ctx.lineTo(gx, h);
      ctx.stroke();
    }
    for (let gy = 0; gy < h; gy += 40) {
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

    const edgeHits: typeof edgeHitRef.current = [];
    for (const e of visible.edges) {
      const sNode = visible.nodeById.get(e.from);
      const dNode = visible.nodeById.get(e.to);
      if (!sNode || !dNode) continue;
      const p0 = toScreen(sNode.x, sNode.y);
      const p1 = toScreen(dNode.x, dNode.y);
      const isSel = selectedEdgeId === e.id;
      const touchesSel = selectedNodeId !== null && (e.from === selectedNodeId || e.to === selectedNodeId);
      const dimmed = (selectedNodeId !== null && !touchesSel) || (selectedEdgeId !== null && !isSel);
      const midX = (p0.sx + p1.sx) / 2;
      const cx = midX;
      const cy = p0.sy + (p1.sy - p0.sy) * 0.25;
      const lw = isSel ? 3 : Math.max(1.2, Math.min(4, 1 + Math.log10(e.weight + 1) * 0.9));

      ctx.save();
      ctx.globalAlpha = dimmed ? 0.14 : isSel ? 1 : 0.78;
      ctx.strokeStyle = e.color;
      ctx.lineWidth = lw;
      ctx.beginPath();
      ctx.moveTo(p0.sx, p0.sy);
      ctx.quadraticCurveTo(cx, cy, p1.sx, p1.sy);
      ctx.stroke();

      const tA = 0.78;
      const u = 1 - tA;
      const ax = u * u * p0.sx + 2 * u * tA * cx + tA * tA * p1.sx;
      const ay = u * u * p0.sy + 2 * u * tA * cy + tA * tA * p1.sy;
      const tx = 2 * u * (cx - p0.sx) + 2 * tA * (p1.sx - cx);
      const ty = 2 * u * (cy - p0.sy) + 2 * tA * (p1.sy - cy);
      const ang = Math.atan2(ty, tx);
      const sz = isSel ? 7 : 5.5;
      ctx.fillStyle = e.color;
      ctx.beginPath();
      ctx.moveTo(ax, ay);
      ctx.lineTo(ax - sz * Math.cos(ang - 0.45), ay - sz * Math.sin(ang - 0.45));
      ctx.lineTo(ax - sz * Math.cos(ang + 0.45), ay - sz * Math.sin(ang + 0.45));
      ctx.closePath();
      ctx.fill();

      if (e.label && ((showLabels && cam.zoom >= 0.45 && visible.edges.length <= 40 && !dimmed) || isSel)) {
        const mx = 0.25 * p0.sx + 0.5 * cx + 0.25 * p1.sx;
        const my = 0.25 * p0.sy + 0.5 * cy + 0.25 * p1.sy;
        ctx.font = '600 9px Roboto, sans-serif';
        const tw = ctx.measureText(e.label).width + 8;
        ctx.fillStyle = '#0e1217';
        ctx.strokeStyle = e.color;
        ctx.lineWidth = 1;
        ctx.beginPath();
        ctx.roundRect(mx - tw / 2, my - 7, tw, 14, 4);
        ctx.fill();
        ctx.stroke();
        ctx.fillStyle = '#f8fafc';
        ctx.textAlign = 'center';
        ctx.textBaseline = 'middle';
        ctx.fillText(e.label, mx, my + 0.5);
      }
      ctx.restore();
      edgeHits.push({ id: e.id, x0: p0.sx, y0: p0.sy, cx, cy, x1: p1.sx, y1: p1.sy });
    }
    edgeHitRef.current = edgeHits;

    const nodeHits: typeof nodeHitRef.current = [];
    for (const nd of visible.nodes) {
      const { sx, sy } = toScreen(nd.x, nd.y);
      const isSel = selectedNodeId === nd.id;
      const connected = selectedNodeId === null || isSel || visible.edges.some(
        (e) => (e.from === selectedNodeId && e.to === nd.id) || (e.to === selectedNodeId && e.from === nd.id),
      );
      const fontSize = Math.max(9.5, Math.min(12, 11 * Math.max(0.85, cam.zoom)));
      ctx.font = `${isSel ? '700' : '500'} ${fontSize}px Roboto, sans-serif`;
      const tw = ctx.measureText(nd.label).width;
      const bw = Math.max(66, tw + 24);
      const bh = 24;
      const rx = sx - bw / 2;
      const ry = sy - bh / 2;

      ctx.save();
      ctx.globalAlpha = connected ? 1 : 0.25;
      ctx.fillStyle = isSel ? '#243041' : '#1b222c';
      ctx.strokeStyle = isSel ? '#f8fafc' : nd.color;
      ctx.lineWidth = isSel ? 2.2 : 1.5;
      ctx.beginPath();
      ctx.roundRect(rx, ry, bw, bh, 6);
      ctx.fill();
      ctx.stroke();

      ctx.fillStyle = nd.color;
      ctx.beginPath();
      ctx.arc(rx + 10, sy, 3.3, 0, Math.PI * 2);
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

  const buildUrl = (script: string, params: Record<string, string>) => {
    const q = new URLSearchParams({ script, start_time: startTime, ...params });
    if (dsn && script.startsWith('dx/')) q.set('clickhouse_dsn', dsn);
    return `/live/clusters/${encodeURIComponent(clusterName)}?${q.toString()}`;
  };

  const linksForNode = (id: string) => {
    const out: Array<{ label: string; href: string }> = [];
    if (id.startsWith('sbob:')) {
      out.push({ label: 'fragment_detail', href: buildUrl('dx/fragment_detail', { fragment_name: id.slice(5) }) });
    } else if (id.startsWith('runtime:') || id.startsWith('learned:')) {
      const name = id.slice(id.indexOf(':') + 1);
      out.push({ label: 'fragment_detail', href: buildUrl('dx/fragment_detail', { fragment_name: name }) });
    } else if (id.startsWith('alert:')) {
      out.push({ label: 'rule_detail', href: buildUrl('dx/rule_detail', {}) });
    } else if (id.includes('/') && !id.includes(' ')) {
      const [a, b] = id.split('/');
      out.push({ label: 'shadow_sbob', href: buildUrl('dx/shadow_sbob', { workload: a, container: b }) });
    }
    return out;
  };

  const onMouseDown = (e: React.MouseEvent<HTMLCanvasElement>) => {
    const rect = e.currentTarget.getBoundingClientRect();
    const mx = e.clientX - rect.left;
    const my = e.clientY - rect.top;
    const hitNode = [...nodeHitRef.current].reverse().find(
      (n) => mx >= n.x && mx <= n.x + n.w && my >= n.y && my <= n.y + n.h,
    );
    dragRef.current = {
      mode: hitNode ? 'node' : 'pan',
      nodeId: hitNode ? hitNode.id : null,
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
    cameraRef.current.zoom = Math.max(0.18, Math.min(3.5, cameraRef.current.zoom * factor));
    setRenderTick((t) => t + 1);
  };

  const selNode = selectedNodeId ? visible.nodeById.get(selectedNodeId) || null : null;
  const selEdge = selectedEdgeId ? visible.edges.find((e) => e.id === selectedEdgeId) || null : null;

  return (
    <div className={classes.root}>
      <div className={classes.toolbar}>
        {graph.relations.length > 1 && (
          <div className={classes.group}>
            <button
              type="button"
              className={`${classes.chip} ${relFilter === 'all' ? classes.chipActive : ''}`}
              onClick={() => setRelFilter('all')}
            >
              All ({graph.edges.length})
            </button>
            {graph.relations.slice(0, 8).map(([rel, count]) => (
              <button
                key={rel}
                type="button"
                className={`${classes.chip} ${relFilter === rel ? classes.chipActive : ''}`}
                onClick={() => setRelFilter(relFilter === rel ? 'all' : rel)}
              >
                <span className={classes.dot} style={{ backgroundColor: semanticColor(rel) }} />
                {rel} ({count})
              </button>
            ))}
          </div>
        )}
        <input
          type="text"
          className={classes.search}
          placeholder="Filter node, relation..."
          value={query}
          onChange={(e) => setQuery(e.target.value)}
        />
        <button
          type="button"
          className={`${classes.chip} ${showLabels ? classes.chipActive : ''}`}
          onClick={() => setShowLabels((v) => !v)}
        >
          Labels
        </button>
        <button type="button" className={classes.chip} onClick={fitView}>Fit</button>
        <div className={classes.statsBar}>
          {visible.nodes.length} nodes · {visible.edges.length} edges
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

        {visible.nodes.length === 0 && (
          <div className={classes.emptyOverlay} data-testid='relation-graph-empty'>
            <div className={classes.emptyTitle}>
              {graph.nodes.length === 0 ? 'No data returned by query' : 'No matching nodes or edges'}
            </div>
            <div className={classes.emptySub}>
              {graph.nodes.length === 0
                ? 'Check the selected namespace, time range, or filters.'
                : 'Clear the filter to see all results.'}
            </div>
          </div>
        )}

        {(selNode || selEdge) && (
          <div className={classes.inspector}>
            <div className={classes.inspectorHeader}>
              <strong style={{ color: '#f8fafc' }}>{selNode ? selNode.label : selEdge.relation}</strong>
              <button
                type="button"
                className={classes.chip}
                onClick={() => { setSelectedNodeId(null); setSelectedEdgeId(null); }}
              >
                ×
              </button>
            </div>

            {selNode && (
              <>
                <div className={classes.kv}>
                  <span className={classes.kvKey}>ID</span>
                  <span className={classes.kvVal}>{selNode.id}</span>
                  <span className={classes.kvKey}>Depth</span>
                  <span className={classes.kvVal}>{selNode.depth}</span>
                  <span className={classes.kvKey}>Degree</span>
                  <span className={classes.kvVal}>{selNode.inDeg} in · {selNode.outDeg} out</span>
                  <span className={classes.kvKey}>Weight</span>
                  <span className={classes.kvVal}>{selNode.weight}</span>
                </div>
                <div>
                  {linksForNode(selNode.id).map((lnk) => (
                    <a key={lnk.label} className={classes.linkBtn} href={lnk.href}>
                      {lnk.label}
                    </a>
                  ))}
                </div>
              </>
            )}

            {selEdge && (
              <div className={classes.kv}>
                <span className={classes.kvKey}>From</span>
                <span className={classes.kvVal}>{selEdge.from}</span>
                <span className={classes.kvKey}>To</span>
                <span className={classes.kvVal}>{selEdge.to}</span>
                <span className={classes.kvKey}>Relation</span>
                <span className={classes.kvVal}>{selEdge.relation}</span>
                <span className={classes.kvKey}>Weight</span>
                <span className={classes.kvVal}>{selEdge.weight}</span>
              </div>
            )}
          </div>
        )}
      </div>
    </div>
  );
});

RelationGraphWidget.displayName = 'RelationGraphWidget';
