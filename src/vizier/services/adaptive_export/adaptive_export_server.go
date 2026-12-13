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
	"crypto/subtle"
	"errors"
	"io"
	"io/fs"
	"net/http"
	"os"
	"strings"
	"time"

	log "github.com/sirupsen/logrus"
)

const (
	listenAddr       = ":8080"
	defaultTokenFile = "/etc/aedx-rows/token"
	maxRowsBytes     = 8 << 20
	// prepareTimeout is how long a start waits for ClickHouse to take the
	// schema. The startup probe in k8s/aedx allows more than this.
	prepareTimeout = time.Minute
	preparePause   = 2 * time.Second
)

type store interface {
	insert(ctx context.Context, table string, rows []byte) error
}

func readToken(path string) ([]byte, error) {
	content, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	token := bytes.TrimSpace(content)
	if len(token) == 0 {
		return nil, errors.New("the token file is empty")
	}
	return token, nil
}

func authorized(r *http.Request, tokenFile string) bool {
	token, err := readToken(tokenFile)
	if err != nil {
		return false
	}
	sent, ok := strings.CutPrefix(r.Header.Get("Authorization"), "Bearer ")
	return ok && subtle.ConstantTimeCompare([]byte(sent), token) == 1
}

func rowsHandler(s store, tokenFile string) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			w.WriteHeader(http.StatusMethodNotAllowed)
			return
		}
		if !authorized(r, tokenFile) {
			w.WriteHeader(http.StatusUnauthorized)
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

func newHandler(s store, tokenFile string) http.Handler {
	mux := http.NewServeMux()
	mux.HandleFunc("/rows", rowsHandler(s, tokenFile))
	mux.HandleFunc("/healthz", func(w http.ResponseWriter, _ *http.Request) {
		w.WriteHeader(http.StatusOK)
	})
	return mux
}

// applyUntil calls apply until it succeeds or ctx ends, and then returns the
// last error. At a first start the name of ClickHouse may not resolve yet.
func applyUntil(ctx context.Context, pause time.Duration, apply func(context.Context) error) error {
	for {
		err := apply(ctx)
		if err == nil {
			return nil
		}
		select {
		case <-ctx.Done():
			return err
		case <-time.After(pause):
			log.WithError(err).Warn("Schema not applied, trying again")
		}
	}
}

func main() {
	ch, err := newClickHouse(os.Getenv)
	if err != nil {
		log.WithError(err).Fatal("ClickHouse is not set up")
	}
	tokenFile := orDefault(os.Getenv("ROWS_TOKEN_FILE"), defaultTokenFile)
	if _, err := readToken(tokenFile); err != nil {
		log.WithError(err).Fatal("Token for the rows endpoint not readable")
	}
	schema, err := fs.Sub(shipped, schemaDir)
	if err != nil {
		log.WithError(err).Fatal("Schema not readable")
	}
	ctx, cancel := context.WithTimeout(context.Background(), prepareTimeout)
	err = applyUntil(ctx, preparePause, func(ctx context.Context) error {
		return ch.prepare(ctx, schema)
	})
	cancel()
	if err != nil {
		log.WithError(err).Fatal("Schema not applied")
	}
	s := &http.Server{
		Addr:              listenAddr,
		Handler:           newHandler(ch, tokenFile),
		ReadHeaderTimeout: 10 * time.Second,
	}
	log.WithField("addr", listenAddr).WithField("clickhouse", ch.endpoint).WithField("database", ch.database).Info("Starting adaptive export")
	log.WithError(s.ListenAndServe()).Fatal("Adaptive export stopped")
}
