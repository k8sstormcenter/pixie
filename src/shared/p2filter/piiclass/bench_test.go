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
	"os"
	"sort"
	"strconv"
	"strings"
	"testing"
	"unicode/utf8"
)

// TestPublicBenchmark scores a detector on a public labelled corpus in the AI4Privacy pii-masking layout:
// one JSON object per line with "source_text" and "privacy_mask" [{label, start, end}], offsets in characters.
//
//	PIICLASS_BENCH_FILE   the corpus (never committed; its licence forbids redistribution)
//	PIICLASS_BENCH_LIMIT  number of texts to read, 0 for all
//	PIICLASS_BENCH_PRED   optional: predictions of another detector, one JSON object per line
//	                      {"uid": …, "spans": [{"start", "end", "class"}]}, character offsets; scored
//	                      with the same code instead of this package
//	PIICLASS_BENCH_OUT    optional: write the result as JSON
//
// A labelled value counts as found when a predicted span overlaps it, and as found with the right class when
// that span's class is the one the label maps to. A predicted span counts as wrong when it overlaps no labelled
// value at all. Labels this package has no class for are listed with what was found anyway.
func TestPublicBenchmark(t *testing.T) {
	path := os.Getenv("PIICLASS_BENCH_FILE")
	if path == "" {
		t.Skip("PIICLASS_BENCH_FILE not set")
	}
	limit, _ := strconv.Atoi(os.Getenv("PIICLASS_BENCH_LIMIT"))
	res, err := scoreCorpus(path, os.Getenv("PIICLASS_BENCH_PRED"), limit)
	if err != nil {
		t.Fatal(err)
	}
	fmt.Print(res.table())
	if out := os.Getenv("PIICLASS_BENCH_OUT"); out != "" {
		b, _ := json.MarshalIndent(res, "", " ")
		if err := os.WriteFile(out, b, 0o644); err != nil {
			t.Fatal(err)
		}
	}
}

// benchClass maps the corpus's labels to this package's classes. A label that is not here has no class.
var benchClass = map[string]string{
	"EMAIL": "email", "TELEPHONENUM": "phone", "CREDITCARDNUMBER": "ccn", "DATEOFBIRTH": "dob",
	"GIVENNAME": "name", "SURNAME": "name", "TITLE": "name",
	"STREET": "address", "CITY": "address", "ZIPCODE": "address", "BUILDINGNUM": "address",
	"SOCIALNUM": "ssn", "IDCARDNUM": "ssn", "PASSPORTNUM": "ssn", "DRIVERLICENSENUM": "ssn", "TAXNUM": "ssn",
	"ACCOUNTNUM": "iban", "PASSWORD": "password", "IP": "ipv4",
}

type labelScore struct {
	Label      string `json:"label"`
	Class      string `json:"class"`
	Gold       int    `json:"gold"`
	Found      int    `json:"found"`
	RightClass int    `json:"right_class"`
}

type classScore struct {
	Class     string `json:"class"`
	Predicted int    `json:"predicted"`
	OnLabel   int    `json:"on_a_labelled_value"`
	OnNothing int    `json:"on_nothing"`
}

type benchResult struct {
	Texts   int          `json:"texts"`
	Bytes   int          `json:"bytes"`
	Labels  []labelScore `json:"labels"`
	Classes []classScore `json:"classes"`
}

type benchSpan struct {
	Start int    `json:"start"`
	End   int    `json:"end"`
	Class string `json:"class"`
	Label string `json:"label"`
}

func scoreCorpus(path, predPath string, limit int) (benchResult, error) {
	var res benchResult
	preds := map[string][]benchSpan{}
	if predPath != "" {
		err := eachLine(predPath, func(b []byte) {
			var p struct {
				UID   json.RawMessage `json:"uid"`
				Spans []benchSpan     `json:"spans"`
			}
			if json.Unmarshal(b, &p) == nil {
				preds[string(p.UID)] = p.Spans
			}
		})
		if err != nil {
			return res, err
		}
	}
	c := New()
	labels := map[string]*labelScore{}
	classes := map[string]*classScore{}
	err := eachLine(path, func(b []byte) {
		if limit > 0 && res.Texts >= limit {
			return
		}
		var row struct {
			Text string          `json:"source_text"`
			UID  json.RawMessage `json:"uid"`
			Mask []benchSpan     `json:"privacy_mask"`
		}
		if json.Unmarshal(b, &row) != nil || row.Text == "" {
			return
		}
		res.Texts++
		res.Bytes += len(row.Text)
		var got []benchSpan // in character offsets, like the corpus
		if predPath != "" {
			got = preds[string(row.UID)]
		} else {
			at := runeIndex(row.Text)
			for _, sp := range c.Find([]byte(row.Text)) {
				got = append(got, benchSpan{Start: at(sp.Start), End: at(sp.End), Class: sp.Class})
			}
		}
		hit := make([]bool, len(got))
		for _, g := range row.Mask {
			ls := labels[g.Label]
			if ls == nil {
				ls = &labelScore{Label: g.Label, Class: benchClass[g.Label]}
				labels[g.Label] = ls
			}
			ls.Gold++
			found, right := false, false
			for i, p := range got {
				if p.Start < g.End && p.End > g.Start {
					hit[i], found = true, true
					if p.Class == ls.Class {
						right = true
					}
				}
			}
			if found {
				ls.Found++
			}
			if right {
				ls.RightClass++
			}
		}
		for i, p := range got {
			cs := classes[p.Class]
			if cs == nil {
				cs = &classScore{Class: p.Class}
				classes[p.Class] = cs
			}
			cs.Predicted++
			if hit[i] {
				cs.OnLabel++
			} else {
				cs.OnNothing++
			}
		}
	})
	for _, l := range labels {
		res.Labels = append(res.Labels, *l)
	}
	sort.Slice(res.Labels, func(i, j int) bool { return res.Labels[i].Gold > res.Labels[j].Gold })
	for _, cs := range classes {
		res.Classes = append(res.Classes, *cs)
	}
	sort.Slice(res.Classes, func(i, j int) bool { return res.Classes[i].Predicted > res.Classes[j].Predicted })
	return res, err
}

// runeIndex returns a function from byte offset to character offset in s.
func runeIndex(s string) func(int) int {
	if utf8.RuneCountInString(s) == len(s) {
		return func(i int) int { return i }
	}
	idx := make([]int, len(s)+1)
	n := 0
	for i := range s {
		idx[i] = n
		n++
	}
	idx[len(s)] = n
	for i := len(s) - 1; i > 0; i-- { // bytes inside a character point at its start
		if idx[i] == 0 {
			idx[i] = idx[i+1]
		}
	}
	return func(i int) int { return idx[i] }
}

func eachLine(path string, fn func([]byte)) error {
	f, err := os.Open(path)
	if err != nil {
		return err
	}
	defer f.Close()
	sc := bufio.NewScanner(f)
	sc.Buffer(make([]byte, 1<<20), 64<<20)
	for sc.Scan() {
		fn(sc.Bytes())
	}
	return sc.Err()
}

func pct(a, b int) string {
	if b == 0 {
		return "   -"
	}
	return fmt.Sprintf("%3.0f%%", 100*float64(a)/float64(b))
}

func (r benchResult) table() string {
	var b strings.Builder
	fmt.Fprintf(&b, "%d texts, %d bytes\n", r.Texts, r.Bytes)
	fmt.Fprintf(&b, "%-18s %-9s %7s %7s %6s %7s %6s\n", "label", "our class", "values", "found", "", "right", "")
	for _, l := range r.Labels {
		cls := l.Class
		if cls == "" {
			cls = "(none)"
		}
		fmt.Fprintf(&b, "%-18s %-9s %7d %7d %6s %7d %6s\n", l.Label, cls, l.Gold, l.Found, pct(l.Found, l.Gold), l.RightClass, pct(l.RightClass, l.Gold))
	}
	fmt.Fprintf(&b, "%-18s %9s %7s %7s\n", "predicted class", "spans", "on a labelled value", "on nothing")
	for _, c := range r.Classes {
		fmt.Fprintf(&b, "%-18s %9d %7d %6s %7d %6s\n", c.Class, c.Predicted, c.OnLabel, pct(c.OnLabel, c.Predicted), c.OnNothing, pct(c.OnNothing, c.Predicted))
	}
	return b.String()
}

func TestBenchScoringCountsWhatItSays(t *testing.T) {
	dir := t.TempDir()
	corpus := dir + "/c.jsonl"
	// the second text has a two-byte character before the value, so byte and character offsets differ
	lines := []string{
		`{"uid":1,"source_text":"mail ada@example.org now","privacy_mask":[{"label":"EMAIL","start":5,"end":20},{"label":"GIVENNAME","start":21,"end":24}]}`,
		`{"uid":2,"source_text":"für bob@example.org","privacy_mask":[{"label":"EMAIL","start":4,"end":19}]}`,
	}
	if err := os.WriteFile(corpus, []byte(strings.Join(lines, "\n")+"\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	r, err := scoreCorpus(corpus, "", 0)
	if err != nil {
		t.Fatal(err)
	}
	by := map[string]labelScore{}
	for _, l := range r.Labels {
		by[l.Label] = l
	}
	if e := by["EMAIL"]; e.Gold != 2 || e.Found != 2 || e.RightClass != 2 {
		t.Errorf("EMAIL %+v", e)
	}
	if n := by["GIVENNAME"]; n.Gold != 1 || n.Found != 0 {
		t.Errorf("GIVENNAME %+v: a name in free text has no key and must count as missed", n)
	}
	// another detector's predictions are scored by the same rule: one right, one on nothing, one of the wrong class
	pred := dir + "/p.jsonl"
	if err := os.WriteFile(pred, []byte(`{"uid":1,"spans":[{"start":5,"end":20,"class":"email"},{"start":0,"end":4,"class":"name"}]}`+"\n"+
		`{"uid":2,"spans":[{"start":4,"end":19,"class":"phone"}]}`+"\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	r, err = scoreCorpus(corpus, pred, 0)
	if err != nil {
		t.Fatal(err)
	}
	for _, l := range r.Labels {
		if l.Label == "EMAIL" && (l.Found != 2 || l.RightClass != 1) {
			t.Errorf("predictions: EMAIL %+v", l)
		}
	}
	for _, c := range r.Classes {
		if c.Class == "name" && c.OnNothing != 1 {
			t.Errorf("predictions: name %+v", c)
		}
	}
}
