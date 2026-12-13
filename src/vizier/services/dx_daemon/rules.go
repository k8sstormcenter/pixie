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
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"regexp"
	"strconv"
	"sync"
	"text/template"
	"time"
)

const (
	defaultWindow = 5 * time.Minute
	defaultEvery  = time.Minute
	maxLookback   = time.Hour
	maxRuns       = 10000
)

var (
	objectName = regexp.MustCompile(`^[a-z0-9]([-a-z0-9.]*[a-z0-9])?$`)
	tableName  = regexp.MustCompile(`^[A-Za-z_][A-Za-z0-9_]*$`)
)

type rule struct {
	Alerts []string `json:"alerts"`
	Table  string   `json:"table"`
	Script string   `json:"script"`
	Window string   `json:"window"`
	Every  string   `json:"every"`

	alerts map[string]bool
	script *template.Template
	window time.Duration
	every  time.Duration
}

type scriptValues struct {
	Namespace string
	Pod       string
	From      int64
	To        int64
	Lookback  int64
}

type run struct {
	at      time.Time
	until   int64
	skipped bool
}

type rules struct {
	list []rule
	now  func() time.Time
	mu   sync.Mutex
	runs map[string]run
}

func loadRules(path string) (*rules, error) {
	content, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	return parseRules(content)
}

func parseRules(content []byte) (*rules, error) {
	var file struct {
		Rules []rule `json:"rules"`
	}
	decoder := json.NewDecoder(bytes.NewReader(content))
	decoder.DisallowUnknownFields()
	if err := decoder.Decode(&file); err != nil {
		return nil, err
	}
	if len(file.Rules) == 0 {
		return nil, errors.New("no rules")
	}
	for i := range file.Rules {
		if err := file.Rules[i].prepare(); err != nil {
			return nil, fmt.Errorf("rule %d: %w", i+1, err)
		}
	}
	return &rules{list: file.Rules, now: time.Now, runs: map[string]run{}}, nil
}

func (r *rule) prepare() error {
	if !tableName.MatchString(r.Table) {
		return fmt.Errorf("table %q is not an identifier", r.Table)
	}
	r.alerts = map[string]bool{}
	for _, id := range r.Alerts {
		r.alerts[id] = true
	}
	if r.Script == "" {
		if r.Window != "" || r.Every != "" {
			return errors.New("window and every need a script")
		}
		return nil
	}
	var err error
	if r.window, err = duration(r.Window, defaultWindow); err != nil {
		return fmt.Errorf("window: %w", err)
	}
	if r.every, err = duration(r.Every, defaultEvery); err != nil {
		return fmt.Errorf("every: %w", err)
	}
	if r.window > maxLookback {
		return fmt.Errorf("window: longer than %s", maxLookback)
	}
	r.script, err = template.New(r.Table).Option("missingkey=error").Parse(r.Script)
	if err != nil {
		return fmt.Errorf("script: %w", err)
	}
	if _, err := r.render(scriptValues{}); err != nil {
		return fmt.Errorf("script: %w", err)
	}
	return nil
}

func duration(value string, fallback time.Duration) (time.Duration, error) {
	if value == "" {
		return fallback, nil
	}
	d, err := time.ParseDuration(value)
	if err == nil && d <= 0 {
		err = errors.New("must be positive")
	}
	return d, err
}

func (r *rule) render(v scriptValues) (string, error) {
	out := &bytes.Buffer{}
	err := r.script.Execute(out, v)
	return out.String(), err
}

func (r *rule) matches(id string) bool {
	return len(r.alerts) == 0 || r.alerts[id]
}

func (k *rules) decide(a alert) []export {
	var exports []export
	now := k.now()
	for i := range k.list {
		r := &k.list[i]
		if !r.matches(a.Rule) {
			continue
		}
		if r.script == nil {
			exports = append(exports, export{Table: r.Table})
			continue
		}
		if x, ok := k.query(i, r, a, now); ok {
			exports = append(exports, x)
		}
	}
	return exports
}

func (k *rules) query(i int, r *rule, a alert, now time.Time) (export, bool) {
	if !objectName.MatchString(a.Namespace) || !objectName.MatchString(a.Pod) {
		return export{}, false
	}
	at := a.Time
	if at <= 0 {
		at = now.UnixNano()
	}
	from, to := at-int64(r.window), at+int64(r.window)
	key := strconv.Itoa(i) + "|" + a.Namespace + "/" + a.Pod

	k.mu.Lock()
	defer k.mu.Unlock()
	last, seen := k.runs[key]
	if seen && now.Sub(last.at) < r.every {
		last.skipped = true
		k.runs[key] = last
		return export{}, false
	}
	if seen && last.skipped && last.until < from {
		from = last.until
	}
	if oldest := now.Add(-maxLookback).UnixNano(); from < oldest {
		from = oldest
	}
	if to > now.UnixNano() {
		to = now.UnixNano()
	}
	if to <= from {
		return export{}, false
	}
	pxl, err := r.render(scriptValues{
		Namespace: a.Namespace,
		Pod:       a.Pod,
		From:      from,
		To:        to,
		Lookback:  (now.UnixNano()-from)/int64(time.Second) + 1,
	})
	if err != nil {
		return export{}, false
	}
	return export{Table: r.Table, PxL: pxl, key: key, until: to}, true
}

func (k *rules) settle(x export) {
	if x.key == "" {
		return
	}
	now := k.now()
	k.mu.Lock()
	defer k.mu.Unlock()
	if len(k.runs) >= maxRuns {
		for key, last := range k.runs {
			if now.Sub(last.at) > maxLookback {
				delete(k.runs, key)
			}
		}
	}
	k.runs[x.key] = run{at: now, until: x.until}
}
