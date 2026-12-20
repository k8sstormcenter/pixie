#!/usr/bin/env python3
# Copyright 2018- The Pixie Authors.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
# SPDX-License-Identifier: Apache-2.0
# flake8: noqa
"""Synthetic regression corpus for piiclass — NO real data: body skeletons shaped like the commons-grid traffic
(API JSON, db-hop rows with *_hash fields, SQL statements, a JS/HTML blob, form/query bodies), injected with
labelled values of every class and with decoys that must not fire. Byte offsets.

    python3 gen_corpus.py corpus.jsonl
"""
from typing import Any
import json, random, sys

random.seed(11)
DST = sys.argv[1]
FIRST = ["Maria", "Lukas", "Anna", "David", "Sophie", "Felix", "Lena", "Jonas", "Laura", "Paul", "Nina", "Tobias"]
LAST = ["Huber", "Gruber", "Bauer", "Wagner", "Pichler", "Steiner", "Moser", "Mayer", "Hofer", "Leitner"]
DOMAINS = ["example.at", "example.org", "mail.example.com", "post.example.net"]
STREETS = ["Hauptstrasse", "Bahnhofstrasse", "Ringstrasse", "Landstrasse", "Kirchgasse"]
CITIES = [("1010", "Wien"), ("4020", "Linz"), ("8010", "Graz"), ("5020", "Salzburg")]


def luhn_ok(d):
    s = 0
    for i, c in enumerate(reversed(d)):
        x = int(c)
        if i % 2 == 1:
            x *= 2
            if x > 9: x -= 9
        s += x
    return s % 10 == 0


def card():
    while True:
        base = "4" + "".join(random.choice("0123456789") for _ in range(14))
        for chk in "0123456789":
            if luhn_ok(base + chk):
                d = base + chk
                return random.choice([d, f"{d[:4]} {d[4:8]} {d[8:12]} {d[12:]}", f"{d[:4]}-{d[4:8]}-{d[8:12]}-{d[12:]}"])


def iban():
    bban = "".join(random.choice("0123456789") for _ in range(16))
    num = int("".join(str(int(c, 36)) for c in (bban + "AT00")))
    s = f"AT{98 - (num % 97):02d}{bban}"
    return random.choice([s, " ".join(s[i:i + 4] for i in range(0, len(s), 4))])


def uuid():
    return "%08x-%04x-4%03x-%04x-%012x" % tuple(random.getrandbits(b) for b in (32, 16, 12, 16, 48))


G = {
    "email": lambda: f"{random.choice(FIRST).lower()}.{random.choice(LAST).lower()}{random.randint(1, 99)}@{random.choice(DOMAINS)}",
    "phone": lambda: random.choice([f"+43 664 {random.randint(100, 999)} {random.randint(1000, 9999)}", f"+4366{random.randint(10000000, 99999999)}", f"0664 {random.randint(100, 999)} {random.randint(1000, 9999)}", f"0664/{random.randint(1000000, 9999999)}"]),
    "ccn": card, "iban": iban,
    "ssn": lambda: f"{random.randint(100, 665):03d}-{random.randint(10, 99):02d}-{random.randint(1000, 9999):04d}",
    "dob": lambda: random.choice([f"{random.randint(1950, 2005)}-{random.randint(1, 12):02d}-{random.randint(1, 28):02d}", f"{random.randint(1, 28):02d}.{random.randint(1, 12):02d}.{random.randint(1950, 2005)}"]),
    "name": lambda: f"{random.choice(FIRST)} {random.choice(LAST)}",
    "address": lambda: f"{random.choice(STREETS)} {random.randint(1, 180)}, {random.choice(CITIES)[0]} {random.choice(CITIES)[1]}",
    "ipv4": lambda: f"203.0.113.{random.randint(1, 254)}",
}
KEYS = {"email": ["email", "owner_email", "contact_email"], "phone": ["phone", "mobile", "tel"], "ccn": ["card_number", "card", "pan"],
        "iban": ["iban", "bank_account"], "ssn": ["ssn", "national_id"], "dob": ["dob", "birth_date"],
        "name": ["owner_name", "full_name", "first_name"], "address": ["address", "street_address"], "ipv4": ["client_ip", "ip_address"]}
DECOYS = [("id", uuid), ("ts", lambda: str(random.randint(1700000000, 1800000000))), ("sha", lambda: "%064x" % random.getrandbits(256)),
          ("ver", lambda: f"10.0.{random.randint(256, 999)}.1"), ("order", lambda: f"ORD-{random.randint(100, 999)}-{random.randint(10, 99)}-{random.randint(1000, 9999)}"),
          ("bad", lambda: "4111111111111112"), ("node", lambda: f"10.42.{random.randint(0, 3)}.{random.randint(1, 254)}"),
          ("ns", lambda: str(random.randint(10 ** 15, 10 ** 16 - 1))), ("name", lambda: random.choice(["k6 run", "k6 simulation", "baseline", "grid-7"])),
          ("owner_name_hash", lambda: "%064x" % random.getrandbits(256)), ("owner_email_hash", lambda: "%064x" % random.getrandbits(256))]

JS = ("</span></header>${kpiStrip([{l:'Members',v:R.members.length,s:Object.entries(byTier).map(([k,v])=>`${v} ${k}`).join(', ')},"
      "{l:'Providers',v:provs.length,s:`${fmtN(DYN.sum(provs.map(m=>m.capacity)))} units pledged / month`}])} "
      "const ids=['%s']; const t0=%d; version='10.0.256.1'; const lut=[%s]; fetch('/api/runs/%s').then(r=>r.json()); ")


def js_blob():
    parts = []
    while sum(len(p) for p in parts) < random.randint(6000, 16000):
        parts.append(JS % (uuid(), random.randint(1700000000000, 1800000000000), ",".join(str(random.randint(0, 99999)) for _ in range(40)), uuid()))
    return "".join(parts)[:16384]


def js_str(s):
    return json.dumps(s)[1:-1]


out: list[dict[str, Any]] = []
stats: dict[str, int] = {}
for i in range(360):
    labels: list[dict[str, Any]] = []
    kind = i % 6
    if kind in (0, 1, 2):   # API JSON body: app shape + injections + decoys
        fields = [("id", uuid()), ("name", random.choice(["k6 run", "k6 simulation"])), ("params", None)]
        text = '{"id":"%s","name":"%s","params":{"N":10,"M":5,"P":2,"hpc":20}' % (fields[0][1], fields[1][1])
        for cls in random.sample(list(G), k=random.randint(1, 4)):
            v, k = G[cls](), random.choice(KEYS[cls])
            text += f',"{k}":"'
            labels.append({"cls": cls, "start": len(text), "end": len(text) + len(js_str(v))})
            text += js_str(v) + '"'
        for dk, dg in random.sample(DECOYS, k=random.randint(1, 4)):
            text += f',"{dk}":"{dg()}"'
        text += "}"
    elif kind == 3:         # db-hop row: pseudonymised, nothing to find
        text = '{"id":"%s","name":"k6 simulation","body":{"params":{"M":5,"N":10}},"owner_name_hash":"%064x","owner_email_hash":"%064x","created":"%d"}' % (uuid(), random.getrandbits(256), random.getrandbits(256), random.randint(1700000000, 1800000000))
    elif kind == 4:         # SQL statement with an e-mail and a phone in clear
        e, p = G["email"](), G["phone"]()
        text = f"INSERT INTO runs (id, owner_email, owner_phone, created) VALUES ('{uuid()}', '"
        labels.append({"cls": "email", "start": len(text), "end": len(text) + len(e)})
        text += e + "', '"
        labels.append({"cls": "phone", "start": len(text), "end": len(text) + len(p)})
        text += p + f"', {random.randint(1700000000, 1800000000)})"
    else:                   # JS/HTML blob (decoys only) or a form body
        if i % 12 == 5:
            e, p, c = G["email"](), G["phone"](), card()
            ee, pe, ce = e.replace("@", "%40"), p.replace("+", "%2B").replace(" ", "+"), c.replace(" ", "+")
            text = f"POST /api/runs?search=grid+load&email={ee}&page=2 HTTP/1.1\r\nHost: commons-grid\r\nContent-Type: application/x-www-form-urlencoded\r\n\r\nphone={pe}&note=hello+world&card={ce}&id={uuid()}"
            labels = [{"cls": "email", "start": text.index(ee), "end": text.index(ee) + len(ee)},
                      {"cls": "phone", "start": text.index("phone=") + 6, "end": text.index("phone=") + 6 + len(pe)},
                      {"cls": "ccn", "start": text.index("card=") + 5, "end": text.index("card=") + 5 + len(ce)}]
        else:
            text = js_blob()
    for l in labels:
        stats[l["cls"]] = stats.get(l["cls"], 0) + 1
        l["start"], l["end"] = len(text[:l["start"]].encode()), len(text[:l["end"]].encode())
    out.append({"id": i, "text": text, "labels": labels})

with open(DST, "w") as f:
    for o in out:
        f.write(json.dumps(o) + "\n")
print("bodies", len(out), "bytes", sum(len(o["text"].encode()) for o in out), "labels", stats)
