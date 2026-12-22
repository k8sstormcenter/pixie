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

package controllers

import (
	"context"
	"strings"

	"github.com/blang/semver"
	log "github.com/sirupsen/logrus"
	v1 "k8s.io/api/core/v1"
	"k8s.io/client-go/informers"
	"k8s.io/client-go/tools/cache"

	"px.dev/pixie/src/shared/status"
)

const (
	// If 25% of the kernel versions are incompatible, then consider Vizier in
	// a degraded state.
	degradedThreshold = .25
)

var kernelMinVersion = semver.Version{Major: 4, Minor: 14, Patch: 0}

func getNodeKernelVersion(node *v1.Node) string {
	version := node.Status.NodeInfo.KernelVersion
	// We don't actually care about pre-release tags, so drop them since they sometimes cause parse error.
	sp := strings.Split(version, "-")
	if len(sp) == 0 {
		return ""
	}
	version = sp[0]
	version = strings.TrimPrefix(version, "v")
	// Minor version can sometime contain a "+", we remove it so it parses properly with semver.
	return strings.TrimSuffix(version, "+")
}

func nodeIsCompatible(version string) bool {
	if version == "" {
		return true
	}
	currentSemVer, err := semver.Make(version)
	if err != nil {
		log.WithError(err).Error("Failed to parse current Node Kernel version")
		return true
	}
	return currentSemVer.GE(kernelMinVersion)
}

type nodeCompatTracker struct {
	numIncompatible   float64
	numNodes          float64
	kernelVersionDist map[string]int
}

func (n *nodeCompatTracker) addNode(node *v1.Node) {
	n.numNodes++
	kernelVersion := getNodeKernelVersion(node)
	n.kernelVersionDist[kernelVersion]++
	if !nodeIsCompatible(kernelVersion) {
		n.numIncompatible++
	}
}

func (n *nodeCompatTracker) removeNode(node *v1.Node) {
	n.numNodes--
	kernelVersion := getNodeKernelVersion(node)
	n.kernelVersionDist[kernelVersion]--
	if !nodeIsCompatible(kernelVersion) {
		n.numIncompatible--
	}
}

func (n *nodeCompatTracker) state() *vizierState {
	if n.numIncompatible > degradedThreshold*n.numNodes {
		return &vizierState{Reason: status.KernelVersionsIncompatible}
	}
	return okState()
}

// NodeWatcher is responsible for tracking the nodes from the K8s API and using the NodeInfo to determine
// whether or not Pixie can successfully collect data on the cluster.
type nodeWatcher struct {
	factory informers.SharedInformerFactory

	compatTracker nodeCompatTracker

	state chan<- *vizierState
}

func (nw *nodeWatcher) emitState(ctx context.Context) {
	st := nw.compatTracker.state()
	select {
	case nw.state <- st:
	case <-ctx.Done():
	default:
	}
}

func (nw *nodeWatcher) start(ctx context.Context) {
	nw.compatTracker = nodeCompatTracker{
		numIncompatible:   0.0,
		numNodes:          0.0,
		kernelVersionDist: make(map[string]int),
	}

	informer := nw.factory.Core().V1().Nodes().Informer()
	_, _ = informer.AddEventHandler(cache.ResourceEventHandlerFuncs{
		AddFunc: func(obj interface{}) {
			nw.onAdd(ctx, obj)
		},
		UpdateFunc: func(oldObj, newObj interface{}) {
			nw.onUpdate(ctx, oldObj, newObj)
		},
		DeleteFunc: func(obj interface{}) {
			nw.onDelete(ctx, obj)
		},
	})
	informer.Run(ctx.Done())
}

func (nw *nodeWatcher) onAdd(ctx context.Context, obj interface{}) {
	node, ok := obj.(*v1.Node)
	if !ok {
		return
	}
	nw.compatTracker.addNode(node)
	nw.emitState(ctx)
}

func (nw *nodeWatcher) onUpdate(ctx context.Context, oldObj, newObj interface{}) {
	oldNode, ok := oldObj.(*v1.Node)
	if ok {
		nw.compatTracker.removeNode(oldNode)
	}
	newNode, ok := newObj.(*v1.Node)
	if ok {
		nw.compatTracker.addNode(newNode)
	}
	nw.emitState(ctx)
}

func (nw *nodeWatcher) onDelete(ctx context.Context, obj interface{}) {
	node, ok := obj.(*v1.Node)
	if !ok {
		return
	}
	nw.compatTracker.removeNode(node)
	nw.emitState(ctx)
}
