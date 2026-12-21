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

import { MockedProvider } from '@apollo/client/testing';
import { Table, TableBody } from '@mui/material';
import { ThemeProvider } from '@mui/material/styles';
import { render, screen } from '@testing-library/react';

import { DARK_THEME, SnackbarProvider } from 'app/components';

import { UserDisplay, UserRow } from './org-users';

describe('UserRow RBAC controls', () => {
  const baseUser: UserDisplay = {
    id: 'user-1',
    name: 'Alice Admin',
    email: 'alice@test.com',
    isApproved: true,
    dataAccessRole: 'every_day_debug',
    isOrgAdmin: false,
  };

  function renderRow(isCurrentUserOrgAdmin: boolean) {
    return render(
      <ThemeProvider theme={DARK_THEME}>
        <SnackbarProvider>
          <MockedProvider mocks={[]} addTypename={false}>
            <Table>
              <TableBody>
                <UserRow
                  user={baseUser}
                  numUsers={2}
                  domainName='test.com'
                  isCurrentUserOrgAdmin={isCurrentUserOrgAdmin}
                />
              </TableBody>
            </Table>
          </MockedProvider>
        </SnackbarProvider>
      </ThemeProvider>,
    );
  }

  it('disables role and org admin controls for non-admins', () => {
    renderRow(false);
    const adminBtn = screen.getByRole('button', { name: 'Member' }) as HTMLButtonElement;
    const roleSelect = screen.getByLabelText('Data access role for alice@test.com');
    expect(adminBtn.disabled).toBe(true);
    expect(roleSelect.getAttribute('aria-disabled')).toBe('true');
  });

  it('enables role and org admin controls for org admins', () => {
    renderRow(true);
    const adminBtn = screen.getByRole('button', { name: 'Member' }) as HTMLButtonElement;
    const roleSelect = screen.getByLabelText('Data access role for alice@test.com');
    expect(adminBtn.disabled).toBe(false);
    expect(roleSelect.getAttribute('aria-disabled')).not.toBe('true');
  });
});
