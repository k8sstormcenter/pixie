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
	"crypto/rand"
	"crypto/sha256"
	"encoding/json"
	"errors"
	"fmt"
	"maps"
	"slices"
	"strings"
	"sync"
	"time"

	"github.com/blang/semver"
	"github.com/cenkalti/backoff/v4"
	"github.com/gogo/protobuf/types"
	log "github.com/sirupsen/logrus"
	"google.golang.org/grpc"
	appsv1 "k8s.io/api/apps/v1"
	v1 "k8s.io/api/core/v1"
	storagev1 "k8s.io/api/storage/v1"
	k8serrors "k8s.io/apimachinery/pkg/api/errors"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/apis/meta/v1/unstructured"
	"k8s.io/apimachinery/pkg/runtime"
	k8stypes "k8s.io/apimachinery/pkg/types"
	"k8s.io/client-go/kubernetes"
	"k8s.io/client-go/rest"
	ctrl "sigs.k8s.io/controller-runtime"
	"sigs.k8s.io/controller-runtime/pkg/builder"
	"sigs.k8s.io/controller-runtime/pkg/client"
	"sigs.k8s.io/controller-runtime/pkg/event"
	"sigs.k8s.io/controller-runtime/pkg/handler"
	"sigs.k8s.io/controller-runtime/pkg/predicate"
	"sigs.k8s.io/controller-runtime/pkg/source"

	"px.dev/pixie/src/api/proto/cloudpb"
	"px.dev/pixie/src/api/proto/vizierconfigpb"
	"px.dev/pixie/src/operator/apis/px.dev/v1alpha1"
	version "px.dev/pixie/src/shared/goversion"
	"px.dev/pixie/src/shared/services"
	"px.dev/pixie/src/shared/status"
	"px.dev/pixie/src/utils/shared/certs"
	"px.dev/pixie/src/utils/shared/k8s"
)

const (
	// This is the key for the annotation that the operator applies on all of its deployed resources for a CRD.
	operatorAnnotation    = "vizier-name"
	clusterSecretJWTKey   = "jwt-signing-key"
	cloudConfigMapName    = "pl-cloud-config"
	clusterSecretsName    = "pl-cluster-secrets"
	serviceTLSCertsSecret = "service-tls-certs"
	// updatingFailedTimeout is the amount of time we wait since an Updated started
	// before we consider the Update Failed.
	updatingFailedTimeout = 10 * time.Minute
	// How often we should check whether a Vizier update failed.
	updatingVizierCheckPeriod = 1 * time.Minute
	// cloudDialTimeout bounds blocking gRPC dials to Pixie Cloud so Reconcile cannot hang indefinitely.
	cloudDialTimeout = 15 * time.Second
)

// defaultClassAnnotationKey is the key in the annotation map which indicates
// a storage class is default.
var defaultClassAnnotationKeys = []string{"storageclass.kubernetes.io/is-default-class", "storageclass.beta.kubernetes.io/is-default-class"}

// The k8s API kinds that should be excluded from a Vizier's nodeSelector setting.
// Resources such as DaemonSets should run on all nodes of the cluster, so applying
// the nodeSelector uniformly across all pods leads to unexpected behavior.
var nodeSelectorExcludedKinds = []string{"DaemonSet"}

// VizierReconciler reconciles a Vizier object
type VizierReconciler struct {
	client.Client
	Scheme *runtime.Scheme

	Clientset  *kubernetes.Clientset
	RestConfig *rest.Config

	monitorMu        sync.RWMutex
	monitor          *VizierMonitor
	lastChecksum     []byte
	deployMu         sync.Mutex
	deployInProgress bool
	repairChMu       sync.Mutex
	repairCh         chan event.GenericEvent
	K8sVersion       string

	sentryFlush  func()
	k8sClientset kubernetes.Interface
	deleteFn     func(context.Context, ctrl.Request) error
	createFn     func(context.Context, ctrl.Request, *v1alpha1.Vizier) error
	deployFn     func(context.Context, ctrl.Request, *v1alpha1.Vizier, bool) error
	repairCoreFn func(context.Context, string, *v1alpha1.Vizier, bool, bool) error
}

// +kubebuilder:rbac:groups=pixie.px.dev,resources=viziers,verbs=get;list;watch;create;update;patch;delete
// +kubebuilder:rbac:groups=pixie.px.dev,resources=viziers/status,verbs=get;update;patch

func getCloudClientConnection(ctx context.Context, cloudAddr string, devCloudNS string, extraDialOpts ...grpc.DialOption) (*grpc.ClientConn, error) {
	isInternal := false

	if devCloudNS != "" {
		cloudAddr = fmt.Sprintf("api-service.%s.svc.cluster.local:51200", devCloudNS)
		isInternal = true
	}

	dialOpts, err := services.GetGRPCClientDialOptsServerSideTLS(isInternal)
	dialOpts = append(dialOpts, extraDialOpts...)
	if err != nil {
		return nil, err
	}

	dialCtx, cancel := context.WithTimeout(ctx, cloudDialTimeout)
	defer cancel()

	c, err := grpc.DialContext(dialCtx, cloudAddr, dialOpts...)
	if err != nil {
		return nil, err
	}

	return c, nil
}

func getLatestVizierVersion(ctx context.Context, client cloudpb.ArtifactTrackerClient) (string, error) {
	req := &cloudpb.GetArtifactListRequest{
		ArtifactName: "vizier",
		ArtifactType: cloudpb.AT_CONTAINER_SET_YAMLS,
		Limit:        1,
	}
	resp, err := client.GetArtifactList(ctx, req)
	if err != nil {
		return "", err
	}

	if len(resp.Artifact) != 1 {
		return "", errors.New("Could not find Vizier artifact")
	}

	return resp.Artifact[0].VersionStr, nil
}

// Kubernetes used to have in-tree plugins for a variety of vendor CSI drivers.
// These provisioners had "kubernetes.io/" prefixes. Often times these provisioner names
// are still used in the storageclass but the calls are redirected to CSIDrivers under new names.
// This map maintains that list of redirects.
// See https://kubernetes.io/docs/concepts/storage/volumes and
// https://kubernetes.io/docs/concepts/storage/storage-classes/#provisioner.
var migratedCSIDrivers = map[string]string{
	"kubernetes.io/aws-ebs":         "ebs.csi.aws.com",
	"kubernetes.io/azure-disk":      "disk.csi.azure.com",
	"kubernetes.io/azure-file":      "file.csi.azure.com",
	"kubernetes.io/cinder":          "cinder.csi.openstack.org",
	"kubernetes.io/gce-pd":          "pd.csi.storage.gke.io",
	"kubernetes.io/portworx-volume": "pxd.portworx.com",
	"kubernetes.io/vsphere-volume":  "csi.vsphere.vmware.com",
}

func hasCSIDriver(clientset *kubernetes.Clientset, name string) (bool, error) {
	_, err := clientset.StorageV1().CSIDrivers().Get(context.Background(), name, metav1.GetOptions{})
	if err != nil && !k8serrors.IsNotFound(err) {
		return false, err
	} else if k8serrors.IsNotFound(err) {
		return false, nil
	}
	return true, nil
}

func defaultStorageClassHasCSIDriver(clientset *kubernetes.Clientset) (bool, error) {
	storageClasses, err := clientset.StorageV1().StorageClasses().List(context.Background(), metav1.ListOptions{})
	if err != nil {
		return false, err
	}

	var defaultStorageClass *storagev1.StorageClass
	// Check annotations map on each storage class to see if default is set to "true".
	for _, storageClass := range storageClasses.Items {
		annotationsMap := storageClass.GetAnnotations()
		for _, key := range defaultClassAnnotationKeys {
			if annotationsMap[key] == "true" {
				defaultStorageClass = &storageClass
				break
			}
		}
	}
	if defaultStorageClass == nil {
		return false, errors.New("no default storage class")
	}
	csi := defaultStorageClass.Provisioner
	if migrated, ok := migratedCSIDrivers[csi]; ok {
		csi = migrated
	}

	// For all non-migrated kubernetes provisioners, kubernetes itself will have an internal provisioner,
	// so no need to check for a CSIDriver.
	if strings.HasPrefix(csi, "kubernetes.io/") {
		return true, nil
	}
	// If the provisioner contains a "/" then we assume it is a custom provisioner that doesn't use the CSI pattern,
	// so we skip checking for a CSIDriver and hope the provisioner works.
	if strings.Contains(csi, "/") {
		return true, nil
	}

	return hasCSIDriver(clientset, csi)
}

// missingNecessaryCSIDriver checks if the user is running an EKS cluster, and if so, whether they are
// missing the CSIDriver. Without the CSI driver, persistent volumes may not be able to be deployed.
func missingNecessaryCSIDriver(clientset *kubernetes.Clientset, k8sVersion string) bool {
	// This check only needs to be done for eks clusters with K8s version > 1.22.0.
	if !strings.Contains(k8sVersion, "-eks-") {
		return false
	}

	parsedVersion, err := semver.ParseTolerant(k8sVersion)
	if err != nil {
		log.WithError(err).Error("Failed to parse K8s cluster version")
		return false
	}
	driverVersionRange, _ := semver.ParseRange("<=1.22.0")
	if driverVersionRange(parsedVersion) {
		return false
	}

	hasDriver, err := defaultStorageClassHasCSIDriver(clientset)
	if err != nil {
		log.WithError(err).Warn("failed to determine if the default storage class has a valid CSI driver")
		return false
	}
	return !hasDriver
}

// validateNumDefaultStorageClasses returns whether at least one default storage class exists.
func validateNumDefaultStorageClasses(clientset *kubernetes.Clientset) (bool, error) {
	storageClasses, err := clientset.StorageV1().StorageClasses().List(context.Background(), metav1.ListOptions{})
	if err != nil {
		return false, err
	}

	defaultClassCount := 0

	// Check annotations map on each storage class to see if default is set to "true".
	for _, storageClass := range storageClasses.Items {
		annotationsMap := storageClass.GetAnnotations()
		for _, key := range defaultClassAnnotationKeys {
			if annotationsMap[key] == "true" {
				// It is possible for some storageClasses to have both the beta/non-beta annotation.
				// We break here so that we don't double count this storageClass.
				defaultClassCount++
				break
			}
		}
	}
	return defaultClassCount >= 1, nil
}

func (r *VizierReconciler) coreClientset() kubernetes.Interface {
	if r.k8sClientset != nil {
		return r.k8sClientset
	}
	if r.Clientset != nil {
		return r.Clientset
	}
	return nil
}

func (r *VizierReconciler) missingCoreVizierResources(ctx context.Context, namespace string) (bool, bool) {
	cs := r.coreClientset()
	if cs == nil {
		return false, false
	}
	var missingConfigs, missingCerts bool
	if _, err := cs.CoreV1().ConfigMaps(namespace).Get(ctx, cloudConfigMapName, metav1.GetOptions{}); k8serrors.IsNotFound(err) {
		missingConfigs = true
	}
	if _, err := cs.CoreV1().Secrets(namespace).Get(ctx, clusterSecretsName, metav1.GetOptions{}); k8serrors.IsNotFound(err) {
		missingConfigs = true
	}
	if _, err := cs.CoreV1().Secrets(namespace).Get(ctx, serviceTLSCertsSecret, metav1.GetOptions{}); k8serrors.IsNotFound(err) {
		missingCerts = true
	}
	return missingConfigs, missingCerts
}

// Reconcile updates the Vizier running in the cluster to match the expected state.
func (r *VizierReconciler) Reconcile(ctx context.Context, req ctrl.Request) (ctrl.Result, error) {
	log.WithField("req", req).Info("Reconciling Vizier...")
	// Fetch vizier CRD to determine what operation should be performed.
	var vizier v1alpha1.Vizier
	if err := r.Get(ctx, req.NamespacedName, &vizier); err != nil {
		r.monitorMu.Lock()
		if r.monitor != nil && r.monitor.namespace == req.Namespace {
			r.monitor.Quit()
			r.monitor = nil
		}
		r.monitorMu.Unlock()

		err = r.deleteVizier(ctx, req)
		if err != nil {
			log.WithError(err).Info("Failed to delete Vizier instance")
		}
		// Vizier CRD deleted. The vizier instance should also be deleted.
		return ctrl.Result{}, err
	}

	r.monitorMu.Lock()
	if r.monitor != nil && r.monitor.namespace == req.Namespace && r.monitor.expectedUID != vizier.UID {
		r.monitor.Quit()
		r.monitor = nil
	}
	r.monitorMu.Unlock()

	// Check if vizier already exists, if not create a new vizier.
	if vizier.Status.VizierPhase == v1alpha1.VizierPhaseNone &&
		vizier.Status.ReconciliationPhase == v1alpha1.ReconciliationPhaseNone {
		// We are creating a new vizier instance.
		err := r.createVizier(ctx, req, &vizier)
		if err != nil {
			log.WithError(err).Info("Failed to deploy new Vizier instance")
			return ctrl.Result{}, err
		}
		return ctrl.Result{Requeue: true}, nil
	}

	err := r.updateVizier(ctx, req, &vizier)
	if err != nil {
		log.WithError(err).Info("Failed to update Vizier instance")
	}

	// Check if we are already monitoring this Vizier.
	r.monitorMu.RLock()
	needsNewMonitor := r.monitor == nil ||
		r.monitor.namespace != req.Namespace ||
		r.monitor.expectedUID != vizier.UID ||
		r.monitor.devCloudNamespace != vizier.Spec.DevCloudNamespace
	r.monitorMu.RUnlock()

	if needsNewMonitor {
		r.monitorMu.Lock()
		if r.monitor != nil {
			r.monitor.Quit()
			r.monitor = nil
		}
		r.monitorMu.Unlock()

		cloudClient, err := getCloudClientConnection(ctx, vizier.Spec.CloudAddr, vizier.Spec.DevCloudNamespace, grpc.FailOnNonTempDialError(true), grpc.WithBlock())
		if err != nil {
			vizier.SetStatus(status.UnableToConnectToCloud)
			var podList v1.PodList
			if listErr := r.List(ctx, &podList, client.InNamespace(req.Namespace), client.MatchingLabels{"app": "pl-monitoring"}); listErr == nil {
				podMap := &concurrentPodMap{unsafeMap: make(map[string]map[string]*podWrapper)}
				for i := range podList.Items {
					pod := &podList.Items[i]
					if pod.DeletionTimestamp == nil {
						podMap.write(pod.Labels["name"], pod.Name, &podWrapper{pod: pod})
					}
				}
				setVizierCondition(&vizier.Status.Conditions, computeDataPlaneReadyCondition(podMap))
			}
			err := r.Status().Update(ctx, &vizier)
			if err != nil {
				if strings.Contains(err.Error(), "timeout") {
					log.WithError(err).Info("Timed out trying to update vizier status. K8s API server may be overloaded")
				} else {
					log.WithError(err).Error("Failed to update vizier status")
				}
			}
			log.WithError(err).Error("Failed to connect to Pixie cloud")
			return ctrl.Result{}, err
		}

		if r.sentryFlush == nil {
			r.sentryFlush = setupSentry(ctx, cloudClient, r.Clientset)
		}

		nn := req.NamespacedName
		mon := &VizierMonitor{
			namespace:         req.Namespace,
			namespacedName:    nn,
			expectedUID:       vizier.UID,
			devCloudNamespace: vizier.Spec.DevCloudNamespace,
			vzUpdate:          r.Status().Update,
			vzGet:             r.Get,
			clientset:         r.Clientset,
			vzSpecUpdate:      r.Update,
			restConfig:        r.RestConfig,
			onCoreDelete: func() {
				r.enqueueCoreRepair(nn)
			},
		}
		mon.InitAndStartMonitor(cloudClient)

		r.monitorMu.Lock()
		r.monitor = mon
		r.monitorMu.Unlock()
	}

	if verErr := r.ensureOperatorVersion(ctx, req.NamespacedName, &vizier); err == nil {
		err = verErr
	}

	// Vizier CRD has been updated, and we should update the running vizier accordingly.
	return ctrl.Result{}, err
}

func (r *VizierReconciler) ensureOperatorVersion(ctx context.Context, nn k8stypes.NamespacedName, vizier *v1alpha1.Vizier) error {
	wantOpVer := version.GetVersion().ToString()
	if vizier.Status.OperatorVersion == wantOpVer {
		return nil
	}
	var err error
	for attempt := 0; attempt < 3; attempt++ {
		if attempt > 0 {
			if getErr := r.Get(ctx, nn, vizier); getErr != nil {
				return getErr
			}
			if vizier.Status.OperatorVersion == wantOpVer {
				return nil
			}
		}
		vizier.Status.OperatorVersion = wantOpVer
		err = r.Status().Update(ctx, vizier)
		if err == nil || !k8serrors.IsConflict(err) {
			break
		}
	}
	if err != nil {
		if strings.Contains(err.Error(), "timeout") {
			log.WithError(err).Info("Timed out trying to update vizier status. K8s API server may be overloaded")
		} else {
			log.WithError(err).Error("Failed to update vizier status")
		}
	}
	return err
}

// updateVizier updates the vizier instance according to the spec.
func (r *VizierReconciler) updateVizier(ctx context.Context, req ctrl.Request, vz *v1alpha1.Vizier) error {
	log.Info("Updating Vizier...")

	if !vz.Spec.DisableAutoUpdate && vz.Status.Version != "" && vz.Spec.Version != "" && vz.Spec.Version != vz.Status.Version {
		if isVizierAutoUpdateDowngrade(vz.Status.Version, vz.Spec.Version) {
			log.WithFields(log.Fields{
				"specVersion":   vz.Spec.Version,
				"statusVersion": vz.Status.Version,
			}).Warn("Auto-update refuses Vizier version downgrade; resetting spec.version to status.version")
			vz.Spec.Version = vz.Status.Version
			if err := r.Update(ctx, vz); err != nil && !k8serrors.IsConflict(err) {
				log.WithError(err).Warn("Failed to reset Vizier spec.version after refusing downgrade")
			}
			return nil
		}
	}

	checksum, err := getSpecChecksum(vz)
	if err != nil {
		return err
	}

	checksumMatched := bytes.Equal(checksum, vz.Status.Checksum) ||
		(len(vz.Status.Checksum) == 0 && bytes.Equal(checksum, r.lastChecksum))
	missingConfigs, missingCerts := r.missingCoreVizierResources(ctx, req.Namespace)

	if checksumMatched {
		if len(vz.Status.Checksum) == 0 && bytes.Equal(checksum, r.lastChecksum) {
			log.Warn("No checksum written to status")
		}
		if !missingConfigs && !missingCerts {
			log.Info("Checksums matched, no need to reconcile")
			return nil
		}
		log.WithFields(log.Fields{
			"missingConfigs": missingConfigs,
			"missingCerts":   missingCerts,
		}).Warn("Core Vizier configs or secrets are missing; running surgical repair")
		return r.repairMissingCoreResources(ctx, req.Namespace, vz, missingConfigs, missingCerts)
	}

	r.deployMu.Lock()
	if r.deployInProgress {
		r.deployMu.Unlock()
		log.Info("Already in the process of updating, nothing to do")
		return nil
	}
	r.deployInProgress = true
	r.deployMu.Unlock()
	defer func() {
		r.deployMu.Lock()
		r.deployInProgress = false
		r.deployMu.Unlock()
	}()

	log.Infof("Status checksum '%x' does not match spec checksum '%x' - running an update", vz.Status.Checksum, checksum)

	if err := r.deployVizier(ctx, req, vz, true); err != nil {
		// Clear ReconciliationPhaseUpdating on failure so cloud-connector does not
		// report VZ_ST_UPDATING (yellow) for 15 minutes and retries can proceed immediately.
		r.markReconciliationFailed(ctx, req.NamespacedName, err)
		return err
	}
	return nil
}

func (r *VizierReconciler) markReconciliationFailed(ctx context.Context, nn k8stypes.NamespacedName, deployErr error) {
	for attempt := 0; attempt < 3; attempt++ {
		var latest v1alpha1.Vizier
		if getErr := r.Get(ctx, nn, &latest); getErr != nil {
			return
		}
		if latest.Status.ReconciliationPhase != v1alpha1.ReconciliationPhaseUpdating {
			return
		}
		latest.SetReconciliationPhase(v1alpha1.ReconciliationPhaseFailed)
		latest.Status.Message = deployErr.Error()
		err := r.Status().Update(ctx, &latest)
		if err == nil || !k8serrors.IsConflict(err) {
			return
		}
	}
}

func (r *VizierReconciler) repairMissingCoreResources(ctx context.Context, namespace string, vz *v1alpha1.Vizier, missingConfigs, missingCerts bool) error {
	if r.repairCoreFn != nil {
		return r.repairCoreFn(ctx, namespace, vz, missingConfigs, missingCerts)
	}
	if missingConfigs {
		cloudClient, err := getCloudClientConnection(ctx, vz.Spec.CloudAddr, vz.Spec.DevCloudNamespace)
		if err != nil {
			log.WithError(err).Error("Failed to connect to Pixie cloud for core config repair")
			return err
		}
		configForVizierResp, err := generateVizierYAMLsConfig(ctx, namespace, r.K8sVersion, vz, cloudClient)
		if err != nil {
			log.WithError(err).Error("Failed to generate configs for Vizier core repair")
			return err
		}
		_ = extractCompanionWorkloads(configForVizierResp.NameToYamlContent)
		if err := r.deployVizierConfigs(ctx, namespace, vz, configForVizierResp.NameToYamlContent); err != nil {
			log.WithError(err).Error("Failed to repair missing Vizier configs")
			return err
		}
		// If pl-cluster-secrets was recreated (empty jwt-signing-key), ensure deployVizierCerts populates it
		// while preserving any existing certs (allowUpdate=false).
		if cs := r.coreClientset(); cs != nil {
			s := k8s.GetSecret(cs, namespace, clusterSecretsName)
			if s == nil || len(s.Data[clusterSecretJWTKey]) == 0 {
				missingCerts = true
			}
		}
	}
	if missingCerts {
		if err := r.deployVizierCerts(ctx, namespace, vz); err != nil {
			log.WithError(err).Error("Failed to repair missing Vizier certs")
			return err
		}
		if err := rolloutVizierWorkloadsForCertRotation(ctx, r.coreClientset(), namespace, vz.Name); err != nil {
			log.WithError(err).Warn("Failed to trigger workload rollout after cert repair")
			return err
		}
	}
	return nil
}

// deleteVizier deletes the vizier instance in the given namespace.
func (r *VizierReconciler) deleteVizier(ctx context.Context, req ctrl.Request) error {
	log.WithField("req", req).Info("Deleting Vizier...")
	r.lastChecksum = nil
	if r.deleteFn != nil {
		return r.deleteFn(ctx, req)
	}
	od := k8s.ObjectDeleter{
		Namespace:  req.Namespace,
		Clientset:  r.Clientset,
		RestConfig: r.RestConfig,
		Timeout:    2 * time.Minute,
	}

	keyValueLabel := operatorAnnotation + "=" + req.Name
	_, _ = od.DeleteByLabel(keyValueLabel)
	return nil
}

// createVizier deploys a new vizier instance in the given namespace.
func (r *VizierReconciler) createVizier(ctx context.Context, req ctrl.Request, vz *v1alpha1.Vizier) error {
	log.Info("Creating a new vizier instance")
	if r.createFn != nil {
		return r.createFn(ctx, req, vz)
	}
	cloudClient, err := getCloudClientConnection(ctx, vz.Spec.CloudAddr, vz.Spec.DevCloudNamespace)
	if err != nil {
		vz.SetStatus(status.UnableToConnectToCloud)
		err := r.Status().Update(ctx, vz)
		if err != nil {
			if strings.Contains(err.Error(), "timeout") {
				log.WithError(err).Info("Timed out trying to update vizier status. K8s API server may be overloaded")
			} else {
				log.WithError(err).Error("Failed to update vizier status")
			}
		}
		log.WithError(err).Error("Failed to connect to Pixie cloud")
		return err
	}

	// If no version is set, we should fetch the latest version. This will trigger another reconcile that will do
	// the actual vizier deployment.
	if vz.Spec.Version == "" {
		atClient := cloudpb.NewArtifactTrackerClient(cloudClient)
		latest, err := getLatestVizierVersion(ctx, atClient)
		if err != nil {
			log.WithError(err).Error("Failed to get latest Vizier version")
			return err
		}
		vz.Spec.Version = latest
		err = r.Update(ctx, vz)
		if err != nil {
			log.WithError(err).Error("Failed to update version in Vizier spec")
			return err
		}
		return nil
	}

	if err := r.deployVizier(ctx, req, vz, false); err != nil {
		r.markReconciliationFailed(ctx, req.NamespacedName, err)
		return err
	}
	return nil
}

func (r *VizierReconciler) deployVizier(ctx context.Context, req ctrl.Request, vz *v1alpha1.Vizier, update bool) error {
	log.Info("Starting a vizier deploy")
	if r.deployFn != nil {
		return r.deployFn(ctx, req, vz, update)
	}
	cloudClient, err := getCloudClientConnection(ctx, vz.Spec.CloudAddr, vz.Spec.DevCloudNamespace)
	if err != nil {
		vz.SetStatus(status.UnableToConnectToCloud)
		err := r.Status().Update(ctx, vz)
		if err != nil {
			if strings.Contains(err.Error(), "timeout") {
				log.WithError(err).Info("Timed out trying to update vizier status. K8s API server may be overloaded")
			} else {
				log.WithError(err).Error("Failed to update vizier status")
			}
		}
		log.WithError(err).Error("Failed to connect to Pixie cloud")
		return err
	}

	// Set the status of the Vizier.
	vz.SetReconciliationPhase(v1alpha1.ReconciliationPhaseUpdating)
	err = r.Status().Update(ctx, vz)
	if err != nil {
		log.WithError(err).Error("Failed to update status in Vizier spec")
		return err
	}

	// Add an additional annotation to our deployed vizier-resources, to allow easier tracking of the vizier resources.
	if vz.Spec.Pod == nil {
		vz.Spec.Pod = &v1alpha1.PodPolicy{}
	}

	if vz.Spec.Pod.Annotations == nil {
		vz.Spec.Pod.Annotations = make(map[string]string)
	}

	if vz.Spec.Pod.Labels == nil {
		vz.Spec.Pod.Labels = make(map[string]string)
	}

	if vz.Spec.Pod.NodeSelector == nil {
		vz.Spec.Pod.NodeSelector = make(map[string]string)
	}

	if !vz.Spec.UseEtcdOperator && !update {
		// Check if the cluster offers PVC support.
		// If it does not, we should default to using the etcd operator, which does not
		// require PVC support.
		defaultStorageExists, err := validateNumDefaultStorageClasses(r.Clientset)
		if err != nil {
			log.WithError(err).Error("Error checking default storage classes")
		}
		missingCSIDriver := missingNecessaryCSIDriver(r.Clientset, r.K8sVersion)

		if !defaultStorageExists || missingCSIDriver {
			log.Warn("No default storage class detected for cluster. Deploying etcd operator instead of statefulset for metadata backend.")
			vz.Spec.UseEtcdOperator = true
		}
	}

	vz.Spec.Pod.Annotations[operatorAnnotation] = req.Name
	vz.Spec.Pod.Labels[operatorAnnotation] = req.Name

	// Update the spec in the k8s api as other parts of the code expect this to be true.
	err = r.Update(ctx, vz)
	if err != nil {
		log.WithError(err).Error("Failed to update spec for Vizier CRD")
		return err
	}

	// Get the checksum up here in case the spec changes midway through.
	checksum, err := getSpecChecksum(vz)
	if err != nil {
		return err
	}

	configForVizierResp, err := generateVizierYAMLsConfig(ctx, req.Namespace, r.K8sVersion, vz, cloudClient)
	if err != nil {
		log.WithError(err).Error("Failed to generate configs for Vizier YAMLs")
		return err
	}
	yamlMap := configForVizierResp.NameToYamlContent
	companionJSON := extractCompanionWorkloads(yamlMap)

	// Update Vizier CRD status sentryDSN so that it can be accessed by other
	// vizier pods.
	vz.Status.SentryDSN = configForVizierResp.SentryDSN

	missingConfigs, missingCerts := r.missingCoreVizierResources(ctx, req.Namespace)
	if !update || missingConfigs || missingCerts {
		err = r.deployVizierConfigs(ctx, req.Namespace, vz, yamlMap)
		if err != nil {
			log.WithError(err).Error("Failed to deploy Vizier configs")
			return err
		}

		err = r.deployVizierCerts(ctx, req.Namespace, vz)
		if err != nil {
			log.WithError(err).Error("Failed to deploy Vizier certs")
			return err
		}

		err = r.deployNATSStatefulset(ctx, req.Namespace, vz, yamlMap)
		if err != nil {
			log.WithError(err).Error("Failed to deploy NATS")
			return err
		}
	} else {
		err = r.upgradeNats(ctx, req.Namespace, vz, yamlMap)
		if err != nil {
			log.WithError(err).Warning("Failed to upgrade nats")
		}
	}

	if vz.Spec.UseEtcdOperator {
		err := r.Clientset.AppsV1().StatefulSets(req.Namespace).Delete(ctx, "vizier-metadata", metav1.DeleteOptions{})
		if err != nil && k8serrors.IsNotFound(err) {
			log.Debug("vizier-metadata statefulset not found, skipping deletion")
		} else if err != nil {
			log.WithError(err).Error("Failed to delete vizier-metadata statefulset")
			return err
		} else {
			log.Info("Deleted vizier-metadata statefulset")
		}
		err = r.deployEtcdStatefulset(ctx, req.Namespace, vz, yamlMap)
		if err != nil {
			log.WithError(err).Error("Failed to deploy etcd")
			return err
		}
	} else {
		// Delete the etcd statefulset if it exists.
		err := r.Clientset.AppsV1().StatefulSets(req.Namespace).Delete(ctx, "pl-etcd", metav1.DeleteOptions{})
		if err != nil && k8serrors.IsNotFound(err) {
			log.Debug("pl-etcd statefulset not found, skipping deletion")
		} else if err != nil {
			log.WithError(err).Error("Failed to delete pl-etcd statefulset")
			return err
		} else {
			log.Info("Deleted pl-etcd statefulset")
		}
		err = r.Clientset.AppsV1().Deployments(req.Namespace).Delete(ctx, "vizier-metadata", metav1.DeleteOptions{})
		if err != nil && k8serrors.IsNotFound(err) {
			log.Debug("vizier-metadata deployment not found, skipping deletion")
		} else if err != nil {
			log.WithError(err).Error("Failed to delete metadata deployment")
			return err
		} else {
			log.Info("Deleted vizier-metadata deployment")
		}
	}
	err = r.deployVizierCore(ctx, req.Namespace, vz, yamlMap, update)
	if err != nil {
		log.WithError(err).Info("Failed to deploy Vizier core")
		return err
	}

	if cs := r.coreClientset(); cs != nil && companionJSON != "" {
		if compErr := reconcileCompanionWorkloads(ctx, cs, req.Namespace, companionJSON); compErr != nil {
			log.WithError(compErr).Warn("Failed to reconcile companion workloads")
		}
	}

	// TODO(michellenguyen): Remove when the operator has the ability to ping CloudConn for Vizier Version.
	// We are currently blindly assuming that the new version is correct.
	_ = waitForCluster(r.Clientset, req.Namespace)

	// Refetch the Vizier resource, as it may have changed in the time in which we were waiting for the cluster.
	err = r.Get(ctx, req.NamespacedName, vz)
	if err != nil {
		log.WithError(err).Info("Failed to get vizier after deploy. Vizier was likely deleted")
		// The Vizier was deleted in the meantime. Do nothing.
		return nil
	}

	vz.Status.Version = vz.Spec.Version
	vz.SetReconciliationPhase(v1alpha1.ReconciliationPhaseReady)
	vz.Status.Message = ""

	vz.Status.Checksum = checksum
	r.lastChecksum = checksum
	err = r.Status().Update(ctx, vz)
	if err != nil {
		return err
	}

	log.Info("Vizier deploy is complete")
	return nil
}

func getSpecChecksum(vz *v1alpha1.Vizier) ([]byte, error) {
	specStr, err := json.Marshal(vz.Spec)
	if err != nil {
		log.WithError(err).Info("Failed to marshal spec to JSON")
		return nil, err
	}
	h := sha256.New()
	h.Write([]byte(specStr))
	return h.Sum(nil), nil
}

func (r *VizierReconciler) upgradeNats(ctx context.Context, namespace string, vz *v1alpha1.Vizier, yamlMap map[string]string) error {
	log.Info("Upgrading NATS if necessary")

	ss, err := r.Clientset.AppsV1().StatefulSets(namespace).Get(ctx, "pl-nats", metav1.GetOptions{})
	if err != nil {
		log.WithError(err).Info("No NATS currently running")
		return r.deployNATSStatefulset(ctx, namespace, vz, yamlMap)
	}

	containers := ss.Spec.Template.Spec.Containers
	if len(containers) == 0 {
		log.Info("NATS seems to have no containers")
		return r.deployNATSStatefulset(ctx, namespace, vz, yamlMap)
	}
	natsImage := containers[0].Image

	resources, err := k8s.GetResourcesFromYAML(strings.NewReader(yamlMap["nats"]))
	if err != nil {
		return err
	}

	var newSS appsv1.StatefulSet
	for _, r := range resources {
		if r.GVK.Kind != "StatefulSet" {
			continue
		}
		err = runtime.DefaultUnstructuredConverter.FromUnstructured(r.Object.UnstructuredContent(), &newSS)
		if err != nil {
			log.WithError(err).Info("Could not decode NATS Statefulset")
			return err
		}
		break
	}

	if len(newSS.Spec.Template.Spec.Containers) == 0 {
		log.Info("New NATS spec seems to have no containers")
		return r.deployNATSStatefulset(ctx, namespace, vz, yamlMap)
	}

	if natsImage == newSS.Spec.Template.Spec.Containers[0].Image {
		log.Info("NATS up to date. Nothing to do.")
		return nil
	}

	log.Info("Will upgrade NATS")
	return r.deployNATSStatefulset(ctx, namespace, vz, yamlMap)
}

func (r *VizierReconciler) deployVizierCerts(ctx context.Context, namespace string, vz *v1alpha1.Vizier) error {
	return deployCerts(ctx, namespace, vz, r.Clientset, r.RestConfig, false)
}

func deployCerts(ctx context.Context, namespace string, vz *v1alpha1.Vizier, clientset kubernetes.Interface, restConfig *rest.Config, update bool) error {
	log.Info("Generating certs")

	s := k8s.GetSecret(clientset, namespace, clusterSecretsName)
	if s == nil {
		return errors.New("pl-cluster-secrets does not exist")
	}
	if s.Data == nil {
		s.Data = make(map[string][]byte)
	}
	// Preserve an existing non-empty jwt-signing-key across cert rotations and reconciles.
	if len(s.Data[clusterSecretJWTKey]) == 0 {
		jwtSigningKey := make([]byte, 64)
		_, err := rand.Read(jwtSigningKey)
		if err != nil {
			return err
		}
		s.Data[clusterSecretJWTKey] = []byte(fmt.Sprintf("%x", jwtSigningKey))
		_, err = clientset.CoreV1().Secrets(namespace).Update(ctx, s, metav1.UpdateOptions{})
		if err != nil {
			return err
		}
	}

	certYAMLs, err := certs.GenerateVizierCertYAMLs(namespace)
	if err != nil {
		return err
	}

	resources, err := k8s.GetResourcesFromYAML(strings.NewReader(certYAMLs))
	if err != nil {
		return err
	}
	for _, r := range resources {
		err = updateResourceConfiguration(r, vz)
		if err != nil {
			return err
		}
	}

	return k8s.ApplyResources(clientset, restConfig, resources, namespace, nil, update)
}

// deployVizierConfigs deploys the secrets, configmaps, and certs that are necessary for running vizier.
func (r *VizierReconciler) deployVizierConfigs(ctx context.Context, namespace string, vz *v1alpha1.Vizier, yamlMap map[string]string) error {
	log.Info("Deploying Vizier configs and secrets")
	resources, err := k8s.GetResourcesFromYAML(strings.NewReader(yamlMap["secrets"]))
	if err != nil {
		return err
	}
	for _, r := range resources {
		err = updateResourceConfiguration(r, vz)
		if err != nil {
			return err
		}
	}
	return k8s.ApplyResources(r.Clientset, r.RestConfig, resources, namespace, nil, false)
}

// deployNATSStatefulset deploys nats to the given namespace.
func (r *VizierReconciler) deployNATSStatefulset(ctx context.Context, namespace string, vz *v1alpha1.Vizier, yamlMap map[string]string) error {
	log.Info("Deploying NATS")
	resources, err := k8s.GetResourcesFromYAML(strings.NewReader(yamlMap["nats"]))
	if err != nil {
		return err
	}
	for _, r := range resources {
		err = updateResourceConfiguration(r, vz)
		if err != nil {
			return err
		}
	}
	return retryDeploy(r.Clientset, r.RestConfig, namespace, resources, true)
}

// deployEtcdStatefulset deploys etcd to the given namespace.
func (r *VizierReconciler) deployEtcdStatefulset(ctx context.Context, namespace string, vz *v1alpha1.Vizier, yamlMap map[string]string) error {
	log.Info("Deploying etcd")
	resources, err := k8s.GetResourcesFromYAML(strings.NewReader(yamlMap["etcd"]))
	if err != nil {
		return err
	}
	for _, r := range resources {
		err = updateResourceConfiguration(r, vz)
		if err != nil {
			return err
		}
	}
	return retryDeploy(r.Clientset, r.RestConfig, namespace, resources, false)
}

// deployVizierCore deploys the core pods and services for running vizier.
func (r *VizierReconciler) deployVizierCore(ctx context.Context, namespace string, vz *v1alpha1.Vizier, yamlMap map[string]string, allowUpdate bool) error {
	log.Info("Deploying Vizier")

	vzYaml := "vizier_persistent"
	if vz.Spec.UseEtcdOperator {
		vzYaml = "vizier_etcd"
	}

	if vz.Spec.Autopilot {
		vzYaml = fmt.Sprintf("%s_ap", vzYaml)
	}

	resources, err := k8s.GetResourcesFromYAML(strings.NewReader(yamlMap[vzYaml]))
	if err != nil {
		log.WithError(err).Error("Error getting resources from Vizier YAML")
		return err
	}

	for _, r := range resources {
		err = updateResourceConfiguration(r, vz)
		if err != nil {
			log.WithError(err).Error("Failed to update resource configuration for resources")
			return err
		}
	}
	err = retryDeploy(r.Clientset, r.RestConfig, namespace, resources, allowUpdate)
	if err != nil {
		log.WithError(err).Error("Retry deploy of Vizier failed")
		return err
	}

	return nil
}

func updateResourceConfiguration(resource *k8s.Resource, vz *v1alpha1.Vizier) error {
	// Add custom labels and annotations to the k8s resource.
	addKeyValueMapToResource("labels", vz.Spec.Pod.Labels, resource.Object.Object)
	addKeyValueMapToResource("annotations", vz.Spec.Pod.Annotations, resource.Object.Object)
	updateResourceRequirements(vz.Spec.Pod.Resources, resource.Object.Object)
	return updatePodSpec(vz.Spec.Pod.NodeSelector, vz.Spec.Pod.Tolerations, vz.Spec.Pod.SecurityContext, resource.Object.Object)
}

func convertResourceType(originalLst v1.ResourceList) *vizierconfigpb.ResourceList {
	transformedList := make(map[string]*vizierconfigpb.ResourceQuantity)
	for rName, rQuantity := range originalLst {
		transformedList[string(rName)] = &vizierconfigpb.ResourceQuantity{
			Value: rQuantity.String(),
		}
	}
	return &vizierconfigpb.ResourceList{
		ResourceList: transformedList,
	}
}

// generateVizierYAMLsConfig is responsible retrieving a yaml map of configurations from
// Pixie Cloud.
func generateVizierYAMLsConfig(ctx context.Context, ns string, k8sVersion string, vz *v1alpha1.Vizier, conn *grpc.ClientConn) (*cloudpb.ConfigForVizierResponse,
	error,
) {
	client := cloudpb.NewConfigServiceClient(conn)

	req := &cloudpb.ConfigForVizierRequest{
		Namespace:  ns,
		K8sVersion: k8sVersion,
		VzSpec: &vizierconfigpb.VizierSpec{
			Version:               vz.Spec.Version,
			DeployKey:             vz.Spec.DeployKey,
			CustomDeployKeySecret: vz.Spec.CustomDeployKeySecret,
			DisableAutoUpdate:     vz.Spec.DisableAutoUpdate,
			UseEtcdOperator:       vz.Spec.UseEtcdOperator,
			ClusterName:           vz.Spec.ClusterName,
			CloudAddr:             vz.Spec.CloudAddr,
			DevCloudNamespace:     vz.Spec.DevCloudNamespace,
			PemMemoryLimit:        vz.Spec.PemMemoryLimit,
			PemMemoryRequest:      vz.Spec.PemMemoryRequest,
			ClockConverter:        string(vz.Spec.ClockConverter),
			DataAccess:            string(vz.Spec.DataAccess),
			Pod_Policy: &vizierconfigpb.PodPolicyReq{
				Labels:      vz.Spec.Pod.Labels,
				Annotations: vz.Spec.Pod.Annotations,
				Resources: &vizierconfigpb.ResourceReqs{
					Limits:   convertResourceType(vz.Spec.Pod.Resources.Limits),
					Requests: convertResourceType(vz.Spec.Pod.Resources.Requests),
				},
				NodeSelector: vz.Spec.Pod.NodeSelector,
				Tolerations:  convertTolerations(vz.Spec.Pod.Tolerations),
			},
			Patches:  vz.Spec.Patches,
			Registry: vz.Spec.Registry,
		},
	}

	if vz.Spec.DataCollectorParams != nil {
		req.VzSpec.DataCollectorParams = &vizierconfigpb.DataCollectorParams{
			DatastreamBufferSize:      vz.Spec.DataCollectorParams.DatastreamBufferSize,
			DatastreamBufferSpikeSize: vz.Spec.DataCollectorParams.DatastreamBufferSpikeSize,
			CustomPEMFlags:            vz.Spec.DataCollectorParams.CustomPEMFlags,
		}
	}

	if vz.Spec.LeadershipElectionParams != nil {
		req.VzSpec.LeadershipElectionParams = &vizierconfigpb.LeadershipElectionParams{
			ElectionPeriodMs: vz.Spec.LeadershipElectionParams.ElectionPeriodMs,
		}
	}

	resp, err := client.GetConfigForVizier(ctx, req)
	if err != nil {
		return nil, err
	}
	return resp, nil
}

// addKeyValueMapToResource adds the given keyValue map to the K8s resource.
func addKeyValueMapToResource(mapName string, keyValues map[string]string, res map[string]interface{}) {
	metadata := make(map[string]interface{})
	md, ok, err := unstructured.NestedFieldNoCopy(res, "metadata")
	if ok && err == nil {
		if mdCast, castOk := md.(map[string]interface{}); castOk {
			metadata = mdCast
		}
	}

	resLabels := make(map[string]interface{})
	l, ok, err := unstructured.NestedFieldNoCopy(res, "metadata", mapName)
	if ok && err == nil {
		if labelsCast, castOk := l.(map[string]interface{}); castOk {
			resLabels = labelsCast
		}
	}

	for k, v := range keyValues {
		resLabels[k] = v
	}
	metadata[mapName] = resLabels

	// If it exists, recursively add the labels to the resource's template (for deployments/daemonsets).
	spec, ok, err := unstructured.NestedFieldNoCopy(res, "spec", "template")
	if ok && err == nil {
		if specCast, castOk := spec.(map[string]interface{}); castOk {
			addKeyValueMapToResource(mapName, keyValues, specCast)
		}
	}

	res["metadata"] = metadata
}

func updateResourceRequirements(requirements v1.ResourceRequirements, res map[string]interface{}) {
	// Traverse through resource object to spec.template.spec.containers. If the path does not exist,
	// the resource can be ignored.

	containers, ok, err := unstructured.NestedFieldNoCopy(res, "spec", "template", "spec", "containers")
	if !ok || err != nil {
		return
	}

	cList, ok := containers.([]interface{})
	if !ok {
		return
	}

	// If containers are specified in the spec, we should update the resource requirements if
	// not already defined.
	for _, c := range cList {
		castedContainer, ok := c.(map[string]interface{})
		if !ok {
			continue
		}

		resources := make(map[string]interface{})
		if r, ok := castedContainer["resources"]; ok {
			castedR, castOk := r.(map[string]interface{})
			if castOk {
				resources = castedR
			}
		}

		requests := make(map[string]interface{})
		if req, ok := resources["requests"]; ok {
			castedReq, ok := req.(map[string]interface{})
			if ok {
				requests = castedReq
			}
		}
		for k, v := range requirements.Requests {
			if _, ok := requests[k.String()]; ok {
				continue
			}

			requests[k.String()] = v.String()
		}
		resources["requests"] = requests

		limits := make(map[string]interface{})
		if req, ok := resources["limits"]; ok {
			castedLim, ok := req.(map[string]interface{})
			if ok {
				limits = castedLim
			}
		}
		for k, v := range requirements.Limits {
			if _, ok := limits[k.String()]; ok {
				continue
			}

			limits[k.String()] = v.String()
		}
		resources["limits"] = limits

		castedContainer["resources"] = resources
	}
}

func convertTolerations(tolerations []v1.Toleration) []*vizierconfigpb.Toleration {
	var castedTolerations []*vizierconfigpb.Toleration
	for _, toleration := range tolerations {
		castedToleration := &vizierconfigpb.Toleration{
			Key:      toleration.Key,
			Operator: string(toleration.Operator),
			Value:    toleration.Value,
			Effect:   string(toleration.Effect),
		}
		if toleration.TolerationSeconds != nil {
			castedToleration.TolerationSeconds = &types.Int64Value{Value: *toleration.TolerationSeconds}
		}
		castedTolerations = append(castedTolerations, castedToleration)
	}
	return castedTolerations
}

func updatePodSpec(nodeSelector map[string]string, tolerations []v1.Toleration, securityCtx *v1alpha1.PodSecurityContext, res map[string]interface{}) error {
	kind, kOk := res["kind"].(string)

	podSpec := make(map[string]interface{})
	md, ok, err := unstructured.NestedFieldNoCopy(res, "spec", "template", "spec")
	if ok && err == nil {
		if podSpecCast, castOk := md.(map[string]interface{}); castOk {
			podSpec = podSpecCast
		}
	}

	if kOk && !slices.Contains(nodeSelectorExcludedKinds, kind) {
		castedNodeSelector := make(map[string]interface{})
		ns, ok := podSpec["nodeSelector"].(map[string]interface{})
		if ok {
			castedNodeSelector = ns
		}
		for k, v := range nodeSelector {
			if _, ok := castedNodeSelector[k]; ok {
				continue
			}
			castedNodeSelector[k] = v
		}
		podSpec["nodeSelector"] = castedNodeSelector
	}

	if len(tolerations) == 0 {
		// Assign an untyped nil rather than a typed ([]v1.Toleration)(nil) so
		// unstructured.DeepCopy does not panic while JSON serialization stays
		// byte-identical ("tolerations":null).
		podSpec["tolerations"] = nil
	} else {
		unstructuredTolerations := make([]interface{}, 0, len(tolerations))
		for i := range tolerations {
			t, err := runtime.DefaultUnstructuredConverter.ToUnstructured(&tolerations[i])
			if err != nil {
				return fmt.Errorf("failed to convert toleration to unstructured object: %w", err)
			}
			unstructuredTolerations = append(unstructuredTolerations, t)
		}
		podSpec["tolerations"] = unstructuredTolerations
	}

	// Add securityContext only if enabled.
	if securityCtx == nil || !securityCtx.Enabled {
		return nil
	}
	sc, ok, err := unstructured.NestedFieldNoCopy(res, "spec", "template", "spec", "securityContext")
	if ok && err == nil {
		if scCast, castOk := sc.(map[string]interface{}); castOk && len(scCast) > 0 {
			return nil // A security context is already specified, we should use that one.
		}
	}

	sCtx := make(map[string]interface{})
	if securityCtx.FSGroup != 0 {
		sCtx["fsGroup"] = securityCtx.FSGroup
	}
	if securityCtx.RunAsUser != 0 {
		sCtx["runAsUser"] = securityCtx.RunAsUser
	}
	if securityCtx.RunAsGroup != 0 {
		sCtx["runAsGroup"] = securityCtx.RunAsGroup
	}

	podSpec["securityContext"] = sCtx
	return nil
}

func waitForCluster(clientset *kubernetes.Clientset, namespace string) error {
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Minute)
	defer cancel()
	t := time.NewTicker(2 * time.Second)
	defer t.Stop()

	clusterID := false
	for !clusterID { // Wait for secret to be updated with clusterID.
		select {
		case <-ctx.Done():
			return errors.New("Timed out waiting for cluster ID")
		case <-t.C:
			s := k8s.GetSecret(clientset, namespace, "pl-cluster-secrets")
			if s == nil {
				return errors.New("Missing cluster secrets")
			}
			if _, ok := s.Data["cluster-id"]; ok {
				clusterID = true
			}
		}
	}

	return nil
}

// watchForFailedVizierUpdates regularly polls for timed-out viziers
// and marks matching Viziers ReconciliationPhases as failed.
func (r *VizierReconciler) watchForFailedVizierUpdates() {
	t := time.NewTicker(updatingVizierCheckPeriod)
	defer t.Stop()
	for range t.C {
		var viziersList v1alpha1.VizierList
		ctx := context.Background()
		err := r.List(ctx, &viziersList)
		if err != nil {
			log.WithError(err).Error("Unable to list the vizier objects")
			continue
		}
		for _, vz := range viziersList.Items {
			// Set the Vizier Reconciliation phase to Failed if an Update has timed out.
			if vz.Status.ReconciliationPhase != v1alpha1.ReconciliationPhaseUpdating {
				continue
			}
			if time.Since(vz.Status.LastReconciliationPhaseTime.Time) < updatingFailedTimeout {
				continue
			}
			log.WithField("namespace", vz.Namespace).WithField("vizier", vz.Name).Info("Marking vizier as failed")
			vz.SetReconciliationPhase(v1alpha1.ReconciliationPhaseFailed)
			err := r.Status().Update(ctx, &vz)
			if err != nil {
				log.WithError(err).Error("Unable to update vizier status")
			}
		}
	}
}

func (r *VizierReconciler) ensureRepairChannel() chan event.GenericEvent {
	r.repairChMu.Lock()
	defer r.repairChMu.Unlock()
	if r.repairCh == nil {
		r.repairCh = make(chan event.GenericEvent, 16)
	}
	return r.repairCh
}

func (r *VizierReconciler) enqueueCoreRepair(nn k8stypes.NamespacedName) {
	ch := r.ensureRepairChannel()
	select {
	case ch <- event.GenericEvent{
		Object: &v1alpha1.Vizier{
			ObjectMeta: metav1.ObjectMeta{
				Name:      nn.Name,
				Namespace: nn.Namespace,
			},
		},
	}:
	default:
	}
}

// rolloutVizierWorkloadsForCertRotation triggers a rolling restart of all StatefulSets,
// Deployments, and DaemonSets belonging to vzName in namespace by setting a fresh
// pod-template annotation. It intentionally selects only vizier-name=<vzName> so
// unrelated workloads (including pixie-operator itself) are never restarted.
func rolloutVizierWorkloadsForCertRotation(ctx context.Context, clientset kubernetes.Interface, namespace, vzName string) error {
	if clientset == nil || vzName == "" {
		return nil
	}
	labelSelector := fmt.Sprintf("%s=%s", operatorAnnotation, vzName)
	patchBytes, err := json.Marshal(map[string]any{
		"spec": map[string]any{
			"template": map[string]any{
				"metadata": map[string]any{
					"annotations": map[string]string{
						"pixie.px.dev/certs-rotated-at": time.Now().UTC().Format(time.RFC3339Nano),
					},
				},
			},
		},
	})
	if err != nil {
		return err
	}

	listOpts := metav1.ListOptions{LabelSelector: labelSelector}
	var firstErr error
	recordErr := func(kind, name string, patchErr error) {
		log.WithError(patchErr).WithFields(log.Fields{
			"kind":      kind,
			"name":      name,
			"namespace": namespace,
		}).Warn("Failed to patch workload for cert rotation rollout")
		if firstErr == nil {
			firstErr = patchErr
		}
	}

	stsList, err := clientset.AppsV1().StatefulSets(namespace).List(ctx, listOpts)
	if err != nil {
		recordErr("StatefulSet", "*", err)
	} else {
		for _, sts := range stsList.Items {
			if _, patchErr := clientset.AppsV1().StatefulSets(namespace).Patch(ctx, sts.Name, k8stypes.StrategicMergePatchType, patchBytes, metav1.PatchOptions{}); patchErr != nil {
				recordErr("StatefulSet", sts.Name, patchErr)
			}
		}
	}

	depList, err := clientset.AppsV1().Deployments(namespace).List(ctx, listOpts)
	if err != nil {
		recordErr("Deployment", "*", err)
	} else {
		for _, dep := range depList.Items {
			if _, patchErr := clientset.AppsV1().Deployments(namespace).Patch(ctx, dep.Name, k8stypes.StrategicMergePatchType, patchBytes, metav1.PatchOptions{}); patchErr != nil {
				recordErr("Deployment", dep.Name, patchErr)
			}
		}
	}

	dsList, err := clientset.AppsV1().DaemonSets(namespace).List(ctx, listOpts)
	if err != nil {
		recordErr("DaemonSet", "*", err)
	} else {
		for _, ds := range dsList.Items {
			if _, patchErr := clientset.AppsV1().DaemonSets(namespace).Patch(ctx, ds.Name, k8stypes.StrategicMergePatchType, patchBytes, metav1.PatchOptions{}); patchErr != nil {
				recordErr("DaemonSet", ds.Name, patchErr)
			}
		}
	}

	return firstErr
}

// vizierSpecOrInitPredicate filters out pure .status updates on Vizier CRs so
// monitor status writes do not trigger redundant Reconcile loops.
func vizierSpecOrInitPredicate() predicate.Predicate {
	return predicate.Funcs{
		CreateFunc:  func(e event.CreateEvent) bool { return true },
		DeleteFunc:  func(e event.DeleteEvent) bool { return true },
		GenericFunc: func(e event.GenericEvent) bool { return true },
		UpdateFunc: func(e event.UpdateEvent) bool {
			if e.ObjectOld == nil || e.ObjectNew == nil {
				return true
			}
			if e.ObjectOld.GetGeneration() != e.ObjectNew.GetGeneration() {
				return true
			}
			if e.ObjectNew.GetDeletionTimestamp() != nil {
				return true
			}
			if !maps.Equal(e.ObjectOld.GetLabels(), e.ObjectNew.GetLabels()) {
				return true
			}
			if !maps.Equal(e.ObjectOld.GetAnnotations(), e.ObjectNew.GetAnnotations()) {
				return true
			}
			oldVz, ok1 := e.ObjectOld.(*v1alpha1.Vizier)
			newVz, ok2 := e.ObjectNew.(*v1alpha1.Vizier)
			return ok1 && ok2 &&
				oldVz.Status.ReconciliationPhase == v1alpha1.ReconciliationPhaseNone &&
				newVz.Status.ReconciliationPhase != v1alpha1.ReconciliationPhaseNone
		},
	}
}

// SetupWithManager sets up the reconciler.
// Core Secret/ConfigMap delete watches are scoped strictly to the Vizier namespace inside
// VizierMonitor (via PartialObjectMetadata metadatainformer) and bridged through repairCh,
// avoiding cluster-wide Secret/ConfigMap list/watch RBAC requirements and Secret .Data caching.
func (r *VizierReconciler) SetupWithManager(mgr ctrl.Manager) error {
	go r.watchForFailedVizierUpdates()
	return ctrl.NewControllerManagedBy(mgr).
		For(&v1alpha1.Vizier{}, builder.WithPredicates(vizierSpecOrInitPredicate())).
		Watches(
			&source.Channel{Source: r.ensureRepairChannel()},
			&handler.EnqueueRequestForObject{},
		).
		Complete(r)
}

// Stop performs any necessary cleanup before shutdown.
func (r *VizierReconciler) Stop() {
	r.monitorMu.Lock()
	mon := r.monitor
	r.monitor = nil
	r.monitorMu.Unlock()
	if mon != nil {
		mon.Quit()
	}
	if r.sentryFlush != nil {
		r.sentryFlush()
	}
}

// setupSentry sets up the error logging.
func setupSentry(ctx context.Context, conn *grpc.ClientConn, clientset *kubernetes.Clientset) func() {
	// Use k8s UID instead of cluserID because newly deployed clusters may take some time to register and receive a clusterID
	clusterUID, err := getClusterUID(clientset)
	if err != nil {
		log.WithError(err).Error("Failed to get Cluster UID")
		return nil
	}

	config, err := getConfigForOperator(ctx, conn)
	if err != nil {
		log.WithError(err).Error("Failed to get Operator config")
		return nil
	}

	flush := services.InitSentryWithDSN(clusterUID, config.SentryOperatorDSN)
	return flush
}

// GetClusterUID gets UID for the cluster, represented by the kube-system namespace UID.
func getClusterUID(clientset *kubernetes.Clientset) (string, error) {
	ksNS, err := clientset.CoreV1().Namespaces().Get(context.Background(), "kube-system", metav1.GetOptions{})
	if err != nil {
		return "", err
	}
	return string(ksNS.UID), nil
}

// getConfigForOperator is responsible retrieving the Operator config from from Pixie Cloud.
func getConfigForOperator(ctx context.Context, conn *grpc.ClientConn) (*cloudpb.ConfigForOperatorResponse, error) {
	client := cloudpb.NewConfigServiceClient(conn)
	req := &cloudpb.ConfigForOperatorRequest{}
	resp, err := client.GetConfigForOperator(ctx, req)
	if err != nil {
		return nil, err
	}
	return resp, nil
}

func retryDeploy(clientset *kubernetes.Clientset, config *rest.Config, namespace string, resources []*k8s.Resource, allowUpdate bool) error {
	bOpts := backoff.NewExponentialBackOff()
	bOpts.InitialInterval = 15 * time.Second
	bOpts.MaxElapsedTime = 5 * time.Minute

	return backoff.Retry(func() error {
		err := k8s.ApplyResources(clientset, config, resources, namespace, nil, allowUpdate)
		if k8s.AllInvalidErrors(err) {
			return backoff.Permanent(err)
		}
		return err
	}, bOpts)
}
