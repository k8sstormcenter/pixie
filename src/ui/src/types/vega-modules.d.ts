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

// Ambient declarations for Vega 6 / Vega-Lite 6 / Vega-Embed 7 packages whose
// types are exposed only via package.json "exports" (not recognized by
// TypeScript moduleResolution: "node").

declare module 'vega-lite' {
  import { Spec as VgSpec } from 'vega';

  export type TopLevelSpec = Record<string, any>;
  export function compile(spec: TopLevelSpec, options?: Record<string, any>): { spec: VgSpec };
}

declare module 'vega-embed' {
  import { Spec as VgSpec } from 'vega';
  import * as vegaLiteImport from 'vega-lite';

  export type VisualizationSpec = VgSpec | vegaLiteImport.TopLevelSpec;
  export const vegaLite: typeof vegaLiteImport;
}
