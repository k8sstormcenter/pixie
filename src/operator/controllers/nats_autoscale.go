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
	"encoding/json"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/url"
	"strings"
	"time"

	log "github.com/sirupsen/logrus"
	appsv1 "k8s.io/api/apps/v1"
	v1 "k8s.io/api/core/v1"
	k8serrors "k8s.io/apimachinery/pkg/api/errors"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/apis/meta/v1/unstructured"
	"k8s.io/client-go/kubernetes"

	pixiev1alpha1 "px.dev/pixie/src/operator/apis/px.dev/v1alpha1" //nolint:staticcheck
	"px.dev/pixie/src/utils/shared/k8s"
)

const (
	natsStatefulSetName     = "pl-nats"
	natsConfigMapName       = "nats-config"
	natsConfigKey           = "nats.conf"
	natsClusterPort         = 6222
	natsMonitorPort         = 8222
	natsAutoScaleAnnotation = "pixie.px.dev/nats-autoscale"

	// natsAutoScaleTargetReplicas is the cluster size scaled to upon saturation.
	natsAutoScaleTargetReplicas int32 = 3

	// natsAutoScaleInterval balances fast burst detection (256Mi OOMs in ~48-127s)
	// against low polling overhead on idle clusters.
	natsAutoScaleInterval = 10 * time.Second

	// natsMemLimitRatioThreshold triggers immediately when container memory limit
	// is configured (e.g. 179 MiB on 256Mi, 358 MiB on 512Mi, 90 MiB on 128Mi).
	natsMemLimitRatioThreshold = 0.70

	// natsMemNoLimitBytesThreshold applies when no memory limit is set on pl-nats.
	// Idle Pixie traffic sits at 14-17 MB; single-member bursts peak at 270-272 MB.
	natsMemNoLimitBytesThreshold int64 = 200 * 1024 * 1024

	// natsInMsgsRateThreshold triggers after consecutive high-rate polls.
	// Idle Pixie traffic is ~3 msgs/s; 100m-capped single-member saturation hit 2,455 msgs/s.
	natsInMsgsRateThreshold float64 = 1000

	// natsConsecutiveSamplesRequired debounces rate and no-limit memory signals.
	natsConsecutiveSamplesRequired = 2

	// natsOOMLookback bounds how recent an OOMKilled termination must be to trigger
	// auto-scaling on the first poll after an operator start/restart.
	natsOOMLookback = 5 * time.Minute

	natsConditionAutoScaled   = "NATSAutoScaled"
	natsEventReasonScaled     = "NATSAutoScaled"
	natsEventReasonRestored   = "NATSAutoScaleRestored"
	natsEventReasonScaleFail  = "NATSAutoScaleFailed"
	natsScaleReasonSlowCons   = "SlowConsumers"
	natsScaleReasonMemPress   = "MemoryPressure"
	natsScaleReasonHighRate   = "HighMessageRate"
	natsScaleReasonOOMKilled  = "OOMKilled"
	natsScaleReasonRestored   = "RestoredAfterRevert"
	natsLegacyRollWaitTimeout = 2 * time.Minute
	natsLegacyRollPollPeriod  = 2 * time.Second
)

// natsVarz is the subset of fields read from NATS monitoring endpoint /varz.
type natsVarz struct {
	ServerID      string `json:"server_id"`
	Mem           int64  `json:"mem"`
	SlowConsumers int64  `json:"slow_consumers"`
	InMsgs        int64  `json:"in_msgs"`
	OutMsgs       int64  `json:"out_msgs"`
	Connections   int64  `json:"connections"`
	Routes        int64  `json:"routes"`
}

// natsSample holds one observation of pl-nats-0 for saturation evaluation.
type natsSample struct {
	Timestamp      time.Time
	HasVarz        bool
	Varz           natsVarz
	MemoryLimit    int64
	RecentOOMCount int32
}

// natsScaleDecision describes whether NATS should scale from 1 to 3 members and why.
type natsScaleDecision struct {
	Scale   bool
	Reason  string
	Message string
}

// natsSaturationDetector evaluates sequential samples of pl-nats-0 and emits a
// scale-up decision once sustained or acute saturation is observed.
type natsSaturationDetector struct {
	prev           *natsSample
	highMemStreak  int
	highRateStreak int
	lastOOMCount   int32
}

func (d *natsSaturationDetector) reset() {
	d.prev = nil
	d.highMemStreak = 0
	d.highRateStreak = 0
	d.lastOOMCount = 0
}

func (d *natsSaturationDetector) Evaluate(sample natsSample) natsScaleDecision {
	if sample.RecentOOMCount > d.lastOOMCount {
		d.lastOOMCount = sample.RecentOOMCount
		return natsScaleDecision{
			Scale:   true,
			Reason:  natsScaleReasonOOMKilled,
			Message: fmt.Sprintf("Scaled pl-nats to %d replicas: pl-nats-0 terminated with OOMKilled (restarts=%d)", natsAutoScaleTargetReplicas, sample.RecentOOMCount),
		}
	}

	if !sample.HasVarz {
		return natsScaleDecision{}
	}

	prev := d.prev
	sameServer := prev != nil && prev.HasVarz && prev.Varz.ServerID != "" && prev.Varz.ServerID == sample.Varz.ServerID
	if prev != nil && !sameServer {
		// Server restarted; counters reset so clear rate streak before establishing new baseline.
		d.highRateStreak = 0
	}

	// Signal 1: slow_consumers disconnects (immediate — direct proof of pending-buffer overflow).
	if sameServer && sample.Varz.SlowConsumers > prev.Varz.SlowConsumers {
		delta := sample.Varz.SlowConsumers - prev.Varz.SlowConsumers
		d.prev = &sample
		return natsScaleDecision{
			Scale:   true,
			Reason:  natsScaleReasonSlowCons,
			Message: fmt.Sprintf("Scaled pl-nats to %d replicas: slow_consumers delta=%d (total=%d, mem=%dB)", natsAutoScaleTargetReplicas, delta, sample.Varz.SlowConsumers, sample.Varz.Mem),
		}
	}
	if !sameServer && sample.Varz.SlowConsumers > 0 {
		d.prev = &sample
		return natsScaleDecision{
			Scale:   true,
			Reason:  natsScaleReasonSlowCons,
			Message: fmt.Sprintf("Scaled pl-nats to %d replicas: slow_consumers=%d (mem=%dB)", natsAutoScaleTargetReplicas, sample.Varz.SlowConsumers, sample.Varz.Mem),
		}
	}

	// Signal 2: memory pressure.
	if sample.MemoryLimit > 0 {
		ratio := float64(sample.Varz.Mem) / float64(sample.MemoryLimit)
		if ratio >= natsMemLimitRatioThreshold {
			d.prev = &sample
			return natsScaleDecision{
				Scale:  true,
				Reason: natsScaleReasonMemPress,
				Message: fmt.Sprintf("Scaled pl-nats to %d replicas: mem=%s/%s (%.1f%% >= %.0f%% limit)",
					natsAutoScaleTargetReplicas, formatMiB(sample.Varz.Mem), formatMiB(sample.MemoryLimit),
					ratio*100, natsMemLimitRatioThreshold*100),
			}
		}
		d.highMemStreak = 0
	} else if sample.Varz.Mem >= natsMemNoLimitBytesThreshold {
		d.highMemStreak++
		if d.highMemStreak >= natsConsecutiveSamplesRequired {
			d.prev = &sample
			return natsScaleDecision{
				Scale:  true,
				Reason: natsScaleReasonMemPress,
				Message: fmt.Sprintf("Scaled pl-nats to %d replicas: mem=%s >= %s for %d consecutive samples",
					natsAutoScaleTargetReplicas, formatMiB(sample.Varz.Mem), formatMiB(natsMemNoLimitBytesThreshold), d.highMemStreak),
			}
		}
	} else {
		d.highMemStreak = 0
	}

	// Signal 3: sustained high message rate.
	if sameServer && sample.Varz.InMsgs >= prev.Varz.InMsgs {
		dt := sample.Timestamp.Sub(prev.Timestamp).Seconds()
		if dt > 0 {
			rate := float64(sample.Varz.InMsgs-prev.Varz.InMsgs) / dt
			if rate >= natsInMsgsRateThreshold {
				d.highRateStreak++
				if d.highRateStreak >= natsConsecutiveSamplesRequired {
					d.prev = &sample
					return natsScaleDecision{
						Scale:  true,
						Reason: natsScaleReasonHighRate,
						Message: fmt.Sprintf("Scaled pl-nats to %d replicas: in_msgs_rate=%.0f msgs/s >= %.0f msgs/s for %d consecutive samples (mem=%s)",
							natsAutoScaleTargetReplicas, rate, natsInMsgsRateThreshold, d.highRateStreak, formatMiB(sample.Varz.Mem)),
					}
				}
			} else {
				d.highRateStreak = 0
			}
		}
	}

	d.prev = &sample
	return natsScaleDecision{}
}

func formatMiB(b int64) string {
	return fmt.Sprintf("%.1fMiB", float64(b)/(1024*1024))
}

// isNATSAutoScaleDisabled returns true if auto-scaling has been turned off via
// VizierSpec.DisableNATSAutoScale or the StatefulSet annotation.
func isNATSAutoScaleDisabled(vz *pixiev1alpha1.Vizier, sts *appsv1.StatefulSet) bool {
	if vz != nil && vz.Spec.DisableNATSAutoScale {
		return true
	}
	if sts != nil && sts.Annotations != nil && strings.EqualFold(strings.TrimSpace(sts.Annotations[natsAutoScaleAnnotation]), "false") {
		return true
	}
	return false
}

// getNATSMemoryLimit returns the memory limit in bytes of the NATS container, or 0 if unset.
func getNATSMemoryLimit(sts *appsv1.StatefulSet) int64 {
	if sts == nil || len(sts.Spec.Template.Spec.Containers) == 0 {
		return 0
	}
	c := sts.Spec.Template.Spec.Containers[0]
	for _, cand := range sts.Spec.Template.Spec.Containers {
		if cand.Name == natsStatefulSetName || cand.Name == "nats" {
			c = cand
			break
		}
	}
	q, ok := c.Resources.Limits[v1.ResourceMemory]
	if !ok {
		return 0
	}
	return q.Value()
}

// getNATSRecentOOMCount returns the restart count if pl-nats-0 recently terminated with OOMKilled.
func getNATSRecentOOMCount(pod *v1.Pod, now time.Time) int32 {
	if pod == nil {
		return 0
	}
	var count int32
	for _, cs := range pod.Status.ContainerStatuses {
		if cs.LastTerminationState.Terminated == nil {
			continue
		}
		term := cs.LastTerminationState.Terminated
		if term.Reason != "OOMKilled" && term.ExitCode != 137 {
			continue
		}
		if term.FinishedAt.IsZero() || now.Sub(term.FinishedAt.Time) <= natsOOMLookback {
			if cs.RestartCount > 0 {
				count += cs.RestartCount
			} else {
				count++
			}
		}
	}
	return count
}

func hasHostnameSpreadConstraint(sts *appsv1.StatefulSet) bool {
	if sts == nil {
		return false
	}
	for _, c := range sts.Spec.Template.Spec.TopologySpreadConstraints {
		if c.TopologyKey == v1.LabelHostname {
			return true
		}
	}
	return false
}

func natsHostnameSpreadConstraint() v1.TopologySpreadConstraint {
	return v1.TopologySpreadConstraint{
		MaxSkew:           1,
		TopologyKey:       v1.LabelHostname,
		WhenUnsatisfiable: v1.ScheduleAnyway,
		LabelSelector: &metav1.LabelSelector{
			MatchLabels: map[string]string{
				"name": natsLabel,
			},
		},
	}
}

func buildNATSRoutes(namespace, serviceName string, replicas int) []string {
	if serviceName == "" {
		serviceName = natsStatefulSetName
	}
	routes := make([]string, 0, replicas)
	for i := 0; i < replicas; i++ {
		routes = append(routes, fmt.Sprintf("nats://pl-nats-%d.%s.%s.svc.cluster.local:%d", i, serviceName, namespace, natsClusterPort))
	}
	return routes
}

func formatRoutesBlock(routes []string, indent string) string {
	var b strings.Builder
	b.WriteString(indent + "routes: [\n")
	for i, r := range routes {
		comma := ","
		if i == len(routes)-1 {
			comma = ""
		}
		b.WriteString(fmt.Sprintf("%s  \"%s\"%s\n", indent, r, comma))
	}
	b.WriteString(indent + "]")
	return b.String()
}

// findTopLevelBlock finds the start index of `<keyword> {` and the index right
// after its matching `}` at brace depth 0.
func findTopLevelBlock(conf, keyword string) (int, int, bool) {
	depth := 0
	inLineComment := false
	inString := false

	for i := 0; i < len(conf); i++ {
		ch := conf[i]
		if inLineComment {
			if ch == '\n' {
				inLineComment = false
			}
			continue
		}
		if inString {
			if ch == '\\' && i+1 < len(conf) {
				i++
				continue
			}
			if ch == '"' {
				inString = false
			}
			continue
		}
		if ch == '#' {
			inLineComment = true
			continue
		}
		if ch == '"' {
			inString = true
			continue
		}
		if depth == 0 && strings.HasPrefix(conf[i:], keyword) {
			// Ensure keyword is not part of a longer identifier.
			prevOK := i == 0 || !isIdentChar(conf[i-1])
			after := i + len(keyword)
			if prevOK && after < len(conf) && !isIdentChar(conf[after]) {
				j := after
				for j < len(conf) && (conf[j] == ' ' || conf[j] == '\t' || conf[j] == ':' || conf[j] == '=') {
					j++
				}
				if j < len(conf) && conf[j] == '{' {
					// Walk until matching closing brace.
					bDepth := 0
					bComment := false
					bString := false
					for k := j; k < len(conf); k++ {
						c := conf[k]
						if bComment {
							if c == '\n' {
								bComment = false
							}
							continue
						}
						if bString {
							if c == '\\' && k+1 < len(conf) {
								k++
								continue
							}
							if c == '"' {
								bString = false
							}
							continue
						}
						if c == '#' {
							bComment = true
							continue
						}
						if c == '"' {
							bString = true
							continue
						}
						if c == '{' {
							bDepth++
						} else if c == '}' {
							bDepth--
							if bDepth == 0 {
								return i, k + 1, true
							}
						}
					}
					return -1, -1, false
				}
			}
		}
		if ch == '{' {
			depth++
		} else if ch == '}' && depth > 0 {
			depth--
		}
	}
	return -1, -1, false
}

func isIdentChar(c byte) bool {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-'
}

// replaceOrInsertRoutesInsideCluster updates or inserts a `routes: [...]` field
// inside a `cluster { ... }` block while preserving all other cluster settings.
func replaceOrInsertRoutesInsideCluster(block string, routes []string) string {
	routesText := formatRoutesBlock(routes, "  ")
	if idx := strings.Index(block, "routes"); idx >= 0 {
		// Replace existing routes: [ ... ] (or routes = [ ... ]) span.
		if openBracket := strings.IndexByte(block[idx:], '['); openBracket >= 0 {
			start := idx
			// Expand start back to start of line to keep indentation tidy.
			for start > 0 && block[start-1] != '\n' {
				start--
			}
			openAbs := idx + openBracket
			if closeBracket := strings.IndexByte(block[openAbs:], ']'); closeBracket >= 0 {
				end := openAbs + closeBracket + 1
				return block[:start] + routesText + block[end:]
			}
		}
	}

	closeIdx := strings.LastIndexByte(block, '}')
	if closeIdx < 0 {
		return block
	}
	prefix := strings.TrimRight(block[:closeIdx], " \t\n")
	return prefix + "\n" + routesText + "\n}"
}

// ensureNATSClusterConfig returns an updated nats.conf containing a cluster block
// with routes for all replicas while preserving existing settings (tls, max_payload,
// max_pending, write_deadline, etc.). It also reports whether the input config
// already had a top-level cluster block (which allows restartless scale-up on
// nats-server v2.9.25).
func ensureNATSClusterConfig(conf, namespace, serviceName string, replicas int) (string, bool) {
	routes := buildNATSRoutes(namespace, serviceName, replicas)
	start, end, found := findTopLevelBlock(conf, "cluster")
	if found {
		updatedBlock := replaceOrInsertRoutesInsideCluster(conf[start:end], routes)
		return conf[:start] + updatedBlock + conf[end:], true
	}

	var b strings.Builder
	trimmed := strings.TrimRight(conf, "\n")
	if trimmed != "" {
		b.WriteString(trimmed)
		b.WriteString("\n\n")
	}
	b.WriteString(fmt.Sprintf("cluster {\n  port: %d\n%s\n}\n", natsClusterPort, formatRoutesBlock(routes, "  ")))
	return b.String(), false
}

func fetchNATSVarz(client HTTPClient, pod *v1.Pod) (*natsVarz, error) {
	u := url.URL{
		Scheme: "http",
		Host:   net.JoinHostPort(k8s.GetPodAddr(*pod), fmt.Sprintf("%d", natsMonitorPort)),
		Path:   "/varz",
	}
	resp, err := client.Get(u.String())
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()

	if resp.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("unexpected /varz status code: %d", resp.StatusCode)
	}
	body, err := io.ReadAll(io.LimitReader(resp.Body, 1<<20))
	if err != nil {
		return nil, err
	}
	var varz natsVarz
	if err := json.Unmarshal(body, &varz); err != nil {
		return nil, err
	}
	return &varz, nil
}

func hasNATSAutoScaledCondition(vz *pixiev1alpha1.Vizier) bool {
	if vz == nil {
		return false
	}
	for _, c := range vz.Status.Conditions {
		if c.Type == natsConditionAutoScaled && c.Status == metav1.ConditionTrue {
			return true
		}
	}
	return false
}

func setVizierCondition(status *pixiev1alpha1.VizierStatus, cond metav1.Condition) {
	for i := range status.Conditions {
		if status.Conditions[i].Type == cond.Type {
			if status.Conditions[i].Status == cond.Status {
				cond.LastTransitionTime = status.Conditions[i].LastTransitionTime
			}
			status.Conditions[i] = cond
			return
		}
	}
	status.Conditions = append(status.Conditions, cond)
}

func (m *VizierMonitor) emitNATSEvent(ctx context.Context, vz *pixiev1alpha1.Vizier, sts *appsv1.StatefulSet, eventType, reason, message string) {
	var ref v1.ObjectReference
	if vz != nil && vz.Name != "" {
		ref = v1.ObjectReference{
			Kind:       "Vizier",
			APIVersion: "px.dev/v1alpha1",
			Namespace:  m.namespace,
			Name:       vz.Name,
			UID:        vz.UID,
		}
	} else if sts != nil {
		ref = v1.ObjectReference{
			Kind:       "StatefulSet",
			APIVersion: "apps/v1",
			Namespace:  m.namespace,
			Name:       sts.Name,
			UID:        sts.UID,
		}
	} else {
		return
	}

	now := metav1.Now()
	ev := &v1.Event{
		ObjectMeta: metav1.ObjectMeta{
			GenerateName: fmt.Sprintf("%s-nats-autoscale-", ref.Name),
			Namespace:    m.namespace,
		},
		InvolvedObject: ref,
		Reason:         reason,
		Message:        message,
		Type:           eventType,
		FirstTimestamp: now,
		LastTimestamp:  now,
		Count:          1,
		Source: v1.EventSource{
			Component: "pixie-operator",
		},
	}
	if _, err := m.clientset.CoreV1().Events(m.namespace).Create(ctx, ev, metav1.CreateOptions{}); err != nil {
		log.WithError(err).Warn("Failed to emit NATS auto-scale event")
	}
}

func (m *VizierMonitor) recordNATSAutoScaleCondition(ctx context.Context, decision natsScaleDecision) {
	if m.vzGet == nil || m.vzUpdate == nil {
		return
	}
	vz := &pixiev1alpha1.Vizier{}
	if err := m.vzGet(ctx, m.namespacedName, vz); err != nil {
		log.WithError(err).Warn("Failed to fetch Vizier to record NATSAutoScaled condition")
		return
	}
	setVizierCondition(&vz.Status, metav1.Condition{
		Type:               natsConditionAutoScaled,
		Status:             metav1.ConditionTrue,
		ObservedGeneration: vz.Generation,
		LastTransitionTime: metav1.Now(),
		Reason:             decision.Reason,
		Message:            decision.Message,
	})
	if err := m.vzUpdate(ctx, vz); err != nil {
		log.WithError(err).Warn("Failed to update Vizier status with NATSAutoScaled condition")
	}
}

func isPodReady(pod *v1.Pod) bool {
	if pod == nil || pod.Status.Phase != v1.PodRunning {
		return false
	}
	for _, c := range pod.Status.Conditions {
		if c.Type == v1.PodReady && c.Status == v1.ConditionTrue {
			return true
		}
	}
	return false
}

func waitForNATSPeersReady(ctx context.Context, clientset kubernetes.Interface, namespace string, startIdx, endIdx int, timeout, poll time.Duration) error {
	deadline := time.NewTimer(timeout)
	defer deadline.Stop()
	ticker := time.NewTicker(poll)
	defer ticker.Stop()

	for {
		allReady := true
		for i := startIdx; i < endIdx; i++ {
			podName := fmt.Sprintf("pl-nats-%d", i)
			pod, err := clientset.CoreV1().Pods(namespace).Get(ctx, podName, metav1.GetOptions{})
			if err != nil || !isPodReady(pod) {
				allReady = false
				break
			}
		}
		if allReady {
			return nil
		}
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-deadline.C:
			return fmt.Errorf("timed out waiting for pl-nats-%d..%d to become Ready", startIdx, endIdx-1)
		case <-ticker.C:
		}
	}
}

// scaleNATSCluster updates nats-config routes and scales sts/pl-nats to targetReplicas.
// When nats.conf already contains a cluster block, pl-nats-0 is never restarted.
// When nats.conf lacked a cluster block (legacy install), pl-nats-1 and pl-nats-2
// are started first via partition=currentReplicas and pl-nats-0 is rolled only
// after the new members are Ready so clients fail over instead of suffering a
// single-member outage.
func scaleNATSCluster(ctx context.Context, clientset kubernetes.Interface, namespace string, waitTimeout, waitPoll time.Duration) (scaled bool, restartedZero bool, err error) {
	sts, err := clientset.AppsV1().StatefulSets(namespace).Get(ctx, natsStatefulSetName, metav1.GetOptions{})
	if err != nil {
		return false, false, err
	}
	currentReplicas := int32(1)
	if sts.Spec.Replicas != nil {
		currentReplicas = *sts.Spec.Replicas
	}
	if currentReplicas >= natsAutoScaleTargetReplicas {
		return false, false, nil
	}

	serviceName := sts.Spec.ServiceName
	if serviceName == "" {
		serviceName = natsStatefulSetName
	}

	cm, err := clientset.CoreV1().ConfigMaps(namespace).Get(ctx, natsConfigMapName, metav1.GetOptions{})
	if err != nil {
		return false, false, fmt.Errorf("failed to get %s configmap: %w", natsConfigMapName, err)
	}
	if cm.Data == nil {
		cm.Data = make(map[string]string)
	}
	updatedConf, hadClusterBlock := ensureNATSClusterConfig(cm.Data[natsConfigKey], namespace, serviceName, int(natsAutoScaleTargetReplicas))
	if updatedConf != cm.Data[natsConfigKey] {
		cm.Data[natsConfigKey] = updatedConf
		if _, err := clientset.CoreV1().ConfigMaps(namespace).Update(ctx, cm, metav1.UpdateOptions{}); err != nil {
			return false, false, fmt.Errorf("failed to update %s configmap: %w", natsConfigMapName, err)
		}
	}

	target := natsAutoScaleTargetReplicas
	sts.Spec.Replicas = &target
	templateChanged := false
	if !hasHostnameSpreadConstraint(sts) {
		sts.Spec.Template.Spec.TopologySpreadConstraints = append(
			sts.Spec.Template.Spec.TopologySpreadConstraints,
			natsHostnameSpreadConstraint(),
		)
		templateChanged = true
	}

	if templateChanged || !hadClusterBlock {
		partition := currentReplicas
		sts.Spec.UpdateStrategy.Type = appsv1.RollingUpdateStatefulSetStrategyType
		sts.Spec.UpdateStrategy.RollingUpdate = &appsv1.RollingUpdateStatefulSetStrategy{
			Partition: &partition,
		}
	}

	if _, err := clientset.AppsV1().StatefulSets(namespace).Update(ctx, sts, metav1.UpdateOptions{}); err != nil {
		return false, false, fmt.Errorf("failed to scale %s statefulset: %w", natsStatefulSetName, err)
	}

	// Legacy configs without a cluster block cannot hot-reload cluster.port in nats-server v2.9.25.
	// Wait until the new members are Ready, then roll pl-nats-0 so it picks up the cluster block.
	if !hadClusterBlock {
		if err := waitForNATSPeersReady(ctx, clientset, namespace, int(currentReplicas), int(target), waitTimeout, waitPoll); err != nil {
			return true, false, err
		}
		latestSTS, err := clientset.AppsV1().StatefulSets(namespace).Get(ctx, natsStatefulSetName, metav1.GetOptions{})
		if err == nil {
			zero := int32(0)
			latestSTS.Spec.UpdateStrategy.Type = appsv1.RollingUpdateStatefulSetStrategyType
			latestSTS.Spec.UpdateStrategy.RollingUpdate = &appsv1.RollingUpdateStatefulSetStrategy{
				Partition: &zero,
			}
			if _, err := clientset.AppsV1().StatefulSets(namespace).Update(ctx, latestSTS, metav1.UpdateOptions{}); err != nil {
				log.WithError(err).Warn("Failed to reset pl-nats StatefulSet partition to 0 after legacy scale-up")
			}
		}
		if err := clientset.CoreV1().Pods(namespace).Delete(ctx, natsPodName, metav1.DeleteOptions{}); err != nil && !k8serrors.IsNotFound(err) {
			return true, false, fmt.Errorf("failed to restart %s after legacy scale-up: %w", natsPodName, err)
		}
		return true, true, nil
	}

	return true, false, nil
}

func (m *VizierMonitor) getNATSScalingInterval() time.Duration {
	if m.natsAutoScaleInterval > 0 {
		return m.natsAutoScaleInterval
	}
	return natsAutoScaleInterval
}

func (m *VizierMonitor) getNATSPod0() *v1.Pod {
	m.podStates.mapMu.Lock()
	defer m.podStates.mapMu.Unlock()
	if m.podStates.unsafeMap == nil {
		return nil
	}
	natsPods, ok := m.podStates.unsafeMap[natsLabel]
	if !ok {
		return nil
	}
	pw, ok := natsPods[natsPodName]
	if !ok || pw == nil {
		return nil
	}
	return pw.pod
}

func (m *VizierMonitor) checkAndAutoScaleNATS() {
	if m.natsDetector == nil {
		m.natsDetector = &natsSaturationDetector{}
	}

	ctx := m.ctx
	if ctx == nil {
		ctx = context.Background()
	}

	var vz *pixiev1alpha1.Vizier
	if m.vzGet != nil {
		fetched := &pixiev1alpha1.Vizier{}
		if err := m.vzGet(ctx, m.namespacedName, fetched); err != nil {
			log.WithError(err).Debug("Failed to get Vizier for NATS auto-scale check")
		} else {
			vz = fetched
		}
	}

	sts, err := m.clientset.AppsV1().StatefulSets(m.namespace).Get(ctx, natsStatefulSetName, metav1.GetOptions{})
	if err != nil {
		if !k8serrors.IsNotFound(err) {
			log.WithError(err).Debug("Failed to get pl-nats StatefulSet for auto-scale check")
		}
		return
	}

	if isNATSAutoScaleDisabled(vz, sts) {
		m.natsDetector.reset()
		return
	}

	currentReplicas := int32(1)
	if sts.Spec.Replicas != nil {
		currentReplicas = *sts.Spec.Replicas
	}
	// Scale up only (1 -> 3); never scale down or past target.
	if currentReplicas >= natsAutoScaleTargetReplicas {
		return
	}

	var decision natsScaleDecision
	eventReason := natsEventReasonScaled
	if hasNATSAutoScaledCondition(vz) {
		// Enforce scale-up high-water mark if an external apply (e.g. helm upgrade
		// with unchanged values) reverted sts/pl-nats back below target replicas.
		decision = natsScaleDecision{
			Scale:  true,
			Reason: natsScaleReasonRestored,
			Message: fmt.Sprintf("Restored pl-nats from %d to %d replicas after external revert (NATSAutoScaled condition is True)",
				currentReplicas, natsAutoScaleTargetReplicas),
		}
		eventReason = natsEventReasonRestored
	} else {
		pod := m.getNATSPod0()
		if pod == nil {
			if fetchedPod, err := m.clientset.CoreV1().Pods(m.namespace).Get(ctx, natsPodName, metav1.GetOptions{}); err == nil {
				pod = fetchedPod
			}
		}
		if pod == nil {
			return
		}

		now := time.Now()
		sample := natsSample{
			Timestamp:      now,
			MemoryLimit:    getNATSMemoryLimit(sts),
			RecentOOMCount: getNATSRecentOOMCount(pod, now),
		}

		if pod.Status.Phase == v1.PodRunning && pod.Status.PodIP != "" {
			varz, err := fetchNATSVarz(m.httpClient, pod)
			if err != nil {
				log.WithError(err).Debug("Failed to fetch NATS /varz for auto-scale check")
			} else {
				sample.HasVarz = true
				sample.Varz = *varz
			}
		}

		decision = m.natsDetector.Evaluate(sample)
		if !decision.Scale {
			return
		}
	}

	waitTimeout := m.natsLegacyWaitTimeout
	if waitTimeout <= 0 {
		waitTimeout = natsLegacyRollWaitTimeout
	}
	waitPoll := m.natsLegacyWaitPoll
	if waitPoll <= 0 {
		waitPoll = natsLegacyRollPollPeriod
	}

	log.WithFields(log.Fields{
		"namespace": m.namespace,
		"reason":    decision.Reason,
		"message":   decision.Message,
	}).Info("Auto-scaling NATS from 1 to 3 members")

	scaled, restartedZero, err := scaleNATSCluster(ctx, m.clientset, m.namespace, waitTimeout, waitPoll)
	if err != nil {
		log.WithError(err).Error("Failed to auto-scale NATS cluster")
		m.emitNATSEvent(ctx, vz, sts, v1.EventTypeWarning, natsEventReasonScaleFail, fmt.Sprintf("%s (error: %v)", decision.Message, err))
		if !scaled {
			return
		}
	}
	if !scaled {
		return
	}

	if restartedZero {
		decision.Message += " (legacy nats.conf lacked cluster block; pl-nats-0 restarted after peers became Ready)"
	} else {
		decision.Message += " (restartless; pl-nats-0 not restarted)"
	}

	m.emitNATSEvent(ctx, vz, sts, v1.EventTypeNormal, eventReason, decision.Message)
	if eventReason == natsEventReasonScaled {
		m.recordNATSAutoScaleCondition(ctx, decision)
	}
	m.natsDetector.reset()
}

func (m *VizierMonitor) runNATSAutoScaler() {
	t := time.NewTicker(m.getNATSScalingInterval())
	defer t.Stop()
	for {
		select {
		case <-m.ctx.Done():
			log.Info("Received cancel, stopping NATS auto-scaler")
			return
		case <-t.C:
			m.checkAndAutoScaleNATS()
		}
	}
}

// preserveScaledNATSState updates the rendered NATS resources before an operator
// redeploy/upgrade so a previously scaled-up NATS cluster is never reverted back to 1.
func preserveScaledNATSState(ctx context.Context, clientset kubernetes.Interface, namespace string, resources []*k8s.Resource) {
	liveSTS, err := clientset.AppsV1().StatefulSets(namespace).Get(ctx, natsStatefulSetName, metav1.GetOptions{})
	if err != nil || liveSTS.Spec.Replicas == nil || *liveSTS.Spec.Replicas <= 1 {
		return
	}
	liveReplicas := int64(*liveSTS.Spec.Replicas)
	serviceName := liveSTS.Spec.ServiceName
	if serviceName == "" {
		serviceName = natsStatefulSetName
	}

	for _, res := range resources {
		if res == nil || res.GVK == nil || res.Object == nil {
			continue
		}
		switch res.GVK.Kind {
		case "StatefulSet":
			if res.Object.GetName() != natsStatefulSetName {
				continue
			}
			desired, _, _ := unstructured.NestedInt64(res.Object.Object, "spec", "replicas")
			if liveReplicas > desired {
				_ = unstructured.SetNestedField(res.Object.Object, liveReplicas, "spec", "replicas")
			}
		case "ConfigMap":
			if res.Object.GetName() != natsConfigMapName {
				continue
			}
			conf, ok, _ := unstructured.NestedString(res.Object.Object, "data", natsConfigKey)
			if !ok {
				continue
			}
			updated, _ := ensureNATSClusterConfig(conf, namespace, serviceName, int(liveReplicas))
			_ = unstructured.SetNestedField(res.Object.Object, updated, "data", natsConfigKey)
		}
	}
}
