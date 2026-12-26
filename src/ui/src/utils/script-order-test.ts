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

import { namespaceRank } from './script-order';

describe('namespaceRank', () => {
  it('puts dx before px and px before all others, and keeps the order inside a namespace', () => {
    const ids = [
      'bpftrace/oom_kill', 'px/cluster', 'dx/kpi_case',
      'pxbeta/service_endpoint', 'px/pod', 'dx/dns_resolve',
    ];
    expect([...ids].sort((a, b) => namespaceRank(a) - namespaceRank(b))).toEqual([
      'dx/kpi_case', 'dx/dns_resolve', 'px/cluster', 'px/pod', 'bpftrace/oom_kill', 'pxbeta/service_endpoint',
    ]);
  });
});
