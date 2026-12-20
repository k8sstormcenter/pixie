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

// Free text in German and English with published specimen numbers. Nothing here is a real person's.
func TestEuropeanFreeText(t *testing.T) {
	for name, c := range map[string]struct {
		text string
		want map[string]string
	}{
		"tax id after its word":        {"Ihre Steuer-ID: 86095742719 wurde gespeichert.", map[string]string{"86095742719": ":ssn"}},
		"a mistyped id after its word": {"Steuer-ID: 86095742718", map[string]string{"86095742718": ":ssn"}},
		"tax id in its printed form":   {"Bescheid zu 86 095 742 719 vom Finanzamt", map[string]string{"86 095 742 719": ":ssn"}},
		"austrian insurance number":    {"SV-Nr. 1237 010180, bitte angeben", map[string]string{"1237 010180": ":ssn"}},
		"german pension number":        {"Rentenversicherungsnummer 15 070649 C 103", map[string]string{"15 070649 C 103": ":ssn"}},
		"swiss insurance number":       {"AHV 756.9217.0769.85", map[string]string{"756.9217.0769.85": ":ssn"}},
		"identity card":                {"Personalausweis: T220001293", map[string]string{"T220001293": ":ssn"}},
		"spanish and finnish":          {"DNI 12345678Z, henkilötunnus 131052-308T", map[string]string{"12345678Z": ":ssn", "131052-308T": ":ssn"}},
		"card after its word":          {"Kreditkarte: 4000 0086 2217 0417 gültig", map[string]string{}},
		"valid card after its word":    {"Kartennummer 6304000000000000", map[string]string{"6304000000000000": ":ccn"}},
		"birth date after its word":    {"geboren am 03.07.1984 in Graz", map[string]string{"03.07.1984": ":dob"}},
		"birth date, english":          {"Date of birth: 1984-07-03", map[string]string{"1984-07-03": ":dob"}},
		"national phone after a word":  {"Tel.: 0316 123456-0 oder Mobil 0664/1234567", map[string]string{"0316 123456-0": ":phone", "0664/1234567": ":phone"}},
		"street with number":           {"Lieferung an Mariahilfer Straße 45/3, 1060 Wien bis Freitag", map[string]string{"Mariahilfer Straße 45/3, 1060 Wien": ":address"}},
		"joined street name":           {"wohnhaft Hauptstraße 12a, D-80331 München", map[string]string{"Hauptstraße 12a, D-80331 München": ":address"}},
		"viennese address":             {"zugestellt an Rupprechtstr 2 Stiege 5/3/48 am Montag", map[string]string{"Rupprechtstr 2 Stiege 5/3/48": ":address"}},
		"viennese address with town":   {"Rupprechtstr 2 Stiege 5/3/48 1040 Wien", map[string]string{"Rupprechtstr 2 Stiege 5/3/48 1040 Wien": ":address"}},
		"the same with a comma":        {"Rupprechtstr 2 Stiege 5/3/48, 1040 Wien, Österreich", map[string]string{"Rupprechtstr 2 Stiege 5/3/48, 1040 Wien": ":address"}},
		"staircase, floor and door":    {"Adresse: Linzer Str. 7, 2. Stock, Tür 9, 4020 Linz", map[string]string{"Linzer Str. 7, 2. Stock, Tür 9, 4020 Linz": ":address"}},
		"house number with slashes":    {"Wohnort Neubaugasse 12a/3/7, 1070 Wien", map[string]string{"Neubaugasse 12a/3/7, 1070 Wien": ":address"}},
		"door as top":                  {"Lieferadresse Praterstraße 45 Top 12", map[string]string{"Praterstraße 45 Top 12": ":address"}},
		"saluted name":                 {"Sehr geehrte Frau Dr. Anna Huber-Maier, anbei", map[string]string{"Anna Huber-Maier": ":name"}},
		"saluted surname":              {"Herr Gruber hat angerufen", map[string]string{"Gruber": ":name"}},
	} {
		got := classesOf(c.text, New().Find([]byte(c.text)))
		for v, want := range c.want {
			if got[v] != want {
				t.Errorf("%s: %q is %q, want %q (all %v)", name, v, got[v], want, got)
			}
		}
		if len(got) != len(c.want) {
			t.Errorf("%s: marked %v, want only %v", name, got, c.want)
		}
	}
}

func TestEuropeanFreeTextDecoys(t *testing.T) {
	for name, text := range map[string]string{
		"an eleven-digit number without its word":  "Bestellung 86095742719 ist unterwegs",
		"ten digits that look like an insurance":   "Rechnung 1238 010180 offen",
		"four port numbers":                        "ports 8080 8443 9090 3000 open",
		"a date that is not a birth date":          "Lieferung am 03.07.2026, Rechnung vom 01.07.2026",
		"a number after a word that is no phone":   "Telegramm 12345678 angekommen, Protokoll 0815",
		"a street word without a house number":     "Der Weg ist das Ziel, am Marktplatz treffen",
		"a word ending in str and a number":        "Der Abstr 2 Wert und Register 5/3/48",
		"a title before something that is no name": "Herr der Ringe, Frau und Mann, Dr. med. dent.",
		"a word that contains a trigger":           "Die Kartei 4000008622170417 und Patin 1234567890123",
		"tax word and a short number":              "Steuernummer 12345",
	} {
		if sp := New().Find([]byte(text)); len(sp) != 0 {
			t.Errorf("%s: marked %v", name, classesOf(text, sp))
		}
	}
}
