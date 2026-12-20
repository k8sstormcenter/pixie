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
import { createStyles, makeStyles } from '@mui/styles';

import { VizierTable } from 'app/api';
import { formatBySemType } from 'app/containers/format-data/format-data';
import { WidgetDisplay } from 'app/containers/live/vis';

export interface StatChartDisplay extends WidgetDisplay {
  readonly title: string;
  readonly stat: {
    readonly value: string;
  };
}

export interface StatChartProps {
  title?: string;
  display: StatChartDisplay;
  table: VizierTable;
  data: any[];
}

const useStyles = makeStyles((theme: Theme) => createStyles({
  root: {
    position: 'relative',
    height: '100%',
    boxSizing: 'border-box',
    padding: '0 14px',
    borderRadius: theme.shape.borderRadius,
    display: 'flex',
    justifyContent: 'flex-start',
    alignItems: 'center',
    gap: 12,
  },
  accent: {
    width: 3,
    height: '58%',
    minHeight: 22,
    borderRadius: 2,
    flexShrink: 0,
  },
  body: {
    display: 'flex',
    flexDirection: 'row',
    alignItems: 'baseline',
    gap: 10,
    minWidth: 0,
    overflow: 'hidden',
  },
  title: {
    fontSize: '0.78rem',
    color: theme.palette.text.secondary,
    whiteSpace: 'nowrap',
    overflow: 'hidden',
    textOverflow: 'ellipsis',
  },
  label: {
    fontSize: '1.55rem',
    fontWeight: 700,
    lineHeight: 1.1,
    color: theme.palette.text.primary,
    whiteSpace: 'nowrap',
  },
  labelUnits: {
    marginLeft: 3,
    fontSize: '0.72rem',
    fontWeight: 500,
    color: theme.palette.text.secondary,
  },
}), { name: 'StatChart' });

function accentForTitle(t: string): string {
  const s = t.toLowerCase();
  if (s.includes('bound') || s.includes('covered')) return '#22c55e';
  if (s.includes('residual') || s.includes('outside') || s.includes('uncovered')) return '#ef4444';
  if (s.includes('alert') || s.includes('uncomparable') || s.includes('unpaired')) return '#f59e0b';
  if (s.includes('node') || s.includes('signed') || s.includes('host')) return '#a78bfa';
  return '#38bdf8';
}

export const StatChart = React.memo<StatChartProps>(({
  title,
  display,
  table,
  data,
}) => {
  const classes = useStyles();

  const { stat: { value: yAxis }, title: innerTitle } = display;
  const valueST = table.relation.getColumnsList().find(col => col.getColumnName() === yAxis).getColumnSemanticType();
  const label = data.length > 0
    ? formatBySemType(valueST, data[data.length - 1][yAxis])
    : formatBySemType(valueST, 0);
  const accent = accentForTitle(innerTitle || title || '');

  return (
    <div className={classes.root} data-title={title}>
      <span className={classes.accent} style={{ backgroundColor: accent }} />
      <div className={classes.body}>
        <span className={classes.label}>
          {label.val}
          {label.units ? <span className={classes.labelUnits}>{label.units}</span> : null}
        </span>
        <span className={classes.title}>{innerTitle}</span>
      </div>
    </div>
  );
});
StatChart.displayName = 'StatChart';
