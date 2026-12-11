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
	"context"
	"crypto/ecdsa"
	"crypto/tls"
	"crypto/x509"
	"encoding/json"
	"encoding/pem"
	"errors"
	"fmt"
	"os"
	"time"

	"github.com/lestrrat-go/jwx/jwa"
	"github.com/lestrrat-go/jwx/jwt"
	"google.golang.org/grpc"
	"google.golang.org/grpc/credentials"
	"google.golang.org/grpc/metadata"

	"px.dev/pixie/src/vizier/services/dx_daemon/directpb"
)

const tokenLifetime = 10 * time.Minute

type alertStream struct {
	conn    *grpc.ClientConn
	client  directpb.AlertStreamClient
	keyFile string
	seq     uint64
	epoch   string
}

func newAlertStream(addr string, keyFile string) (*alertStream, error) {
	if _, err := readKey(keyFile); err != nil {
		return nil, err
	}
	conn, err := grpc.Dial(addr, grpc.WithTransportCredentials(credentials.NewTLS(&tls.Config{
		MinVersion:         tls.VersionTLS12,
		InsecureSkipVerify: true, //nolint:gosec
	})))
	if err != nil {
		return nil, err
	}
	return &alertStream{conn: conn, client: directpb.NewAlertStreamClient(conn), keyFile: keyFile}, nil
}

func readKey(path string) (*ecdsa.PrivateKey, error) {
	content, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	block, _ := pem.Decode(content)
	if block == nil {
		return nil, fmt.Errorf("%s holds no PEM block", path)
	}
	if key, err := x509.ParseECPrivateKey(block.Bytes); err == nil {
		return key, nil
	}
	parsed, err := x509.ParsePKCS8PrivateKey(block.Bytes)
	if err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	key, ok := parsed.(*ecdsa.PrivateKey)
	if !ok {
		return nil, fmt.Errorf("%s holds no EC key", path)
	}
	return key, nil
}

func (s *alertStream) token() (string, error) {
	key, err := readKey(s.keyFile)
	if err != nil {
		return "", err
	}
	now := time.Now()
	claims := jwt.New()
	for name, value := range map[string]interface{}{
		jwt.AudienceKey:   "node-agent",
		jwt.SubjectKey:    "dx",
		jwt.IssuerKey:     "PL",
		jwt.IssuedAtKey:   now,
		jwt.ExpirationKey: now.Add(tokenLifetime),
	} {
		if err := claims.Set(name, value); err != nil {
			return "", err
		}
	}
	signed, err := jwt.Sign(claims, jwa.ES256, key)
	return string(signed), err
}

func (s *alertStream) run(ctx context.Context, deliver func(context.Context, alert) error) error {
	token, err := s.token()
	if err != nil {
		return err
	}
	ctx, cancel := context.WithCancel(ctx)
	defer cancel()
	stream, err := s.client.Subscribe(metadata.AppendToOutgoingContext(ctx, "authorization", "Bearer "+token),
		&directpb.SubscribeRequest{SinceSeq: s.seq, ProducerEpoch: s.epoch})
	if err != nil {
		return err
	}
	for {
		batch, err := stream.Recv()
		if err != nil {
			return err
		}
		for _, a := range batch.Alerts {
			row, err := alertRow(a)
			if err != nil {
				return err
			}
			namespace, pod := workload(a.RuntimeK8SDetails)
			if err := deliver(ctx, alert{Rule: a.RuleId, Namespace: namespace, Pod: pod, Time: a.EventTimeNs, Row: row}); err != nil {
				return err
			}
			s.seq = a.Seq
		}
		if len(batch.Alerts) == 0 && batch.Gap && batch.OldestSeq > 0 {
			s.seq = batch.OldestSeq - 1
		}
		s.epoch = batch.ProducerEpoch
	}
}

func workload(details []byte) (string, string) {
	var w struct {
		Namespace string `json:"namespace"`
		Pod       string `json:"podName"`
	}
	if json.Unmarshal(details, &w) != nil {
		return "", ""
	}
	return w.Namespace, w.Pod
}

func alertRow(a *directpb.Alert) ([]byte, error) {
	if a == nil {
		return nil, errors.New("empty alert")
	}
	return json.Marshal(struct {
		Seq                   uint64 `json:"seq"`
		Hostname              string `json:"hostname"`
		EventTimeNs           int64  `json:"event_time_ns"`
		RuleID                string `json:"rule_id"`
		Message               string `json:"message"`
		BaseRuntimeMetadata   string `json:"base_runtime_metadata"`
		RuntimeK8sDetails     string `json:"runtime_k8s_details"`
		RuntimeProcessDetails string `json:"runtime_process_details"`
		CloudMetadata         string `json:"cloud_metadata"`
		MitreTactic           string `json:"mitre_tactic"`
		MitreTechnique        string `json:"mitre_technique"`
	}{
		Seq:                   a.Seq,
		Hostname:              a.Hostname,
		EventTimeNs:           a.EventTimeNs,
		RuleID:                a.RuleId,
		Message:               a.Message,
		BaseRuntimeMetadata:   string(a.BaseRuntimeMetadata),
		RuntimeK8sDetails:     string(a.RuntimeK8SDetails),
		RuntimeProcessDetails: string(a.RuntimeProcessDetails),
		CloudMetadata:         string(a.CloudMetadata),
		MitreTactic:           a.MitreTactic,
		MitreTechnique:        a.MitreTechnique,
	})
}
