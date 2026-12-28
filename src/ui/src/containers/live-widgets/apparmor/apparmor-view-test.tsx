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

import { act, fireEvent, render, screen } from '@testing-library/react';

import { AppArmorView } from './apparmor-view';

describe('AppArmorView split divider', () => {
  const sampleProfiles = [
    {
      event_time: '2026-12-27T14:00:00Z',
      namespace: 'sim-redis',
      workload_kind: 'Deployment',
      workload_name: 'sim-redis',
      container: 'redis',
      workload_strategy: 'RollingUpdate',
      replicas: 1,
      source_profile: 'sim-redis/redis-bound',
      managed_by: 'user',
      complain_profile: 'redis-sbob-complain',
      enforce_profile: 'redis-sbob-enforce',
      attached_profile: 'redis-sbob-complain',
      attached_mode: 'Complain',
      attached_spec_checksum: '11111111aaaa',
      latest_spec_checksum: '11111111aaaa',
      spo_version: 'v1.1.3',
      spo_status: 'Installed',
      complain_installed_nodes: 1,
      enforce_installed_nodes: 1,
      nodes_total: 1,
      pods_attached: 1,
      pods_total: 1,
      observation_seconds: 120,
      enforce_overlap_warnings: JSON.stringify({
        lines: [
          {
            id: 'r1',
            dimension: 'exec',
            in_sbob: true,
            sbob_syntax: 'exec: /usr/local/bin/redis-server',
            apparmor_syntax: '/usr/local/bin/redis-server ixr',
            selinux_syntax: '—',
          },
        ],
      }),
    },
  ];

  beforeEach(() => {
    window.localStorage.clear();
  });

  it('supports dragging, clamping, persisting, resetting, and keyboard resizing', () => {
    render(<AppArmorView data={sampleProfiles} />);
    const sep = screen.getByRole('separator', { name: 'Resize workload and profile panels' });
    expect(sep.getAttribute('aria-valuenow')).toBe('38');

    const mainEl = sep.parentElement as HTMLElement;
    jest.spyOn(mainEl, 'getBoundingClientRect').mockReturnValue({
      left: 0,
      top: 0,
      right: 1000,
      bottom: 600,
      width: 1000,
      height: 600,
      x: 0,
      y: 0,
      toJSON: () => ({}),
    });

    const dispatchWindowPointer = (type: 'pointermove' | 'pointerup', clientX: number) => {
      act(() => {
        const ev = new MouseEvent(type, { bubbles: true, cancelable: true, clientX });
        window.dispatchEvent(ev);
      });
    };

    fireEvent.pointerDown(sep, { clientX: 380, pointerId: 1 });
    dispatchWindowPointer('pointermove', 600);
    dispatchWindowPointer('pointerup', 600);
    expect(sep.getAttribute('aria-valuenow')).toBe('60');
    expect(window.localStorage.getItem('px-lsm-split-pct')).toBe('60');

    fireEvent.pointerDown(sep, { clientX: 600, pointerId: 1 });
    dispatchWindowPointer('pointermove', 50);
    dispatchWindowPointer('pointerup', 50);
    expect(sep.getAttribute('aria-valuenow')).toBe('18');
    expect(window.localStorage.getItem('px-lsm-split-pct')).toBe('18');

    fireEvent.pointerDown(sep, { clientX: 180, pointerId: 1 });
    dispatchWindowPointer('pointermove', 950);
    dispatchWindowPointer('pointerup', 950);
    expect(sep.getAttribute('aria-valuenow')).toBe('82');
    expect(window.localStorage.getItem('px-lsm-split-pct')).toBe('82');

    fireEvent.keyDown(sep, { key: 'ArrowLeft' });
    expect(sep.getAttribute('aria-valuenow')).toBe('79');
    fireEvent.keyDown(sep, { key: 'ArrowRight' });
    expect(sep.getAttribute('aria-valuenow')).toBe('82');

    fireEvent.doubleClick(sep);
    expect(sep.getAttribute('aria-valuenow')).toBe('38');
    expect(window.localStorage.getItem('px-lsm-split-pct')).toBe('38');
  });

  it('surfaces Blocked attachment status and sanitized message without forbidden terms', () => {
    const blockedProfiles = [
      {
        ...sampleProfiles[0],
        image_digest: `docker.io/library/redis@sha256:${'c'.repeat(64)}`,
        attachment_phase: 'Blocked',
        attachment_message: 'SPO profile not ready=false: expectedImageDigest mismatch',
      },
    ];
    const { container } = render(<AppArmorView data={blockedProfiles} />);
    const alertEl = screen.getByRole('alert');
    expect(alertEl.textContent).toContain('Attachment Blocked:');
    expect(alertEl.textContent).toContain('expectedImageDigest mismatch');
    expect(container.textContent).not.toMatch(/\b(SPO|Telemetry|looking safe|safe|ready)\b/i);
  });

  it('collapses spec.subtract rules by default and labels them accurately instead of Not in SBoB', () => {
    const withSubtract = [
      {
        ...sampleProfiles[0],
        enforce_overlap_warnings: JSON.stringify({
          lines: [
            {
              id: 'exec-0',
              dimension: 'exec',
              in_sbob: true,
              sbob_syntax: 'exec: /usr/local/bin/redis-server',
              apparmor_syntax: '/usr/local/bin/redis-server ix,',
              selinux_syntax: '—',
              apparmor_convertible: true,
              apparmor_map_note: '= Match',
            },
            {
              id: 'exec-1',
              dimension: 'exec',
              in_sbob: true,
              sbob_syntax: 'exec: /bin/cat',
              apparmor_syntax: '/bin/cat ix,',
              selinux_syntax: '—',
              apparmor_convertible: true,
              apparmor_map_note: '= Match',
            },
            {
              id: 'sub-exec-0',
              dimension: 'exec',
              in_sbob: false,
              sbob_syntax: 'exec: /*/apk',
              apparmor_syntax: '/*/apk ix,',
              selinux_syntax: '—',
              apparmor_convertible: true,
              apparmor_map_note: '≠ Subtracted',
            },
          ],
        }),
      },
    ];
    const { container } = render(<AppArmorView data={withSubtract} />);
    expect(screen.queryByText('exec: /*/apk')).toBeNull();
    expect(screen.queryByRole('button', { name: /SBoB Overlay/i })).toBeNull();
    const toggle = screen.getByRole('button', { name: /1 subtracted rule\(s\)/i });
    fireEvent.click(toggle);
    expect(screen.getByText('exec: /*/apk')).toBeTruthy();
    expect(screen.getByText('omitted (default-deny)')).toBeTruthy();
    expect(screen.getByText('≠ Subtracted (omitted in profile spec)')).toBeTruthy();
    expect(container.textContent).not.toContain('Not in SBoB');
    expect(container.textContent).not.toMatch(/\b(SPO|Telemetry|looking safe|safe|ready)\b/i);

    fireEvent.click(screen.getByLabelText('Allow exec: /*/apk'));
    expect(screen.getByRole('button', { name: 'SBoB Overlay (1)' })).toBeTruthy();
    expect(screen.queryByRole('button', { name: /subtracted rule\(s\)/i })).toBeNull();
    expect(screen.getByText('exec: /*/apk')).toBeTruthy();
    expect(screen.getAllByText('= Match')).toHaveLength(3);

    fireEvent.click(screen.getByLabelText('Allow exec: /bin/cat'));
    expect(screen.getByText('exec: /bin/cat')).toBeTruthy();
    expect(screen.getByText('≠ Subtracted')).toBeTruthy();
    expect(screen.queryByRole('button', { name: /subtracted rule\(s\)/i })).toBeNull();
    expect(screen.getByRole('button', { name: 'SBoB Overlay (2)' })).toBeTruthy();
  });
});
