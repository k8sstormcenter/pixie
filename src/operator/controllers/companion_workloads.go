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
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"strings"

	"github.com/blang/semver"
	log "github.com/sirupsen/logrus"
	corev1 "k8s.io/api/core/v1"
	k8serrors "k8s.io/apimachinery/pkg/api/errors"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/client-go/kubernetes"
)

const companionWorkloadsYAMLKey = "__companion_workloads.json"

type companionWorkloadSpec struct {
	Namespace  string `json:"namespace,omitempty"`
	Kind       string `json:"kind,omitempty"`
	Name       string `json:"name"`
	Container  string `json:"container,omitempty"`
	Image      string `json:"image"`
	PullSecret string `json:"pullSecret,omitempty"`
}

func parseSemVerClean(raw string) (semver.Version, bool) {
	trimmed := strings.TrimSpace(raw)
	trimmed = strings.TrimPrefix(trimmed, "v")
	noMeta, _, _ := strings.Cut(trimmed, "+")
	if noMeta == "" {
		return semver.Version{}, false
	}
	v, err := semver.Parse(noMeta)
	if err != nil {
		return semver.Version{}, false
	}
	return v, true
}

// isVizierAutoUpdateDowngrade reports whether targetVer is strictly older than
// currentVer when both are valid non-dev semver strings (> 0.0.0).
func isVizierAutoUpdateDowngrade(currentVer, targetVer string) bool {
	cur, ok := parseSemVerClean(currentVer)
	if !ok || cur.LE(semver.Version{}) {
		return false
	}
	target, ok := parseSemVerClean(targetVer)
	if !ok || target.LE(semver.Version{}) {
		return false
	}
	return target.LT(cur)
}

func extractCompanionWorkloads(yamlMap map[string]string) string {
	if yamlMap == nil {
		return ""
	}
	raw := yamlMap[companionWorkloadsYAMLKey]
	delete(yamlMap, companionWorkloadsYAMLKey)
	return raw
}

func hasValidPullSecrets(ctx context.Context, cs kubernetes.Interface, namespace string, podSpec *corev1.PodSpec, extraSecret string) bool {
	secretNames := make([]string, 0, len(podSpec.ImagePullSecrets)+1)
	seen := make(map[string]struct{}, len(podSpec.ImagePullSecrets)+1)
	for _, ref := range podSpec.ImagePullSecrets {
		name := strings.TrimSpace(ref.Name)
		if name == "" {
			continue
		}
		if _, ok := seen[name]; !ok {
			seen[name] = struct{}{}
			secretNames = append(secretNames, name)
		}
	}
	if extra := strings.TrimSpace(extraSecret); extra != "" {
		if _, ok := seen[extra]; !ok {
			seen[extra] = struct{}{}
			secretNames = append(secretNames, extra)
		}
	}
	if len(secretNames) == 0 {
		return false
	}

	for _, secName := range secretNames {
		sec, err := cs.CoreV1().Secrets(namespace).Get(ctx, secName, metav1.GetOptions{})
		if err != nil {
			return false
		}
		if sec.Type != corev1.SecretTypeDockerConfigJson {
			return false
		}
		if len(bytes.TrimSpace(sec.Data[corev1.DockerConfigJsonKey])) == 0 {
			return false
		}
	}
	return true
}

func applyCompanionImageUpdate(ctx context.Context, cs kubernetes.Interface, ns string, podSpec *corev1.PodSpec, spec companionWorkloadSpec) bool {
	if !hasValidPullSecrets(ctx, cs, ns, podSpec, spec.PullSecret) {
		return false
	}

	targetIdx := -1
	if spec.Container != "" {
		for i, c := range podSpec.Containers {
			if c.Name == spec.Container {
				targetIdx = i
				break
			}
		}
	} else if len(podSpec.Containers) == 1 {
		targetIdx = 0
	}
	if targetIdx < 0 {
		return false
	}

	changed := false
	if podSpec.Containers[targetIdx].Image != spec.Image {
		podSpec.Containers[targetIdx].Image = spec.Image
		changed = true
	}

	if extra := strings.TrimSpace(spec.PullSecret); extra != "" {
		found := false
		for _, ref := range podSpec.ImagePullSecrets {
			if ref.Name == extra {
				found = true
				break
			}
		}
		if !found {
			podSpec.ImagePullSecrets = append(podSpec.ImagePullSecrets, corev1.LocalObjectReference{Name: extra})
			changed = true
		}
	}
	return changed
}

func reconcileCompanionWorkloads(ctx context.Context, cs kubernetes.Interface, defaultNamespace, rawJSON string) error {
	trimmed := strings.TrimSpace(rawJSON)
	if trimmed == "" || cs == nil {
		return nil
	}

	var specs []companionWorkloadSpec
	if err := json.Unmarshal([]byte(trimmed), &specs); err != nil {
		return fmt.Errorf("failed to parse companion workloads JSON: %w", err)
	}

	var firstErr error
	recordErr := func(err error) {
		if firstErr == nil {
			firstErr = err
		}
	}

	for _, spec := range specs {
		if strings.TrimSpace(spec.Name) == "" || strings.TrimSpace(spec.Image) == "" {
			continue
		}
		ns := strings.TrimSpace(spec.Namespace)
		if ns == "" {
			ns = defaultNamespace
		}

		kind := strings.TrimSpace(spec.Kind)
		switch kind {
		case "DaemonSet":
			if err := reconcileCompanionDaemonSet(ctx, cs, ns, spec); err != nil {
				recordErr(err)
			}
		case "Deployment":
			if err := reconcileCompanionDeployment(ctx, cs, ns, spec); err != nil {
				recordErr(err)
			}
		case "":
			found, err := tryReconcileCompanionDaemonSet(ctx, cs, ns, spec)
			if err != nil {
				recordErr(err)
				continue
			}
			if !found {
				if err := reconcileCompanionDeployment(ctx, cs, ns, spec); err != nil {
					recordErr(err)
				}
			}
		default:
			log.WithFields(log.Fields{
				"kind":      kind,
				"name":      spec.Name,
				"namespace": ns,
			}).Debug("Ignoring unsupported companion workload kind")
		}
	}

	return firstErr
}

func tryReconcileCompanionDaemonSet(ctx context.Context, cs kubernetes.Interface, ns string, spec companionWorkloadSpec) (bool, error) {
	ds, err := cs.AppsV1().DaemonSets(ns).Get(ctx, spec.Name, metav1.GetOptions{})
	if err != nil {
		if k8serrors.IsNotFound(err) {
			return false, nil
		}
		return false, err
	}
	if !applyCompanionImageUpdate(ctx, cs, ns, &ds.Spec.Template.Spec, spec) {
		return true, nil
	}
	if _, err := cs.AppsV1().DaemonSets(ns).Update(ctx, ds, metav1.UpdateOptions{}); err != nil {
		return true, err
	}
	return true, nil
}

func reconcileCompanionDaemonSet(ctx context.Context, cs kubernetes.Interface, ns string, spec companionWorkloadSpec) error {
	_, err := tryReconcileCompanionDaemonSet(ctx, cs, ns, spec)
	return err
}

func reconcileCompanionDeployment(ctx context.Context, cs kubernetes.Interface, ns string, spec companionWorkloadSpec) error {
	dep, err := cs.AppsV1().Deployments(ns).Get(ctx, spec.Name, metav1.GetOptions{})
	if err != nil {
		if k8serrors.IsNotFound(err) {
			return nil
		}
		return err
	}
	if !applyCompanionImageUpdate(ctx, cs, ns, &dep.Spec.Template.Spec, spec) {
		return nil
	}
	_, err = cs.AppsV1().Deployments(ns).Update(ctx, dep, metav1.UpdateOptions{})
	return err
}
