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

// The form of a query result as the tracer renders it, taken from a business application's demo data.
func TestQueryResultColumnsNameTheirValues(t *testing.T) {
	res := "id,name,email,phone,mobile,street,street2,zip,city,vat,function\n" +
		"45,Abigail Peterson,abigail.peterson39@example.com,[NULL],[NULL],[NULL],[NULL],[NULL],[NULL],[NULL],[NULL]\n" +
		"35,Addison Olson,addison.olson28@example.com,(223)-399-7637,[NULL],77 Santa Barbara Rd,[NULL],94523,Pleasant Hill,US12345673,Sales Representative\n" +
		"19,Floyd Steward,floyd.steward34@example.com,(145)-138-3401,[NUL... [TRUNCATED]"
	got := classesOf(res, New().Find([]byte(res)))
	for v, want := range map[string]string{
		"Abigail Peterson": ":name", "abigail.peterson39@example.com": ":email",
		"Addison Olson": ":name", "(223)-399-7637": ":phone", "77 Santa Barbara Rd": ":address", "94523": ":address", "Pleasant Hill": ":address",
		"Floyd Steward": ":name", "(145)-138-3401": ":phone",
	} {
		if got[v] != want {
			t.Errorf("%q is %q, want %q", v, got[v], want)
		}
	}
	for _, v := range []string{"45", "35", "Sales Representative", "[NULL]", "US12345673", "[NUL"} {
		if got[v] != "" {
			t.Errorf("%q was marked %s", v, got[v])
		}
	}
}

func TestQueryResultsThatAreNotPersonal(t *testing.T) {
	for name, res := range map[string]string{
		"a catalogue":            "id,name,price\n1,Garden Chair,4900\n2,Table,12900",
		"a name beside one mail": "id,name,owner_email\n1,Grid Run 12,ada@example.org",
		"no header":              "45,Abigail Peterson,abigail\n46,Audrey Peterson,audrey",
		"prose with commas":      "Dear all, please note, the meeting moved\nRegards, the team",
	} {
		got := classesOf(res, New().Find([]byte(res)))
		delete(got, "ada@example.org") // an e-mail has its own form
		if len(got) != 0 {
			t.Errorf("%s: marked %v", name, got)
		}
	}
	// a value with a comma shifts the columns: only values with a form of their own are taken
	res := "id,name,email,phone,street\n7,Miller, Ada,ada@example.org,+43 1 5551234,Hauptstr. 5"
	got := classesOf(res, New().Find([]byte(res)))
	if got["ada@example.org"] != ":email" || got["Miller"] != "" || got[" Ada"] != "" {
		t.Errorf("shifted row: %v", got)
	}
}

func TestABareNameIsAPersonOnlyInAContactRecord(t *testing.T) {
	contact := `{"result": [{"id": 45, "name": "Abigail Peterson", "email": "abigail@example.com", "phone": false, "street": "77 Santa Barbara Rd", "zip": "94523", "city": "Pleasant Hill"}, {"id": 46, "name": "Garden Chair", "price": 49}]}`
	got := classesOf(contact, New().Find([]byte(contact)))
	if got["Abigail Peterson"] != ":name" {
		t.Errorf("the name of a contact record: %v", got)
	}
	if got["Garden Chair"] != "" {
		t.Errorf("the name of the object beside it was marked: %v", got)
	}
	// an employee record names its subject's own fields with a qualifier
	employee := `{"id": 7, "name": "Anita Oliver", "work_email": "anita.oliver32@example.com", "work_phone": "(555)-497-4804", "private_street": "215 Vine St", "private_city": "Scranton"}`
	if got := classesOf(employee, New().Find([]byte(employee))); got["Anita Oliver"] != ":name" {
		t.Errorf("an employee record: %v", got)
	}
	for name, body := range map[string]string{
		"a title with its owner's contact": `{"name":"k6 simulation","owner_email":"ada@example.org","owner_phone":"+43 1 5551234","city":"Linz"}`,
		"an address without a contact":     `{"name":"Depot North","street":"Hafenstraße 3","zip":"4020","city":"Linz"}`,
		"a contact without an address":     `{"name":"baseline","email":"ada@example.org","phone":"+43 1 5551234"}`,
		"a number for a name":              `{"name":"4711","email":"ada@example.org","street":"Hafenstraße 3"}`,
	} {
		got := classesOf(body, New().Find([]byte(body)))
		for v, cls := range got {
			if cls == ":name" {
				t.Errorf("%s: %q was marked as a name", name, v)
			}
		}
	}
}
