import * as React from 'react';

import { ThemeProvider } from '@mui/material/styles';
import { render, screen } from '@testing-library/react';

import { DARK_THEME } from 'app/components';

import { TableSummary } from './query-result-viewer';

function renderSummary(props: React.ComponentProps<typeof TableSummary>) {
  return render(
    <ThemeProvider theme={DARK_THEME}>
      <TableSummary {...props} />
    </ThemeProvider>,
  );
}

describe('<TableSummary />', () => {
  it('shows empty state when numRows is 0 even with positive visible range', () => {
    renderSummary({ visibleStart: 1, visibleStop: 1, numRows: 0, isOverload: false });
    expect(screen.getByText('No records to show')).toBeTruthy();
  });

  it('shows empty state when numRows is 0 and visible range is 0..0', () => {
    renderSummary({ visibleStart: 0, visibleStop: 0, numRows: 0, isOverload: false });
    expect(screen.getByText('No records to show')).toBeTruthy();
  });

  it('shows empty state when visibleStop is less than visibleStart', () => {
    renderSummary({ visibleStart: 2, visibleStop: 1, numRows: 5, isOverload: false });
    expect(screen.getByText('No records to show')).toBeTruthy();
  });

  it('caps displayed record count to numRows when viewport exceeds data', () => {
    renderSummary({ visibleStart: 0, visibleStop: 9, numRows: 5, isOverload: false });
    expect(screen.getByText('Showing 5 records')).toBeTruthy();
  });

  it('shows visible range out of total when data exceeds viewport', () => {
    const { container } = renderSummary({ visibleStart: 0, visibleStop: 14, numRows: 100, isOverload: false });
    expect(container.textContent).toBe('Showing 1 - 15 out of 100 records');
  });

  it('includes overload warning when isOverload is true', () => {
    const { container } = renderSummary({ visibleStart: 0, visibleStop: 4, numRows: 5, isOverload: true });
    expect(container.textContent).toContain('Showing 5 records');
    expect(container.textContent).toContain('keeping only latest to reduce memory pressure');
  });
});
