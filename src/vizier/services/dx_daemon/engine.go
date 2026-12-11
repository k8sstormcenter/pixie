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

package main

import (
	"bytes"
	"context"
	"errors"
	"fmt"
)

type alert struct {
	Rule string
	Row  []byte
}

type export struct {
	Table string
	PxL   string
}

type engine interface {
	decide(a alert) []export
}

const (
	sampleRuleID = "R0001"
	sampleTable  = "sample_alerts"
)

type sampleRule struct{}

func (sampleRule) decide(a alert) []export {
	if a.Rule != sampleRuleID {
		return nil
	}
	return []export{{Table: sampleTable}}
}

type querier interface {
	query(ctx context.Context, pxl string) ([]byte, error)
}

type writer interface {
	write(ctx context.Context, table string, rows []byte) error
}

func handle(ctx context.Context, e engine, p querier, w writer, a alert) error {
	var errs []error
	for _, x := range e.decide(a) {
		rows := append(bytes.Clone(a.Row), '\n')
		if x.PxL != "" {
			var err error
			rows, err = p.query(ctx, x.PxL)
			if err != nil {
				errs = append(errs, fmt.Errorf("query for %s: %w", x.Table, err))
				continue
			}
		}
		if len(rows) == 0 {
			continue
		}
		if err := w.write(ctx, x.Table, rows); err != nil {
			errs = append(errs, fmt.Errorf("write to %s: %w", x.Table, err))
		}
	}
	return errors.Join(errs...)
}
