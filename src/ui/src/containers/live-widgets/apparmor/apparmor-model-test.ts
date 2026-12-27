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
  buildSBoBOverlayPatchYaml,
  canonicalImageDigest,
  isAppArmorProfileColumns,
  sanitizeAttachmentMessage,
  splitAppArmorNullHat,
} from './apparmor-model';

describe('apparmor-model', () => {
  it('detects dx/apparmor profile columns without matching standard tables', () => {
    expect(isAppArmorProfileColumns(['namespace', 'pod', 'status'])).toBe(false);
    expect(isAppArmorProfileColumns([
      'namespace', 'workload_name', 'complain_profile', 'enforce_profile', 'attached_mode', 'spo_status',
    ])).toBe(true);
  });

  it('computes unified windowTotalAlerts from g_events without cross-workload profile bleed', () => {
    expect(splitAppArmorNullHat('redis-sbob-complain//null-/usr/bin/chown')).toEqual({
      rootProfile: 'redis-sbob-complain',
      hatChild: '/usr/bin/chown',
    });

    const profileRows = [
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
        latest_spec_checksum: '22222222bbbb',
        image_digest: 'docker.io/library/redis@sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef',
        attachment_phase: 'Applied',
        spo_version: 'v1.1.3',
        spo_status: 'Installed',
        complain_installed_nodes: 1,
        enforce_installed_nodes: 1,
        nodes_total: 1,
        pods_attached: 1,
        pods_total: 1,
        observation_seconds: 8600,
        allowed_events: 999,
        denied_events: 444,
        nodes_log_reporting: 1,
        ratelimit_suppressed: 31,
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
            {
              id: 'r2',
              dimension: 'port',
              in_sbob: true,
              sbob_syntax: 'port: tcp listen :6379',
              apparmor_syntax: '—',
              selinux_syntax: '(allow process redis_port_t (tcp_socket (name_bind)))',
            },
          ],
        }),
      },
      {
        event_time: '2026-12-27T14:00:00Z',
        namespace: 'lsm-showcase',
        workload_kind: 'Pod',
        workload_name: 'other-redis',
        container: 'redis',
        source_profile: 'lsm-showcase/redis-sbob',
        managed_by: 'user',
        complain_profile: 'redis-sbob-complain',
        enforce_profile: 'redis-sbob-enforce',
        attached_profile: 'redis-sbob-complain',
        attached_mode: 'Complain',
        spo_status: 'Installed',
        nodes_total: 1,
      },
      {
        event_time: '2026-12-27T14:00:00Z',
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

    const eventRows = [
      {
        namespace: 'sim-redis',
        workload_name: 'sim-redis',
        container: 'redis',
        profile: 'redis-sbob-complain//null-/usr/bin/uname',
        status: 'ALLOWED',
        mode_at_observation: 'Complain',
        operation: 'exec',
        comm: 'sh',
        target: '/usr/bin/uname',
        requested_mask: 'x',
        denied_mask: 'x',
        count: 4,
      },
      {
        namespace: 'sim-redis',
        workload_name: 'sim-redis',
        container: 'redis',
        profile: 'redis-sbob-enforce',
        status: 'DENIED',
        mode_at_observation: 'Enforce',
        operation: 'open',
        comm: 'cat',
        target: '/etc/hostname',
        requested_mask: 'r',
        denied_mask: 'r',
        count: 6,
      },
      {
        namespace: 'sim-redis',
        workload_name: 'sim-redis',
        container: 'redis',
        profile: 'redis-sbob-complain',
        status: 'ALLOWED',
        mode_at_observation: 'Complain',
        operation: 'open',
        comm: 'sh',
        target: '/etc/hostname',
        requested_mask: 'r',
        denied_mask: 'r',
        count: 5,
      },
    ];

    const catalog = buildAppArmorCatalog(profileRows, [], eventRows);
    expect(catalog).toHaveLength(3);

    const otherRedis = catalog.find((c) => c.workloadName === 'other-redis');
    expect(otherRedis).toBeDefined();
    expect(otherRedis?.events).toHaveLength(0);
    expect(otherRedis?.windowTotalAlerts).toBe(0);

    const redis = catalog.find((c) => c.workloadName === 'sim-redis');
    expect(redis).toBeDefined();
    if (!redis) throw new Error('expected sim-redis');
    expect(redis.windowComplainEvents).toBe(9);
    expect(redis.windowBlockedEvents).toBe(6);
    expect(redis.windowTotalAlerts).toBe(15);

    const hostnameLine = redis.lines.find((l) => l.sbobSyntax === 'file: /etc/hostname [r]');
    expect(hostnameLine).toBeDefined();
    expect(hostnameLine?.complainHits).toBe(5);
    expect(hostnameLine?.blockedHits).toBe(6);
    expect(hostnameLine?.sbobAlertHits).toBe(11);

    const unameLine = redis.lines.find((l) => l.sbobSyntax === 'exec: /usr/bin/uname');
    expect(unameLine).toBeDefined();
    if (!unameLine) throw new Error('expected uname line');
    expect(unameLine.inSbob).toBe(false);
    expect(unameLine.apparmorConvertible).toBe(true);
    expect(unameLine.selinuxConvertible).toBe(false);
    expect(unameLine.complainHits).toBe(4);

    const editedLines = redis.lines.map((l) => {
      if (l.id === unameLine.id) return { ...l, inSbob: true };
      if (l.id === 'r1') return { ...l, inSbob: false };
      return l;
    });
    const patch = buildSBoBOverlayPatchYaml(redis, editedLines);
    expect(patch.addedCount).toBe(1);
    expect(patch.subtractedCount).toBe(1);
    expect(patch.yaml).toContain('path: /usr/bin/uname');
    expect(patch.yaml).toContain('subtract:');
    expect(patch.yaml).toContain('path: /usr/local/bin/redis-server');

    const blockPlan = buildAppArmorSwitchPlan(redis, 'Enforce');
    expect(blockPlan.canExecuteOperatorSwitch).toBe(true);
    expect(blockPlan.targetProfile).toBe('redis-sbob-enforce');
    expect(blockPlan.operatorManifestYaml).toContain('kind: AppArmorAttachment');
    expect(blockPlan.operatorManifestYaml).toContain('expectedSpecChecksum: 22222222bbbb');
    expect(blockPlan.operatorManifestYaml).toContain(
      'expectedImageDigest: sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef',
    );

    const offPlan = buildAppArmorSwitchPlan(redis, 'Off');
    expect(offPlan.canExecuteOperatorSwitch).toBe(true);
    expect(offPlan.operatorManifestYaml).toContain('kubectl delete apparmorattachment');

    const unboundPlan = buildAppArmorSwitchPlan(catalog[2], 'Enforce');
    expect(unboundPlan.canExecuteOperatorSwitch).toBe(false);
    expect(unboundPlan.blockReason).toContain('managed-by=user');
  });

  it('maps SELinux port AVC events to convertible SELinux CIL lines and emits AppArmorAttachment', () => {
    expect(canonicalImageDigest('containerd://repo@SHA256:' + 'a'.repeat(64))).toBe(`sha256:${'a'.repeat(64)}`);
    expect(sanitizeAttachmentMessage('SPO profile not ready=false')).toBe('LSM profile not available=false');

    const catalog = buildAppArmorCatalog(
      [
        {
          hostname: 'rocky9-selinux-worker',
          namespace: 'lsm-showcase',
          workload_kind: 'Deployment',
          workload_name: 'demo-rocky9-selinux-enforcing',
          container: 'demo',
          sbob_name: 'lsm-showcase/sbob-redis-selinux',
          complain_profile: 'sbob_redis_demo.process',
          enforce_profile: 'sbob_redis_demo.process',
          active_profile: 'sbob_redis_demo.process',
          active_mode: 'Enforce',
          spec_checksum: 'fedcba9876543210',
          image_digest: `docker.io/library/python@sha256:${'b'.repeat(64)}`,
          attachment_phase: 'Blocked',
          attachment_message: 'expectedImageDigest mismatch after rollout',
          spo_status: 'Installed',
          nodes_installed: 1,
          nodes_total: 1,
        },
      ],
      [],
      [
        {
          hostname: 'rocky9-selinux-worker',
          namespace: 'lsm-showcase',
          workload_name: 'demo-rocky9-selinux-enforcing',
          container: 'demo',
          profile: 'sbob_redis_demo.process',
          action: 'DENIED',
          operation: 'selinux:tcp_socket',
          comm: 'python3',
          name: 'tcp:22',
          requested_mask: 'name_bind',
          denied_mask: 'name_bind',
          count: 2,
        },
      ],
    );

    expect(catalog[0].defaultEngine).toBe('selinux');
    expect(catalog[0].attachedMode).toBe('Enforce');
    expect(catalog[0].attachmentPhase).toBe('Blocked');
    expect(catalog[0].attachmentMessage).toBe('expectedImageDigest mismatch after rollout');
    expect(catalog[0].windowBlockedEvents).toBe(2);
    expect(catalog[0].windowTotalAlerts).toBe(2);
    const seLine = catalog[0].lines.find((l) => l.selinuxSyntax.includes('ssh_port_t'));
    expect(seLine).toBeDefined();
    expect(seLine?.selinuxConvertible).toBe(true);
    expect(seLine?.apparmorConvertible).toBe(false);
    expect(seLine?.blockedHits).toBe(2);
    expect(seLine?.sbobAlertHits).toBe(2);

    const sePlan = buildAppArmorSwitchPlan(catalog[0], 'Enforce', 'selinux');
    expect(sePlan.operatorManifestYaml).toContain('kind: AppArmorAttachment');
    expect(sePlan.operatorManifestYaml).toContain('localhostProfile: sbob_redis_demo.process');
    expect(sePlan.operatorManifestYaml).toContain('expectedSpecChecksum: fedcba9876543210');
    expect(sePlan.operatorManifestYaml).toContain(`expectedImageDigest: sha256:${'b'.repeat(64)}`);
    expect(sePlan.gitopsPatchCommand).toContain(
      '"containers":[{"name":"demo","securityContext":{"seLinuxOptions":{"type":"sbob_redis_demo.process"}}}]',
    );
  });
});
