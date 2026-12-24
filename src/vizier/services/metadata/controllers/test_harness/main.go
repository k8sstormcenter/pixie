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
	"flag"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"os/signal"
	"strings"
	"sync"
	"syscall"
	"time"

	"github.com/cockroachdb/pebble"
	"github.com/cockroachdb/pebble/vfs"
	"github.com/gofrs/uuid"
	"github.com/nats-io/nats.go"
	"google.golang.org/grpc"

	"px.dev/pixie/src/utils"
	"px.dev/pixie/src/vizier/services/metadata/controllers"
	"px.dev/pixie/src/vizier/services/metadata/controllers/agent"
	"px.dev/pixie/src/vizier/services/metadata/controllers/tracepoint"
	"px.dev/pixie/src/vizier/services/metadata/metadatapb"
	"px.dev/pixie/src/vizier/services/metadata/storepb"
	"px.dev/pixie/src/vizier/services/shared/agentpb"
	"px.dev/pixie/src/vizier/utils/datastore/pebbledb"
)

type fakeAgentManager struct {
	mu     sync.Mutex
	agents []*agentpb.Agent
	queues map[uuid.UUID][][]byte
}

func newFakeAgentManager(agentIDs []uuid.UUID) *fakeAgentManager {
	agents := make([]*agentpb.Agent, 0, len(agentIDs))
	queues := make(map[uuid.UUID][][]byte, len(agentIDs))
	now := time.Now().UnixNano()
	for i, id := range agentIDs {
		agents = append(agents, &agentpb.Agent{
			ASID:            uint32(i + 1),
			LastHeartbeatNS: now,
			CreateTimeNS:    now,
			Info: &agentpb.AgentInfo{
				AgentID: utils.ProtoFromUUID(id),
				HostInfo: &agentpb.HostInfo{
					Hostname: fmt.Sprintf("pem-%d", i+1),
					PodName:  fmt.Sprintf("pem-%d", i+1),
				},
				Capabilities: &agentpb.AgentCapabilities{
					CollectsData: true,
				},
			},
		})
		queues[id] = nil
	}
	return &fakeAgentManager{
		agents: agents,
		queues: queues,
	}
}

func (f *fakeAgentManager) RegisterAgent(*agentpb.Agent) (uint32, error) { return 0, nil }
func (f *fakeAgentManager) UpdateHeartbeat(uuid.UUID) error              { return nil }
func (f *fakeAgentManager) DeleteAgent(uuid.UUID) error                  { return nil }
func (f *fakeAgentManager) ApplyAgentUpdate(*agent.Update) error         { return nil }
func (f *fakeAgentManager) NewAgentUpdateCursor() uuid.UUID              { return uuid.Nil }
func (f *fakeAgentManager) DeleteAgentUpdateCursor(uuid.UUID)            {}
func (f *fakeAgentManager) GetAgentUpdates(uuid.UUID) ([]*metadatapb.AgentUpdate, *storepb.ComputedSchema, error) {
	return nil, nil, nil
}
func (f *fakeAgentManager) UpdateConfig(string, string, string, string) error { return nil }
func (f *fakeAgentManager) GetComputedSchema() (*storepb.ComputedSchema, error) {
	return &storepb.ComputedSchema{}, nil
}

func (f *fakeAgentManager) GetAgentIDForHostnamePair(*agent.HostnameIPPair) (string, error) {
	return "", nil
}
func (f *fakeAgentManager) GetServiceCIDR() string       { return "" }
func (f *fakeAgentManager) GetPodCIDRs() []string        { return nil }
func (f *fakeAgentManager) GetControlPlaneIPs() []string { return nil }

func (f *fakeAgentManager) GetActiveAgents() ([]*agentpb.Agent, error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	out := make([]*agentpb.Agent, len(f.agents))
	copy(out, f.agents)
	return out, nil
}

func (f *fakeAgentManager) MessageAgents(agentIDs []uuid.UUID, msg []byte) error {
	f.mu.Lock()
	defer f.mu.Unlock()
	for _, id := range agentIDs {
		cp := make([]byte, len(msg))
		copy(cp, msg)
		f.queues[id] = append(f.queues[id], cp)
	}
	return nil
}

func (f *fakeAgentManager) MessageActiveAgents(msg []byte) error {
	f.mu.Lock()
	defer f.mu.Unlock()
	for _, a := range f.agents {
		id := utils.UUIDFromProtoOrNil(a.Info.AgentID)
		cp := make([]byte, len(msg))
		copy(cp, msg)
		f.queues[id] = append(f.queues[id], cp)
	}
	return nil
}

func (f *fakeAgentManager) popMessage(agentID uuid.UUID) ([]byte, bool) {
	f.mu.Lock()
	defer f.mu.Unlock()
	q := f.queues[agentID]
	if len(q) == 0 {
		return nil, false
	}
	msg := q[0]
	f.queues[agentID] = q[1:]
	return msg, true
}

func main() {
	agentIDsFlag := flag.String("agent_ids", "", "Comma-separated list of agent UUIDs")
	flag.Parse()

	var agentIDs []uuid.UUID
	for _, part := range strings.Split(*agentIDsFlag, ",") {
		part = strings.TrimSpace(part)
		if part == "" {
			continue
		}
		id, err := uuid.FromString(part)
		if err != nil {
			fmt.Fprintf(os.Stderr, "invalid agent UUID %q: %v\n", part, err)
			os.Exit(1)
		}
		agentIDs = append(agentIDs, id)
	}

	c, err := pebble.Open("test_harness", &pebble.Options{FS: vfs.NewMem()})
	if err != nil {
		fmt.Fprintf(os.Stderr, "failed to open in-memory pebble: %v\n", err)
		os.Exit(1)
	}
	db := pebbledb.New(c, 3*time.Second)
	defer db.Close()

	tpStore := tracepoint.NewDatastore(db)
	agtMgr := newFakeAgentManager(agentIDs)
	tpMgr := tracepoint.NewManager(tpStore, agtMgr, 5*time.Minute)
	defer tpMgr.Close()

	atl, err := controllers.NewAgentTopicListener(agtMgr, tpMgr, func(string, []byte) error {
		return nil
	})
	if err != nil {
		fmt.Fprintf(os.Stderr, "failed to create agent topic listener: %v\n", err)
		os.Exit(1)
	}
	defer atl.Stop()

	mdsServer := controllers.NewServer(nil, db, nil, agtMgr, tpMgr)

	grpcLis, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		fmt.Fprintf(os.Stderr, "failed to listen for gRPC: %v\n", err)
		os.Exit(1)
	}
	grpcSrv := grpc.NewServer()
	metadatapb.RegisterMetadataTracepointServiceServer(grpcSrv, mdsServer)
	go func() {
		_ = grpcSrv.Serve(grpcLis)
	}()
	defer grpcSrv.Stop()

	mux := http.NewServeMux()
	mux.HandleFunc("/agent_to_mds", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			w.WriteHeader(http.StatusMethodNotAllowed)
			return
		}
		body, err := io.ReadAll(r.Body)
		if err != nil {
			http.Error(w, err.Error(), http.StatusBadRequest)
			return
		}
		if err := atl.HandleMessage(&nats.Msg{Data: body}); err != nil {
			http.Error(w, err.Error(), http.StatusInternalServerError)
			return
		}
		w.WriteHeader(http.StatusOK)
	})
	mux.HandleFunc("/mds_to_agent", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodGet {
			w.WriteHeader(http.StatusMethodNotAllowed)
			return
		}
		id, err := uuid.FromString(r.URL.Query().Get("agent_id"))
		if err != nil {
			http.Error(w, err.Error(), http.StatusBadRequest)
			return
		}
		msg, ok := agtMgr.popMessage(id)
		if !ok {
			w.WriteHeader(http.StatusNoContent)
			return
		}
		w.Header().Set("Content-Type", "application/octet-stream")
		w.WriteHeader(http.StatusOK)
		_, _ = w.Write(msg)
	})

	httpLis, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		fmt.Fprintf(os.Stderr, "failed to listen for HTTP: %v\n", err)
		os.Exit(1)
	}
	httpSrv := &http.Server{Handler: mux}
	go func() {
		_ = httpSrv.Serve(httpLis)
	}()
	defer func() {
		_ = httpSrv.Shutdown(context.Background())
	}()

	fmt.Printf("READY grpc=%s http=%s\n", grpcLis.Addr().String(), httpLis.Addr().String())
	_ = os.Stdout.Sync()

	sigCh := make(chan os.Signal, 1)
	signal.Notify(sigCh, syscall.SIGINT, syscall.SIGTERM)

	stdinDone := make(chan struct{})
	go func() {
		_, _ = io.Copy(io.Discard, os.Stdin)
		close(stdinDone)
	}()

	select {
	case <-sigCh:
	case <-stdinDone:
	}
}
