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

import { alpha } from '@mui/material';
import { Theme } from '@mui/material/styles';
import { createStyles, makeStyles } from '@mui/styles';

import { ROW_RETENTION_LIMIT, VizierTable } from 'app/api';
import { WidgetDisplay } from 'app/containers/live/vis';
import { CompleteColumnDef, LiveDataTable } from 'app/containers/live-data-table/live-data-table';
import { ResultsContext, useLatestRowCount } from 'app/context/results-context';
import { Arguments } from 'app/utils/args-utils';

const useStyles = makeStyles(({ spacing, typography, palette }: Theme) => createStyles({
  root: {
    height: '100%',
    display: 'flex',
    flexDirection: 'column',
    overflowX: 'hidden',
    // Bypass the padding of the parent <Paper>, but keep the rounding of the border
    margin: spacing(-0.75),
    marginTop: 0,
    borderBottomLeftRadius: 'inherit',
    borderBottomRightRadius: 'inherit',
  },
  table: {
    display: 'flex',
    flexGrow: 1,
  },
  tableSummary: {
    marginTop: spacing(1.5),
    marginBottom: spacing(0.5),
    paddingTop: spacing(1),
    paddingRight: spacing(1),
    textAlign: 'right',
    ...typography.subtitle2,
  },
  tableSummaryExtern: { // For when this is sent up to a widget titlebar
    ...typography.caption,
    color: palette.foreground.one,

    '& $overload': { color: palette.foreground.three },
    '& $muted': { color: palette.foreground.three },
  },
  externalControls: {
    display: 'flex',
    flexFlow: 'row nowrap',
    gap: spacing(1),
    justifyContent: 'flex-end',
    alignItems: 'center',
  },
  filterBar: {
    display: 'flex',
    alignItems: 'center',
    gap: 4,
  },
  filterSelect: {
    backgroundColor: '#12161c',
    color: '#cbd5e1',
    border: '1px solid #303a49',
    borderRadius: 4,
    padding: '2px 4px',
    fontSize: 11,
    maxWidth: 110,
    outline: 'none',
  },
  filterInput: {
    backgroundColor: '#12161c',
    color: '#e2e8f0',
    border: '1px solid #303a49',
    borderRadius: 4,
    padding: '2px 7px',
    fontSize: 11,
    width: 118,
    outline: 'none',
    '&:focus': {
      borderColor: '#38bdf8',
    },
  },
  filterClear: {
    backgroundColor: 'transparent',
    color: '#94a3b8',
    border: 'none',
    cursor: 'pointer',
    fontSize: 13,
    lineHeight: 1,
    padding: '0 2px',
    '&:hover': {
      color: '#ffffff',
    },
  },
  overload: {
    fontStyle: 'italic',
    color: alpha(palette.foreground.one, 0.8),
  },
  muted: {
    color: alpha(palette.foreground.one, 0.8),
  },
}), { name: 'QueryResultViewer' });

export const TableSummary = React.memo<{
  visibleStart: number, visibleStop: number, numRows: number, isOverload: boolean,
}>(({
  visibleStart, visibleStop, numRows, isOverload,
}) => {
  const classes = useStyles();

  const overloadWarning = isOverload
    ? <span className={classes.overload}>{' (keeping only latest to reduce memory pressure)'}</span>
    : '';

  const count = visibleStop - visibleStart + 1;

  if (numRows <= 0 || count <= 0) {
    return <span>No records to show</span>;
  } else if (count >= numRows) {
    return <>
      <span>Showing {numRows} records</span>
      {overloadWarning}
    </>;
  } else {
    return (
      <span>
        Showing {visibleStart + 1} - {visibleStop + 1}
        <span className={classes.muted}>{' out of '}</span>
        {numRows} records
        {overloadWarning}
      </span>
    );
  }
});
TableSummary.displayName = 'TableSummary';

export interface QueryResultTableDisplay extends WidgetDisplay {
  gutterColumn?: string,
}

export interface QueryResultTableProps {
  display: QueryResultTableDisplay;
  table: VizierTable;
  propagatedArgs: Arguments;
  customGutters?: Array<CompleteColumnDef>;
  /** If set, controls including the table summary will be rendered to this ref instead of underneath the table */
  setExternalControls?: React.RefCallback<React.ReactNode>;
}

export const QueryResultTable = React.memo<QueryResultTableProps>(({
  display, table, propagatedArgs, customGutters, setExternalControls,
}) => {
  const classes = useStyles();
  const { streaming } = React.useContext(ResultsContext);

  // Ensures the summary updates while streaming queries.
  const numRows = useLatestRowCount(table.name);
  const isOverload = streaming && numRows >= ROW_RETENTION_LIMIT;

  const [colFilters, setColFilters] = React.useState<Record<string, string>>({});
  const onColumnFilterChange = React.useCallback((colId: string, value: string) => {
    setColFilters((prev) => {
      if (!value) {
        if (!(colId in prev)) return prev;
        const next = { ...prev };
        delete next[colId];
        return next;
      }
      return { ...prev, [colId]: value };
    });
  }, []);
  const clearAllFilters = React.useCallback(() => setColFilters({}), []);
  const activeFilterEntries = React.useMemo(
    () => Object.entries(colFilters).filter(([, v]) => v.trim().length > 0),
    [colFilters],
  );
  const parseQuantity = (rawNum: string, unit: string): number => {
    const n = Number(rawNum);
    if (!Number.isFinite(n)) return NaN;
    const u = unit.toLowerCase();
    if (u === 'kb' || u === 'kib' || u === 'k') return n * 1024;
    if (u === 'mb' || u === 'mib' || u === 'm') return n * 1024 * 1024;
    if (u === 'gb' || u === 'gib' || u === 'g') return n * 1024 * 1024 * 1024;
    if (u === 'b') return n;
    if (u === 'ns') return n;
    if (u === 'us' || u === 'µs') return n * 1000;
    if (u === 'ms') return n * 1000000;
    if (u === 's' || u === 'sec') return n * 1000000000;
    if (u === 'min') return n * 60000000000;
    if (u === 'h' || u === 'hr') return n * 3600000000000;
    return n;
  };
  const filteredRows = React.useMemo(() => {
    if (activeFilterEntries.length === 0) return undefined;
    return table.rows.filter((row) => activeFilterEntries.every(([col, raw]) => {
      const q = raw.trim();
      const v = row[col];
      if (v === null || v === undefined) return false;
      const cmp = q.match(/^(>=|<=|!=|>|<|=)\s*(-?\d+(?:\.\d+)?)\s*([a-zA-Zµ]*)$/);
      if (cmp) {
        const num = Number(v);
        const rhs = parseQuantity(cmp[2], cmp[3]);
        if (Number.isFinite(num) && Number.isFinite(rhs)) {
          if (cmp[1] === '>') return num > rhs;
          if (cmp[1] === '>=') return num >= rhs;
          if (cmp[1] === '<') return num < rhs;
          if (cmp[1] === '<=') return num <= rhs;
          if (cmp[1] === '!=') return num !== rhs;
          return num === rhs;
        }
      }
      if (q.toLowerCase() === 'true' || q.toLowerCase() === 'false') {
        if (typeof v === 'boolean') return String(v) === q.toLowerCase();
      }
      const s = typeof v === 'object' ? JSON.stringify(v) : String(v);
      return s.toLowerCase().includes(q.toLowerCase());
    }));
  }, [table, activeFilterEntries]);
  const activeRowCount = filteredRows ? filteredRows.length : numRows;

  const [visibleStart, setVisibleStart] = React.useState(0);
  const [visibleStop, setVisibleStop] = React.useState(0);

  const onRowsRendered = React.useCallback(({ visibleStartIndex, visibleStopIndex }) => {
    setVisibleStart(visibleStartIndex);
    setVisibleStop(visibleStopIndex);
  }, []);

  const [globalControls, setGlobalControls] = React.useState<React.ReactNode>(null);
  const globalControlsRef = React.useCallback((el: React.ReactNode) => { setGlobalControls(el); }, []);

  React.useEffect(() => {
    if (setExternalControls) {
      setExternalControls(
        <div className={classes.externalControls}>
          {activeFilterEntries.length > 0 && (
            <button
              type="button"
              className={classes.filterClear}
              onClick={clearAllFilters}
              style={{
                border: '1px solid #38bdf8',
                borderRadius: 4,
                padding: '2px 7px',
                fontSize: 11,
                color: '#38bdf8',
              }}
            >
              Clear filters ({activeFilterEntries.length})
            </button>
          )}
          <div className={classes.tableSummaryExtern}>
            <TableSummary
              visibleStart={visibleStart}
              visibleStop={visibleStop}
              numRows={activeRowCount}
              isOverload={isOverload}
            />
          </div>
          {globalControls}
        </div>,
      );
    }
  }, [
    setExternalControls, isOverload, activeRowCount, visibleStart, visibleStop, globalControls,
    activeFilterEntries.length, clearAllFilters, classes.filterClear, classes.tableSummaryExtern,
    classes.externalControls,
  ]);

  // To reduce how many components update when scrolling
  const defaultSummary = React.useMemo(() => {
    if (setExternalControls) return null;
    return (
      <div className={classes.tableSummary}>
        <TableSummary
          visibleStart={visibleStart}
          visibleStop={visibleStop}
          numRows={activeRowCount}
          isOverload={isOverload}
        />
      </div>
    );
  }, [setExternalControls, classes.tableSummary, visibleStart, visibleStop, activeRowCount, isOverload]);

  // This gets memoized too, since scrolling should _only_ be updating the innermost <List /> and the summary.
  // Without this, the entire context stack in between the two wastes as much as 8ms per scroll event changing nothing.
  return React.useMemo(() => (
    <div className={classes.root}>
      <div className={classes.table}>
        <LiveDataTable
          table={table}
          filteredRows={filteredRows}
          columnFilters={colFilters}
          onColumnFilterChange={onColumnFilterChange}
          gutterColumns={[display.gutterColumn, ...(customGutters ?? [])].filter(g => g)}
          propagatedArgs={propagatedArgs}
          onRowsRendered={onRowsRendered}
          setExternalControls={setExternalControls ? globalControlsRef : null}
        />
      </div>
      {defaultSummary}
    </div>
  ), [
    classes.root, classes.table, defaultSummary, customGutters, display.gutterColumn, globalControlsRef,
    onRowsRendered, propagatedArgs, setExternalControls, table, filteredRows, colFilters, onColumnFilterChange,
  ]);
});
QueryResultTable.displayName = 'QueryResultTable';
