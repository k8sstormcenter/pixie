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

package k8smeta

import (
	"context"
	"encoding/json"
	"fmt"
	"os"
	"sort"
	"strings"
	"sync"
	"sync/atomic"
	"time"
	"unicode/utf8"

	"github.com/gogo/protobuf/proto"
	"github.com/gogo/protobuf/types"
	"github.com/nats-io/nats.go"
	log "github.com/sirupsen/logrus"
	v1 "k8s.io/api/core/v1"
	apierrors "k8s.io/apimachinery/pkg/api/errors"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/apis/meta/v1/unstructured"
	"k8s.io/apimachinery/pkg/runtime/schema"
	"k8s.io/apimachinery/pkg/watch"
	"k8s.io/client-go/dynamic"
	"k8s.io/client-go/rest"
)

const (
	// WorkloadProfileUpdatesTopic is the NATS subject where vizier-metadata publishes workload profile snapshots.
	WorkloadProfileUpdatesTopic = "KelvinWorkloadProfileUpdates"
	// WorkloadProfileSyncRequestTopic is the NATS subject where Kelvin requests a full snapshot replay.
	WorkloadProfileSyncRequestTopic = "KelvinWorkloadProfileSyncRequest"
	// WorkloadProfileMaxChunkBytes bounds each NATS slice well below the default 1 MB NATS max_payload limit.
	WorkloadProfileMaxChunkBytes = 384 * 1024

	profileLeaderPollInterval = 250 * time.Millisecond
	profileRetryMissingCRD    = 30 * time.Second
	profileRetryTransientErr  = 5 * time.Second
	profileMaxInitialRetries  = 3
)

// WorkloadProfileWatcherConfig configures the optional Kubernetes custom resource watched for workload profiles.
type WorkloadProfileWatcherConfig struct {
	Group             string
	Version           string
	Resource          string
	RoleAnnotation    string
	ExcludeRole       string
	BindingKey        string
	ChunkSize         int
	RetryTransientErr time.Duration
}

// WorkloadProfileConfigFromEnv builds a WorkloadProfileWatcherConfig from PL_WORKLOAD_PROFILE_* environment variables.
func WorkloadProfileConfigFromEnv() WorkloadProfileWatcherConfig {
	return WorkloadProfileWatcherConfig{
		Group:          strings.TrimSpace(os.Getenv("PL_WORKLOAD_PROFILE_GROUP")),
		Version:        envOrDefault("PL_WORKLOAD_PROFILE_VERSION", "v1beta1"),
		Resource:       envOrDefault("PL_WORKLOAD_PROFILE_RESOURCE", "runtimeprofiles"),
		RoleAnnotation: envOrDefault("PL_WORKLOAD_PROFILE_ROLE_ANNOTATION", "profile-role"),
		ExcludeRole:    strings.TrimSpace(os.Getenv("PL_WORKLOAD_PROFILE_EXCLUDE_ROLE")),
		BindingKey:     envOrDefault("PL_WORKLOAD_PROFILE_BINDING_KEY", "runtime-profile"),
		ChunkSize:      WorkloadProfileMaxChunkBytes,
	}
}

func envOrDefault(key string, fallback string) string {
	val := strings.TrimSpace(os.Getenv(key))
	if val == "" {
		return fallback
	}
	return val
}

// GVR returns the GroupVersionResource configured for this watcher.
func (c WorkloadProfileWatcherConfig) GVR() schema.GroupVersionResource {
	ver := c.Version
	if ver == "" {
		ver = "v1beta1"
	}
	res := c.Resource
	if res == "" {
		res = "runtimeprofiles"
	}
	return schema.GroupVersionResource{
		Group:    c.Group,
		Version:  ver,
		Resource: res,
	}
}

type workloadProfileSyncEnvelope struct {
	Type       string `json:"type"`
	Epoch      string `json:"epoch,omitempty"`
	Ns         string `json:"ns,omitempty"`
	Name       string `json:"name,omitempty"`
	RV         string `json:"rv,omitempty"`
	ChunkIdx   int    `json:"chunk_idx"`
	ChunkCount int    `json:"chunk_count"`
	Data       string `json:"data,omitempty"`
}

type cachedWorkloadProfile struct {
	ns      string
	name    string
	rv      string
	rawJSON string
}

type retryProfileTarget struct {
	ns   string
	name string
}

// WorkloadProfileWatcher watches configured workload profile custom resources, fetches full .spec via individual
// GET calls per namespace/name, and streams snapshots and deltas to the singleton Kelvin instance over NATS.
type WorkloadProfileWatcher struct {
	namespaces []string
	dynClient  dynamic.Interface
	nc         *nats.Conn
	isLeader   interface{}
	cfg        WorkloadProfileWatcherConfig

	mu          sync.RWMutex
	pubMu       sync.Mutex
	cache       map[string]cachedWorkloadProfile
	fetched     map[string]cachedWorkloadProfile
	retryKeys   map[string]retryProfileTarget
	listRetries int
	synced      bool
	epochSeq    atomic.Uint64

	sub      *nats.Subscription
	cancelFn context.CancelFunc
	wg       sync.WaitGroup
	stopOnce sync.Once
}

// NewWorkloadProfileWatcher creates and starts an env-configured in-cluster workload profile watcher.
// When PL_WORKLOAD_PROFILE_GROUP is unset (default ""), K8s watching is a clean no-op.
func NewWorkloadProfileWatcher(
	namespaces []string,
	nc *nats.Conn,
	isLeader interface{},
) (*WorkloadProfileWatcher, error) {
	cfg := WorkloadProfileConfigFromEnv()
	if cfg.Group == "" {
		return NewWorkloadProfileWatcherWithConfig(namespaces, nil, nc, isLeader, cfg)
	}
	kubeConfig, err := rest.InClusterConfig()
	if err != nil {
		return nil, err
	}
	dynClient, err := dynamic.NewForConfig(kubeConfig)
	if err != nil {
		return nil, err
	}
	return NewWorkloadProfileWatcherWithConfig(namespaces, dynClient, nc, isLeader, cfg)
}

// NewWorkloadProfileWatcherWithConfig creates and starts a WorkloadProfileWatcher with explicit client and config.
func NewWorkloadProfileWatcherWithConfig(
	namespaces []string,
	dynClient dynamic.Interface,
	nc *nats.Conn,
	isLeader interface{},
	cfg WorkloadProfileWatcherConfig,
) (*WorkloadProfileWatcher, error) {
	if len(namespaces) == 0 {
		namespaces = []string{v1.NamespaceAll}
	}
	if cfg.Version == "" {
		cfg.Version = "v1beta1"
	}
	if cfg.Resource == "" {
		cfg.Resource = "runtimeprofiles"
	}
	if cfg.RoleAnnotation == "" {
		cfg.RoleAnnotation = "profile-role"
	}
	if cfg.BindingKey == "" {
		cfg.BindingKey = "runtime-profile"
	}
	if cfg.ChunkSize <= 0 {
		cfg.ChunkSize = WorkloadProfileMaxChunkBytes
	}
	if cfg.RetryTransientErr <= 0 {
		cfg.RetryTransientErr = profileRetryTransientErr
	}

	ctx, cancel := context.WithCancel(context.Background())
	w := &WorkloadProfileWatcher{
		namespaces: namespaces,
		dynClient:  dynClient,
		nc:         nc,
		isLeader:   isLeader,
		cfg:        cfg,
		cache:      make(map[string]cachedWorkloadProfile),
		fetched:    make(map[string]cachedWorkloadProfile),
		retryKeys:  make(map[string]retryProfileTarget),
		synced:     cfg.Group == "" || dynClient == nil,
		cancelFn:   cancel,
	}

	if nc != nil {
		sub, err := nc.Subscribe(WorkloadProfileSyncRequestTopic, w.handleSyncRequest)
		if err != nil {
			cancel()
			return nil, err
		}
		w.sub = sub
	}

	if cfg.Group != "" && dynClient != nil {
		w.wg.Add(1)
		go w.run(ctx)
	}
	return w, nil
}

// Stop terminates background watch loops and unsubscribes from NATS.
func (w *WorkloadProfileWatcher) Stop() {
	w.stopOnce.Do(func() {
		if w.sub != nil {
			_ = w.sub.Unsubscribe()
		}
		w.cancelFn()
		w.wg.Wait()
	})
}

func lookupMetaByKeyOrSuffix(m map[string]string, key string) string {
	if len(m) == 0 || key == "" {
		return ""
	}
	if val, ok := m[key]; ok {
		return val
	}
	if strings.Contains(key, "/") {
		return ""
	}
	keys := make([]string, 0, len(m))
	for k := range m {
		keys = append(keys, k)
	}
	sort.Strings(keys)
	for _, k := range keys {
		slash := strings.LastIndexByte(k, '/')
		if slash >= 0 && k[slash+1:] == key {
			return m[k]
		}
	}
	return ""
}

func matchesExcludedRole(role string, excludeCSV string) bool {
	if role == "" {
		return false
	}
	if role == "suggestion" {
		return true
	}
	if excludeCSV == "" {
		return false
	}
	for _, part := range strings.Split(excludeCSV, ",") {
		trimmed := strings.TrimSpace(part)
		if trimmed != "" && role == trimmed {
			return true
		}
	}
	return false
}

func lookupMeta(labels, annotations map[string]string, key string) string {
	if v := lookupMetaByKeyOrSuffix(labels, key); v != "" {
		return v
	}
	return lookupMetaByKeyOrSuffix(annotations, key)
}

// ShouldIncludeWorkloadProfile returns true if a custom resource represents a User-managed profile
// or an authored fragment while excluding roles listed in cfg.ExcludeRole.
func ShouldIncludeWorkloadProfile(
	obj *unstructured.Unstructured,
	cfg WorkloadProfileWatcherConfig,
) bool {
	if obj == nil {
		return false
	}
	labels := obj.GetLabels()
	annotations := obj.GetAnnotations()
	if lookupMeta(labels, annotations, "ignore") == "true" {
		return false
	}
	if strings.EqualFold(lookupMeta(labels, annotations, "managed-by"), "User") {
		return true
	}

	roleKey := cfg.RoleAnnotation
	if roleKey == "" {
		roleKey = "profile-role"
	}
	role := lookupMeta(labels, annotations, roleKey)
	if matchesExcludedRole(role, cfg.ExcludeRole) {
		return false
	}

	subject, _, _ := unstructured.NestedString(obj.Object, "subject")
	statusEmpty := lookupMeta(labels, annotations, "status") == ""
	cname := lookupMeta(labels, annotations, "workload-container-name")
	if cname == "" {
		cname = lookupMeta(labels, annotations, "container-name")
	}
	isHost := subject == "host" ||
		lookupMeta(labels, annotations, "subject") == "host" ||
		lookupMeta(labels, annotations, "subject-type") == "host" ||
		lookupMeta(labels, annotations, "workload-kind") == "Node" ||
		lookupMeta(labels, annotations, "host-fragment") != "" ||
		strings.HasPrefix(cname, "host-")
	hasHostMeta := lookupMeta(labels, annotations, "host-fragment") != "" ||
		lookupMeta(labels, annotations, "fragment-type") != "" ||
		lookupMeta(labels, annotations, "fragment-class") != "" ||
		statusEmpty
	if isHost && hasHostMeta {
		return true
	}

	if statusEmpty && (lookupMeta(labels, annotations, "fragment-type") != "" ||
		lookupMeta(labels, annotations, "fragment-class") != "" ||
		lookupMeta(labels, annotations, "bundle") != "") {
		return true
	}

	if cfg.BindingKey != "" {
		if lookupMeta(labels, annotations, cfg.BindingKey) != "" && statusEmpty {
			return true
		}
	}
	return false
}

func (w *WorkloadProfileWatcher) leaderActive() bool {
	switch v := w.isLeader.(type) {
	case nil:
		return true
	case *atomic.Bool:
		return v == nil || v.Load()
	case *bool:
		return v == nil || *v
	case func() bool:
		return v == nil || v()
	case bool:
		return v
	default:
		return true
	}
}

func (w *WorkloadProfileWatcher) handleSyncRequest(msg *nats.Msg) {
	if !w.leaderActive() {
		return
	}
	var req struct {
		Type string `json:"type"`
	}
	pb := &types.StringValue{}
	if err := proto.Unmarshal(msg.Data, pb); err != nil {
		return
	}
	if err := json.Unmarshal([]byte(pb.Value), &req); err != nil || req.Type != "resync" {
		return
	}

	w.mu.RLock()
	ready := w.synced
	w.mu.RUnlock()
	if !ready {
		return
	}
	w.broadcastSnapshot()
}

func (w *WorkloadProfileWatcher) run(ctx context.Context) {
	defer w.wg.Done()

	for {
		for !w.leaderActive() {
			select {
			case <-ctx.Done():
				return
			case <-time.After(profileLeaderPollInterval):
			}
		}
		if ctx.Err() != nil {
			return
		}
		retryDelay := w.listAndWatchCycle(ctx)
		if retryDelay <= 0 {
			continue
		}
		select {
		case <-ctx.Done():
			return
		case <-time.After(retryDelay):
		}
	}
}

func (w *WorkloadProfileWatcher) resourceForNamespace(ns string) dynamic.ResourceInterface {
	gvr := w.cfg.GVR()
	if ns == "" || ns == v1.NamespaceAll {
		return w.dynClient.Resource(gvr)
	}
	return w.dynClient.Resource(gvr).Namespace(ns)
}

func (w *WorkloadProfileWatcher) fetchFullProfile(
	ctx context.Context,
	ns string,
	name string,
) (*unstructured.Unstructured, error) {
	gvr := w.cfg.GVR()
	if ns != "" {
		return w.dynClient.Resource(gvr).Namespace(ns).Get(ctx, name, metav1.GetOptions{})
	}
	return w.dynClient.Resource(gvr).Get(ctx, name, metav1.GetOptions{})
}

func (w *WorkloadProfileWatcher) retryTransientDelay() time.Duration {
	if w.cfg.RetryTransientErr > 0 {
		return w.cfg.RetryTransientErr
	}
	return profileRetryTransientErr
}

func (w *WorkloadProfileWatcher) listAndWatchCycle(ctx context.Context) time.Duration {
	nextCache := make(map[string]cachedWorkloadProfile)
	failedInList := make(map[string]retryProfileTarget)
	seenKeys := make(map[string]bool)
	var watchTargets []struct {
		ns string
		rv string
	}

	for _, ns := range w.namespaces {
		if !w.leaderActive() {
			return profileLeaderPollInterval
		}
		listObj, err := w.resourceForNamespace(ns).List(ctx, metav1.ListOptions{})
		if err != nil {
			if apierrors.IsForbidden(err) {
				log.WithError(err).Warn("Workload profile API forbidden (check metadata RBAC); snapshot empty")
				w.fetched = make(map[string]cachedWorkloadProfile)
				w.retryKeys = make(map[string]retryProfileTarget)
				w.listRetries = 0
				w.pubMu.Lock()
				w.mu.Lock()
				w.cache = make(map[string]cachedWorkloadProfile)
				w.synced = true
				w.mu.Unlock()
				w.broadcastSnapshotLocked()
				w.pubMu.Unlock()
				return profileRetryMissingCRD
			}
			if apierrors.IsNotFound(err) {
				log.WithError(err).Debug("Workload profile API not available; snapshot empty")
				w.fetched = make(map[string]cachedWorkloadProfile)
				w.retryKeys = make(map[string]retryProfileTarget)
				w.listRetries = 0
				w.pubMu.Lock()
				w.mu.Lock()
				w.cache = make(map[string]cachedWorkloadProfile)
				w.synced = true
				w.mu.Unlock()
				w.broadcastSnapshotLocked()
				w.pubMu.Unlock()
				return profileRetryMissingCRD
			}
			log.WithError(err).Warn("Failed to list workload profiles; will retry")
			return w.retryTransientDelay()
		}

		watchTargets = append(watchTargets, struct {
			ns string
			rv string
		}{ns: ns, rv: listObj.GetResourceVersion()})

		for i := range listObj.Items {
			if !w.leaderActive() {
				return profileLeaderPollInterval
			}
			item := &listObj.Items[i]
			if !ShouldIncludeWorkloadProfile(item, w.cfg) {
				continue
			}
			itemNs := item.GetNamespace()
			itemName := item.GetName()
			if itemName == "" {
				continue
			}
			key := itemNs + "/" + itemName
			seenKeys[key] = true

			if existing, ok := w.fetched[key]; ok && existing.rv != "" && existing.rv == item.GetResourceVersion() {
				nextCache[key] = existing
				delete(w.retryKeys, key)
				continue
			}

			// Aggregated storage LIST omits .spec: always fetch the full object via individual GET.
			fullObj, getErr := w.fetchFullProfile(ctx, itemNs, itemName)
			if getErr != nil {
				if apierrors.IsNotFound(getErr) {
					delete(w.fetched, key)
					delete(w.retryKeys, key)
					continue
				}
				log.WithError(getErr).WithField("profile", key).Warn("Failed to GET workload profile during list")
				failedInList[key] = retryProfileTarget{ns: itemNs, name: itemName}
				if prev, ok := w.fetched[key]; ok {
					nextCache[key] = prev
				}
				continue
			}
			delete(w.retryKeys, key)
			if !ShouldIncludeWorkloadProfile(fullObj, w.cfg) {
				delete(w.fetched, key)
				continue
			}
			rawBytes, marshalErr := fullObj.MarshalJSON()
			if marshalErr != nil {
				continue
			}
			entry := cachedWorkloadProfile{
				ns:      itemNs,
				name:    itemName,
				rv:      fullObj.GetResourceVersion(),
				rawJSON: string(rawBytes),
			}
			w.fetched[key] = entry
			nextCache[key] = entry
		}
	}

	for k := range w.fetched {
		if !seenKeys[k] {
			delete(w.fetched, k)
			delete(w.retryKeys, k)
		}
	}

	if len(failedInList) > 0 {
		w.listRetries++
		if w.listRetries < profileMaxInitialRetries {
			return w.retryTransientDelay()
		}
		log.WithField("failed_count", len(failedInList)).Warn(
			"Publishing workload profile snapshot without persistently failing profile(s); will keep retrying failed keys",
		)
	}
	w.listRetries = 0
	w.retryKeys = failedInList

	w.pubMu.Lock()
	w.mu.Lock()
	w.cache = nextCache
	w.synced = true
	w.mu.Unlock()
	w.broadcastSnapshotLocked()
	w.pubMu.Unlock()

	if len(watchTargets) == 0 {
		return w.retryTransientDelay()
	}

	watchCtx, cancelWatch := context.WithCancel(ctx)
	defer cancelWatch()

	eventCh := make(chan watch.Event, 64)
	var watchWg sync.WaitGroup
	for _, target := range watchTargets {
		watcher, err := w.resourceForNamespace(target.ns).Watch(watchCtx, metav1.ListOptions{
			ResourceVersion:     target.rv,
			AllowWatchBookmarks: true,
		})
		if err != nil {
			cancelWatch()
			watchWg.Wait()
			return w.retryTransientDelay()
		}
		watchWg.Add(1)
		go func(wt watch.Interface) {
			defer watchWg.Done()
			defer wt.Stop()
			for {
				select {
				case <-watchCtx.Done():
					return
				case ev, ok := <-wt.ResultChan():
					if !ok {
						cancelWatch()
						return
					}
					select {
					case eventCh <- ev:
					case <-watchCtx.Done():
						return
					}
				}
			}
		}(watcher)
	}

	doneCh := make(chan struct{})
	go func() {
		watchWg.Wait()
		close(doneCh)
	}()

	leaderTicker := time.NewTicker(profileLeaderPollInterval)
	defer leaderTicker.Stop()
	retryTicker := time.NewTicker(w.retryTransientDelay())
	defer retryTicker.Stop()

	for {
		select {
		case <-ctx.Done():
			cancelWatch()
			<-doneCh
			return 0
		case <-doneCh:
			return time.Second
		case <-leaderTicker.C:
			if !w.leaderActive() {
				cancelWatch()
				<-doneCh
				return profileLeaderPollInterval
			}
		case <-retryTicker.C:
			if !w.leaderActive() {
				cancelWatch()
				<-doneCh
				return profileLeaderPollInterval
			}
			w.retryFailedKeys(ctx)
		case ev := <-eventCh:
			if !w.leaderActive() {
				cancelWatch()
				<-doneCh
				return profileLeaderPollInterval
			}
			if ev.Type == watch.Error {
				cancelWatch()
				<-doneCh
				return time.Second
			}
			w.handleWatchEvent(ctx, ev)
		}
	}
}

func (w *WorkloadProfileWatcher) retryFailedKeys(ctx context.Context) {
	if len(w.retryKeys) == 0 {
		return
	}
	for key, target := range w.retryKeys {
		if ctx.Err() != nil || !w.leaderActive() {
			return
		}
		if !w.fetchAndPublishKey(ctx, key, target.ns, target.name) {
			continue
		}
		delete(w.retryKeys, key)
	}
}

func (w *WorkloadProfileWatcher) deleteAndPublishLocked(key string, ns string, name string) {
	w.mu.Lock()
	_, existed := w.cache[key]
	delete(w.cache, key)
	w.mu.Unlock()
	if existed {
		w.publishEnvelope(workloadProfileSyncEnvelope{
			Type:       "delete",
			Ns:         ns,
			Name:       name,
			ChunkCount: 1,
		})
	}
}

func (w *WorkloadProfileWatcher) fetchAndPublishKey(ctx context.Context, key string, ns string, name string) bool {
	fullObj, err := w.fetchFullProfile(ctx, ns, name)
	if err != nil {
		if apierrors.IsNotFound(err) {
			delete(w.fetched, key)
			w.pubMu.Lock()
			w.deleteAndPublishLocked(key, ns, name)
			w.pubMu.Unlock()
			return true
		}
		log.WithError(err).WithField("profile", key).Warn("Failed to GET workload profile; queued for per-key retry")
		return false
	}
	if !ShouldIncludeWorkloadProfile(fullObj, w.cfg) {
		delete(w.fetched, key)
		w.pubMu.Lock()
		w.deleteAndPublishLocked(key, ns, name)
		w.pubMu.Unlock()
		return true
	}

	rawBytes, err := fullObj.MarshalJSON()
	if err != nil {
		return true
	}
	entry := cachedWorkloadProfile{
		ns:      ns,
		name:    name,
		rv:      fullObj.GetResourceVersion(),
		rawJSON: string(rawBytes),
	}
	w.fetched[key] = entry
	w.pubMu.Lock()
	w.mu.Lock()
	w.cache[key] = entry
	w.mu.Unlock()
	w.publishProfileUpsert("", entry)
	w.pubMu.Unlock()
	return true
}

func (w *WorkloadProfileWatcher) handleWatchEvent(ctx context.Context, ev watch.Event) {
	if ev.Type == watch.Bookmark {
		return
	}
	uObj, ok := ev.Object.(*unstructured.Unstructured)
	if !ok || uObj == nil {
		return
	}
	ns := uObj.GetNamespace()
	name := uObj.GetName()
	if name == "" {
		return
	}
	key := ns + "/" + name

	if ev.Type == watch.Deleted {
		delete(w.fetched, key)
		delete(w.retryKeys, key)
		w.pubMu.Lock()
		w.deleteAndPublishLocked(key, ns, name)
		w.pubMu.Unlock()
		return
	}

	if ev.Type != watch.Added && ev.Type != watch.Modified {
		return
	}

	if !ShouldIncludeWorkloadProfile(uObj, w.cfg) {
		delete(w.fetched, key)
		delete(w.retryKeys, key)
		w.pubMu.Lock()
		w.deleteAndPublishLocked(key, ns, name)
		w.pubMu.Unlock()
		return
	}

	if prev, exists := w.fetched[key]; exists && prev.rv != "" && prev.rv == uObj.GetResourceVersion() {
		delete(w.retryKeys, key)
		return
	}

	if w.fetchAndPublishKey(ctx, key, ns, name) {
		delete(w.retryKeys, key)
	} else {
		w.retryKeys[key] = retryProfileTarget{ns: ns, name: name}
	}
}

func (w *WorkloadProfileWatcher) broadcastSnapshot() {
	if !w.leaderActive() || w.nc == nil {
		return
	}
	w.pubMu.Lock()
	defer w.pubMu.Unlock()
	w.broadcastSnapshotLocked()
}

func (w *WorkloadProfileWatcher) broadcastSnapshotLocked() {
	if !w.leaderActive() || w.nc == nil {
		return
	}
	epoch := fmt.Sprintf("epoch-%d", w.epochSeq.Add(1))

	w.mu.RLock()
	keys := make([]string, 0, len(w.cache))
	for k := range w.cache {
		keys = append(keys, k)
	}
	sort.Strings(keys)
	entries := make([]cachedWorkloadProfile, 0, len(keys))
	for _, k := range keys {
		entries = append(entries, w.cache[k])
	}
	w.mu.RUnlock()

	w.publishEnvelope(workloadProfileSyncEnvelope{
		Type:       "snapshot_begin",
		Epoch:      epoch,
		ChunkCount: 1,
	})
	for _, entry := range entries {
		w.publishProfileUpsert(epoch, entry)
	}
	w.publishEnvelope(workloadProfileSyncEnvelope{
		Type:       "snapshot_end",
		Epoch:      epoch,
		ChunkCount: 1,
	})
}

func (w *WorkloadProfileWatcher) publishProfileUpsert(epoch string, entry cachedWorkloadProfile) {
	raw := entry.rawJSON
	if len(raw) == 0 {
		return
	}
	chunkSize := w.cfg.ChunkSize
	if chunkSize <= 0 {
		chunkSize = WorkloadProfileMaxChunkBytes
	}
	var chunks []string
	for start := 0; start < len(raw); {
		end := start + chunkSize
		if end > len(raw) {
			end = len(raw)
		} else if end < len(raw) {
			origEnd := end
			for end > start && !utf8.RuneStart(raw[end]) {
				end--
			}
			if end == start {
				end = origEnd
			}
		}
		chunks = append(chunks, raw[start:end])
		start = end
	}
	totalChunks := len(chunks)
	for idx, chunk := range chunks {
		w.publishEnvelope(workloadProfileSyncEnvelope{
			Type:       "upsert",
			Epoch:      epoch,
			Ns:         entry.ns,
			Name:       entry.name,
			RV:         entry.rv,
			ChunkIdx:   idx,
			ChunkCount: totalChunks,
			Data:       chunk,
		})
	}
}

func (w *WorkloadProfileWatcher) publishEnvelope(env workloadProfileSyncEnvelope) {
	if w.nc == nil || !w.leaderActive() {
		return
	}
	rawEnv, err := json.Marshal(env)
	if err != nil {
		return
	}
	pbBytes, err := proto.Marshal(&types.StringValue{Value: string(rawEnv)})
	if err != nil {
		return
	}
	if pubErr := w.nc.Publish(WorkloadProfileUpdatesTopic, pbBytes); pubErr != nil {
		log.WithError(pubErr).Warn("Failed to publish workload profile update over NATS")
	}
}
