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

	log "github.com/sirupsen/logrus"
)

type alert struct {
	Rule      string
	Namespace string
	Pod       string
	Time      int64
	Row       []byte
}

type export struct {
	Table string
	PxL   string
	key   string
	until int64
}

type engine interface {
	decide(a alert) []export
	settle(x export)
}

type querier interface {
	query(ctx context.Context, pxl string, emit func(rows []byte) error) error
}

type writer interface {
	write(ctx context.Context, table string, rows []byte) error
}

type writeError struct{ err error }

func (e writeError) Error() string { return e.err.Error() }
func (e writeError) Unwrap() error { return e.err }

func handle(ctx context.Context, e engine, p querier, w writer, a alert) error {
	var errs []error
	for _, x := range e.decide(a) {
		if x.PxL == "" {
			if err := w.write(ctx, x.Table, append(bytes.Clone(a.Row), '\n')); err != nil {
				errs = append(errs, fmt.Errorf("write to %s: %w", x.Table, err))
			}
			continue
		}
		err := p.query(ctx, x.PxL, func(rows []byte) error {
			if err := w.write(ctx, x.Table, rows); err != nil {
				return writeError{err}
			}
			return nil
		})
		var failed writeError
		switch {
		case errors.As(err, &failed):
			errs = append(errs, fmt.Errorf("write to %s: %w", x.Table, failed.err))
		case err != nil:
			errs = append(errs, fmt.Errorf("query for %s: %w", x.Table, err))
		default:
			e.settle(x)
		}
	}
	return errors.Join(errs...)
}

func deliverTo(e engine, p querier, w writer) func(context.Context, alert) error {
	return func(ctx context.Context, a alert) error {
		ctx, cancel := context.WithTimeout(ctx, exportTimeout)
		defer cancel()
		err := handle(ctx, e, p, w, a)
		if errors.Is(err, errUnreachable) {
			return err
		}
		if err != nil {
			log.WithError(err).WithField("rule", a.Rule).Warn("Alert not exported in full")
		}
		return nil
	}
}
