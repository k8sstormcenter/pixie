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

package controllers_test

import (
	"context"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"

	"github.com/spf13/viper"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"

	"px.dev/pixie/src/api/proto/vizierpb"
	"px.dev/pixie/src/shared/p2filter"
	"px.dev/pixie/src/shared/services/authcontext"
	"px.dev/pixie/src/shared/services/jwtpb"
	srvutils "px.dev/pixie/src/shared/services/utils"
	"px.dev/pixie/src/vizier/services/query_broker/controllers"
)

const testSigningKey = "test-p2-signing-key-32bytes-long"

func signUserJWT(t *testing.T, role jwtpb.DataAccessRole, orgScrub bool) string {
	t.Helper()
	claims := srvutils.GenerateJWTForUser("u1", "o1", "alice@example.com", time.Now().Add(time.Hour), "withpixie.ai")
	claims.GetUserClaims().DataAccessRole = role
	claims.GetUserClaims().OrgP2ScrubbingEnabled = orgScrub
	tok, err := srvutils.SignJWTClaims(claims, testSigningKey)
	require.NoError(t, err)
	return tok
}

func signServiceJWT(t *testing.T, serviceID string) string {
	t.Helper()
	claims := srvutils.GenerateJWTForService(serviceID, "withpixie.ai")
	claims.ExpiresAt = time.Now().Add(time.Hour).Unix()
	tok, err := srvutils.SignJWTClaims(claims, testSigningKey)
	require.NoError(t, err)
	return tok
}

func ctxWithJWT(tok string) context.Context {
	return authcontext.NewContext(context.Background(), &authcontext.AuthContext{
		AuthToken: tok,
	})
}

func TestDataPrivacy_RedactionModes(t *testing.T) {
	viper.Set("jwt_signing_key", testSigningKey)
	t.Cleanup(func() {
		viper.Set("jwt_signing_key", "")
		viper.Set("data_access", "Full")
		viper.Set("p2_scrub_force_on", false)
		viper.Set("p2_scrubber_url", "")
		viper.Set("p2_allowed_services", "dx,adaptive_export,query_broker,cloud_conn")
	})

	t.Run("remote scrubber configured returns cluster floor only", func(t *testing.T) {
		viper.Set("data_access", "Full")
		viper.Set("p2_scrub_force_on", true)
		viper.Set("p2_scrubber_url", "http://127.0.0.1:9999/p2/scrub")

		dp, err := controllers.CreateDataPrivacyManager("pl")
		require.NoError(t, err)
		opts, err := dp.RedactionOptions(context.Background())
		require.NoError(t, err)
		assert.Nil(t, opts)

		viper.Set("data_access", "Restricted")
		dp, err = controllers.CreateDataPrivacyManager("pl")
		require.NoError(t, err)
		opts, err = dp.RedactionOptions(context.Background())
		require.NoError(t, err)
		require.NotNil(t, opts)
		assert.True(t, opts.UseFullRedaction)
		assert.False(t, opts.UsePxRedactPiiBestEffort)
	})

	t.Run("no remote scrubber falls back to built-in P2 redaction", func(t *testing.T) {
		viper.Set("data_access", "Full")
		viper.Set("p2_scrub_force_on", false)
		viper.Set("p2_scrubber_url", "")

		dp, err := controllers.CreateDataPrivacyManager("pl")
		require.NoError(t, err)

		// Missing JWT -> built-in P2 redaction enabled (fail-closed).
		opts, err := dp.RedactionOptions(context.Background())
		require.NoError(t, err)
		require.NotNil(t, opts)
		assert.False(t, opts.UseFullRedaction)
		assert.True(t, opts.UsePxRedactPiiBestEffort)

		// Everyday debug JWT -> built-in P2 redaction enabled.
		opts, err = dp.RedactionOptions(ctxWithJWT(signUserJWT(t, jwtpb.DATA_ACCESS_EVERYDAY_DEBUG, false)))
		require.NoError(t, err)
		require.NotNil(t, opts)
		assert.True(t, opts.UsePxRedactPiiBestEffort)

		// Sensitive JWT with org toggle ON -> built-in P2 redaction enabled.
		opts, err = dp.RedactionOptions(ctxWithJWT(signUserJWT(t, jwtpb.DATA_ACCESS_SENSITIVE, true)))
		require.NoError(t, err)
		require.NotNil(t, opts)
		assert.True(t, opts.UsePxRedactPiiBestEffort)

		// Sensitive JWT with org toggle OFF -> cluster floor (nil for Full).
		opts, err = dp.RedactionOptions(ctxWithJWT(signUserJWT(t, jwtpb.DATA_ACCESS_SENSITIVE, false)))
		require.NoError(t, err)
		assert.Nil(t, opts)

		// Allowlisted service JWT -> cluster floor (nil for Full).
		opts, err = dp.RedactionOptions(ctxWithJWT(signServiceJWT(t, "adaptive_export")))
		require.NoError(t, err)
		assert.Nil(t, opts)

		// Force-scrub overrides sensitive user and service tokens.
		viper.Set("p2_scrub_force_on", true)
		opts, err = dp.RedactionOptions(ctxWithJWT(signUserJWT(t, jwtpb.DATA_ACCESS_SENSITIVE, false)))
		require.NoError(t, err)
		require.NotNil(t, opts)
		assert.True(t, opts.UsePxRedactPiiBestEffort)
	})

	t.Run("Restricted floor preserved with built-in fallback", func(t *testing.T) {
		viper.Set("data_access", "Restricted")
		viper.Set("p2_scrub_force_on", false)
		viper.Set("p2_scrubber_url", "")

		dp, err := controllers.CreateDataPrivacyManager("pl")
		require.NoError(t, err)
		opts, err := dp.RedactionOptions(context.Background())
		require.NoError(t, err)
		require.NotNil(t, opts)
		assert.True(t, opts.UseFullRedaction)
		assert.True(t, opts.UsePxRedactPiiBestEffort)
	})
}

func TestIsTracepointDeploymentAllowed(t *testing.T) {
	viper.Set("jwt_signing_key", testSigningKey)
	viper.Set("p2_scrub_force_on", false)
	t.Cleanup(func() {
		viper.Set("jwt_signing_key", "")
		viper.Set("p2_scrub_force_on", false)
	})

	assert.False(t, controllers.IsTracepointDeploymentAllowed(nil))
	assert.False(t, controllers.IsTracepointDeploymentAllowed(&authcontext.AuthContext{}))
	assert.False(t, controllers.IsTracepointDeploymentAllowed(&authcontext.AuthContext{
		AuthToken: signUserJWT(t, jwtpb.DATA_ACCESS_EVERYDAY_DEBUG, false),
	}))
	assert.False(t, controllers.IsTracepointDeploymentAllowed(&authcontext.AuthContext{
		AuthToken: signUserJWT(t, jwtpb.DATA_ACCESS_SENSITIVE, true),
	}))
	assert.False(t, controllers.IsTracepointDeploymentAllowed(&authcontext.AuthContext{
		AuthToken: signServiceJWT(t, "rogue_svc"),
	}))
	assert.True(t, controllers.IsTracepointDeploymentAllowed(&authcontext.AuthContext{
		AuthToken: signServiceJWT(t, "adaptive_export"),
	}))
	assert.True(t, controllers.IsTracepointDeploymentAllowed(&authcontext.AuthContext{
		AuthToken: signServiceJWT(t, "query_broker"),
	}))
	assert.True(t, controllers.IsTracepointDeploymentAllowed(&authcontext.AuthContext{
		AuthToken: signUserJWT(t, jwtpb.DATA_ACCESS_SENSITIVE, false),
	}))

	viper.Set("p2_scrub_force_on", true)
	assert.False(t, controllers.IsTracepointDeploymentAllowed(&authcontext.AuthContext{
		AuthToken: signUserJWT(t, jwtpb.DATA_ACCESS_SENSITIVE, false),
	}))
	assert.False(t, controllers.IsTracepointDeploymentAllowed(&authcontext.AuthContext{
		AuthToken: signServiceJWT(t, "adaptive_export"),
	}))
}

func TestP2FilterGuard_RemoteScrubberVizierRowBatch(t *testing.T) {
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		var req struct {
			StringCols map[string][]string `json:"string_cols"`
		}
		require.NoError(t, json.NewDecoder(r.Body).Decode(&req))
		out := make(map[string][]string, len(req.StringCols))
		for k, vals := range req.StringCols {
			scrubbed := make([]string, len(vals))
			for i, v := range vals {
				scrubbed[i] = strings.ReplaceAll(v, "alice@example.com", "[EMAIL]")
			}
			out[k] = scrubbed
		}
		w.Header().Set("Content-Type", "application/json")
		require.NoError(t, json.NewEncoder(w).Encode(map[string]any{
			"scrubbed":       true,
			"reason":         "remote_scrubbed",
			"redacted_spans": 1,
			"string_cols":    out,
		}))
	}))
	defer srv.Close()

	guard := p2filter.NewGuard(
		[]byte(testSigningKey),
		p2filter.WithScrubberURL(srv.URL),
		p2filter.WithAllowedServices("dx", "adaptive_export", "query_broker", "cloud_conn"),
	)

	makeBatch := func() *vizierpb.RowBatchData {
		return &vizierpb.RowBatchData{
			TableID: "t1",
			NumRows: 1,
			Cols: []*vizierpb.Column{
				{ColData: &vizierpb.Column_StringData{StringData: &vizierpb.StringColumn{Data: [][]byte{[]byte("payments")}}}},
				{ColData: &vizierpb.Column_StringData{StringData: &vizierpb.StringColumn{Data: [][]byte{[]byte("10.244.1.5 alice@example.com")}}}},
			},
		}
	}
	colNames := []string{"namespace", "req_headers"}

	t.Run("missing JWT scrubs via remote scrubber", func(t *testing.T) {
		rb := makeBatch()
		d := guard.FilterVizierRowBatch("", "http_events", colNames, rb)
		assert.True(t, d.Scrubbed)
		assert.Equal(t, "payments", string(rb.Cols[0].GetStringData().Data[0]))
		assert.Equal(t, "10.244.1.5 [EMAIL]", string(rb.Cols[1].GetStringData().Data[0]))
	})

	t.Run("sensitive JWT with org toggle off bypasses scrubber", func(t *testing.T) {
		rb := makeBatch()
		d := guard.FilterVizierRowBatch(signUserJWT(t, jwtpb.DATA_ACCESS_SENSITIVE, false), "http_events", colNames, rb)
		assert.False(t, d.Scrubbed)
		assert.True(t, d.AuditedSensitiveAccess)
		assert.Contains(t, string(rb.Cols[1].GetStringData().Data[0]), "alice@example.com")
	})

	t.Run("remote scrubber error fails closed to [REDACTED]", func(t *testing.T) {
		errSrv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			http.Error(w, "unavailable", http.StatusInternalServerError)
		}))
		defer errSrv.Close()

		errGuard := p2filter.NewGuard([]byte(testSigningKey), p2filter.WithScrubberURL(errSrv.URL))
		rb := makeBatch()
		d := errGuard.FilterVizierRowBatch("", "http_events", colNames, rb)
		assert.True(t, d.Scrubbed)
		assert.Equal(t, "remote_scrubber_error_fail_closed", d.Reason)
		assert.Equal(t, "payments", string(rb.Cols[0].GetStringData().Data[0]))
		assert.Equal(t, "[REDACTED]", string(rb.Cols[1].GetStringData().Data[0]))
	})
}
