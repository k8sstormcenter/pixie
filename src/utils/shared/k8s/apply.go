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

package k8s

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"reflect"
	"regexp"
	"strings"

	log "github.com/sirupsen/logrus"
	k8serrors "k8s.io/apimachinery/pkg/api/errors"
	"k8s.io/apimachinery/pkg/api/meta"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/apis/meta/v1/unstructured"
	"k8s.io/apimachinery/pkg/runtime"
	"k8s.io/apimachinery/pkg/runtime/schema"
	jsonserializer "k8s.io/apimachinery/pkg/runtime/serializer/json"
	"k8s.io/apimachinery/pkg/util/yaml"
	"k8s.io/client-go/dynamic"
	"k8s.io/client-go/kubernetes"
	"k8s.io/client-go/rest"
	"k8s.io/client-go/restmapper"
	"k8s.io/klog/v2"
)

func init() {
	// Suppress k8s log output.
	klog.InitFlags(nil)
	err := flag.Set("logtostderr", "false")
	if err != nil {
		log.WithError(err).Error("Failed to set flag")
	}
	err = flag.Set("v", "9")
	if err != nil {
		log.WithError(err).Error("Failed to set flag")
	}
	err = flag.Set("alsologtostderr", "false")
	if err != nil {
		log.WithError(err).Error("Failed to set flag")
	}

	// Suppress k8s log output.
	klog.SetOutput(io.Discard)
}

// ConvertResourceToYAML converts the given object to a YAML which can be applied.
func ConvertResourceToYAML(obj runtime.Object) (string, error) {
	buf := new(bytes.Buffer)
	e := jsonserializer.NewYAMLSerializer(jsonserializer.DefaultMetaFactory, nil, nil)
	err := e.Encode(obj, buf)
	if err != nil {
		return "", err
	}
	return buf.String(), nil
}

// ApplyYAML does the equivalent of a kubectl apply for the given yaml. If allowUpdate is true, then we update the resource
// if it already exists.
func ApplyYAML(clientset kubernetes.Interface, config *rest.Config, namespace string, yamlFile io.Reader, allowUpdate bool) error {
	return ApplyYAMLForResourceTypes(clientset, config, namespace, yamlFile, []string{}, allowUpdate)
}

// KeyValueStringToMap converts a user-inputted label string (label1=value,label2=value2) into a string map.
// Supports values that contain commas, as long as they are surrounded by quotes.
// eg. (label1="valuea,valueb",label2=value2)
func KeyValueStringToMap(labels string) (map[string]string, error) {
	labelMap := make(map[string]string)
	if labels == "" {
		return labelMap, nil
	}

	// Support values that contain commas by replacing all values that are in quotes with a placeholder, and then replacing the placeholder after splitting on commas.
	quotedReplMap := make(map[string]string)

	pattern, err := regexp.Compile(`"([^"]+)"`)
	if err != nil {
		return labelMap, err
	}
	quotedMatches := pattern.FindAllStringSubmatch(labels, -1)
	for i, quotedMatch := range quotedMatches {
		if len(quotedMatch) < 2 {
			continue
		}
		match := quotedMatch[1]
		repl := fmt.Sprintf("__val%d__", i)
		quotedReplMap[repl] = match
		labels = strings.Replace(labels, fmt.Sprintf(`"%s"`, match), repl, 1)
	}

	splitString := strings.Split(labels, ",")
	for _, labelPair := range splitString {
		splitLabel := strings.Split(labelPair, "=")
		if len(splitLabel) != 2 || splitLabel[0] == "" || splitLabel[1] == "" {
			return nil, errors.New("Label string is malformed")
		}
		if _, ok := quotedReplMap[splitLabel[0]]; ok {
			return nil, errors.New("Can not have quoted key, only quoted values")
		}
		val := splitLabel[1]
		if origVal, ok := quotedReplMap[splitLabel[1]]; ok {
			val = origVal
		}
		labelMap[splitLabel[0]] = val
	}
	return labelMap, nil
}

// ApplyYAMLForResourceTypes only applies the specified types in the given YAML file.
func ApplyYAMLForResourceTypes(clientset kubernetes.Interface, config *rest.Config, namespace string, yamlFile io.Reader, allowedResources []string, allowUpdate bool) error {
	resources, err := GetResourcesFromYAML(yamlFile)
	if err != nil {
		return err
	}

	return ApplyResources(clientset, config, resources, namespace, allowedResources, allowUpdate)
}

// Resource is an unstructured resource object with a group kind mapping.
type Resource struct {
	Object *unstructured.Unstructured
	GVK    *schema.GroupVersionKind
}

// GetResourcesFromYAML parses the YAMLs into K8s resource objects that can be passed to the API.
func GetResourcesFromYAML(yamlFile io.Reader) ([]*Resource, error) {
	resources := make([]*Resource, 0)

	decodedYAML := yaml.NewYAMLOrJSONDecoder(yamlFile, 4096)

	for {
		ext := runtime.RawExtension{}
		err := decodedYAML.Decode(&ext)

		if err != nil && err == io.EOF {
			break
		} else if err != nil {
			return nil, err
		}
		if ext.Raw == nil {
			continue
		}

		_, gvk, err := unstructured.UnstructuredJSONScheme.Decode(ext.Raw, nil, nil)
		if err != nil {
			log.WithError(err).Fatal(err.Error())
			return nil, err
		}

		var unstructRes unstructured.Unstructured
		unstructRes.Object = make(map[string]interface{})
		var unstructBlob interface{}

		err = json.Unmarshal(ext.Raw, &unstructBlob)
		if err != nil {
			return nil, err
		}

		unstructRes.Object = unstructBlob.(map[string]interface{})

		resources = append(resources, &Resource{
			Object: &unstructRes,
			GVK:    gvk,
		})
	}

	return resources, nil
}

// AllInvalidErrors reports whether err is non-nil and every leaf error
// (recursively unwrapping joined/wrapped errors) satisfies k8serrors.IsInvalid.
func AllInvalidErrors(err error) bool {
	if err == nil {
		return false
	}
	if multi, ok := err.(interface{ Unwrap() []error }); ok {
		errs := multi.Unwrap()
		if len(errs) == 0 {
			return false
		}
		for _, e := range errs {
			if !AllInvalidErrors(e) {
				return false
			}
		}
		return true
	}
	if single, ok := err.(interface{ Unwrap() error }); ok {
		if inner := single.Unwrap(); inner != nil {
			return AllInvalidErrors(inner)
		}
	}
	return k8serrors.IsInvalid(err)
}

// ApplyResources applies the following resources to the give namespace/cluster.
func ApplyResources(clientset kubernetes.Interface, config *rest.Config, resources []*Resource, namespace string, allowedResources []string, allowUpdate bool) error {
	discoveryClient := clientset.Discovery()

	apiGroupResources, err := restmapper.GetAPIGroupResources(discoveryClient)
	if err != nil {
		return err
	}
	rm := restmapper.NewDiscoveryRESTMapper(apiGroupResources)

	var applyErrs []error
	for _, resource := range resources {
		mapping, err := rm.RESTMapping(resource.GVK.GroupKind(), resource.GVK.Version)
		if err != nil {
			applyErrs = append(applyErrs, err)
			continue
		}

		k8sRes := mapping.Resource.Resource
		if len(allowedResources) != 0 {
			validResource := false
			for _, res := range allowedResources {
				if res == k8sRes {
					validResource = true
				}
			}
			if !validResource {
				continue // Don't apply this resource.
			}
		}

		var restconfig *rest.Config
		if config == nil {
			restconfig = &rest.Config{}
		} else {
			restconfig = rest.CopyConfig(config)
		}
		restconfig.GroupVersion = &schema.GroupVersion{
			Group:   mapping.GroupVersionKind.Group,
			Version: mapping.GroupVersionKind.Version,
		}
		dynamicClient, err := dynamic.NewForConfig(restconfig)
		if err != nil {
			applyErrs = append(applyErrs, err)
			continue
		}

		res := dynamicClient.Resource(mapping.Resource)
		objNS := namespace
		if objNS == "" { // If no namespace specified, use the namespace from the resource.
			if nestedNS, ok, _ := unstructured.NestedString(resource.Object.Object, "metadata", "namespace"); ok {
				objNS = nestedNS
			}
		}
		nsRes := res.Namespace(objNS)

		// Use the rest mapping's scope to decide between cluster- and
		// namespace-scoped client paths. The previous implementation kept a
		// hardcoded allowlist of cluster-scoped kinds and tried to namespace-
		// qualify everything else, which produced "the server could not find
		// the requested resource" 404s for any cluster-scoped resource not
		// in the list (e.g. APIService, PriorityClass, or cluster-scoped CRs
		// like RuntimeRuleAlertBinding).
		createRes := nsRes
		if mapping.Scope != nil && mapping.Scope.Name() == meta.RESTScopeNameRoot {
			createRes = res
		}

		_, err = createRes.Create(context.Background(), resource.Object, metav1.CreateOptions{})
		if err != nil {
			if !k8serrors.IsAlreadyExists(err) {
				applyErrs = append(applyErrs, err)
			} else if (k8sRes == "clusterroles" || k8sRes == "cronjobs") || allowUpdate {
				err = updateExistingResource(context.Background(), createRes, k8sRes, resource.Object)
				if err != nil {
					log.WithError(err).WithFields(log.Fields{"resource": k8sRes, "name": resource.Object.GetName()}).Error("Could not update K8s resource")
					applyErrs = append(applyErrs, fmt.Errorf("failed to update %s %q: %w", k8sRes, resource.Object.GetName(), err))
				}
			}
		}
	}

	return errors.Join(applyErrs...)
}

func cloneUnstructured(desired *unstructured.Unstructured) (*unstructured.Unstructured, error) {
	raw, err := desired.MarshalJSON()
	if err != nil {
		return nil, fmt.Errorf("failed to marshal unstructured %s %q: %w", desired.GetKind(), desired.GetName(), err)
	}
	obj := &unstructured.Unstructured{}
	if err := obj.UnmarshalJSON(raw); err != nil {
		return nil, fmt.Errorf("failed to unmarshal unstructured %s %q: %w", desired.GetKind(), desired.GetName(), err)
	}
	return obj, nil
}

func updateExistingResource(ctx context.Context, res dynamic.ResourceInterface, k8sRes string, desired *unstructured.Unstructured) error {
	if k8sRes == "persistentvolumeclaims" || k8sRes == "jobs" {
		log.WithFields(log.Fields{"resource": k8sRes, "name": desired.GetName()}).Warn("Skipping update for existing immutable K8s resource")
		return nil
	}

	var err error
	for attempt := 0; attempt < 3; attempt++ {
		existing, getErr := res.Get(ctx, desired.GetName(), metav1.GetOptions{})
		if getErr != nil {
			return getErr
		}

		obj, cloneErr := cloneUnstructured(desired)
		if cloneErr != nil {
			return cloneErr
		}
		obj.SetResourceVersion(existing.GetResourceVersion())

		if k8sRes == "secrets" || k8sRes == "configmaps" {
			if imm, _ := existing.Object["immutable"].(bool); imm {
				if desiredSubsetMatchesExisting(obj.Object, existing.Object, "apiVersion", "kind", "metadata", "immutable") {
					obj.Object["immutable"] = true
				} else {
					log.WithFields(log.Fields{
						"resource": k8sRes,
						"name":     desired.GetName(),
					}).Warn("Skipping update for immutable Secret/ConfigMap because immutable data differs")
					return nil
				}
			}
		}

		if k8sRes == "services" {
			preserveServiceImmutableFields(existing, obj)
		}

		if shouldSkipImmutableOnlyDiff(k8sRes, existing, obj) {
			log.WithFields(log.Fields{"resource": k8sRes, "name": desired.GetName()}).Warn("Skipping update for K8s resource because only immutable fields differ")
			return nil
		}

		_, err = res.Update(ctx, obj, metav1.UpdateOptions{})
		if err == nil || !k8serrors.IsConflict(err) {
			return err
		}
	}
	return err
}

func shouldSkipImmutableOnlyDiff(k8sRes string, existing, obj *unstructured.Unstructured) bool {
	switch k8sRes {
	case "statefulsets":
		existingSpec, _ := existing.Object["spec"].(map[string]interface{})
		desiredSpec, _ := obj.Object["spec"].(map[string]interface{})
		if existingSpec != nil && desiredSpec != nil {
			if dVCT, ok := desiredSpec["volumeClaimTemplates"]; ok && dVCT != nil {
				if eVCT, ok := existingSpec["volumeClaimTemplates"]; ok && desiredSubsetMatches(dVCT, eVCT) {
					desiredSpec["volumeClaimTemplates"] = eVCT
				}
			}
		}
		return immutableSpecFieldsOnlyDiff(existing, obj, "volumeClaimTemplates", "selector", "serviceName", "podManagementPolicy")
	case "deployments", "daemonsets":
		return immutableSpecFieldsOnlyDiff(existing, obj, "selector")
	case "rolebindings", "clusterrolebindings":
		dRoleRef, ok := obj.Object["roleRef"]
		if !ok || dRoleRef == nil {
			return false
		}
		if desiredSubsetMatches(dRoleRef, existing.Object["roleRef"]) {
			return false
		}
		return metadataLabelsAndAnnotationsMatch(obj, existing) &&
			desiredSubsetMatchesExisting(obj.Object, existing.Object, "apiVersion", "kind", "metadata", "roleRef")
	default:
		return false
	}
}

func immutableSpecFieldsOnlyDiff(existing, obj *unstructured.Unstructured, immutableFields ...string) bool {
	existingSpec, _ := existing.Object["spec"].(map[string]interface{})
	desiredSpec, _ := obj.Object["spec"].(map[string]interface{})
	if desiredSpec == nil {
		return false
	}

	immutableDiffers := false
	for _, field := range immutableFields {
		dv, hasDesired := desiredSpec[field]
		if !hasDesired || dv == nil {
			continue
		}
		if !desiredSubsetMatches(dv, existingSpec[field]) {
			immutableDiffers = true
			break
		}
	}
	if !immutableDiffers {
		return false
	}

	return metadataLabelsAndAnnotationsMatch(obj, existing) &&
		desiredSubsetMatchesExisting(desiredSpec, existingSpec, immutableFields...)
}

func metadataLabelsAndAnnotationsMatch(desired, existing *unstructured.Unstructured) bool {
	dMeta, _ := desired.Object["metadata"].(map[string]interface{})
	if dMeta == nil {
		return true
	}
	eMeta, _ := existing.Object["metadata"].(map[string]interface{})
	for _, key := range []string{"labels", "annotations"} {
		dv, has := dMeta[key]
		if !has || dv == nil {
			continue
		}
		if !desiredSubsetMatches(dv, eMeta[key]) {
			return false
		}
	}
	return true
}

func desiredSubsetMatchesExisting(desired, existing map[string]interface{}, excludeTopKeys ...string) bool {
	excluded := make(map[string]struct{}, len(excludeTopKeys))
	for _, k := range excludeTopKeys {
		excluded[k] = struct{}{}
	}
	for k, dv := range desired {
		if _, skip := excluded[k]; skip {
			continue
		}
		if dv == nil {
			continue
		}
		if !desiredSubsetMatches(dv, existing[k]) {
			return false
		}
	}
	return true
}

func desiredSubsetMatches(desired, existing interface{}) bool {
	if desired == nil {
		return true
	}
	switch d := desired.(type) {
	case map[string]interface{}:
		if len(d) == 0 {
			if existing == nil {
				return true
			}
			_, ok := existing.(map[string]interface{})
			return ok
		}
		e, ok := existing.(map[string]interface{})
		if !ok {
			return false
		}
		for k, dv := range d {
			if dv == nil {
				continue
			}
			if !desiredSubsetMatches(dv, e[k]) {
				return false
			}
		}
		return true
	case []interface{}:
		e, ok := existing.([]interface{})
		if !ok || len(d) != len(e) {
			return false
		}
		for i := range d {
			if !desiredSubsetMatches(d[i], e[i]) {
				return false
			}
		}
		return true
	default:
		if df, ok := toFloat64(desired); ok {
			ef, ok := toFloat64(existing)
			return ok && df == ef
		}
		return reflect.DeepEqual(desired, existing)
	}
}

func toFloat64(v interface{}) (float64, bool) {
	switch n := v.(type) {
	case int:
		return float64(n), true
	case int8:
		return float64(n), true
	case int16:
		return float64(n), true
	case int32:
		return float64(n), true
	case int64:
		return float64(n), true
	case uint:
		return float64(n), true
	case uint8:
		return float64(n), true
	case uint16:
		return float64(n), true
	case uint32:
		return float64(n), true
	case uint64:
		return float64(n), true
	case float32:
		return float64(n), true
	case float64:
		return n, true
	default:
		return 0, false
	}
}

func preserveServiceImmutableFields(existing, desired *unstructured.Unstructured) {
	existingSpec, ok := existing.Object["spec"].(map[string]interface{})
	if !ok {
		return
	}
	desiredSpec, ok := desired.Object["spec"].(map[string]interface{})
	if !ok || desiredSpec == nil {
		desiredSpec = make(map[string]interface{})
		desired.Object["spec"] = desiredSpec
	}

	immutableFields := []string{"clusterIP", "clusterIPs", "ipFamilies", "ipFamilyPolicy", "healthCheckNodePort"}
	for _, field := range immutableFields {
		existingVal, exists := existingSpec[field]
		if !exists || existingVal == nil {
			continue
		}
		desiredVal, hasDesired := desiredSpec[field]
		if !hasDesired || desiredVal == nil {
			desiredSpec[field] = existingVal
			continue
		}
		if s, isStr := desiredVal.(string); isStr && s == "" {
			desiredSpec[field] = existingVal
		}
	}
}
