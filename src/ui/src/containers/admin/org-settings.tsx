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

import { gql, useMutation, useQuery } from '@apollo/client';
import {
  Button,
  Link,
  Table,
  TableBody,
  TableHead,
  TableRow,
} from '@mui/material';
import { Theme } from '@mui/material/styles';
import { createStyles, makeStyles } from '@mui/styles';

import OrgContext from 'app/common/org-context';
import { InviteLinkReset } from 'app/containers/admin/invite-link-reset';
import { GQLOrgInfo } from 'app/types/schema';

import {
  StyledTableCell, StyledTableHeaderCell,
} from './utils';

const useStyles = makeStyles((theme: Theme) => createStyles({
  root: {
    width: '100%',
    maxWidth: theme.breakpoints.values.lg,
    margin: '0 auto',
  },
  tableHeadRow: {
    '& > th': {
      fontWeight: 'normal',
      textTransform: 'uppercase',
      color: theme.palette.foreground.grey4,
    },
  },
  error: {
    padding: theme.spacing(1),
  },
  button: {
    width: theme.spacing(12),
  },
}), { name: 'OrgSettings' });

type OrgSettingsDisplay = Pick<GQLOrgInfo, 'id' | 'name' | 'enableApprovals' | 'p2ScrubbingEnabled'>;

export const GET_ORG_SETTINGS_QUERY = gql`
  query getSettingsForCurrentOrg{
    org {
      id
      name
      enableApprovals
      p2ScrubbingEnabled
    }
    user {
      id
      isOrgAdmin
    }
  }
`;

export const UPDATE_ORG_SETTINGS_MUTATION = gql`
  mutation UpdateOrgApprovalSetting ($orgID: ID!, $enableApprovals: Boolean, $p2ScrubbingEnabled: Boolean) {
    UpdateOrgSettings(
      orgID: $orgID,
      orgSettings: { enableApprovals: $enableApprovals, p2ScrubbingEnabled: $p2ScrubbingEnabled }
    ) {
      id
      name
      enableApprovals
      p2ScrubbingEnabled
    }
  }
`;

const P2_SCRUB_ENABLED_DESC =
  'Enabled (Org-Wide Override). All sensitive PII, credentials, cookies, tokens, and secret parameters ' +
  'are scrubbed before entering ClickHouse and across all UI/CLI/API queries for every user ' +
  '(including Sensitive Data Access). Unlocks the dx/p2_privacy view.';

const P2_SCRUB_DISABLED_DESC =
  'Disabled (default). Everyday Debug users receive P2-scrubbed query results; Sensitive Data Access ' +
  'users can inspect unredacted payloads, and raw forensic payloads are retained in ClickHouse.';

export const OrgSettings = React.memo(() => {
  const classes = useStyles();

  const { org: { domainName } } = React.useContext(OrgContext);

  const { data, loading, error } = useQuery<{
    org: OrgSettingsDisplay;
    user: { id: string; isOrgAdmin: boolean };
  }>(
    GET_ORG_SETTINGS_QUERY,
    // To avoid a confusing desync, ignore the cache on first fetch.
    { pollInterval: 60000, fetchPolicy: 'network-only', nextFetchPolicy: 'cache-and-network' },
  );
  const org = data?.org;
  const isCurrentUserOrgAdmin = data?.user?.isOrgAdmin ?? false;

  const [updateOrgSettings] = useMutation<
  { UpdateOrgSettings: OrgSettingsDisplay },
  { orgID: string; enableApprovals?: boolean; p2ScrubbingEnabled?: boolean }
  >(
    UPDATE_ORG_SETTINGS_MUTATION,
  );

  const toggleApprovals = React.useCallback(() => {
    if (!org) return;
    updateOrgSettings({
      optimisticResponse: {
        UpdateOrgSettings: {
          id: org.id,
          name: org.name,
          enableApprovals: !org.enableApprovals,
          p2ScrubbingEnabled: org.p2ScrubbingEnabled,
        },
      },
      variables: { orgID: org.id, enableApprovals: !org.enableApprovals },
    }).then();
  }, [org, updateOrgSettings]);

  const toggleP2Scrubbing = React.useCallback(() => {
    if (!org) return;
    updateOrgSettings({
      optimisticResponse: {
        UpdateOrgSettings: {
          id: org.id,
          name: org.name,
          enableApprovals: org.enableApprovals,
          p2ScrubbingEnabled: !org.p2ScrubbingEnabled,
        },
      },
      variables: { orgID: org.id, p2ScrubbingEnabled: !org.p2ScrubbingEnabled },
    }).then();
  }, [org, updateOrgSettings]);

  if (loading) {
    return <div className={classes.error}>Loading...</div>;
  }
  if (error) {
    return <div className={classes.error}>{error.toString()}</div>;
  }

  return (
    <div className={classes.root}>
      <Table>
        <TableHead>
          <TableRow className={classes.tableHeadRow}>
            <StyledTableHeaderCell>Setting</StyledTableHeaderCell>
            <StyledTableHeaderCell>Description</StyledTableHeaderCell>
            <StyledTableHeaderCell>Action</StyledTableHeaderCell>
          </TableRow>
        </TableHead>
        <TableBody>
          <TableRow key='approvals'>
            <StyledTableCell>Approvals</StyledTableCell>
            <StyledTableCell>
              {
                org.enableApprovals
                  ? 'Disabling will allow any user who registers in the org to log in and use Pixie without approval.'
                  : 'Enabling will require each user who registers in the org to be approved before they can log in.'
              }
            </StyledTableCell>
            <StyledTableCell>
              <Button
                className={classes.button}
                onClick={toggleApprovals}
                variant='outlined'
                color='primary'
              >
                { org.enableApprovals ? 'Disable' : 'Enable' }
              </Button>
            </StyledTableCell>
          </TableRow>
          <TableRow key='p2-scrubbing'>
            <StyledTableCell>P2 Sensitive Data Scrubbing</StyledTableCell>
            <StyledTableCell>
              { org.p2ScrubbingEnabled ? P2_SCRUB_ENABLED_DESC : P2_SCRUB_DISABLED_DESC }
              {org.p2ScrubbingEnabled && (
                <>
                  {' '}
                  <Link href='/live?script=dx%2Fp2_privacy' color='secondary' underline='hover'>
                    Open dx/p2_privacy view
                  </Link>
                </>
              )}
            </StyledTableCell>
            <StyledTableCell>
              <Button
                className={classes.button}
                onClick={toggleP2Scrubbing}
                disabled={!isCurrentUserOrgAdmin}
                variant='outlined'
                color='primary'
              >
                { org.p2ScrubbingEnabled ? 'Disable' : 'Enable' }
              </Button>
            </StyledTableCell>
          </TableRow>
        </TableBody>
      </Table>
      {!domainName && <InviteLinkReset orgID={org?.id} />}
    </div>
  );
});
OrgSettings.displayName = 'OrgSettings';
