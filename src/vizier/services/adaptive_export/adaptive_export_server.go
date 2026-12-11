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
	"context"
	"errors"
	"io"
	"io/fs"
	"net/http"
	"os"
	"time"

	log "github.com/sirupsen/logrus"
)

const (
	listenAddr     = ":8080"
	maxRowsBytes   = 8 << 20
	prepareTimeout = time.Minute
)

type store interface {
	insert(ctx context.Context, table string, rows []byte) error
}

func rowsHandler(s store) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			w.WriteHeader(http.StatusMethodNotAllowed)
			return
		}
		rows, err := io.ReadAll(http.MaxBytesReader(w, r.Body, maxRowsBytes))
		var tooLarge *http.MaxBytesError
		if errors.As(err, &tooLarge) {
			w.WriteHeader(http.StatusRequestEntityTooLarge)
			return
		}
		if err != nil {
			w.WriteHeader(http.StatusBadRequest)
			return
		}
		table := r.URL.Query().Get("table")
		err = s.insert(r.Context(), table, rows)
		if errors.Is(err, errNotAnIdentifier) {
			w.WriteHeader(http.StatusBadRequest)
			return
		}
		if err != nil {
			log.WithError(err).WithField("table", table).Error("Rows not written")
			w.WriteHeader(http.StatusBadGateway)
			return
		}
		w.WriteHeader(http.StatusNoContent)
	}
}

func newHandler(s store) http.Handler {
	mux := http.NewServeMux()
	mux.HandleFunc("/rows", rowsHandler(s))
	mux.HandleFunc("/healthz", func(w http.ResponseWriter, _ *http.Request) {
		w.WriteHeader(http.StatusOK)
	})
	return mux
}

func main() {
	ch, err := newClickHouse(os.Getenv)
	if err != nil {
		log.WithError(err).Fatal("ClickHouse is not set up")
	}
	schema, err := fs.Sub(shipped, schemaDir)
	if err != nil {
		log.WithError(err).Fatal("Schema not readable")
	}
	ctx, cancel := context.WithTimeout(context.Background(), prepareTimeout)
	err = ch.prepare(ctx, schema)
	cancel()
	if err != nil {
		log.WithError(err).Fatal("Schema not applied")
	}
	s := &http.Server{
		Addr:              listenAddr,
		Handler:           newHandler(ch),
		ReadHeaderTimeout: 10 * time.Second,
	}
	log.WithField("addr", listenAddr).WithField("clickhouse", ch.endpoint).WithField("database", ch.database).Info("Starting adaptive export")
	log.WithError(s.ListenAndServe()).Fatal("Adaptive export stopped")
}
