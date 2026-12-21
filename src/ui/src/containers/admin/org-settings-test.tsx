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

import { MockedProvider, MockedResponse } from '@apollo/client/testing';
import { ThemeProvider } from '@mui/material/styles';
import { render, screen, waitFor } from '@testing-library/react';

import OrgContext from 'app/common/org-context';
import { DARK_THEME } from 'app/components';

import { GET_ORG_SETTINGS_QUERY, OrgSettings } from './org-settings';

function renderOrgSettings(mocks: MockedResponse[]) {
  const orgValue = {
    org: {
      id: 'org-1',
      name: 'test-org',
      domainName: 'test.com',
      idePaths: [],
    },
  };
  return render(
    <ThemeProvider theme={DARK_THEME}>
      <MockedProvider mocks={mocks} addTypename={false}>
        <OrgContext.Provider value={orgValue}>
          <OrgSettings />
        </OrgContext.Provider>
      </MockedProvider>
    </ThemeProvider>,
  );
}

describe('OrgSettings', () => {
  it('disables P2 scrubbing toggle for non-admin users', async () => {
    const mocks: MockedResponse[] = [
      {
        request: { query: GET_ORG_SETTINGS_QUERY },
        result: {
          data: {
            org: {
              id: 'org-1',
              name: 'test-org',
              enableApprovals: false,
              p2ScrubbingEnabled: false,
            },
            user: {
              id: 'user-1',
              isOrgAdmin: false,
            },
          },
        },
      },
    ];

    renderOrgSettings(mocks);
    await waitFor(() => {
      expect(screen.getByText('P2 Sensitive Data Scrubbing')).toBeTruthy();
    });

    const buttons = screen.getAllByRole('button', { name: 'Enable' }) as HTMLButtonElement[];
    expect(buttons).toHaveLength(2);
    expect(buttons[0].disabled).toBe(false);
    expect(buttons[1].disabled).toBe(true);
    expect(screen.queryByRole('link', { name: 'Open dx/p2_privacy view' })).toBeNull();
  });

  it('enables P2 scrubbing toggle for org admins and shows override description', async () => {
    const mocks: MockedResponse[] = [
      {
        request: { query: GET_ORG_SETTINGS_QUERY },
        result: {
          data: {
            org: {
              id: 'org-1',
              name: 'test-org',
              enableApprovals: false,
              p2ScrubbingEnabled: true,
            },
            user: {
              id: 'user-1',
              isOrgAdmin: true,
            },
          },
        },
      },
    ];

    renderOrgSettings(mocks);
    await waitFor(() => {
      expect(screen.getByText(/Enabled \(Org-Wide Override\)/)).toBeTruthy();
    });

    const disableBtn = screen.getByRole('button', { name: 'Disable' }) as HTMLButtonElement;
    expect(disableBtn.disabled).toBe(false);
    const privacyLink = screen.getByRole('link', { name: 'Open dx/p2_privacy view' }) as HTMLAnchorElement;
    expect(privacyLink.getAttribute('href')).toBe('/live?script=dx%2Fp2_privacy');
  });
});
