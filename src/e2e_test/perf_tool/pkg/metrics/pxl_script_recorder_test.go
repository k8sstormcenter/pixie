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

package metrics

import (
	"context"
	"testing"

	"github.com/stretchr/testify/assert"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/status"

	"px.dev/pixie/src/api/go/pxapi"
)

type fakeScriptExecutor struct {
	err error
}

func (f *fakeScriptExecutor) ExecuteScript(context.Context, string, pxapi.TableMuxer) (*pxapi.ScriptResults, error) {
	return nil, f.err
}

func TestExecuteScript_CanceledIsNotAnError(t *testing.T) {
	r := &pxlScriptRecorderImpl{vz: &fakeScriptExecutor{err: status.Error(codes.Canceled, "context canceled")}}
	assert.NoError(t, r.executeScript(context.Background()))
}

func TestExecuteScript_OtherErrorsAreReturned(t *testing.T) {
	r := &pxlScriptRecorderImpl{vz: &fakeScriptExecutor{err: status.Error(codes.Unavailable, "cluster is not in a healthy state")}}
	assert.Error(t, r.executeScript(context.Background()))
}
