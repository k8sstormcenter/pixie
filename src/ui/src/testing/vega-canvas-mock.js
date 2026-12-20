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

// vega-canvas@2.0.0 uses top-level await in src/nodeCanvas.js, which
// esbuild-jest cannot compile to CJS. In Jest (jsdom), document.createElement('canvas')
// is already backed by node-canvas, matching vega-canvas/index.browser.js.
function domCanvas(w, h) {
  if (typeof document !== 'undefined' && document.createElement) {
    const c = document.createElement('canvas');
    if (c && c.getContext) {
      c.width = w;
      c.height = h;
      return c;
    }
  }
  return null;
}

const domImage = () => (typeof Image !== 'undefined' ? Image : null);

module.exports = {
  domCanvas,
  nodeCanvas: () => null,
  canvas: domCanvas,
  image: domImage,
};
