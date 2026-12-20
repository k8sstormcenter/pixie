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
	"regexp"
	"strings"

	"px.dev/pixie/src/shared/p2filter/piiclass/internal/pii"
)

// Free text has no field name to lean on. These finders take a value for personal data when it stands in the
// printed form of its kind, or when a word that names the kind stands right before it and the value passes
// that kind's check. German-speaking countries first.

// houseNo is a house number and what Austrian and German addresses add to it: staircase, floor and door as
// words or as a run joined by slashes ("2 Stiege 5/3/48", "12a/3/7", "45 Top 12", "7, 2. Stock, Tür 9").
const houseNo = `\d{1,4}[a-zA-Z]?(?:\s?[/-]\s?\d{1,4}[a-zA-Z]?)*(?:,?\s(?:\d\.\s)?(?:Stiege|Stg\.?|Tür|Tuer|Top|Stock|OG|EG|DG|Haus|Block|Whg\.?|Wohnung|Zi\.?|Zimmer)(?:\s?\d{1,4}[a-zA-Z]?(?:\s?/\s?\d{1,4})*)?){0,3}`

var (
	// identifiers whose printed form is distinctive on its own
	chAHV   = regexp.MustCompile(`\b756[. ]?\d{4}[. ]?\d{4}[. ]?\d{2}\b`)
	deRVNR  = regexp.MustCompile(`\b\d{2} ?\d{6} ?[A-Z] ?\d{3}\b`)
	atSVNRf = regexp.MustCompile(`\b\d{4}[ /-]\d{6}\b`)
	deTaxF  = regexp.MustCompile(`\b\d{2} \d{3} \d{3} \d{3}\b`)
	fiHETU  = regexp.MustCompile(`\b\d{6}[+\-A-FU-Y]\d{3}[0-9A-Y]\b`)
	esDNI   = regexp.MustCompile(`\b(?:\d{8}|[XYZ]\d{7})-?[A-Z]\b`)

	// a word that names a national identifier, then at most a few separators, then the candidate

	// German street names end in a street word, joined ("Hauptstraße 12") or apart ("Mariahilfer Straße 45")
	street  = regexp.MustCompile(`\b[A-ZÄÖÜ][\wäöüßÄÖÜ.\-]*(?:stra(?:ß|ss)e|str\.?|gasse|weg|platz|allee|ring|damm|ufer|steig|zeile|markt|graben|chaussee|promenade)\s+` + houseNo + `|\b[A-ZÄÖÜ][\wäöüßÄÖÜ.\-]+(?:er|e|en)?\s+(?:Stra(?:ß|ss)e|Str\.?|Gasse|Weg|Platz|Allee|Ring|Damm|Ufer|Markt)\s+` + houseNo)
	plzCity = regexp.MustCompile(`^,?\s{1,3}(?:(?:D|A|CH)-)?\d{4,5}\s+[A-ZÄÖÜ][\wäöüßÄÖÜ.\-]{2,30}(?:\s(?:am|an der|im|bei|ob der)\s[A-ZÄÖÜ][\wäöüß]+)?`)

	saluted = regexp.MustCompile(`\b(?:Herrn?|Frau|Hr\.|Fr\.|Mr\.?|Mrs\.?|Ms\.?|Dr\.|Prof\.|Mag\.|Dipl\.-Ing\.|Ing\.)\s+(?:(?:Dr\.|Prof\.|Mag\.|med\.|jur\.|Dipl\.-Ing\.|Ing\.)\s+){0,3}([A-ZÄÖÜ][a-zäöüß]+(?:-[A-ZÄÖÜ][a-zäöüß]+)?(?:\s+(?:von |van |de |zu )?[A-ZÄÖÜ][a-zäöüß]+(?:-[A-ZÄÖÜ][a-zäöüß]+)?){0,2})`)
	// words that follow a title and are not names
	notName = map[string]bool{"Der": true, "Die": true, "Das": true, "Und": true, "Oder": true, "Doktor": true, "Professor": true}
)

func strip(s string) string {
	return strings.Map(func(r rune) rune {
		if r == ' ' || r == '.' || r == '-' || r == '/' {
			return -1
		}
		return r
	}, s)
}

// nationalID says the candidate, separators removed, is a valid identifier of one of the kinds this package
// knows.
func nationalID(v string) bool {
	return ValidDESteuerID(v) || ValidATSVNR(v) || ValidDERVNR(v) || ValidCHAHV(v) || ValidDEAusweis(v) ||
		ValidNLBSN(v) || ValidPLPESEL(v) || ValidBENN(v) || ValidSEPNR(v) || ValidESDNI(v) || ValidFIHETU(v)
}

func hasDigit(s string) bool {
	for i := 0; i < len(s); i++ {
		if isDigit(s[i]) {
			return true
		}
	}
	return false
}

// Words that name a kind of value, lower case. A value is read right after one of them: at most six bytes
// that are neither letter nor digit in between. The scan is a plain substring search per word; patterns with
// many alternatives cost more than the rest of the classifier together.
var (
	idWords = []string{
		"steuer-id", "steuerid", "steueridentifikationsnummer", "steuerliche identifikationsnummer", "identifikationsnummer", "idnr", "steuernummer", "steuer-nr", "tax id", "tax number", "tax identification number", "tin",
		"sozialversicherungsnummer", "sozialversicherungsnr", "sv-nr", "sv-nummer", "svnr", "versicherungsnummer", "rentenversicherungsnummer", "social security number", "social security no", "ssn", "national id", "national identification number",
		"personalausweisnummer", "personalausweis-nr", "personalausweis", "ausweisnummer", "ausweis-nr", "reisepassnummer", "reisepass-nr", "reisepass", "passnummer", "pass-nr", "passport number", "passport no", "passport", "id card number", "id card",
		"führerscheinnummer", "driver's license", "driver license", "driving licence",
		"bsn", "burgerservicenummer", "pesel", "personnummer", "rijksregisternummer", "numéro national", "numero national", "dni", "nie", "henkilötunnus", "ahv-nr", "ahv-nummer", "ahvn13", "ahv", "avs",
	}
	cardWords  = []string{"kreditkartennummer", "kreditkarte", "kartennummer", "karten-nr", "kartennr", "card number", "card no", "credit card", "debit card", "card", "cc", "pan", "visa", "mastercard", "amex", "maestro"}
	dobWords   = []string{"geboren am", "geboren", "geb. am", "geb.", "geburtsdatum", "geburtstag", "date of birth", "dob", "born on", "born", "né le", "née le", "nato il", "nata il", "nacido el", "nacida el"}
	phoneWords = []string{"telefonnummer", "telefon", "tel.", "tel", "mobilnummer", "mobiltelefon", "mobil", "mobile", "handynummer", "handy", "fax", "phone number", "phone", "rufnummer", "durchwahl", "erreichbar unter", "call"}
	streetTrig = []string{"straße", "strasse", "str.", "str ", "gasse", "weg ", "platz ", "allee ", "ring ", "damm ", "ufer ", "steig ", "zeile ", "markt ", "graben ", "chaussee ", "promenade "}
	titleTrig  = []string{"Herr", "Frau", "Hr.", "Fr.", "Mr", "Ms", "Dr.", "Prof.", "Mag.", "Ing."}
)

// afterWords calls fn with the bounds of the text that follows each occurrence of one of words in ls, the
// lower-cased body: the word must not be part of a longer word, up to six separator bytes are skipped, and
// the value is the longest run of bytes value accepts, at most max long.
func afterWords(ls string, words []string, maxLen int, value func(byte) bool, fn func(a, b int)) {
	for _, w := range words {
		for from := 0; ; {
			i := strings.Index(ls[from:], w)
			if i < 0 {
				break
			}
			i += from
			from = i + len(w)
			if i > 0 && isAlnum(ls[i-1]) {
				continue
			}
			a := from
			if a < len(ls) && isAlnum(ls[a]) && !isDigit(ls[a]) { // the word goes on: "tel" in "telegram"
				continue
			}
			for n := 0; a < len(ls) && n < 6 && !isAlnum(ls[a]) && ls[a] != '+' && ls[a] != '('; n++ {
				a++
			}
			b := a
			for b < len(ls) && b-a < maxLen && value(ls[b]) {
				b++
			}
			for b > a && !isAlnum(ls[b-1]) && ls[b-1] != ')' {
				b--
			}
			if b > a {
				fn(a, b)
			}
		}
	}
}

func idByte(c byte) bool {
	return isDigit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == ' ' || c == '.' || c == '-' || c == '/'
}
func numByte(c byte) bool  { return isDigit(c) || c == ' ' || c == '-' }
func dateByte(c byte) bool { return isDigit(c) || c == '.' || c == '/' || c == '-' }
func phoneByte(c byte) bool {
	return isDigit(c) || c == ' ' || c == '+' || c == '(' || c == ')' || c == '/' || c == '.' || c == '-'
}

var dateShape = regexp.MustCompile(`^(?:\d{1,2}[./-]\d{1,2}[./-]\d{2,4}|\d{4}-\d{2}-\d{2})`)

// euSpans finds European personal data in free text.
func euSpans(s string) []Span {
	var out []Span
	add := func(cls string, a, b int) { out = append(out, Span{Class: cls, Start: a, End: b, Source: "floor"}) }
	if containsAny(s, titleTrig) {
		for _, m := range saluted.FindAllStringSubmatchIndex(s, -1) {
			first := s[m[2]:m[3]]
			if i := strings.IndexByte(first, ' '); i > 0 {
				first = first[:i]
			}
			if !notName[first] {
				add("name", m[2], m[3])
			}
		}
	}
	if !hasDigit(s) {
		return out
	}
	ls := lower(s)
	if len(ls) != len(s) { // lower-casing moved the bytes (rare letters): offsets would not carry over
		ls = s
	}
	each := func(re *regexp.Regexp, ok func(string) bool) {
		for _, m := range re.FindAllStringIndex(s, -1) {
			if ok(strip(s[m[0]:m[1]])) && !hyphenGlued(s, m[0], m[1]) {
				add("ssn", m[0], m[1])
			}
		}
	}
	if strings.Contains(s, "756") {
		each(chAHV, ValidCHAHV)
	}
	if printedID(s) {
		each(deRVNR, ValidDERVNR)
		each(atSVNRf, ValidATSVNR)
		each(deTaxF, ValidDESteuerID)
		each(esDNI, ValidESDNI)
		for _, m := range fiHETU.FindAllStringIndex(s, -1) { // not stripped: the century sign can be '-'
			if ValidFIHETU(s[m[0]:m[1]]) {
				add("ssn", m[0], m[1])
			}
		}
	}
	afterWords(ls, idWords, 26, idByte, func(a, b int) {
		// the value may run on into the next word: take its longest valid prefix that ends on a boundary
		for e := b; e > a+6; e-- {
			if !isAlnum(s[e-1]) || (e < b && isAlnum(s[e])) {
				continue
			}
			v := strings.ToUpper(strip(s[a:e]))
			if nationalID(v) || (len(v) >= 8 && len(v) <= 13 && plausibleID(v)) {
				add("ssn", a, e)
				return
			}
		}
	})
	afterWords(ls, cardWords, 37, numByte, func(a, b int) {
		if v := strip(s[a:b]); len(v) >= 13 && len(v) <= 19 && digitsOnly(v) && pii.Luhn(v) {
			add("ccn", a, b)
		}
	})
	afterWords(ls, dobWords, 10, dateByte, func(a, b int) {
		if m := dateShape.FindStringIndex(s[a:b]); m != nil {
			add("dob", a, a+m[1])
		}
	})
	afterWords(ls, phoneWords, 24, phoneByte, func(a, b int) {
		if countDigits(s[a:b]) >= 7 && (s[a] == '+' || s[a] == '0' || s[a] == '(') {
			add("phone", a, b)
		}
	})
	if containsAny(ls, streetTrig) {
		for _, m := range street.FindAllStringIndex(s, -1) {
			// "str" without a dot ends many words; as a street it needs a name of some length before it
			if w, _, _ := strings.Cut(s[m[0]:m[1]], " "); strings.HasSuffix(w, "str") && len(w) < 7 {
				continue
			}
			end := m[1]
			if c := plzCity.FindStringIndex(s[end:]); c != nil {
				end += c[1]
			}
			add("address", m[0], end)
		}
	}
	return out
}

// printedID is a cheap test for the printed forms the distinctive patterns look for: a digit followed by a
// separator or a capital letter and then a digit again somewhere in the text.
func printedID(s string) bool {
	for i := 1; i+1 < len(s); i++ {
		c := s[i]
		if (c == ' ' || c == '/' || c == '-' || c == '+' || (c >= 'A' && c <= 'Z')) && isDigit(s[i-1]) && (isDigit(s[i+1]) || (s[i+1] >= 'A' && s[i+1] <= 'Z')) {
			return true
		}
	}
	return false
}

// plausibleID accepts, right after a word that names an identifier, a value that is mostly digits and long
// enough to be one, for the national schemes this package has no check for. A value of letters only is a word.
func plausibleID(v string) bool {
	d := 0
	for i := 0; i < len(v); i++ {
		if isDigit(v[i]) {
			d++
		}
	}
	return d >= 6 && d*10 >= len(v)*6
}
