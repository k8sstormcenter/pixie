import * as React from 'react';

import { ThemeProvider } from '@mui/material/styles';
import { fireEvent, render, screen } from '@testing-library/react';

import { DARK_THEME } from 'app/components';
import { LiveRouteContext } from 'app/containers/App/live-routing';
import { GraphDisplay } from 'app/containers/live-widgets/graph/graph';

import { RelationGraphWidget } from './relation-graph-widget';

const DISPLAY_SPEC: GraphDisplay = {
  '@type': 'types.px.dev/px.vispb.Graph',
  adjacencyList: {
    fromColumn: 'from_entity',
    toColumn: 'to_entity',
  },
  edgeWeightColumn: 'bytes_total',
};

const ROUTE_CTX = {
  clusterName: 'test-cluster',
  scriptId: 'px/net_flow_graph',
  args: {},
  embedState: { widget: null, isEmbedded: false, disableTimePicker: false },
  push: jest.fn(),
};

function renderGraph(data: Array<Record<string, any>>) {
  return render(
    <ThemeProvider theme={DARK_THEME}>
      <LiveRouteContext.Provider value={ROUTE_CTX}>
        <RelationGraphWidget data={data} display={DISPLAY_SPEC} />
      </LiveRouteContext.Provider>
    </ThemeProvider>,
  );
}

describe('<RelationGraphWidget />', () => {
  it('shows empty query state when data is empty', () => {
    renderGraph([]);
    expect(screen.getByTestId('relation-graph-empty')).toBeTruthy();
    expect(screen.getByText('No data returned by query')).toBeTruthy();
    expect(screen.getByText('0 nodes · 0 edges')).toBeTruthy();
  });

  it('shows empty query state when rows lack from/to entities', () => {
    renderGraph([
      { from_entity: '', to_entity: 'svc-b', bytes_total: 10 },
      { from_entity: 'pod-a', to_entity: '', bytes_total: 20 },
    ]);
    expect(screen.getByText('No data returned by query')).toBeTruthy();
    expect(screen.getByText('0 nodes · 0 edges')).toBeTruthy();
  });

  it('hides empty overlay for valid edges and shows filter empty state when filtered out', () => {
    renderGraph([
      { from_entity: 'pod-a', to_entity: 'svc-b', bytes_total: 42 },
    ]);
    expect(screen.queryByTestId('relation-graph-empty')).toBeNull();
    expect(screen.getByText('2 nodes · 1 edges')).toBeTruthy();

    const search = screen.getByPlaceholderText('Filter node, relation...');
    fireEvent.change(search, { target: { value: 'does-not-exist' } });

    expect(screen.getByText('No matching nodes or edges')).toBeTruthy();
    expect(screen.getByText('0 nodes · 0 edges')).toBeTruthy();
  });
});
