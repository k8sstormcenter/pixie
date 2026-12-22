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
	"bufio"
	"context"
	"encoding/binary"
	"flag"
	"io"
	"log"
	"os"
	"os/signal"
	"path/filepath"
	"strconv"
	"syscall"
	"time"

	"github.com/gogo/protobuf/proto"
	"github.com/sirupsen/logrus"
	corev1 "k8s.io/api/core/v1"
	"k8s.io/apimachinery/pkg/watch"
	"k8s.io/client-go/kubernetes"
	"k8s.io/client-go/rest"
	"k8s.io/client-go/tools/clientcmd"

	"px.dev/pixie/src/shared/k8s/metadatapb"
	"px.dev/pixie/src/vizier/services/metadata/controllers/k8smeta"
)

func envOrString(key, def string) string {
	if v := os.Getenv(key); v != "" {
		return v
	}
	return def
}

func envOrBool(key string, def bool) bool {
	if v := os.Getenv(key); v != "" {
		if b, err := strconv.ParseBool(v); err == nil {
			return b
		}
	}
	return def
}

func envOrDuration(key string, def time.Duration) time.Duration {
	if v := os.Getenv(key); v != "" {
		if d, err := time.ParseDuration(v); err == nil && d > 0 {
			return d
		}
	}
	return def
}

func loadKubeConfig() (*rest.Config, error) {
	cfg, err := rest.InClusterConfig()
	if err == nil {
		return cfg, nil
	}
	if kubeconfig := os.Getenv("KUBECONFIG"); kubeconfig != "" {
		return clientcmd.BuildConfigFromFlags("", kubeconfig)
	}
	return nil, err
}

func syncJWKSOnce(parentCtx context.Context, fetch func(context.Context) ([]byte, error), outPath string) error {
	ctx, cancel := context.WithTimeout(parentCtx, 10*time.Second)
	defer cancel()
	raw, err := fetch(ctx)
	if err != nil {
		return err
	}
	if dir := filepath.Dir(outPath); dir != "" && dir != "." {
		if err := os.MkdirAll(dir, 0o700); err != nil {
			return err
		}
	}
	tmp := outPath + ".tmp"
	if err := os.WriteFile(tmp, raw, 0o600); err != nil {
		return err
	}
	return os.Rename(tmp, outPath)
}

func writeFrame(w io.Writer, ru *metadatapb.ResourceUpdate) error {
	payload, err := proto.Marshal(ru)
	if err != nil || len(payload) == 0 {
		return err
	}
	var hdr [4]byte
	binary.BigEndian.PutUint32(hdr[:], uint32(len(payload)))
	if _, err := w.Write(hdr[:]); err != nil {
		return err
	}
	_, err = w.Write(payload)
	return err
}

func hasTopic(topics []string, want string) bool {
	for _, t := range topics {
		if t == want {
			return true
		}
	}
	return false
}

type k8sUpdateConverter struct {
	nodeName   string
	uv         int64
	state      k8smeta.ProcessorState
	processors map[string]k8smeta.UpdateProcessor
}

func newK8sUpdateConverter(nodeName string) *k8sUpdateConverter {
	return &k8sUpdateConverter{
		nodeName: nodeName,
		state: k8smeta.ProcessorState{
			LeaderMsgs: make(map[string]*metadatapb.Endpoints),
			PodCIDRs:   make([]string, 0),
			NodeToIP:   make(map[string]string),
			PodToIP:    make(map[string]string),
		},
		processors: map[string]k8smeta.UpdateProcessor{
			"endpoints":   &k8smeta.EndpointsUpdateProcessor{},
			"services":    &k8smeta.ServiceUpdateProcessor{},
			"pods":        &k8smeta.PodUpdateProcessor{},
			"nodes":       &k8smeta.NodeUpdateProcessor{},
			"namespaces":  &k8smeta.NamespaceUpdateProcessor{},
			"replicasets": &k8smeta.ReplicaSetUpdateProcessor{},
			"deployments": &k8smeta.DeploymentUpdateProcessor{},
		},
	}
}

func (c *k8sUpdateConverter) handleMessage(msg *k8smeta.K8sResourceMessage, bw *bufio.Writer) error {
	if msg == nil || msg.Object == nil {
		return nil
	}
	p, ok := c.processors[msg.ObjectType]
	if !ok {
		return nil
	}
	if msg.EventType == watch.Deleted {
		p.SetDeleted(msg.Object)
	}
	if !p.ValidateUpdate(msg.Object, &c.state) {
		return nil
	}
	if msg.ObjectType == "pods" && c.nodeName != "" {
		if pod := msg.Object.GetPod(); pod != nil && pod.Spec != nil &&
			pod.Spec.NodeName != "" && pod.Spec.NodeName != c.nodeName {
			return nil
		}
	}
	stored := p.GetStoredProtos(msg.Object)
	if len(stored) == 0 {
		return nil
	}
	storedUpdates := make([]*k8smeta.StoredUpdate, len(stored))
	for i, s := range stored {
		c.uv++
		storedUpdates[i] = &k8smeta.StoredUpdate{Update: s, UpdateVersion: c.uv}
	}
	wrote := false
	for _, out := range p.GetUpdatesToSend(storedUpdates, &c.state) {
		if !hasTopic(out.Topics, k8smeta.KelvinUpdateTopic) || out.Update == nil {
			continue
		}
		if pu := out.Update.GetPodUpdate(); pu != nil &&
			c.nodeName != "" && pu.NodeName != "" && pu.NodeName != c.nodeName {
			continue
		}
		if err := writeFrame(bw, out.Update); err != nil {
			return err
		}
		wrote = true
	}
	if wrote {
		return bw.Flush()
	}
	return nil
}

func main() {
	frameOut := os.Stdout
	os.Stdout = os.Stderr
	log.SetOutput(os.Stderr)
	logrus.SetOutput(os.Stderr)
	flag.CommandLine.SetOutput(os.Stderr)

	jwksOut := flag.String("jwks_out", envOrString("PL_JWKS_OUT_FILE", ""), "Output path for atomic OIDC JWKS JSON sync.")
	jwksRefresh := flag.Duration("jwks_refresh_interval", envOrDuration("PL_JWKS_REFRESH_INTERVAL", 5*time.Minute), "JWKS refresh interval.")
	jwksOnly := flag.Bool("jwks_only", envOrBool("PL_JWKS_ONLY", false), "Only sync OIDC JWKS without streaming K8s metadata.")
	nodeName := flag.String("node_name", envOrString("PL_NODE_NAME", ""), "Filter PodUpdates to this K8s node name.")
	flag.Parse()

	ctx, stop := signal.NotifyContext(context.Background(), syscall.SIGTERM, syscall.SIGINT)
	defer stop()

	if fi, err := os.Stdin.Stat(); err == nil && (fi.Mode()&(os.ModeNamedPipe|os.ModeSocket) != 0) {
		go func() {
			_, _ = io.Copy(io.Discard, os.Stdin)
			stop()
		}()
	}

	kubeCfg, err := loadKubeConfig()
	if err != nil {
		logrus.WithError(err).Fatal("Failed to load Kubernetes client config")
	}
	clientset, err := kubernetes.NewForConfig(kubeCfg)
	if err != nil {
		logrus.WithError(err).Fatal("Failed to create Kubernetes clientset")
	}

	if *jwksOut != "" {
		interval := *jwksRefresh
		if interval <= 0 {
			interval = 5 * time.Minute
		}
		fetchJWKS := func(reqCtx context.Context) ([]byte, error) {
			return clientset.Discovery().RESTClient().Get().AbsPath("/openid/v1/jwks").DoRaw(reqCtx)
		}
		if err := syncJWKSOnce(ctx, fetchJWKS, *jwksOut); err != nil {
			logrus.WithError(err).Warn("Initial OIDC JWKS sync failed")
		}
		go func() {
			ticker := time.NewTicker(interval)
			defer ticker.Stop()
			for {
				select {
				case <-ctx.Done():
					return
				case <-ticker.C:
					if err := syncJWKSOnce(ctx, fetchJWKS, *jwksOut); err != nil {
						logrus.WithError(err).Warn("Periodic OIDC JWKS sync failed")
					}
				}
			}
		}()
	}

	if *jwksOnly {
		<-ctx.Done()
		return
	}

	updateCh := make(chan *k8smeta.K8sResourceMessage, 1024)
	mc, err := k8smeta.NewControllerWithClientSet([]string{corev1.NamespaceAll}, updateCh, clientset)
	if err != nil {
		logrus.WithError(err).Fatal("Failed to start K8s metadata controller")
	}
	defer mc.Stop()

	bw := bufio.NewWriter(frameOut)
	conv := newK8sUpdateConverter(*nodeName)
	for {
		select {
		case <-ctx.Done():
			return
		case msg := <-updateCh:
			if err := conv.handleMessage(msg, bw); err != nil {
				logrus.WithError(err).Info("Stopping K8s metadata stream after stdout write error")
				return
			}
		}
	}
}
