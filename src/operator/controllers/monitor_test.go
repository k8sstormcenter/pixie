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
	"fmt"
	"io"
	"net/http"
	"testing"
	"time"

	"github.com/gogo/protobuf/types"
	"github.com/golang/mock/gomock"
	"github.com/stretchr/testify/assert"
	appsv1 "k8s.io/api/apps/v1"
	v1 "k8s.io/api/core/v1"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/runtime"
	k8stypes "k8s.io/apimachinery/pkg/types"
	"k8s.io/client-go/kubernetes"
	testclient "k8s.io/client-go/kubernetes/fake"
	"k8s.io/client-go/rest"
	k8stesting "k8s.io/client-go/testing"
	"sigs.k8s.io/controller-runtime/pkg/client"

	"px.dev/pixie/src/api/proto/cloudpb"
	mock_cloudpb "px.dev/pixie/src/api/proto/cloudpb/mock"
	"px.dev/pixie/src/operator/apis/px.dev/v1alpha1"
	"px.dev/pixie/src/shared/status"
)

type FakeHTTPClient struct {
	responses map[string]string
}

func (f *FakeHTTPClient) Get(url string) (*http.Response, error) {
	if resp, ok := f.responses[url]; ok {
		status := "200"
		statusCode := 200
		if resp != "" {
			status = "503"
			statusCode = 503
		}
		return &http.Response{
			Status:     status,
			StatusCode: statusCode,
			Body:       io.NopCloser(bytes.NewBufferString(resp)),
		}, nil
	}

	return &http.Response{
		Status:     "404",
		StatusCode: 404,
		Body:       io.NopCloser(bytes.NewBufferString("")),
	}, nil
}

func TestMonitor_queryPodStatusz(t *testing.T) {
	httpClient := &FakeHTTPClient{
		responses: map[string]string{
			"https://127-0-0-1.pl.pod.cluster.local:8080/statusz":   "",
			"https://127-0-0-3.pl2.pod.cluster.local:50100/statusz": "CloudConnectFailed",
		},
	}

	tests := []struct {
		name           string
		podPort        int32
		podIP          string
		podNamespace   string
		expectedStatus string
		expectedOK     bool
	}{
		{
			name:           "OK",
			podPort:        8080,
			podIP:          "127.0.0.1",
			podNamespace:   "pl",
			expectedStatus: "",
			expectedOK:     true,
		},
		{
			name:           "404",
			podPort:        50100,
			podIP:          "127.0.0.2",
			expectedStatus: "",
			expectedOK:     true,
		},
		{
			name:           "unhealthy",
			podPort:        50100,
			podIP:          "127.0.0.3",
			podNamespace:   "pl2",
			expectedStatus: "CloudConnectFailed",
			expectedOK:     false,
		},
	}

	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			ok, status := queryPodStatusz(httpClient, &v1.Pod{
				Status: v1.PodStatus{
					PodIP: test.podIP,
				},
				ObjectMeta: metav1.ObjectMeta{
					Namespace: test.podNamespace,
				},
				Spec: v1.PodSpec{
					Containers: []v1.Container{
						{
							Ports: []v1.ContainerPort{
								{
									ContainerPort: test.podPort,
								},
							},
						},
					},
				},
			})

			assert.Equal(t, test.expectedStatus, status)
			assert.Equal(t, test.expectedOK, ok)
		})
	}
}

func TestMonitor_getCloudConnState(t *testing.T) {
	tests := []struct {
		name                string
		cloudConnStatusz    string
		cloudConnPhase      v1.PodPhase
		expectedVizierPhase v1alpha1.VizierPhase
		expectedReason      status.VizierReason
	}{
		{
			name:                "healthy",
			cloudConnStatusz:    "",
			cloudConnPhase:      v1.PodRunning,
			expectedVizierPhase: v1alpha1.VizierPhaseHealthy,
			expectedReason:      "",
		},
		{
			name:                "updating",
			cloudConnStatusz:    "",
			cloudConnPhase:      v1.PodPending,
			expectedVizierPhase: v1alpha1.VizierPhaseUnhealthy,
			expectedReason:      status.CloudConnectorPodPending,
		},
		{
			name:                "unhealthy but running",
			cloudConnStatusz:    "CloudConnectFailed",
			cloudConnPhase:      v1.PodRunning,
			expectedVizierPhase: v1alpha1.VizierPhaseUnhealthy,
			expectedReason:      status.CloudConnectorFailedToConnect,
		},
	}

	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			httpClient := &FakeHTTPClient{
				responses: map[string]string{
					"https://127-0-0-1.pl.pod.cluster.local:8080/statusz": test.cloudConnStatusz,
				},
			}

			pods := &concurrentPodMap{unsafeMap: make(map[string]map[string]*podWrapper)}
			pods.write(
				"vizier-cloud-connector",
				"vizier-cloud-connector-abcdefg",
				&podWrapper{
					pod: &v1.Pod{
						Status: v1.PodStatus{
							PodIP: "127.0.0.1",
							Phase: test.cloudConnPhase,
						},
						ObjectMeta: metav1.ObjectMeta{
							Namespace: "pl",
						},
						Spec: v1.PodSpec{
							Containers: []v1.Container{
								{
									Ports: []v1.ContainerPort{
										{
											ContainerPort: 8080,
										},
									},
								},
							},
						},
					},
				})

			state := getCloudConnState(httpClient, pods)
			assert.Equal(t, test.expectedReason, state.Reason)
			assert.Equal(t, test.expectedVizierPhase, v1alpha1.ReasonToPhase(state.Reason))
		})
	}
}

// The following is a test for getStatefulMetadataPendingState.
// It should test the following cases:
// 1. Vizier metadata pod with statefulset is pending and initContainers are complete: MetadataStatefulSetPodPending
// 2. Vizier metadata pod with statefulset is pending and initContainers are not complete: empty
// 3. Vizier metadata pod with statefulset is not pending: empty
// 4. Vizier metadata pod is owned by a replicaset: empty

func TestMonitor_getStatefulMetadataPendingState(t *testing.T) {
	tests := []struct {
		name           string
		pod            *v1.Pod
		lastTime       time.Time
		expectedReason status.VizierReason
	}{
		{
			name: "Vizier metadata pod with statefulset is pending and initContainers are complete",
			pod: &v1.Pod{
				Status: v1.PodStatus{
					Phase: v1.PodPending,
					InitContainerStatuses: []v1.ContainerStatus{
						{
							State: v1.ContainerState{
								Terminated: &v1.ContainerStateTerminated{
									ExitCode: 0,
								},
							},
						},
					},
				},
				ObjectMeta: metav1.ObjectMeta{
					OwnerReferences: []metav1.OwnerReference{
						{
							Kind: "StatefulSet",
						},
					},
				},
			},
			lastTime:       time.Now().Add(-10 * time.Minute),
			expectedReason: status.MetadataStatefulSetPodPending,
		},
		{
			name: "Vizier metadata pod with statefulset is pending and initContainers are complete, but timeout not hit",
			pod: &v1.Pod{
				Status: v1.PodStatus{
					Phase: v1.PodPending,
					InitContainerStatuses: []v1.ContainerStatus{
						{
							State: v1.ContainerState{
								Terminated: &v1.ContainerStateTerminated{
									ExitCode: 0,
								},
							},
						},
					},
				},
				ObjectMeta: metav1.ObjectMeta{
					OwnerReferences: []metav1.OwnerReference{
						{
							Kind: "StatefulSet",
						},
					},
				},
			},
			lastTime:       time.Now(),
			expectedReason: "",
		},
		{
			name: "Vizier metadata pod with statefulset is pending and initContainers are not complete",
			pod: &v1.Pod{
				Status: v1.PodStatus{
					Phase: v1.PodPending,
					InitContainerStatuses: []v1.ContainerStatus{
						{
							State: v1.ContainerState{
								Terminated: &v1.ContainerStateTerminated{
									ExitCode: 1,
								},
							},
						},
					},
				},
				ObjectMeta: metav1.ObjectMeta{
					OwnerReferences: []metav1.OwnerReference{
						{
							Kind: "StatefulSet",
						},
					},
				},
			},
			lastTime:       time.Now().Add(-10 * time.Minute),
			expectedReason: "",
		},
		{
			name: "Vizier metadata pod with statefulset is not pending",
			pod: &v1.Pod{
				Status: v1.PodStatus{
					Phase: v1.PodRunning,
					InitContainerStatuses: []v1.ContainerStatus{
						{
							State: v1.ContainerState{
								Terminated: &v1.ContainerStateTerminated{
									ExitCode: 0,
								},
							},
						},
					},
				},
				ObjectMeta: metav1.ObjectMeta{
					OwnerReferences: []metav1.OwnerReference{
						{
							Kind: "StatefulSet",
						},
					},
				},
			},
			lastTime:       time.Now().Add(-10 * time.Minute),
			expectedReason: "",
		},
		{
			name: "Vizier metadata pod with statefulset is not pending",
			pod: &v1.Pod{
				Status: v1.PodStatus{
					Phase: v1.PodPending,
					InitContainerStatuses: []v1.ContainerStatus{
						{
							State: v1.ContainerState{
								Terminated: &v1.ContainerStateTerminated{
									ExitCode: 0,
								},
							},
						},
					},
				},
				ObjectMeta: metav1.ObjectMeta{
					OwnerReferences: []metav1.OwnerReference{
						{
							Kind: "Replicaset",
						},
					},
				},
			},
			lastTime:       time.Now().Add(-10 * time.Minute),
			expectedReason: "",
		},
	}

	for _, test := range tests {
		pods := &concurrentPodMap{unsafeMap: make(map[string]map[string]*podWrapper)}
		pods.write(
			"vizier-metadata",
			"vizier-metadata-0",
			&podWrapper{
				pod: test.pod,
			})
		lastTime := metav1.NewTime(test.lastTime)
		state := getStatefulMetadataPendingState(pods, &v1alpha1.Vizier{
			Status: v1alpha1.VizierStatus{
				LastReconciliationPhaseTime: &lastTime,
			},
		})
		assert.Equal(t, test.expectedReason, state.Reason)
	}
}

func TestMonitor_repairVizier_NATS(t *testing.T) {
	tests := []struct {
		name               string
		podName            string
		state              *vizierState
		expectedError      string
		expectedDeleteCall string
	}{
		{
			name:               "natsPodFailed and correct name",
			podName:            "pl-nats-0",
			state:              &vizierState{Reason: status.NATSPodFailed},
			expectedError:      "",
			expectedDeleteCall: "pl-nats-0",
		},
		{
			name:               "natsPodFailed and incorrect name",
			podName:            "pl-nats-fail",
			state:              &vizierState{Reason: status.NATSPodFailed},
			expectedError:      "not found",
			expectedDeleteCall: "pl-nats-fail",
		},
		{
			name:               "natsPodPending and correct name",
			podName:            "pl-nats-0",
			state:              &vizierState{Reason: status.NATSPodPending},
			expectedError:      "",
			expectedDeleteCall: "",
		},
		{
			name:               "natsPod is running and correct name",
			podName:            "pl-nats-0",
			state:              &vizierState{Reason: ""},
			expectedError:      "",
			expectedDeleteCall: "",
		},
	}

	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			testPod := &v1.Pod{
				TypeMeta: metav1.TypeMeta{
					Kind:       "Pod",
					APIVersion: "v1",
				},
				ObjectMeta: metav1.ObjectMeta{
					Name:      test.podName,
					Namespace: "pl-nats",
				},
				Spec: v1.PodSpec{
					Containers: []v1.Container{
						{
							Name:            "nginx",
							Image:           "nginx",
							ImagePullPolicy: "Always",
						},
					},
				},
			}

			// Setting deleteCall to an empty string and changing it to test.podName if a delete action is called
			deleteCall := ""

			cs := testclient.NewSimpleClientset(testPod)
			cs.PrependReactor("*", "*", func(action k8stesting.Action) (bool, runtime.Object, error) {
				switch action := action.(type) {
				case k8stesting.DeleteActionImpl:
					// Records name of the pod sent to the delete function
					deleteCall = action.Name
					return false, nil, nil

				default:
					return false, nil, fmt.Errorf("No reaction implemented for %s", action)
				}
			})

			monitor := &VizierMonitor{clientset: cs, namespace: "pl-nats"}
			err := monitor.repairVizier(test.state)

			if test.expectedError != "" {
				assert.ErrorContains(t, err, test.expectedError)
			} else {
				assert.Nil(t, err)
				assert.Regexp(t, test.expectedDeleteCall, deleteCall)
			}
		})
	}
}

func TestMonitor_repairVizier_PVC(t *testing.T) {
	tests := []struct {
		name         string
		state        *vizierState
		updateCalled bool
	}{
		{
			name:         "MetadataPVCStorageClassUnavailable",
			state:        &vizierState{Reason: status.MetadataPVCStorageClassUnavailable},
			updateCalled: true,
		},
		{
			name:         "StateNotHandled",
			state:        &vizierState{Reason: status.CloudConnectorPodFailed},
			updateCalled: false,
		},
	}

	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			cs := testclient.NewSimpleClientset()

			checkUpdateCall := false
			update := func(ctx context.Context, obj client.Object, opts ...client.UpdateOption) error {
				checkUpdateCall = true
				return nil
			}

			get := func(ctx context.Context, namespacedName k8stypes.NamespacedName, obj client.Object, opts ...client.GetOption) error {
				return nil
			}

			monitor := &VizierMonitor{clientset: cs, namespace: "pl-nats", vzGet: get, vzSpecUpdate: update}

			err := monitor.repairVizier(test.state)
			assert.Equal(t, test.updateCalled, checkUpdateCall)
			assert.Nil(t, err)
		})
	}
}

func TestMonitor_getCloudConnState_SeveralCloudConns(t *testing.T) {
	httpClient := &FakeHTTPClient{
		responses: map[string]string{},
	}

	pods := &concurrentPodMap{unsafeMap: make(map[string]map[string]*podWrapper)}

	spec := v1.PodSpec{
		Containers: []v1.Container{
			{
				Ports: []v1.ContainerPort{
					{
						ContainerPort: 8080,
					},
				},
			},
		},
	}
	pods.write("vizier-cloud-connector", "vizier-cloud-connector-abcdefg", &podWrapper{
		pod: &v1.Pod{
			Status: v1.PodStatus{
				PodIP: "127.0.0.1",
				Phase: v1.PodRunning,
			},
			Spec: spec,
		},
	})
	pods.write("vizier-cloud-connector", "vizier-cloud-connector-12345678", &podWrapper{
		pod: &v1.Pod{
			Status: v1.PodStatus{
				PodIP: "127.0.0.1",
				Phase: v1.PodPending,
			},
			Spec: spec,
		},
	})

	state := getCloudConnState(httpClient, pods)
	assert.Equal(t, status.CloudConnectorPodPending, state.Reason)
	assert.Equal(t, v1alpha1.VizierPhaseUnhealthy, v1alpha1.ReasonToPhase(state.Reason))
}

func TestMonitor_NATSPods(t *testing.T) {
	httpClient := &FakeHTTPClient{
		responses: map[string]string{
			"http://127-0-0-1.pl.pod.cluster.local:8222": "",
			"http://127-0-0-3.pl.pod.cluster.local:8222": "NATS Failed",
		},
	}

	tests := []struct {
		name                string
		podMissing          bool
		natsIP              string
		natsPhase           v1.PodPhase
		expectedReason      status.VizierReason
		expectedVizierPhase v1alpha1.VizierPhase
		// The metadata label part of the pod that this is a part of.
		natsPodNameLabel string
		// The name of the nats pod.
		natsPodName string
	}{
		{
			name:                "OK",
			natsIP:              "127.0.0.1",
			natsPhase:           v1.PodRunning,
			expectedReason:      "",
			expectedVizierPhase: v1alpha1.VizierPhaseHealthy,
			natsPodNameLabel:    natsLabel,
			natsPodName:         natsPodName,
		},
		{
			name:                "pending",
			natsIP:              "127.0.0.2",
			natsPhase:           v1.PodPending,
			expectedReason:      "NATSPodPending",
			expectedVizierPhase: v1alpha1.VizierPhaseUnhealthy,
			natsPodNameLabel:    natsLabel,
			natsPodName:         natsPodName,
		},
		{
			name:                "missing",
			podMissing:          true,
			expectedReason:      "NATSPodMissing",
			expectedVizierPhase: v1alpha1.VizierPhaseUnhealthy,
		},
		{
			name:                "unhealthy",
			natsIP:              "127.0.0.3",
			natsPhase:           v1.PodRunning,
			expectedReason:      "NATSPodFailed",
			expectedVizierPhase: v1alpha1.VizierPhaseUnhealthy,
			natsPodNameLabel:    natsLabel,
			natsPodName:         natsPodName,
		},
		{
			name:                "missing if nats pod is not named and label is natsLabel",
			expectedReason:      "NATSPodMissing",
			expectedVizierPhase: v1alpha1.VizierPhaseUnhealthy,
			natsPodNameLabel:    natsLabel,
			natsPodName:         "random_pod",
		},
		{
			name:                "missing if nats pod is not named and label is empty",
			expectedReason:      "NATSPodMissing",
			expectedVizierPhase: v1alpha1.VizierPhaseUnhealthy,
			natsPodNameLabel:    "",
			natsPodName:         "random_pod",
		},
	}

	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			pods := &concurrentPodMap{unsafeMap: make(map[string]map[string]*podWrapper)}
			if !test.podMissing {
				pods.write(
					test.natsPodNameLabel,
					test.natsPodName,
					&podWrapper{
						pod: &v1.Pod{
							Status: v1.PodStatus{
								PodIP: test.natsIP,
								Phase: test.natsPhase,
							},
							ObjectMeta: metav1.ObjectMeta{
								Namespace: "pl",
							},
						},
					},
				)
			}

			state := getNATSState(httpClient, pods)
			assert.Equal(t, test.expectedReason, state.Reason)
			assert.Equal(t, test.expectedVizierPhase, v1alpha1.ReasonToPhase(state.Reason))
		})
	}
}

func TestMonitor_getControlPlanePodState(t *testing.T) {
	type phasePlane struct {
		phase      v1.PodPhase
		plane      string
		conditions []v1.PodCondition
	}
	tests := []struct {
		name                string
		expectedVizierPhase v1alpha1.VizierPhase
		expectedReason      status.VizierReason
		podPhases           map[string]phasePlane
	}{
		{
			name:                "healthy",
			expectedVizierPhase: v1alpha1.VizierPhaseHealthy,
			podPhases: map[string]phasePlane{
				"vizier-metadata": {
					phase:      v1.PodRunning,
					plane:      "control",
					conditions: healthyConditions,
				},
				"kelvin": {
					phase:      v1.PodRunning,
					plane:      "data",
					conditions: healthyConditions,
				},
			},
			expectedReason: "",
		},
		{
			name:                "pending metadata",
			expectedVizierPhase: v1alpha1.VizierPhaseUnhealthy,
			podPhases: map[string]phasePlane{
				"vizier-metadata": {
					phase: v1.PodPending,
					plane: "control",
				},
				"vizier-query-broker": {
					phase:      v1.PodRunning,
					plane:      "control",
					conditions: healthyConditions,
				},
				"kelvin": {
					phase:      v1.PodRunning,
					plane:      "data",
					conditions: healthyConditions,
				},
			},
			expectedReason: status.ControlPlanePodsPending,
		},
		{
			name:                "healthy even if data plane pod is pending",
			expectedVizierPhase: v1alpha1.VizierPhaseHealthy,
			podPhases: map[string]phasePlane{
				"vizier-metadata": {
					phase:      v1.PodRunning,
					plane:      "control",
					conditions: healthyConditions,
				},
				"kelvin": {
					phase: v1.PodPending,
					plane: "data",
				},
			},
			expectedReason: "",
		},
		{
			name:                "healthy if control plane pod succeeded",
			expectedVizierPhase: v1alpha1.VizierPhaseHealthy,
			podPhases: map[string]phasePlane{
				"vizier-metadata": {
					phase:      v1.PodRunning,
					plane:      "control",
					conditions: healthyConditions,
				},
				"vizier-certmgr": {
					phase: v1.PodSucceeded,
					plane: "",
				},
			},
			expectedReason: "",
		},
		{
			name:                "healthy even if no-plane-pod is pending",
			expectedVizierPhase: v1alpha1.VizierPhaseHealthy,
			podPhases: map[string]phasePlane{
				"vizier-metadata": {
					phase:      v1.PodRunning,
					plane:      "control",
					conditions: healthyConditions,
				},
				"kelvin": {
					phase:      v1.PodRunning,
					plane:      "data",
					conditions: healthyConditions,
				},
				"no-plane-pod": {
					phase: v1.PodPending,
					plane: "",
				},
			},
			expectedReason: "",
		},
		{
			name:                "unhealthy if any control pod is failing",
			expectedVizierPhase: v1alpha1.VizierPhaseUnhealthy,
			podPhases: map[string]phasePlane{
				"vizier-metadata": {
					phase:      v1.PodRunning,
					plane:      "control",
					conditions: healthyConditions,
				},
				"vizier-query-broker": {
					phase: v1.PodFailed,
					plane: "control",
				},
				"kelvin": {
					phase:      v1.PodRunning,
					plane:      "data",
					conditions: healthyConditions,
				},
			},
			expectedReason: status.ControlPlanePodsFailed,
		},
		{
			name:                "unhealthy if any control pod cant be scheduled because of tain",
			expectedVizierPhase: v1alpha1.VizierPhaseUnhealthy,
			podPhases: map[string]phasePlane{
				"vizier-metadata": {
					phase: v1.PodPending,
					plane: "control",
					conditions: []v1.PodCondition{
						{
							Type:    v1.PodScheduled,
							Status:  v1.ConditionFalse,
							Reason:  v1.PodReasonUnschedulable,
							Message: "0/2 nodes are available: 2 node(s) had taint {key1: value1}, that the pod didn't tolerate.",
						},
					},
				},
			},
			expectedReason: status.ControlPlaneFailedToScheduleBecauseOfTaints,
		},
		{
			name:                "unhealthy if any control pod cant be scheduled generic",
			expectedVizierPhase: v1alpha1.VizierPhaseUnhealthy,
			podPhases: map[string]phasePlane{
				"vizier-metadata": {
					phase: v1.PodPending,
					plane: "control",
					conditions: []v1.PodCondition{
						{
							Type:    v1.PodScheduled,
							Status:  v1.ConditionFalse,
							Reason:  v1.PodReasonUnschedulable,
							Message: "generic condition",
						},
					},
				},
			},
			expectedReason: status.ControlPlaneFailedToSchedule,
		},
	}

	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			pods := &concurrentPodMap{unsafeMap: make(map[string]map[string]*podWrapper)}
			for podLabel, p := range test.podPhases {
				labels := make(map[string]string)
				if p.plane != "" {
					labels["plane"] = p.plane
				}

				pods.write(podLabel, podLabel, &podWrapper{pod: &v1.Pod{
					ObjectMeta: metav1.ObjectMeta{
						Labels: labels,
					},
					Status: v1.PodStatus{
						Conditions: p.conditions,
						Phase:      p.phase,
					},
				}})
			}

			state := getControlPlanePodState(pods)
			assert.Equal(t, test.expectedReason, state.Reason)
			assert.Equal(t, test.expectedVizierPhase, v1alpha1.ReasonToPhase(state.Reason))
		})
	}
}

var healthyConditions = []v1.PodCondition{
	{
		Type:   v1.PodReady,
		Status: v1.ConditionTrue,
	},
	{
		Type:   v1.PodScheduled,
		Status: v1.ConditionTrue,
	},
}

var insufficientMemoryPodCondition = v1.PodCondition{
	Type:    v1.PodScheduled,
	Status:  v1.ConditionFalse,
	Reason:  v1.PodReasonUnschedulable,
	Message: "0/2 nodes are available: 2 Insufficient memory.",
}

func TestMonitor_getPEMsSomeInsufficientMemory(t *testing.T) {
	type pem struct {
		name       string
		phase      v1.PodPhase
		conditions []v1.PodCondition
	}
	tests := []struct {
		name                string
		expectedVizierPhase v1alpha1.VizierPhase
		expectedReason      status.VizierReason
		pems                []pem
	}{
		{
			name:                "healthy",
			expectedVizierPhase: v1alpha1.VizierPhaseHealthy,
			pems: []pem{
				{
					name:       "vizier-pem-abcdefg",
					phase:      v1.PodRunning,
					conditions: healthyConditions,
				},
				{
					name:       "vizier-pem-123456",
					phase:      v1.PodRunning,
					conditions: healthyConditions,
				},
			},
			expectedReason: "",
		},
		{
			name:                "no pems",
			expectedVizierPhase: v1alpha1.VizierPhaseUnhealthy,
			expectedReason:      status.PEMsMissing,
		},
		{
			name:                "degraded if some (not all) are insufficient memory",
			expectedVizierPhase: v1alpha1.VizierPhaseDegraded,
			pems: []pem{
				{
					name:       "vizier-pem-abcdefg",
					phase:      v1.PodRunning,
					conditions: healthyConditions,
				},
				{
					name:  "vizier-pem-123456",
					phase: v1.PodPending,
					conditions: []v1.PodCondition{
						insufficientMemoryPodCondition,
					},
				},
				{
					name:  "vizier-pem-zyx987",
					phase: v1.PodPending,
					conditions: []v1.PodCondition{
						insufficientMemoryPodCondition,
					},
				},
			},
			expectedReason: status.PEMsSomeInsufficientMemory,
		},
		{
			name:                "unhealthy if all are insufficient memory",
			expectedVizierPhase: v1alpha1.VizierPhaseUnhealthy,
			pems: []pem{
				{
					name:  "vizier-pem-abcdefg",
					phase: v1.PodPending,
					conditions: []v1.PodCondition{
						insufficientMemoryPodCondition,
					},
				},
				{
					name:  "vizier-pem-123456",
					phase: v1.PodPending,
					conditions: []v1.PodCondition{
						insufficientMemoryPodCondition,
					},
				},
			},
			expectedReason: status.PEMsAllInsufficientMemory,
		},
		{
			name:                "pod pending for unrelated reason",
			expectedVizierPhase: v1alpha1.VizierPhaseHealthy,
			pems: []pem{
				{
					name:  "vizier-pem-abcdefg",
					phase: v1.PodPending,
					conditions: []v1.PodCondition{
						{
							Reason:  "FailedScheduling",
							Message: "foo",
						},
					},
				},
			},
			expectedReason: "",
		},
	}

	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			pems := &concurrentPodMap{unsafeMap: make(map[string]map[string]*podWrapper)}
			for _, p := range test.pems {
				pems.write(vizierPemLabel, p.name, &podWrapper{
					pod: &v1.Pod{
						ObjectMeta: metav1.ObjectMeta{Name: p.name},
						Status: v1.PodStatus{
							Phase:      p.phase,
							Conditions: p.conditions,
						},
					},
				})
			}

			state := getPEMResourceLimitsState(pems)
			assert.Equal(t, test.expectedReason, state.Reason)
			assert.Equal(t, test.expectedVizierPhase, v1alpha1.ReasonToPhase(state.Reason))
		})
	}
}

func TestMonitor_getVizierVersionState(t *testing.T) {
	tests := []struct {
		name                string
		latestVersion       string
		currentVersion      string
		expectedReason      status.VizierReason
		expectedVizierPhase v1alpha1.VizierPhase
	}{
		{
			name:                "up-to-date",
			latestVersion:       "0.5.6",
			currentVersion:      "0.5.6",
			expectedReason:      "",
			expectedVizierPhase: v1alpha1.VizierPhaseHealthy,
		},
		{
			name:                "same minor",
			latestVersion:       "0.5.8",
			currentVersion:      "0.5.6",
			expectedReason:      "",
			expectedVizierPhase: v1alpha1.VizierPhaseHealthy,
		},
		{
			name:                "one minor less",
			latestVersion:       "0.5.6",
			currentVersion:      "0.4.6",
			expectedReason:      "",
			expectedVizierPhase: v1alpha1.VizierPhaseHealthy,
		},
		{
			name:                "major not matching",
			latestVersion:       "1.5.6",
			currentVersion:      "0.5.6",
			expectedReason:      status.VizierVersionTooOld,
			expectedVizierPhase: v1alpha1.VizierPhaseUnhealthy,
		},
		{
			name:                "two minor less",
			latestVersion:       "0.5.6",
			currentVersion:      "0.3.6",
			expectedReason:      status.VizierVersionTooOld,
			expectedVizierPhase: v1alpha1.VizierPhaseUnhealthy,
		},
		{
			name:                "two minor less with patch",
			latestVersion:       "0.5.6",
			currentVersion:      "0.3.6-pre-r0.45",
			expectedReason:      status.VizierVersionTooOld,
			expectedVizierPhase: v1alpha1.VizierPhaseUnhealthy,
		},
		{
			name:                "dev version",
			latestVersion:       "0.5.6",
			currentVersion:      "0.0.0-dev+Modified.0000000.19700101000000.0",
			expectedReason:      "",
			expectedVizierPhase: v1alpha1.VizierPhaseHealthy,
		},
		{
			name:                "same minor with patch",
			latestVersion:       "0.5.8",
			currentVersion:      "0.5.6-pre-r0.45",
			expectedReason:      "",
			expectedVizierPhase: v1alpha1.VizierPhaseHealthy,
		},
	}

	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			ctrl := gomock.NewController(t)
			ats := mock_cloudpb.NewMockArtifactTrackerClient(ctrl)

			ats.EXPECT().GetArtifactList(gomock.Any(),
				&cloudpb.GetArtifactListRequest{
					ArtifactName: "vizier",
					ArtifactType: cloudpb.AT_CONTAINER_SET_YAMLS,
					Limit:        1,
				}).
				Return(&cloudpb.ArtifactSet{
					Name: "vizier",
					Artifact: []*cloudpb.Artifact{
						{
							VersionStr: test.latestVersion,
							Timestamp:  &types.Timestamp{Seconds: 10},
						},
					},
				}, nil)

			versionState := getVizierVersionState(ats, &v1alpha1.Vizier{
				Status: v1alpha1.VizierStatus{
					Version: test.currentVersion,
				},
			})

			assert.Equal(t, test.expectedReason, versionState.Reason)
			assert.Equal(t, test.expectedVizierPhase, v1alpha1.ReasonToPhase(versionState.Reason))
		})
	}
}

func TestMonitor_getPEMCrashingState(t *testing.T) {
	terminatedErrorState := v1.ContainerState{
		Terminated: &v1.ContainerStateTerminated{
			Reason: "Error",
		},
	}
	healthyContainerState := v1.ContainerState{Running: &v1.ContainerStateRunning{}}
	crashLoopBackoffState := v1.ContainerState{
		Waiting: &v1.ContainerStateWaiting{
			Reason: "CrashLoopBackOff",
		},
	}

	tests := []struct {
		name                string
		expectedVizierPhase v1alpha1.VizierPhase
		expectedReason      status.VizierReason
		pems                []struct {
			name           string
			phase          v1.PodPhase
			containerState v1.ContainerState
		}
	}{
		{
			name:                "healthy",
			expectedVizierPhase: v1alpha1.VizierPhaseHealthy,
			pems: []struct {
				name           string
				phase          v1.PodPhase
				containerState v1.ContainerState
			}{
				{
					name:           "vizier-pem-abcdefg",
					phase:          v1.PodRunning,
					containerState: healthyContainerState,
				},
				{
					name:           "vizier-pem-123456",
					phase:          v1.PodRunning,
					containerState: healthyContainerState,
				},
			},
			expectedReason: "",
		},
		{
			name:                "all crashing loop backoff",
			expectedVizierPhase: v1alpha1.VizierPhaseUnhealthy,
			pems: []struct {
				name           string
				phase          v1.PodPhase
				containerState v1.ContainerState
			}{
				{
					name:           "vizier-pem-abcdefg",
					phase:          v1.PodRunning,
					containerState: crashLoopBackoffState,
				},
				{
					name:           "vizier-pem-123456",
					phase:          v1.PodRunning,
					containerState: crashLoopBackoffState,
				},
			},
			expectedReason: status.PEMsAllFailing,
		},
		{
			name:                "all terminated with error",
			expectedVizierPhase: v1alpha1.VizierPhaseUnhealthy,
			pems: []struct {
				name           string
				phase          v1.PodPhase
				containerState v1.ContainerState
			}{
				{
					name:           "vizier-pem-abcdefg",
					phase:          v1.PodRunning,
					containerState: terminatedErrorState,
				},
				{
					name:           "vizier-pem-123456",
					phase:          v1.PodRunning,
					containerState: terminatedErrorState,
				},
			},
			expectedReason: status.PEMsAllFailing,
		},
		{
			name:                "degraded if some (not all) are failing",
			expectedVizierPhase: v1alpha1.VizierPhaseDegraded,
			pems: []struct {
				name           string
				phase          v1.PodPhase
				containerState v1.ContainerState
			}{
				{
					name:           "vizier-pem-abcdefg",
					phase:          v1.PodRunning,
					containerState: healthyContainerState,
				},
				{
					name:           "vizier-pem-123456",
					phase:          v1.PodRunning,
					containerState: crashLoopBackoffState,
				},
			},
			expectedReason: status.PEMsHighFailureRate,
		},
		{
			name:                "pending pods are ignored for this checker",
			expectedVizierPhase: v1alpha1.VizierPhaseHealthy,
			pems: []struct {
				name           string
				phase          v1.PodPhase
				containerState v1.ContainerState
			}{
				{
					name:           "vizier-pem-abcdefg",
					phase:          v1.PodPending,
					containerState: healthyContainerState,
				},
				{
					name:           "vizier-pem-123456",
					phase:          v1.PodPending,
					containerState: crashLoopBackoffState,
				},
			},
			expectedReason: "",
		},
		{
			name:                "no pems",
			expectedVizierPhase: v1alpha1.VizierPhaseUnhealthy,
			expectedReason:      status.PEMsMissing,
		},
	}

	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			pems := &concurrentPodMap{unsafeMap: make(map[string]map[string]*podWrapper)}
			for _, p := range test.pems {
				pems.write(vizierPemLabel, p.name, &podWrapper{
					pod: &v1.Pod{
						ObjectMeta: metav1.ObjectMeta{Name: p.name},
						Status: v1.PodStatus{
							Phase: p.phase,
							ContainerStatuses: []v1.ContainerStatus{
								{
									Name:  "pem",
									State: p.containerState,
								},
							},
						},
					},
				})
			}

			state := getPEMCrashingState(pems)
			assert.Equal(t, test.expectedReason, state.Reason)
			assert.Equal(t, test.expectedVizierPhase, v1alpha1.ReasonToPhase(state.Reason))
		})
	}
}

func makePod(name string, phase v1.PodPhase, ownerKind string) *v1.Pod {
	return &v1.Pod{
		TypeMeta: metav1.TypeMeta{
			Kind:       "Pod",
			APIVersion: "v1",
		},
		ObjectMeta: metav1.ObjectMeta{
			Name:      name,
			Namespace: "pl",
			Labels: map[string]string{
				"name": "vizier-metadata",
			},
			OwnerReferences: []metav1.OwnerReference{
				{
					APIVersion: "apps/v1",
					Kind:       ownerKind,
					Name:       "vizier-metadata",
				},
			},
		},
		Status: v1.PodStatus{
			Phase: phase,
		},
		Spec: v1.PodSpec{
			Containers: []v1.Container{
				{
					Name:            "nginx",
					Image:           "nginx",
					ImagePullPolicy: "Always",
				},
			},
		},
	}
}

func TestMonitor_repairVizier_consolidateVizierDeployments(t *testing.T) {
	tests := []struct {
		name  string
		state *vizierState
		pods  []runtime.Object
		// hasEtcdOperator is the state of the metadata backed system before the repair.
		hasEtcdOperator bool
		// repairCallsUpdate is used to check if the vizier deployment should be updated by repairVizier.
		repairCallsUpdate bool
		// forceUpdate is used to force the update of the vizier deployment by setting status.
		forceUpdate bool
	}{
		{
			name:  "UseEtcdOperator - persistent running defaults to persistent",
			state: &vizierState{Reason: status.ControlPlanePodsPending},
			pods: []runtime.Object{
				&appsv1.Deployment{
					ObjectMeta: metav1.ObjectMeta{
						Name:      "vizier-metadata",
						Namespace: "pl",
					},
				},
				&appsv1.StatefulSet{
					ObjectMeta: metav1.ObjectMeta{
						Name:      "vizier-metadata",
						Namespace: "pl",
					},
				},
				makePod("vizier-metadata-0", v1.PodRunning, "StatefulSet"),
				makePod("vizier-metadata-9dk39aj", v1.PodPending, "Deployment"),
			},
			hasEtcdOperator:   true,
			repairCallsUpdate: false,
			forceUpdate:       false,
		},
		{
			name:  "!UseEtcdOperator - persistent running defaults to persistent",
			state: &vizierState{Reason: status.ControlPlanePodsPending},
			pods: []runtime.Object{
				&appsv1.Deployment{
					ObjectMeta: metav1.ObjectMeta{
						Name:      "vizier-metadata",
						Namespace: "pl",
					},
				},
				&appsv1.StatefulSet{
					ObjectMeta: metav1.ObjectMeta{
						Name:      "vizier-metadata",
						Namespace: "pl",
					},
				},
				makePod("vizier-metadata-0", v1.PodRunning, "StatefulSet"),
				makePod("vizier-metadata-9dk39aj", v1.PodRunning, "Deployment"),
			},
			hasEtcdOperator:   false,
			repairCallsUpdate: false,
			forceUpdate:       false,
		},
		{
			name:  "no problems if only stateful",
			state: &vizierState{Reason: status.ControlPlanePodsPending},
			pods: []runtime.Object{
				&appsv1.StatefulSet{
					ObjectMeta: metav1.ObjectMeta{
						Name:      "vizier-metadata",
						Namespace: "pl",
					},
				},
				makePod("vizier-metadata-0", v1.PodPending, "StatefulSet"),
			},
			hasEtcdOperator:   true,
			repairCallsUpdate: false,
			forceUpdate:       false,
		},
		{
			name:  "no problems if only deployment",
			state: &vizierState{Reason: status.ControlPlanePodsPending},
			pods: []runtime.Object{
				&appsv1.Deployment{
					ObjectMeta: metav1.ObjectMeta{
						Name:      "vizier-metadata",
						Namespace: "pl",
					},
				},
				makePod("vizier-metadata-9dk39aj", v1.PodPending, "Deployment"),
			},
			hasEtcdOperator:   true,
			repairCallsUpdate: false,
			forceUpdate:       false,
		},
	}

	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			cs := testclient.NewSimpleClientset(test.pods...)
			get := func(ctx context.Context, namespacedName k8stypes.NamespacedName, obj client.Object, opts ...client.GetOption) error {
				vz := obj.(*v1alpha1.Vizier)
				vz.Spec.UseEtcdOperator = test.hasEtcdOperator
				vz.Status.Checksum = []byte("1234")
				return nil
			}
			callsSpecUpdate := false
			callsStatusUpdate := false
			specUpdate := func(ctx context.Context, obj client.Object, opts ...client.UpdateOption) error {
				callsSpecUpdate = true
				return nil
			}
			statusUpdate := func(ctx context.Context, obj client.Object, opts ...client.SubResourceUpdateOption) error {
				callsStatusUpdate = true
				return nil
			}
			monitor := &VizierMonitor{clientset: cs, vzGet: get, vzSpecUpdate: specUpdate, vzUpdate: statusUpdate, namespace: "pl"}
			err := monitor.repairVizier(test.state)
			assert.Equal(t, test.repairCallsUpdate, callsSpecUpdate || callsStatusUpdate)
			assert.Equal(t, test.forceUpdate, callsStatusUpdate)
			assert.Nil(t, err)
		})
	}
}

func TestMonitor_reconcileStatus_UIDCheck(t *testing.T) {
	t.Run("refuses to overwrite status and quits when UID mismatches", func(t *testing.T) {
		ctx, cancel := context.WithCancel(context.Background())
		defer cancel()

		statusUpdated := false
		get := func(
			ctx context.Context,
			namespacedName k8stypes.NamespacedName,
			obj client.Object,
			opts ...client.GetOption,
		) error {
			vz := obj.(*v1alpha1.Vizier)
			vz.Name = namespacedName.Name
			vz.Namespace = namespacedName.Namespace
			vz.UID = "uid-new"
			vz.Status.VizierPhase = v1alpha1.VizierPhaseNone
			vz.Status.ReconciliationPhase = v1alpha1.ReconciliationPhaseNone
			return nil
		}
		statusUpdate := func(ctx context.Context, obj client.Object, opts ...client.SubResourceUpdateOption) error {
			statusUpdated = true
			return nil
		}

		monitor := &VizierMonitor{
			ctx:            ctx,
			cancel:         cancel,
			namespace:      "pl",
			namespacedName: k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"},
			expectedUID:    "uid-old",
			vzGet:          get,
			vzUpdate:       statusUpdate,
			podStates:      &concurrentPodMap{unsafeMap: make(map[string]map[string]*podWrapper)},
			nodeState:      okState(),
			pvcState:       okState(),
			certState:      okState(),
		}

		monitor.reconcileStatus()

		assert.False(t, statusUpdated)
		assert.ErrorIs(t, ctx.Err(), context.Canceled)
	})

	t.Run("updates status when UID matches", func(t *testing.T) {
		ctx, cancel := context.WithCancel(context.Background())
		defer cancel()

		var updatedPhase v1alpha1.VizierPhase
		statusUpdated := false
		get := func(
			ctx context.Context,
			namespacedName k8stypes.NamespacedName,
			obj client.Object,
			opts ...client.GetOption,
		) error {
			vz := obj.(*v1alpha1.Vizier)
			vz.Name = namespacedName.Name
			vz.Namespace = namespacedName.Namespace
			vz.UID = "uid-current"
			return nil
		}
		statusUpdate := func(ctx context.Context, obj client.Object, opts ...client.SubResourceUpdateOption) error {
			statusUpdated = true
			updatedPhase = obj.(*v1alpha1.Vizier).Status.VizierPhase
			return nil
		}

		monitor := &VizierMonitor{
			ctx:            ctx,
			cancel:         cancel,
			clientset:      testclient.NewSimpleClientset(),
			namespace:      "pl",
			namespacedName: k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"},
			expectedUID:    "uid-current",
			httpClient:     &FakeHTTPClient{responses: map[string]string{}},
			vzGet:          get,
			vzUpdate:       statusUpdate,
			podStates:      &concurrentPodMap{unsafeMap: make(map[string]map[string]*podWrapper)},
			nodeState:      okState(),
			pvcState:       okState(),
			certState:      okState(),
		}

		monitor.reconcileStatus()

		assert.True(t, statusUpdated)
		assert.Equal(t, v1alpha1.VizierPhaseUnhealthy, updatedPhase)
		assert.NoError(t, ctx.Err())
	})

	t.Run("skips status update when monitor already quit", func(t *testing.T) {
		ctx, cancel := context.WithCancel(context.Background())
		getCalled := false
		statusUpdated := false

		monitor := &VizierMonitor{
			ctx:         ctx,
			cancel:      cancel,
			expectedUID: "uid-current",
			vzGet: func(
				ctx context.Context,
				namespacedName k8stypes.NamespacedName,
				obj client.Object,
				opts ...client.GetOption,
			) error {
				getCalled = true
				return nil
			},
			vzUpdate: func(ctx context.Context, obj client.Object, opts ...client.SubResourceUpdateOption) error {
				statusUpdated = true
				return nil
			},
		}

		monitor.Quit()
		monitor.reconcileStatus()

		assert.False(t, getCalled)
		assert.False(t, statusUpdated)
	})
}

func TestMonitor_repairVizier_UIDMismatch(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	specUpdated := false
	statusUpdated := false
	cs := testclient.NewSimpleClientset(&appsv1.StatefulSet{
		ObjectMeta: metav1.ObjectMeta{
			Name:      "pl-etcd",
			Namespace: "pl",
		},
	})

	monitor := &VizierMonitor{
		ctx:         ctx,
		cancel:      cancel,
		clientset:   cs,
		namespace:   "pl",
		expectedUID: "uid-old",
		vzGet: func(
			ctx context.Context,
			namespacedName k8stypes.NamespacedName,
			obj client.Object,
			opts ...client.GetOption,
		) error {
			vz := obj.(*v1alpha1.Vizier)
			vz.UID = "uid-new"
			return nil
		},
		vzSpecUpdate: func(ctx context.Context, obj client.Object, opts ...client.UpdateOption) error {
			specUpdated = true
			return nil
		},
		vzUpdate: func(ctx context.Context, obj client.Object, opts ...client.SubResourceUpdateOption) error {
			statusUpdated = true
			return nil
		},
	}

	err := monitor.repairVizier(&vizierState{Reason: status.MetadataPVCStorageClassUnavailable})
	assert.NoError(t, err)
	assert.False(t, specUpdated)
	assert.False(t, statusUpdated)
	assert.ErrorIs(t, ctx.Err(), context.Canceled)

	// Reset context to verify EtcdPodsCrashing also aborts before deleting pl-etcd when UID mismatches.
	ctx2, cancel2 := context.WithCancel(context.Background())
	defer cancel2()
	monitor.ctx = ctx2
	monitor.cancel = cancel2

	err = monitor.repairVizier(&vizierState{Reason: status.EtcdPodsCrashing})
	assert.NoError(t, err)
	assert.False(t, statusUpdated)
	assert.ErrorIs(t, ctx2.Err(), context.Canceled)
	_, getErr := cs.AppsV1().StatefulSets("pl").Get(context.Background(), "pl-etcd", metav1.GetOptions{})
	assert.NoError(t, getErr)
}

func TestMonitor_NATSStartupGraceAndConsecutiveFailures(t *testing.T) {
	baseTime := time.Date(2026, 12, 22, 12, 0, 0, 0, time.UTC)
	now := baseTime
	tracker := &natsHealthTracker{
		now: func() time.Time { return now },
	}

	failingClient := &FakeHTTPClient{
		responses: map[string]string{
			"http://127-0-0-3.pl.pod.cluster.local:8222": "NATS Failed",
		},
	}
	healthyClient := &FakeHTTPClient{
		responses: map[string]string{
			"http://127-0-0-3.pl.pod.cluster.local:8222": "",
		},
	}

	startTime := metav1.NewTime(baseTime.Add(-30 * time.Second))
	pods := &concurrentPodMap{unsafeMap: make(map[string]map[string]*podWrapper)}
	pods.write(natsLabel, natsPodName, &podWrapper{
		pod: &v1.Pod{
			ObjectMeta: metav1.ObjectMeta{Namespace: "pl"},
			Status: v1.PodStatus{
				PodIP:     "127.0.0.3",
				Phase:     v1.PodRunning,
				StartTime: &startTime,
			},
		},
	})

	// Within 90s startup grace, repeated probe errors stay NATSPodPending and do not count toward threshold.
	for i := 0; i < 4; i++ {
		st := getNATSStateWithTracker(failingClient, pods, tracker)
		assert.Equal(t, status.NATSPodPending, st.Reason)
	}
	assert.Equal(t, 0, tracker.consecutiveFailures)

	// Past startup grace, require natsProbeFailureThreshold (5) consecutive failures before returning NATSPodFailed.
	now = baseTime.Add(2 * time.Minute)
	for i := 0; i < natsProbeFailureThreshold-1; i++ {
		assert.Equal(t, status.NATSPodPending, getNATSStateWithTracker(failingClient, pods, tracker).Reason)
	}

	// A healthy probe resets the consecutive failure counter.
	assert.Equal(t, status.VizierReason(""), getNATSStateWithTracker(healthyClient, pods, tracker).Reason)
	assert.Equal(t, 0, tracker.consecutiveFailures)

	for i := 0; i < natsProbeFailureThreshold-1; i++ {
		assert.Equal(t, status.NATSPodPending, getNATSStateWithTracker(failingClient, pods, tracker).Reason)
	}
	assert.Equal(t, status.NATSPodFailed, getNATSStateWithTracker(failingClient, pods, tracker).Reason)
}

func TestMonitor_repairVizier_TLSCertsExpired_PreservesAllPods(t *testing.T) {
	pemPod := &v1.Pod{
		ObjectMeta: metav1.ObjectMeta{
			Name:      "vizier-pem-abc",
			Namespace: "pl",
			Labels:    map[string]string{"app": "pl-monitoring", "name": vizierPemLabel},
		},
	}
	qbPod := &v1.Pod{
		ObjectMeta: metav1.ObjectMeta{
			Name:      "vizier-query-broker-abc",
			Namespace: "pl",
			Labels:    map[string]string{"app": "pl-monitoring", "name": vizierQueryBrokerLabel},
		},
	}
	natsPod := &v1.Pod{
		ObjectMeta: metav1.ObjectMeta{
			Name:      natsPodName,
			Namespace: "pl",
			Labels:    map[string]string{"app": "pl-monitoring", "name": natsLabel},
		},
	}
	nonVizierPod := &v1.Pod{
		ObjectMeta: metav1.ObjectMeta{
			Name:      "clickhouse-0",
			Namespace: "pl",
			Labels:    map[string]string{"app": "clickhouse"},
		},
	}
	clusterSecrets := &v1.Secret{
		ObjectMeta: metav1.ObjectMeta{
			Name:      clusterSecretsName,
			Namespace: "pl",
		},
		Data: map[string][]byte{
			clusterSecretJWTKey: []byte("existing-jwt-key"),
		},
	}
	cs := testclient.NewSimpleClientset(pemPod, qbPod, natsPod, nonVizierPod, clusterSecrets)

	vz := &v1alpha1.Vizier{
		ObjectMeta: metav1.ObjectMeta{
			Name:      "pixie",
			Namespace: "pl",
			UID:       "uid-1",
		},
		Spec: v1alpha1.VizierSpec{
			Pod: &v1alpha1.PodPolicy{
				Labels:      map[string]string{},
				Annotations: map[string]string{},
			},
		},
	}
	monitor := &VizierMonitor{
		ctx:            context.Background(),
		clientset:      cs,
		namespace:      "pl",
		namespacedName: k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"},
		expectedUID:    "uid-1",
		vzGet: func(ctx context.Context, key k8stypes.NamespacedName, obj client.Object, opts ...client.GetOption) error {
			vz.DeepCopyInto(obj.(*v1alpha1.Vizier))
			return nil
		},
	}

	err := monitor.repairVizier(&vizierState{Reason: status.TLSCertsExpired})
	assert.NoError(t, err)

	remaining, err := cs.CoreV1().Pods("pl").List(context.Background(), metav1.ListOptions{})
	assert.NoError(t, err)
	assert.Len(t, remaining.Items, 4, "rotating TLS certs in place must not delete any pods")

	sec, err := cs.CoreV1().Secrets("pl").Get(context.Background(), clusterSecretsName, metav1.GetOptions{})
	assert.NoError(t, err)
	assert.Equal(t, []byte("existing-jwt-key"), sec.Data[clusterSecretJWTKey])
}

func TestMonitor_repairVizier_TLSCertsExpired_RollsVizierWorkloadsOnly(t *testing.T) {
	sts := &appsv1.StatefulSet{
		ObjectMeta: metav1.ObjectMeta{
			Name:      "pl-nats",
			Namespace: "pl",
			Labels:    map[string]string{operatorAnnotation: "pixie"},
		},
	}
	ccDep := &appsv1.Deployment{
		ObjectMeta: metav1.ObjectMeta{
			Name:      "vizier-cloud-connector",
			Namespace: "pl",
			Labels:    map[string]string{operatorAnnotation: "pixie"},
		},
	}
	opDep := &appsv1.Deployment{
		ObjectMeta: metav1.ObjectMeta{
			Name:      "pixie-operator",
			Namespace: "pl",
			Labels:    map[string]string{"app": "pixie-operator"},
		},
	}
	pemDS := &appsv1.DaemonSet{
		ObjectMeta: metav1.ObjectMeta{
			Name:      "vizier-pem",
			Namespace: "pl",
			Labels:    map[string]string{operatorAnnotation: "pixie"},
		},
	}
	pemPod := &v1.Pod{
		ObjectMeta: metav1.ObjectMeta{
			Name:      "vizier-pem-abc",
			Namespace: "pl",
			Labels:    map[string]string{"app": "pl-monitoring", "name": vizierPemLabel},
		},
	}
	clusterSecrets := &v1.Secret{
		ObjectMeta: metav1.ObjectMeta{
			Name:      clusterSecretsName,
			Namespace: "pl",
		},
		Data: map[string][]byte{
			clusterSecretJWTKey: []byte("existing-jwt-key"),
		},
	}
	cs := testclient.NewSimpleClientset(sts, ccDep, opDep, pemDS, pemPod, clusterSecrets)

	vz := &v1alpha1.Vizier{
		ObjectMeta: metav1.ObjectMeta{
			Name:      "pixie",
			Namespace: "pl",
			UID:       "uid-1",
		},
		Spec: v1alpha1.VizierSpec{
			Pod: &v1alpha1.PodPolicy{
				Labels:      map[string]string{},
				Annotations: map[string]string{},
			},
		},
	}
	deployCalled := false
	monitor := &VizierMonitor{
		ctx:            context.Background(),
		clientset:      cs,
		namespace:      "pl",
		namespacedName: k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"},
		expectedUID:    "uid-1",
		certState:      &vizierState{Reason: status.TLSCertsExpired},
		vzGet: func(ctx context.Context, key k8stypes.NamespacedName, obj client.Object, opts ...client.GetOption) error {
			vz.DeepCopyInto(obj.(*v1alpha1.Vizier))
			return nil
		},
		deployCertsFn: func(ctx context.Context, ns string, vz *v1alpha1.Vizier, c kubernetes.Interface, rc *rest.Config, update bool) error {
			deployCalled = true
			assert.True(t, update)
			return nil
		},
	}

	err := monitor.repairVizier(&vizierState{Reason: status.TLSCertsExpired})
	assert.NoError(t, err)
	assert.True(t, deployCalled)
	assert.True(t, isOk(monitor.certState))

	// Raw pods must NOT be deleted.
	pods, err := cs.CoreV1().Pods("pl").List(context.Background(), metav1.ListOptions{})
	assert.NoError(t, err)
	assert.Len(t, pods.Items, 1)

	// jwt-signing-key must be preserved.
	sec, err := cs.CoreV1().Secrets("pl").Get(context.Background(), clusterSecretsName, metav1.GetOptions{})
	assert.NoError(t, err)
	assert.Equal(t, []byte("existing-jwt-key"), sec.Data[clusterSecretJWTKey])

	// Vizier-owned controllers must receive pixie.px.dev/certs-rotated-at annotation.
	gotSTS, err := cs.AppsV1().StatefulSets("pl").Get(context.Background(), "pl-nats", metav1.GetOptions{})
	assert.NoError(t, err)
	assert.NotEmpty(t, gotSTS.Spec.Template.Annotations["pixie.px.dev/certs-rotated-at"])

	gotCC, err := cs.AppsV1().Deployments("pl").Get(context.Background(), "vizier-cloud-connector", metav1.GetOptions{})
	assert.NoError(t, err)
	assert.NotEmpty(t, gotCC.Spec.Template.Annotations["pixie.px.dev/certs-rotated-at"])

	gotDS, err := cs.AppsV1().DaemonSets("pl").Get(context.Background(), "vizier-pem", metav1.GetOptions{})
	assert.NoError(t, err)
	assert.NotEmpty(t, gotDS.Spec.Template.Annotations["pixie.px.dev/certs-rotated-at"])

	// pixie-operator (no vizier-name label) must NOT be touched.
	gotOp, err := cs.AppsV1().Deployments("pl").Get(context.Background(), "pixie-operator", metav1.GetOptions{})
	assert.NoError(t, err)
	assert.Empty(t, gotOp.Spec.Template.Annotations["pixie.px.dev/certs-rotated-at"])
}

type countingHTTPClient struct {
	calls int
}

func (c *countingHTTPClient) Get(url string) (*http.Response, error) {
	c.calls++
	return &http.Response{
		Status:     "200",
		StatusCode: 200,
		Body:       io.NopCloser(bytes.NewBufferString("")),
	}, nil
}

func TestMonitor_500PodRolloutTriggersOnlySingleDataPlaneFlip(t *testing.T) {
	httpClient := &countingHTTPClient{}
	vz := &v1alpha1.Vizier{
		ObjectMeta: metav1.ObjectMeta{
			Name:      "pixie",
			Namespace: "pl",
			UID:       "uid-1",
		},
	}
	statusUpdates := 0
	m := &VizierMonitor{
		ctx:             context.Background(),
		namespace:       "pl",
		namespacedName:  k8stypes.NamespacedName{Namespace: "pl", Name: "pixie"},
		expectedUID:     "uid-1",
		httpClient:      httpClient,
		podStates:       &concurrentPodMap{unsafeMap: make(map[string]map[string]*podWrapper)},
		nodeState:       okState(),
		pvcState:        okState(),
		certState:       okState(),
		reconcileCh:     make(chan struct{}, 1),
		dataPlaneFlipCh: make(chan struct{}, 1),
		vzGet: func(ctx context.Context, key k8stypes.NamespacedName, obj client.Object, opts ...client.GetOption) error {
			vz.DeepCopyInto(obj.(*v1alpha1.Vizier))
			return nil
		},
		vzUpdate: func(ctx context.Context, obj client.Object, opts ...client.SubResourceUpdateOption) error {
			statusUpdates++
			vz = obj.(*v1alpha1.Vizier).DeepCopy()
			return nil
		},
	}

	flipCount := 0
	drainFlip := func() {
		select {
		case <-m.dataPlaneFlipCh:
			flipCount++
		default:
		}
	}

	// Add 1 Ready vizier-query-broker pod.
	m.onAddPod(&v1.Pod{
		ObjectMeta: metav1.ObjectMeta{
			Name:      "vizier-query-broker-1",
			Namespace: "pl",
			Labels:    map[string]string{"app": "pl-monitoring", "name": vizierQueryBrokerLabel},
		},
		Status: v1.PodStatus{
			Phase:      v1.PodRunning,
			Conditions: []v1.PodCondition{{Type: v1.PodReady, Status: v1.ConditionTrue}},
		},
	})
	drainFlip()

	// Seed 100 PEM pods as Pending first.
	for i := 0; i < 100; i++ {
		m.onAddPod(&v1.Pod{
			ObjectMeta: metav1.ObjectMeta{
				Name:      fmt.Sprintf("vizier-pem-%d", i),
				Namespace: "pl",
				Labels:    map[string]string{"app": "pl-monitoring", "name": vizierPemLabel},
			},
			Status: v1.PodStatus{
				Phase:      v1.PodPending,
				Conditions: []v1.PodCondition{{Type: v1.PodReady, Status: v1.ConditionFalse}},
			},
		})
		drainFlip()
	}

	// Reset flipCount after initial seeding; rollout transitions should emit 0 flips until the 100th PEM becomes Ready.
	flipCount = 0
	for i := 0; i < 100; i++ {
		name := fmt.Sprintf("vizier-pem-%d", i)
		p := &v1.Pod{
			ObjectMeta: metav1.ObjectMeta{
				Name:      name,
				Namespace: "pl",
				Labels:    map[string]string{"app": "pl-monitoring", "name": vizierPemLabel},
			},
			Status: v1.PodStatus{
				Phase:      v1.PodRunning,
				Conditions: []v1.PodCondition{{Type: v1.PodReady, Status: v1.ConditionFalse}},
			},
		}
		m.onUpdatePod(nil, p)
		drainFlip()

		pWithIP := p.DeepCopy()
		pWithIP.Status.PodIP = fmt.Sprintf("10.0.0.%d", i)
		m.onUpdatePod(p, pWithIP)
		drainFlip()

		pReady := pWithIP.DeepCopy()
		pReady.Status.Conditions = []v1.PodCondition{{Type: v1.PodReady, Status: v1.ConditionTrue}}
		m.onUpdatePod(pWithIP, pReady)
		drainFlip()

		if i < 99 {
			assert.Equal(t, 0, flipCount, "must not flip before the 100th PEM is Ready (i=%d)", i)
		}
	}

	assert.Equal(t, 1, flipCount, "expected exactly 1 aggregate flip when the 100th PEM became Ready")
	assert.Empty(t, m.reconcileCh, "pod events must never trigger full reconcileCh")

	// syncDataPlaneConditionOnly must update DataPlaneReady without touching httpClient (:8222 / /statusz).
	m.syncDataPlaneConditionOnly()
	assert.Equal(t, 0, httpClient.calls, "syncDataPlaneConditionOnly must never issue HTTP probes")
	assert.Equal(t, 1, statusUpdates)

	var found *metav1.Condition
	for i := range vz.Status.Conditions {
		if vz.Status.Conditions[i].Type == dataPlaneReadyConditionType {
			found = &vz.Status.Conditions[i]
			break
		}
	}
	assert.NotNil(t, found)
	assert.Equal(t, metav1.ConditionTrue, found.Status)
	assert.Equal(t, "DataPlaneReady", found.Reason)

	// Calling syncDataPlaneConditionOnly again with unchanged condition must be a no-op.
	m.syncDataPlaneConditionOnly()
	assert.Equal(t, 1, statusUpdates)
}

func TestMonitor_DataPlaneReadyCondition(t *testing.T) {
	readyPod := func(name, label string) *podWrapper {
		return &podWrapper{
			pod: &v1.Pod{
				ObjectMeta: metav1.ObjectMeta{Name: name, Namespace: "pl", Labels: map[string]string{"name": label}},
				Status: v1.PodStatus{
					Phase: v1.PodRunning,
					Conditions: []v1.PodCondition{
						{Type: v1.PodReady, Status: v1.ConditionTrue},
					},
				},
			},
		}
	}
	notReadyPod := func(name, label string) *podWrapper {
		return &podWrapper{
			pod: &v1.Pod{
				ObjectMeta: metav1.ObjectMeta{Name: name, Namespace: "pl", Labels: map[string]string{"name": label}},
				Status: v1.PodStatus{
					Phase: v1.PodRunning,
					Conditions: []v1.PodCondition{
						{Type: v1.PodReady, Status: v1.ConditionFalse},
					},
				},
			},
		}
	}

	t.Run("ready independently of cloud connector", func(t *testing.T) {
		pods := &concurrentPodMap{unsafeMap: make(map[string]map[string]*podWrapper)}
		pods.write(vizierPemLabel, "vizier-pem-1", readyPod("vizier-pem-1", vizierPemLabel))
		pods.write(vizierQueryBrokerLabel, "vizier-query-broker-1", readyPod("vizier-query-broker-1", vizierQueryBrokerLabel))

		cond := computeDataPlaneReadyCondition(pods)
		assert.Equal(t, dataPlaneReadyConditionType, cond.Type)
		assert.Equal(t, metav1.ConditionTrue, cond.Status)
		assert.Equal(t, "DataPlaneReady", cond.Reason)
	})

	t.Run("query broker not ready", func(t *testing.T) {
		pods := &concurrentPodMap{unsafeMap: make(map[string]map[string]*podWrapper)}
		pods.write(vizierPemLabel, "vizier-pem-1", readyPod("vizier-pem-1", vizierPemLabel))
		pods.write(vizierQueryBrokerLabel, "vizier-query-broker-1", notReadyPod("vizier-query-broker-1", vizierQueryBrokerLabel))

		cond := computeDataPlaneReadyCondition(pods)
		assert.Equal(t, metav1.ConditionFalse, cond.Status)
		assert.Equal(t, "QueryBrokerNotReady", cond.Reason)
	})

	t.Run("pem not ready", func(t *testing.T) {
		pods := &concurrentPodMap{unsafeMap: make(map[string]map[string]*podWrapper)}
		pods.write(vizierPemLabel, "vizier-pem-1", notReadyPod("vizier-pem-1", vizierPemLabel))
		pods.write(vizierQueryBrokerLabel, "vizier-query-broker-1", readyPod("vizier-query-broker-1", vizierQueryBrokerLabel))

		cond := computeDataPlaneReadyCondition(pods)
		assert.Equal(t, metav1.ConditionFalse, cond.Status)
		assert.Equal(t, "PEMsNotReady", cond.Reason)
	})
}

func TestMonitor_TriggerReconcile_NonBlocking(t *testing.T) {
	m := &VizierMonitor{reconcileCh: make(chan struct{}, 1)}
	m.TriggerReconcile()
	m.TriggerReconcile()
	select {
	case <-m.reconcileCh:
	default:
		t.Fatal("expected reconcileCh to contain a wakeup signal")
	}
}

func TestMonitor_repairVizier_RunningNATSNotDeleted(t *testing.T) {
	runningNATS := &v1.Pod{
		ObjectMeta: metav1.ObjectMeta{
			Name:      natsPodName,
			Namespace: "pl",
			Labels:    map[string]string{"name": natsLabel},
		},
		Status: v1.PodStatus{Phase: v1.PodRunning},
	}
	cs := testclient.NewSimpleClientset(runningNATS)
	deleted := false
	cs.PrependReactor("delete", "pods", func(action k8stesting.Action) (bool, runtime.Object, error) {
		deleted = true
		return false, nil, nil
	})

	pods := &concurrentPodMap{unsafeMap: make(map[string]map[string]*podWrapper)}
	pods.write(natsLabel, natsPodName, &podWrapper{pod: runningNATS})

	m := &VizierMonitor{
		clientset: cs,
		namespace: "pl",
		podStates: pods,
	}
	err := m.repairVizier(&vizierState{Reason: status.NATSPodFailed})
	assert.NoError(t, err)
	assert.False(t, deleted, "Running pl-nats-0 pod must never be deleted by operator over HTTP probe blips")
}

func TestMonitor_getVizierVersionState_DisableAutoUpdateSkipsCloudSkew(t *testing.T) {
	vz := &v1alpha1.Vizier{
		Spec:   v1alpha1.VizierSpec{Version: "0.14.21+bpf17", DisableAutoUpdate: true},
		Status: v1alpha1.VizierStatus{Version: "0.14.21+bpf17"},
	}
	// When DisableAutoUpdate is true, version-skew degradation short-circuits cleanly to okState().
	st := getVizierVersionState(nil, vz)
	if assert.NotNil(t, st) {
		assert.Equal(t, status.VizierReason(""), st.Reason)
	}
}
