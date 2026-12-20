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

package piiclass

import (
	"bufio"
	"encoding/json"
	"fmt"
	"math"
	"os"
	"regexp"
	"runtime"
	"testing"
	"time"
)

// shape renders a value's form with 10 bytes of context, digits as 9 and letters as a: the corpus is synthetic,
// but the gate's output should still never look like a value.
func shape(t string, s, e int) string {
	lo, hi := max(0, s-10), min(len(t), e+10)
	b := []byte(t[lo:hi])
	for i, c := range b {
		switch {
		case c >= '0' && c <= '9':
			b[i] = '9'
		case c >= 'a' && c <= 'z' || c >= 'A' && c <= 'Z':
			b[i] = 'a'
		case c == '\n' || c == '\r':
			b[i] = ' '
		}
	}
	return string(b[:s-lo]) + "[" + string(b[s-lo:e-lo]) + "]" + string(b[e-lo:])
}

// The regression gate: testdata/corpus.jsonl is synthetic (testdata/gen_corpus.py — body skeletons shaped like
// real traffic, labelled injections, decoys; no real data). Per class precision and recall must stay at or above
// the floor measured when the classifier was written, collateral (bytes redacted outside any label) must stay
// near zero, and the classifier must stay within its speed budget relative to the host (speedGate).
func TestRegressionGate(t *testing.T) {
	type label struct {
		Cls        string `json:"cls"`
		Start, End int
	}
	type doc struct {
		Text   string  `json:"text"`
		Labels []label `json:"labels"`
	}
	f, err := os.Open("testdata/corpus.jsonl")
	if err != nil {
		t.Skip("no corpus:", err)
	}
	defer f.Close()
	var docs []doc
	sc := bufio.NewScanner(f)
	sc.Buffer(make([]byte, 1<<20), 1<<24)
	for sc.Scan() {
		var d doc
		if err := json.Unmarshal(sc.Bytes(), &d); err == nil {
			docs = append(docs, d)
		}
	}
	c := New()
	type tally struct{ tp, fp, fn int }
	per := map[string]*tally{}
	collateral, total := 0, 0
	var spans [][]Span
	texts := make([]string, 0, len(docs))
	for _, d := range docs {
		spans = append(spans, c.Find([]byte(d.Text)))
		total += len(d.Text)
		texts = append(texts, d.Text)
	}
	for i, d := range docs {
		got := spans[i]
		matched := make([]bool, len(got))
		for _, lb := range d.Labels {
			if per[lb.Cls] == nil {
				per[lb.Cls] = &tally{}
			}
			hit := false
			for j, g := range got {
				lo, hi := max(g.Start, lb.Start), min(g.End, lb.End)
				if g.Class == lb.Cls && hi > lo && (hi-lo)*2 >= lb.End-lb.Start {
					hit, matched[j] = true, true
				}
			}
			if hit {
				per[lb.Cls].tp++
			} else {
				per[lb.Cls].fn++
				if os.Getenv("GATE_DEBUG") != "" {
					t.Logf("FN %-8s %s", lb.Cls, shape(d.Text, lb.Start, lb.End))
				}
			}
		}
		for j, g := range got {
			if !matched[j] {
				if per[g.Class] == nil {
					per[g.Class] = &tally{}
				}
				per[g.Class].fp++
				if os.Getenv("GATE_DEBUG") != "" {
					t.Logf("FP %-8s %s", g.Class, shape(d.Text, g.Start, g.End))
				}
			}
			inside := 0
			for _, lb := range d.Labels {
				if lo, hi := max(g.Start, lb.Start), min(g.End, lb.End); hi > lo {
					inside += hi - lo
				}
			}
			collateral += (g.End - g.Start) - inside
		}
	}
	t.Logf("bodies=%d bytes=%d collateral=%dB", len(docs), total, collateral)
	floor := map[string][2]float64{ // precision, recall
		"email": {0.99, 0.99}, "phone": {0.95, 0.99}, "ccn": {0.99, 0.99}, "iban": {0.99, 0.99}, "ssn": {0.99, 0.99},
		"ipv4": {0.99, 0.99}, "dob": {0.99, 0.99}, "name": {0.99, 0.99}, "address": {0.99, 0.99},
	}
	for cls, want := range floor {
		ty := per[cls]
		if ty == nil {
			t.Errorf("%s: no labels in corpus", cls)
			continue
		}
		p := float64(ty.tp) / float64(max(ty.tp+ty.fp, 1))
		r := float64(ty.tp) / float64(max(ty.tp+ty.fn, 1))
		t.Logf("%-8s tp=%-4d fp=%-3d fn=%-3d precision=%.3f recall=%.3f", cls, ty.tp, ty.fp, ty.fn, p, r)
		if p < want[0] || r < want[1] {
			t.Errorf("%s below floor: precision %.3f (>= %.2f) recall %.3f (>= %.2f)", cls, p, want[0], r, want[1])
		}
	}
	if collateral > 64 {
		t.Errorf("collateral %d B > 64 B", collateral)
	}
	ok, msg := speedGate(texts, c.Find)
	t.Log(msg)
	if !ok {
		t.Error(msg)
	}
}

// gateTexts reads the bodies of testdata/corpus.jsonl.
func gateTexts(t *testing.T) []string {
	f, err := os.Open("testdata/corpus.jsonl")
	if err != nil {
		t.Skip("no corpus:", err)
	}
	defer f.Close()
	var texts []string
	sc := bufio.NewScanner(f)
	sc.Buffer(make([]byte, 1<<20), 1<<24)
	for sc.Scan() {
		var d struct {
			Text string `json:"text"`
		}
		if err := json.Unmarshal(sc.Bytes(), &d); err == nil {
			texts = append(texts, d.Text)
		}
	}
	return texts
}

// The speed gate measures the classifier against the host it runs on, not against a fixed number of MB/s:
// a fixed budget fails a healthy classifier on a slow host and lets a slowed-down one through on a fast host.
//
// speedRef is the calibration: a fixed reference scan with Go's own regexp over the same corpus. It does
// the same kind of single-threaded work on the same bytes (byte-pattern matching over the bodies), but no
// classifier code, so a slower host makes both slower and a slower classifier makes only one slower.
// speedRuns passes of each are interleaved (so a burst of load hits both) and the best of each is taken,
// which removes scheduling noise. The gate is the ratio classifier/reference.
//
// speedBudgetRatio: the healthy ratio at ad568eb, best of 7, measured as 2.07-2.17 (median 2.11) in 10
// repeats on each of two 4-core EPYC-Rome hosts (k3s-1 server, k3s-1 worker-2). The budget is set at
// sqrt(2) x 2.11 = 3.0, the geometric middle between healthy (2.11) and a 2x slowdown (4.22): a healthy
// host has 1.4x headroom, and a 2x slowdown lands 1.4x above it. It holds on a host whose healthy ratio is
// between 1.5 and 3.0.
var speedRef = []*regexp.Regexp{
	regexp.MustCompile(`[A-Za-z0-9._%+\-]+@[A-Za-z0-9.\-]+\.[A-Za-z]{2,}`),
	regexp.MustCompile(`\d[\d \-]{7,}\d`),
	regexp.MustCompile(`\b\d{1,3}(?:\.\d{1,3}){3}\b`),
	regexp.MustCompile(`\b[A-Z]{2}\d{2}[A-Z0-9]{10,30}\b`),
	regexp.MustCompile(`"[A-Za-z_]+"\s*:\s*"[^"]*"`),
}

const (
	speedRuns        = 7
	speedBudgetRatio = 3.0
)

// speedGate is the throughput half of the regression gate: whether find is fast enough over the corpus,
// relative to the reference scan on the same host.
func speedGate(texts []string, find func([]byte) []Span) (bool, string) {
	total := 0
	for _, s := range texts {
		total += len(s)
	}
	// One thread for both: the classifier allocates and the reference hardly does, so with more procs the
	// collector's workers compete for the host's busy cores and only the classifier pays for it (on a
	// 32-core host with 16 cores busy the healthy ratio rose from 2.0 to 2.9). A collection before each
	// timed pass starts both from the same heap.
	defer runtime.GOMAXPROCS(runtime.GOMAXPROCS(1))
	bestFind, bestRef := time.Duration(math.MaxInt64), time.Duration(math.MaxInt64)
	for i := 0; i < speedRuns; i++ {
		runtime.GC()
		t0 := time.Now()
		for _, s := range texts {
			for _, re := range speedRef {
				re.FindAllStringIndex(s, -1)
			}
		}
		bestRef = min(bestRef, time.Since(t0))
		runtime.GC()
		t0 = time.Now()
		for _, s := range texts {
			find([]byte(s))
		}
		bestFind = min(bestFind, time.Since(t0))
	}
	ratio := float64(bestFind) / float64(bestRef)
	msg := fmt.Sprintf("speed ratio classifier/reference %.2f (budget %.1f; best of %d, 1 proc): classifier %.1f MB/s, reference %.1f MB/s, %.0f us/body",
		ratio, speedBudgetRatio, speedRuns, float64(total)/1e6/bestFind.Seconds(), float64(total)/1e6/bestRef.Seconds(),
		float64(bestFind.Microseconds())/float64(len(texts)))
	if ratio > speedBudgetRatio {
		return false, "too slow: " + msg
	}
	return true, msg
}

// The gate must catch a real slowdown of the classifier: the same classifier made to do its work twice is
// 2x slower, on any host, and must not pass.
func TestSpeedGateCatchesA2xSlowdown(t *testing.T) {
	texts := gateTexts(t)
	c := New()
	twice := func(b []byte) []Span {
		c.Find(b)
		return c.Find(b)
	}
	if ok, msg := speedGate(texts, twice); ok {
		t.Errorf("a 2x slower classifier passes the speed gate: %s", msg)
	} else {
		t.Logf("caught: %s", msg)
	}
}
