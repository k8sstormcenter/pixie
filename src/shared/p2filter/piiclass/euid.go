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

import "strings"

// National identifiers with a check digit, for the German-speaking countries first and a few other EU states.
// Each validator takes the identifier with its separators removed and says whether the check digit and the
// structure are right. A check of one digit accepts one random number in ten, so a bare digit run is taken as
// an identifier only in its own printed form or next to a word that names it (euid_find.go).

func digitsOnly(s string) bool {
	if s == "" {
		return false
	}
	for i := 0; i < len(s); i++ {
		if s[i] < '0' || s[i] > '9' {
			return false
		}
	}
	return true
}

// iso7064mod1110 is the check of ISO 7064 MOD 11,10 over the digits before the last.
func iso7064mod1110(s string) bool {
	p := 10
	for i := 0; i < len(s)-1; i++ {
		sum := (int(s[i]-'0') + p) % 10
		if sum == 0 {
			sum = 10
		}
		p = (sum * 2) % 11
	}
	c := 11 - p
	if c == 10 {
		c = 0
	}
	return c == int(s[len(s)-1]-'0')
}

// ValidDESteuerID: German tax identification number, 11 digits, first not 0, in the first ten exactly one
// digit two or three times and the others at most once, check digit ISO 7064 MOD 11,10.
func ValidDESteuerID(s string) bool {
	if len(s) != 11 || !digitsOnly(s) || s[0] == '0' {
		return false
	}
	var n [10]int
	for i := 0; i < 10; i++ {
		n[s[i]-'0']++
	}
	multi := 0
	for _, c := range n {
		switch {
		case c == 2 || c == 3:
			multi++
		case c > 3:
			return false
		}
	}
	return multi == 1 && iso7064mod1110(s)
}

// ValidDEVAT: German VAT number, DE and 9 digits, same check.
func ValidDEVAT(s string) bool {
	return len(s) == 11 && strings.HasPrefix(s, "DE") && digitsOnly(s[2:]) && s[2] != '0' && iso7064mod1110(s[2:])
}

// ValidDERVNR: German pension insurance number: area (2 digits), birth date DDMMYY, initial letter, serial
// (2 digits), check digit. The letter counts as its position in the alphabet, two digits; weights
// 2,1,2,5,7,1,2,1,2,1,2,1, digit sums of the products, modulo 10.
func ValidDERVNR(s string) bool {
	if len(s) != 12 || !digitsOnly(s[:8]) || s[8] < 'A' || s[8] > 'Z' || !digitsOnly(s[9:]) {
		return false
	}
	if d, m := int(s[2]-'0')*10+int(s[3]-'0'), int(s[4]-'0')*10+int(s[5]-'0'); d < 1 || d > 31 || m < 1 || m > 12 {
		return false
	}
	letter := int(s[8]-'A') + 1
	d := []int{}
	for i := 0; i < 8; i++ {
		d = append(d, int(s[i]-'0'))
	}
	d = append(d, letter/10, letter%10, int(s[9]-'0'), int(s[10]-'0'))
	w := []int{2, 1, 2, 5, 7, 1, 2, 1, 2, 1, 2, 1}
	sum := 0
	for i, x := range d {
		p := x * w[i]
		sum += p/10 + p%10
	}
	return sum%10 == int(s[11]-'0')
}

// check731 is the 7-3-1 check of machine-readable travel documents: digits as they are, letters A=10 … Z=35.
func check731(body string, check byte) bool {
	w := [3]int{7, 3, 1}
	sum := 0
	for i := 0; i < len(body); i++ {
		c := body[i]
		var v int
		switch {
		case c >= '0' && c <= '9':
			v = int(c - '0')
		case c >= 'A' && c <= 'Z':
			v = int(c-'A') + 10
		default:
			return false
		}
		sum += v * w[i%3]
	}
	return check >= '0' && check <= '9' && sum%10 == int(check-'0')
}

// ValidDEAusweis: German identity card or passport number, 9 characters of the document alphabet and the
// 7-3-1 check digit.
func ValidDEAusweis(s string) bool {
	if len(s) != 10 {
		return false
	}
	letters := 0
	for i := 0; i < 9; i++ {
		c := s[i]
		switch {
		case c >= '0' && c <= '9':
		case strings.IndexByte("CFGHJKLMNPRTVWXYZ", c) >= 0:
			letters++
		default:
			return false
		}
	}
	return letters >= 1 && strings.IndexByte("CFGHJKLMNPRTVWXY", s[0]) >= 0 && check731(s[:9], s[9])
}

// ValidATSVNR: Austrian social insurance number: serial (3 digits), check digit, birth date DDMMYY.
// Check = (3a + 7b + 9c + 5d + 8e + 4f + 2g + 1h + 6i) mod 11 over the other nine digits; 10 is never issued.
func ValidATSVNR(s string) bool {
	if len(s) != 10 || !digitsOnly(s) || s[0] == '0' {
		return false
	}
	if m := int(s[6]-'0')*10 + int(s[7]-'0'); m < 1 || m > 15 { // months 13 to 15 are used when the day is unknown
		return false
	}
	w := []int{3, 7, 9, 0, 5, 8, 4, 2, 1, 6}
	sum := 0
	for i := range w {
		sum += int(s[i]-'0') * w[i]
	}
	return sum%11 == int(s[3]-'0')
}

// ValidATUID: Austrian VAT number, ATU and 8 digits.
func ValidATUID(s string) bool {
	if len(s) != 11 || !strings.HasPrefix(s, "ATU") || !digitsOnly(s[3:]) {
		return false
	}
	d := s[3:]
	sum := 0
	for i := 0; i < 7; i++ {
		v := int(d[i] - '0')
		if i%2 == 1 {
			v = v/5 + (v*2)%10
		}
		sum += v
	}
	return (10-(sum+4)%10)%10 == int(d[7]-'0')
}

// ValidCHAHV: Swiss social insurance number, 13 digits beginning 756, EAN-13 check digit.
func ValidCHAHV(s string) bool {
	if len(s) != 13 || !digitsOnly(s) || !strings.HasPrefix(s, "756") {
		return false
	}
	sum := 0
	for i := 0; i < 12; i++ {
		v := int(s[i] - '0')
		if i%2 == 1 {
			v *= 3
		}
		sum += v
	}
	return (10-sum%10)%10 == int(s[12]-'0')
}

// ValidCHUID: Swiss business identification number, CHE and 9 digits, weights 5,4,3,2,7,6,5,4 modulo 11.
func ValidCHUID(s string) bool {
	if len(s) != 12 || !strings.HasPrefix(s, "CHE") || !digitsOnly(s[3:]) {
		return false
	}
	w := []int{5, 4, 3, 2, 7, 6, 5, 4}
	sum := 0
	for i, x := range w {
		sum += int(s[3+i]-'0') * x
	}
	c := 11 - sum%11
	if c == 11 {
		c = 0
	}
	return c != 10 && c == int(s[11]-'0')
}

// ValidESDNI: Spanish DNI (8 digits and a letter) or NIE (X, Y or Z, 7 digits and a letter).
func ValidESDNI(s string) bool {
	if len(s) != 9 {
		return false
	}
	num := s[:8]
	switch s[0] {
	case 'X':
		num = "0" + s[1:8]
	case 'Y':
		num = "1" + s[1:8]
	case 'Z':
		num = "2" + s[1:8]
	}
	if !digitsOnly(num) {
		return false
	}
	n := 0
	for i := 0; i < 8; i++ {
		n = n*10 + int(num[i]-'0')
	}
	return "TRWAGMYFPDXBNJZSQVHLCKE"[n%23] == s[8]
}

// ValidNLBSN: Dutch citizen service number, 9 digits, the eleven test with the last weight -1.
func ValidNLBSN(s string) bool {
	if len(s) != 9 || !digitsOnly(s) {
		return false
	}
	sum := 0
	for i := 0; i < 8; i++ {
		sum += int(s[i]-'0') * (9 - i)
	}
	sum -= int(s[8] - '0')
	return sum%11 == 0 && s != "000000000"
}

// ValidPLPESEL: Polish PESEL, 11 digits, weights 1,3,7,9 repeating.
func ValidPLPESEL(s string) bool {
	if len(s) != 11 || !digitsOnly(s) {
		return false
	}
	w := []int{1, 3, 7, 9, 1, 3, 7, 9, 1, 3}
	sum := 0
	for i, x := range w {
		sum += int(s[i]-'0') * x
	}
	if m := (int(s[2]-'0')*10 + int(s[3]-'0')) % 20; m < 1 || m > 12 {
		return false
	}
	return (10-sum%10)%10 == int(s[10]-'0')
}

// ValidBENN: Belgian national number, 11 digits: 97 minus the first nine modulo 97, with a leading 2 for
// people born from 2000.
func ValidBENN(s string) bool {
	if len(s) != 11 || !digitsOnly(s) {
		return false
	}
	var n, c int64
	for i := 0; i < 9; i++ {
		n = n*10 + int64(s[i]-'0')
	}
	c = int64(s[9]-'0')*10 + int64(s[10]-'0')
	if m := int(s[2]-'0')*10 + int(s[3]-'0'); m > 12 {
		return false
	}
	return 97-n%97 == c || 97-(2000000000+n)%97 == c
}

// ValidSEPNR: Swedish personal number, 10 digits (YYMMDDNNNC), Luhn.
func ValidSEPNR(s string) bool {
	if len(s) == 12 {
		s = s[2:]
	}
	if len(s) != 10 || !digitsOnly(s) {
		return false
	}
	if m := int(s[2]-'0')*10 + int(s[3]-'0'); m < 1 || m > 12 {
		return false
	}
	sum := 0
	for i := 0; i < 10; i++ {
		v := int(s[i] - '0')
		if i%2 == 0 {
			if v *= 2; v > 9 {
				v -= 9
			}
		}
		sum += v
	}
	return sum%10 == 0
}

// ValidFIHETU: Finnish personal identity code, DDMMYY, a century sign, three digits and a check character.
func ValidFIHETU(s string) bool {
	if len(s) != 11 || !digitsOnly(s[:6]) || !digitsOnly(s[7:10]) || strings.IndexByte("+-ABCDEFYXWVU", s[6]) < 0 {
		return false
	}
	n := 0
	for _, c := range s[:6] + s[7:10] {
		n = n*10 + int(c-'0')
	}
	return "0123456789ABCDEFHJKLMNPRSTUVWXY"[n%31] == s[10]
}
