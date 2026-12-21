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

import { Script } from 'app/utils/script-bundle';

import { filterScriptsForOrg, P2_PRIVACY_SCRIPT_ID } from './scripts-context';

function makeScript(id: string): Script {
  return {
    id,
    title: id,
    description: `${id} description`,
    vis: { variables: [], widgets: [], globalFuncs: [] },
    code: 'import px\n',
    hidden: false,
  };
}

describe('filterScriptsForOrg', () => {
  const sampleScripts = [
    makeScript('px/http_data'),
    makeScript(P2_PRIVACY_SCRIPT_ID),
    makeScript('dx/process_forest'),
  ];

  it('hides dx/p2_privacy when p2ScrubbingEnabled is false', () => {
    const filtered = filterScriptsForOrg(sampleScripts, false);
    expect(filtered.map((s) => s.id)).toEqual(['px/http_data', 'dx/process_forest']);
  });

  it('surfaces dx/p2_privacy when p2ScrubbingEnabled is true', () => {
    const filtered = filterScriptsForOrg(sampleScripts, true);
    expect(filtered.map((s) => s.id)).toEqual([
      'px/http_data',
      P2_PRIVACY_SCRIPT_ID,
      'dx/process_forest',
    ]);
  });
});
