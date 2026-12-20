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
	"strings"
	"testing"
)

// TestShopEval scores the classifier on a capture of the sample shop against the values its load generator
// planted. It needs PIICLASS_SHOP_DIR with manifest.jsonl and rows.jsonl of one run and is skipped without.
// A planted value counts when it stands in a captured field and a span covers it; kinds shorter than six
// bytes are left out, they occur inside other values by chance.
func TestShopEval(t *testing.T) {
	dir := os.Getenv("PIICLASS_SHOP_DIR")
	if dir == "" {
		t.Skip("PIICLASS_SHOP_DIR not set")
	}
	type val struct{ kind, v string }
	var vals []val
	scan := func(name string, each func([]byte)) {
		f, err := os.Open(dir + "/" + name)
		if err != nil {
			t.Fatal(err)
		}
		defer f.Close()
		sc := bufio.NewScanner(f)
		sc.Buffer(make([]byte, 1<<20), 256<<20)
		for sc.Scan() {
			each(sc.Bytes())
		}
	}
	scan("manifest.jsonl", func(b []byte) {
		var m map[string]any
		if json.Unmarshal(b, &m) != nil {
			return
		}
		v, _ := m["value"].(string)
		k, _ := m["kind"].(string)
		if len(v) >= 5 && k != "late_marker" {
			vals = append(vals, val{k, v})
		}
	})
	var rows []map[string]string
	scan("rows.jsonl", func(b []byte) {
		var raw map[string]any
		if json.Unmarshal(b, &raw) != nil {
			return
		}
		r := map[string]string{}
		for k, v := range raw {
			if s, ok := v.(string); ok {
				r[k] = s
			}
		}
		if strings.Contains(r["pod"], "/") {
			rows = append(rows, r)
		}
	})
	sort.SliceStable(rows, func(i, j int) bool { return rows[i]["time_"] < rows[j]["time_"] })

	c, st := New(), &Statements{}
	present, found := map[string]int{}, map[string]int{}
	as := map[string]map[string]int{}
	other := map[string]int{}
	bytes := 0
	for _, r := range rows {
		for name, s := range r {
			switch name {
			case "pod", "client", "upid", "conn_id", "time_", "_table", "remote_addr", "local_addr", "req_cmd":
				continue
			}
			if len(s) < 6 {
				continue
			}
			bytes += len(s)
			var spans []Span
			if r["_table"] == "pgsql" && name == "req" {
				spans = c.FindPG(st, r["upid"]+"|"+r["remote_addr"]+"|"+r["remote_port"], r["req_cmd"], s)
			} else {
				spans = c.Find([]byte(s))
			}
			covered := make([]bool, len(spans))
			seen := map[string]bool{}
			for _, v := range vals {
				i := strings.Index(s, v.v)
				if i < 0 || seen[v.kind+v.v] {
					continue
				}
				seen[v.kind+v.v] = true
				present[v.kind]++
				for j, sp := range spans {
					if sp.Start <= i && sp.End >= i+len(v.v) {
						covered[j] = true
						found[v.kind]++
						if as[v.kind] == nil {
							as[v.kind] = map[string]int{}
						}
						as[v.kind][sp.Kind+":"+sp.Class]++
						break
					}
				}
			}
			for j, sp := range spans {
				if !covered[j] {
					other[r["_table"]+" "+name+" "+sp.Kind+":"+sp.Class]++
				}
			}
		}
	}
	fmt.Printf("%d rows, %d bytes classified\n", len(rows), bytes)
	var kinds []string
	for k := range present {
		kinds = append(kinds, k)
	}
	sort.Strings(kinds)
	for _, k := range kinds {
		fmt.Printf("%-18s on the wire %5d  covered %5d  as %v\n", k, present[k], found[k], as[k])
	}
	var o []string
	for k, n := range other {
		o = append(o, fmt.Sprintf("%6d %s", n, k))
	}
	sort.Sort(sort.Reverse(sort.StringSlice(o)))
	fmt.Println("marked without a planted value under it:")
	for _, l := range o {
		fmt.Println(" ", l)
	}
}
