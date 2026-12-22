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

	log "github.com/sirupsen/logrus"
	v1 "k8s.io/api/core/v1"
	storagev1 "k8s.io/api/storage/v1"
	k8serrors "k8s.io/apimachinery/pkg/api/errors"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/client-go/informers"
	"k8s.io/client-go/kubernetes"
	"k8s.io/client-go/tools/cache"

	"px.dev/pixie/src/shared/status"
)

const (
	// The name of the metadata-pvc.
	metadataPVC = "metadata-pv-claim"
	// Legacy annotation specifying a PVC's storage class when spec.storageClassName is nil.
	legacyStorageClassAnnotation = "volume.beta.kubernetes.io/storage-class"
)

func hasDefaultStorageClass(clientset kubernetes.Interface) (bool, error) {
	storageClasses, err := clientset.StorageV1().StorageClasses().List(context.Background(), metav1.ListOptions{})
	if err != nil {
		return false, err
	}
	for _, sc := range storageClasses.Items {
		annotations := sc.GetAnnotations()
		for _, key := range defaultClassAnnotationKeys {
			if annotations[key] == "true" {
				return true, nil
			}
		}
	}
	return false, nil
}

// Returns whether the storage class name requested by the pvc is valid for the Kubernetes instance.
func metadataPVCState(clientset kubernetes.Interface, pvc *v1.PersistentVolumeClaim) *vizierState {
	if pvc == nil {
		return &vizierState{Reason: status.MetadataPVCMissing}
	}

	if pvc.Status.Phase == v1.ClaimBound {
		return okState()
	}

	var storageClassName string
	if pvc.Spec.StorageClassName != nil && *pvc.Spec.StorageClassName != "" {
		storageClassName = *pvc.Spec.StorageClassName
	} else if pvc.Annotations != nil {
		storageClassName = pvc.Annotations[legacyStorageClassAnnotation]
	}

	if storageClassName == "" {
		hasDefault, err := hasDefaultStorageClass(clientset)
		if err != nil {
			log.WithError(err).Error("Failed to list storageclasses")
			return &vizierState{Reason: status.MetadataPVCPendingBinding}
		}
		if !hasDefault {
			return &vizierState{Reason: status.MetadataPVCStorageClassUnavailable}
		}
		return &vizierState{Reason: status.MetadataPVCPendingBinding}
	}

	sc, err := clientset.StorageV1().StorageClasses().Get(context.Background(), storageClassName, metav1.GetOptions{})
	if err != nil && k8serrors.IsNotFound(err) { // If no storage class is available, we cannot dynamically provision the PV.
		return &vizierState{Reason: status.MetadataPVCStorageClassUnavailable}
	} else if err != nil {
		log.WithError(err).Error("Failed to get storageclasses")
		return &vizierState{Reason: status.MetadataPVCPendingBinding}
	}
	if sc != nil && sc.VolumeBindingMode != nil && *sc.VolumeBindingMode == storagev1.VolumeBindingWaitForFirstConsumer {
		return okState()
	}
	return &vizierState{Reason: status.MetadataPVCPendingBinding}
}

// pvcWatcher is responsible for tracking the PVC from the K8s API and using the PVC Info to determine
// whether or not Pixie can successfully run the metadata service on this cluster.
type pvcWatcher struct {
	clientset kubernetes.Interface
	factory   informers.SharedInformerFactory

	namespace string

	state chan<- *vizierState
}

func (pw *pvcWatcher) emit(ctx context.Context, st *vizierState) {
	select {
	case pw.state <- st:
	case <-ctx.Done():
	default:
	}
}

func (pw *pvcWatcher) start(ctx context.Context) {
	informer := pw.factory.Core().V1().PersistentVolumeClaims().Informer()
	_, _ = informer.AddEventHandler(cache.ResourceEventHandlerFuncs{
		AddFunc: func(obj interface{}) {
			pw.onAdd(ctx, obj)
		},
		UpdateFunc: func(oldObj, newObj interface{}) {
			pw.onUpdate(ctx, oldObj, newObj)
		},
		DeleteFunc: func(obj interface{}) {
			pw.onDelete(ctx, obj)
		},
	})
	informer.Run(ctx.Done())
}

func (pw *pvcWatcher) isMetadataPVC(obj interface{}) bool {
	pvc, ok := obj.(*v1.PersistentVolumeClaim)
	if !ok {
		return false
	}
	return pvc.Namespace == pw.namespace && pvc.Name == metadataPVC
}

func (pw *pvcWatcher) onAdd(ctx context.Context, obj interface{}) {
	if !pw.isMetadataPVC(obj) {
		return
	}
	pw.emit(ctx, metadataPVCState(pw.clientset, obj.(*v1.PersistentVolumeClaim)))
}

func (pw *pvcWatcher) onUpdate(ctx context.Context, oldObj, newObj interface{}) {
	if !pw.isMetadataPVC(newObj) {
		return
	}
	pw.emit(ctx, metadataPVCState(pw.clientset, newObj.(*v1.PersistentVolumeClaim)))
}

func (pw *pvcWatcher) onDelete(ctx context.Context, obj interface{}) {
	if !pw.isMetadataPVC(obj) {
		return
	}
	pw.emit(ctx, metadataPVCState(pw.clientset, nil))
}
