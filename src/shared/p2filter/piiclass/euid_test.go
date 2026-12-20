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

import "testing"

// Published specimen and textbook numbers, not real people. They confirm the check rules independently of
// this code: each was taken from the issuing authority's description or the standard worked example.
func TestNationalIdentifiersPublishedExamples(t *testing.T) {
	for name, c := range map[string]struct {
		ok   func(string) bool
		good []string
		bad  []string
	}{
		"DE Steuer-ID":   {ValidDESteuerID, []string{"86095742719", "47036892816", "65929970489", "57549285017", "25768131411"}, []string{"86095742718", "12345678901", "00000000000", "11111111111"}},
		"DE VAT":         {ValidDEVAT, []string{"DE136695976"}, []string{"DE136695977", "DE000000000"}},
		"DE RVNR":        {ValidDERVNR, []string{"15070649C103"}, []string{"15070649C104", "15320649C103"}},
		"DE Ausweis":     {ValidDEAusweis, []string{"T220001293"}, []string{"T220001294", "1220001293"}},
		"AT SVNR":        {ValidATSVNR, []string{"1237010180"}, []string{"1238010180", "1237010181"}},
		"AT UID":         {ValidATUID, []string{"ATU13585627"}, []string{"ATU13585626"}},
		"CH AHV":         {ValidCHAHV, []string{"7569217076985"}, []string{"7569217076984", "7559217076985"}},
		"CH UID":         {ValidCHUID, []string{"CHE116281710"}, []string{"CHE116281711"}},
		"ES DNI and NIE": {ValidESDNI, []string{"12345678Z", "X1234567L"}, []string{"12345678A", "X1234567A"}},
		"NL BSN":         {ValidNLBSN, []string{"111222333", "123456782"}, []string{"111222334", "000000000"}},
		"PL PESEL":       {ValidPLPESEL, []string{"44051401359"}, []string{"44051401358"}},
		"BE national":    {ValidBENN, []string{"85073003328"}, []string{"85073003329"}},
		"SE personal":    {ValidSEPNR, []string{"8112189876", "198112189876"}, []string{"8112189877"}},
		"FI HETU":        {ValidFIHETU, []string{"131052-308T"}, []string{"131052-308U", "131052/308T"}},
	} {
		for _, s := range c.good {
			if !c.ok(s) {
				t.Errorf("%s: published example %s was refused", name, s)
			}
		}
		for _, s := range c.bad {
			if c.ok(s) {
				t.Errorf("%s: %s was accepted", name, s)
			}
		}
	}
}
