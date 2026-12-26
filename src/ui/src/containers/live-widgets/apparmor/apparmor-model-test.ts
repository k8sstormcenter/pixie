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

import {
  buildAppArmorCatalog,
  buildAppArmorSwitchPlan,
  isAppArmorProfileColumns,
  splitAppArmorNullHat,
} from './apparmor-model';

describe('apparmor-model', () => {
  it('detects dx/apparmor profile columns without matching standard tables', () => {
    expect(isAppArmorProfileColumns(['namespace', 'pod', 'status'])).toBe(false);
    expect(isAppArmorProfileColumns([
      'namespace', 'workload_name', 'complain_profile', 'enforce_profile', 'attached_mode', 'spo_status',
    ])).toBe(true);
  });

  it('preserves raw ALLOWED/AUDIT/DENIED kernel statuses, null-hats, policy notes, and spec drift', () => {
    expect(splitAppArmorNullHat('redis-sbob-complain//null-/usr/bin/chown')).toEqual({
      rootProfile: 'redis-sbob-complain',
      hatChild: '/usr/bin/chown',
    });

    const profileRows = [
      {
        event_time: '2026-12-26T14:00:00Z',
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
        latest_spec_checksum: '22222222bbbb',
        spo_version: 'v1.1.3',
        spo_status: 'Installed',
        complain_installed_nodes: 1,
        enforce_installed_nodes: 1,
        nodes_total: 1,
        pods_attached: 1,
        pods_total: 1,
        observation_seconds: 8600,
        starts_under_profile: 2,
        restarts_under_profile: 0,
        allowed_events: 99,
        audit_events: 0,
        denied_events: 14,
        nodes_log_reporting: 1,
        ratelimit_suppressed: 31,
      },
      {
        event_time: '2026-12-26T14:00:00Z',
        namespace: 'cert-manager',
        workload_kind: 'Deployment',
        workload_name: 'cert-manager',
        container: 'cert-manager-controller',
        managed_by: 'bob',
        source_profile: 'cert-manager/shadow-cert-manager',
        attached_mode: 'none',
        spo_status: 'Pending',
        nodes_total: 1,
      },
    ];
    const noteRows = [
      {
        namespace: 'sim-redis',
        workload_kind: 'Deployment',
        workload_name: 'sim-redis',
        container: 'redis',
        category: 'allowed_beyond',
        note_text: 'SPO includes abstractions/base in every profile',
      },
      {
        namespace: 'sim-redis',
        workload_kind: 'Deployment',
        workload_name: 'sim-redis',
        container: 'redis',
        category: 'enforce_differences',
        note_text: 'SPO adds deny rules on /proc only in Enforce mode',
      },
    ];
    const eventRows = [
      {
        namespace: 'sim-redis',
        workload_name: 'sim-redis',
        container: 'redis',
        profile: 'redis-sbob-complain//null-/usr/bin/chown',
        status: 'ALLOWED',
        mode_at_observation: 'Complain',
        operation: 'getattr',
        class: 'file',
        comm: 'chown',
        target: '/etc/nsswitch.conf',
        requested_mask: 'r',
        denied_mask: 'r',
        count: 18,
      },
      {
        namespace: 'sim-redis',
        workload_name: 'sim-redis',
        container: 'redis',
        profile: 'redis-sbob-enforce',
        status: 'DENIED',
        mode_at_observation: 'Enforce',
        operation: 'open',
        class: 'file',
        comm: 'cp',
        target: '/etc/shadow',
        requested_mask: 'r',
        denied_mask: 'r',
        count: 6,
      },
    ];

    const catalog = buildAppArmorCatalog(profileRows, noteRows, eventRows);
    expect(catalog).toHaveLength(2);
    const redis = catalog[0];
    expect(redis.isUserAuthoredBound).toBe(true);
    expect(redis.newerProfileAvailable).toBe(true);
    expect(redis.allowedBeyondCount).toBe(1);
    expect(redis.enforceDifferencesCount).toBe(1);
    expect(redis.events).toHaveLength(2);
    expect(redis.events[0].status).toBe('ALLOWED');
    expect(redis.events[0].hatChild).toBe('/usr/bin/chown');
    expect(redis.events[1].status).toBe('DENIED');

    const blockPlan = buildAppArmorSwitchPlan(redis, 'Enforce');
    expect(blockPlan.canExecuteOperatorSwitch).toBe(true);
    expect(blockPlan.targetProfile).toBe('redis-sbob-enforce');
    expect(blockPlan.operatorManifestYaml).toContain('kind: AppArmorAttachment');
    expect(blockPlan.rolloutNotices.some((n) => n.includes('replicas=1'))).toBe(true);
    expect(blockPlan.rolloutNotices.some((n) => n.includes('suppressed 31'))).toBe(true);

    const shadowPlan = buildAppArmorSwitchPlan(catalog[1], 'Enforce');
    expect(shadowPlan.canExecuteOperatorSwitch).toBe(false);
    expect(shadowPlan.blockReason).toContain('managed-by=user');
    expect(catalog[1].spoVersion).toBe('');
  });

  it('maps unexpected kernel status strings to UNKNOWN rather than ALLOWED', () => {
    const catalog = buildAppArmorCatalog(
      [
        {
          namespace: 'sim-redis',
          workload_kind: 'Deployment',
          workload_name: 'sim-redis',
          container: 'redis',
          managed_by: 'user',
          complain_profile: 'redis-sbob-complain',
          enforce_profile: 'redis-sbob-enforce',
          attached_mode: 'Complain',
          spo_status: 'Installed',
          nodes_total: 1,
        },
      ],
      [],
      [
        {
          namespace: 'sim-redis',
          workload_name: 'sim-redis',
          container: 'redis',
          profile: 'redis-sbob-complain',
          status: 'CORRUPT_STATUS',
          operation: 'open',
          comm: 'redis-server',
          target: '/data/dump.rdb',
          count: 1,
        },
      ],
    );
    expect(catalog[0].events).toHaveLength(1);
    expect(catalog[0].events[0].status).toBe('UNKNOWN');
  });

  it('ingests live ClickHouse dx_apparmor_profiles and dx_apparmor_events DDL columns', () => {
    expect(isAppArmorProfileColumns([
      'namespace', 'workload_name', 'complain_profile', 'enforce_profile', 'active_mode', 'spo_status',
    ])).toBe(true);

    const catalog = buildAppArmorCatalog(
      [
        {
          event_time: '2026-12-26 11:55:36.545338000',
          hostname: 'node-1',
          namespace: 'sim-redis',
          workload_kind: 'Deployment',
          workload_name: 'sim-redis',
          container: 'redis',
          sbob_name: 'sim-redis/sim-redis-redis',
          complain_profile: 'redis-sbob-complain',
          enforce_profile: 'redis-sbob-enforce',
          active_profile: 'redis-sbob-complain',
          active_mode: 'Complain',
          spo_status: 'Installed',
          nodes_installed: 1,
          nodes_total: 1,
          pods_attached: 1,
          pods_total: 1,
          observation_seconds: 1080,
          allowed_events: 188,
          audit_events: 0,
          denied_events: 0,
          nodes_log_reporting: 1,
          ratelimit_suppressed: 0,
          not_expressed_count: 47,
          subtract_unexpressed_count: 156,
          subtract_overlapping_allow_count: 37,
          enforce_overlap_warnings: '[]',
          enforce_differences_summary:
            'Includes abstractions/base (allowed beyond SBoB); Enforce adds deny rules on /proc.',
        },
      ],
      [],
      [
        {
          hostname: 'node-1',
          namespace: 'sim-redis',
          workload_name: 'sim-redis',
          container: 'redis',
          profile: 'redis-sbob-complain//null-/usr/bin/uname',
          action: 'ALLOWED',
          operation: 'getattr',
          comm: 'uname',
          name: '/etc/ld.so.cache',
          requested_mask: 'r',
          denied_mask: 'r',
          count: 2,
        },
      ],
    );

    expect(catalog).toHaveLength(1);
    const rec = catalog[0];
    expect(rec.isUserAuthoredBound).toBe(true);
    expect(rec.attachedMode).toBe('Complain');
    expect(rec.allowedBeyondCount).toBe(37);
    expect(rec.notExpressedCount).toBe(203);
    expect(rec.enforceDifferencesCount).toBe(2);
    expect(rec.enforceDifferencesNotes).toHaveLength(2);
    expect(rec.events).toHaveLength(1);
    expect(rec.events[0].node).toBe('node-1');
    expect(rec.events[0].status).toBe('ALLOWED');
    expect(rec.events[0].hatChild).toBe('/usr/bin/uname');
    expect(rec.events[0].target).toBe('/etc/ld.so.cache');
  });
});
