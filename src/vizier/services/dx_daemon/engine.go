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
	"regexp"

	log "github.com/sirupsen/logrus"
)

type alert struct {
	Rule      string
	Namespace string
	Pod       string
	Row       []byte
}

type export struct {
	Table string
	PxL   string
}

type engine interface {
	decide(a alert) []export
}

const (
	sampleAlertsTable = "sample_alerts"
	sampleQueryRule   = "R0001"
	sampleQueryTable  = "http_events"
	sampleQuery       = `import px
df = px.DataFrame(table='http_events', start_time='-5m')
df.namespace = df.ctx['namespace']
df.pod = df.ctx['pod']
df.hostname = px._exec_hostname()
df = df[df.pod == '%s/%s']
df = df[['time_', 'upid', 'namespace', 'pod', 'remote_addr', 'remote_port', 'local_addr', 'local_port',
         'trace_role', 'encrypted', 'major_version', 'minor_version', 'content_type', 'req_headers',
         'req_method', 'req_path', 'req_body', 'req_body_size', 'resp_headers', 'resp_status',
         'resp_message', 'resp_body', 'resp_body_size', 'latency', 'hostname']]
px.display(df)
`
)

var objectName = regexp.MustCompile(`^[a-z0-9]([-a-z0-9.]*[a-z0-9])?$`)

type sampleRule struct{}

func (sampleRule) decide(a alert) []export {
	exports := []export{{Table: sampleAlertsTable}}
	if a.Rule == sampleQueryRule && objectName.MatchString(a.Namespace) && objectName.MatchString(a.Pod) {
		exports = append(exports, export{Table: sampleQueryTable, PxL: fmt.Sprintf(sampleQuery, a.Namespace, a.Pod)})
	}
	return exports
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
