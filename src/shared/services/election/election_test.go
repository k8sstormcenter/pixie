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

package election

import (
	"context"
	"os"
	"testing"
	"time"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	coordinationv1 "k8s.io/api/coordination/v1"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	testclient "k8s.io/client-go/kubernetes/fake"
)

func int32Ptr(v int32) *int32 {
	return &v
}

func stringPtr(v string) *string {
	return &v
}

func TestCampaign_CancelWhileWaitingReturnsContextErr(t *testing.T) {
	now := metav1.MicroTime{Time: time.Now()}
	fakeClient := testclient.NewSimpleClientset(&coordinationv1.Lease{
		ObjectMeta: metav1.ObjectMeta{
			Name:      "cloud-conn-election",
			Namespace: "pl",
		},
		Spec: coordinationv1.LeaseSpec{
			HolderIdentity:       stringPtr("other-pod"),
			LeaseDurationSeconds: int32Ptr(60),
			AcquireTime:          &now,
			RenewTime:            &now,
		},
	})

	mgr, err := NewK8sLeaderElectionMgr("pl", 500, 1000, "cloud-conn-election")
	require.NoError(t, err)
	mgr.client = fakeClient

	ctx, cancel := context.WithCancel(context.Background())
	go func() {
		time.Sleep(80 * time.Millisecond)
		cancel()
	}()

	err = mgr.Campaign(ctx)
	assert.Equal(t, context.Canceled, err)

	start := time.Now()
	mgr.WaitStopped(5 * time.Second)
	assert.Less(t, time.Since(start), 2*time.Second)
}

func TestWaitStopped_ReleasesLeasePromptlyOnCancel(t *testing.T) {
	fakeClient := testclient.NewSimpleClientset()

	mgr, err := NewK8sLeaderElectionMgr("pl", 500, 1000, "cloud-conn-election")
	require.NoError(t, err)
	mgr.client = fakeClient

	ctx, cancel := context.WithCancel(context.Background())
	require.NoError(t, mgr.Campaign(ctx))

	hostname, err := os.Hostname()
	require.NoError(t, err)

	lease, err := fakeClient.CoordinationV1().Leases("pl").Get(context.Background(), "cloud-conn-election", metav1.GetOptions{})
	require.NoError(t, err)
	require.NotNil(t, lease.Spec.HolderIdentity)
	assert.Equal(t, hostname, *lease.Spec.HolderIdentity)

	start := time.Now()
	cancel()
	mgr.WaitStopped(5 * time.Second)
	elapsed := time.Since(start)
	assert.Less(t, elapsed, 2*time.Second)

	lease, err = fakeClient.CoordinationV1().Leases("pl").Get(context.Background(), "cloud-conn-election", metav1.GetOptions{})
	require.NoError(t, err)
	require.NotNil(t, lease.Spec.HolderIdentity)
	assert.Equal(t, "", *lease.Spec.HolderIdentity)
}
