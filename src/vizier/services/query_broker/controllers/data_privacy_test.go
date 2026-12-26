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
	"crypto/ecdsa"
	"crypto/ed25519"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"net"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/spf13/viper"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	"google.golang.org/grpc"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/credentials/insecure"
	"google.golang.org/grpc/metadata"
	"google.golang.org/grpc/status"
	"google.golang.org/grpc/test/bufconn"

	"px.dev/pixie/src/api/proto/vizierpb"
	"px.dev/pixie/src/carnot/carnotpb"
	"px.dev/pixie/src/carnot/planner/distributedpb"
	"px.dev/pixie/src/carnot/planner/dynamic_tracing/ir/logicalpb"
	"px.dev/pixie/src/carnot/planner/plannerpb"
	"px.dev/pixie/src/common/base/statuspb"
	"px.dev/pixie/src/shared/p2filter"
	"px.dev/pixie/src/shared/services/authcontext"
	"px.dev/pixie/src/shared/services/env"
	"px.dev/pixie/src/shared/services/jwtpb"
	pxserver "px.dev/pixie/src/shared/services/server"
	srvutils "px.dev/pixie/src/shared/services/utils"
	"px.dev/pixie/src/vizier/services/metadata/metadatapb"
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

func signUserJWTWithCloudCap(t *testing.T, role jwtpb.DataAccessRole, orgScrub bool, priv ed25519.PrivateKey, clusterID string) string {
	t.Helper()
	claims := srvutils.GenerateJWTForUser("u1", "o1", "alice@example.com", time.Now().Add(time.Hour), "withpixie.ai")
	claims.GetUserClaims().DataAccessRole = role
	claims.GetUserClaims().OrgP2ScrubbingEnabled = orgScrub
	tok, err := srvutils.ProtoToToken(claims)
	require.NoError(t, err)
	capAssertion, err := p2filter.SignCloudCapability(priv, p2filter.CloudCapabilityClaims{
		Sub:       "u1",
		OrgID:     "o1",
		ClusterID: clusterID,
		Role:      role.String(),
		OrgScrub:  orgScrub,
		Exp:       time.Now().Add(5 * time.Minute).Unix(),
	})
	require.NoError(t, err)
	require.NoError(t, tok.Set(p2filter.CloudCapabilityClaimKey, capAssertion))
	signed, err := srvutils.SignToken(tok, testSigningKey)
	require.NoError(t, err)
	return signed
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
	pub, priv, err := ed25519.GenerateKey(rand.Reader)
	require.NoError(t, err)
	const clusterID = "123e4567-e89b-12d3-a456-426655440001"

	tmpDir := t.TempDir()
	saTokFile := filepath.Join(tmpDir, "token")
	require.NoError(t, os.WriteFile(saTokFile, []byte("k8s-bound-sa-jwt"), 0o600))
	pubKeyFile := filepath.Join(tmpDir, "cloud_cap.pub")
	require.NoError(t, os.WriteFile(pubKeyFile, []byte(hex.EncodeToString(pub)), 0o600))

	var gotAuth, gotCapHeader string
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		gotAuth = r.Header.Get("Authorization")
		gotCapHeader = r.Header.Get("X-PX-P2-Capability")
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
		p2filter.WithCallerTokenFile(saTokFile),
		p2filter.WithCloudCapabilityPubKeyFile(pubKeyFile),
		p2filter.WithClusterID(clusterID),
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

	t.Run("everyday JWT scrubs via remote scrubber with SA token and no outbound capability header", func(t *testing.T) {
		rb := makeBatch()
		tok := signUserJWTWithCloudCap(t, jwtpb.DATA_ACCESS_EVERYDAY_DEBUG, true, priv, clusterID)
		d := guard.FilterVizierRowBatch(tok, "http_events", colNames, rb)
		assert.True(t, d.Scrubbed)
		assert.Equal(t, "payments", string(rb.Cols[0].GetStringData().Data[0]))
		assert.Equal(t, "10.244.1.5 [EMAIL]", string(rb.Cols[1].GetStringData().Data[0]))
		assert.Equal(t, "Bearer k8s-bound-sa-jwt", gotAuth)
		assert.Empty(t, gotCapHeader)
	})

	t.Run("forged HS256 sensitive JWT without Cloud Ed25519 px_cloud_cap fails closed", func(t *testing.T) {
		rb := makeBatch()
		forgedHS256 := signUserJWT(t, jwtpb.DATA_ACCESS_SENSITIVE, false)
		d := guard.FilterVizierRowBatch(forgedHS256, "http_events", colNames, rb)
		assert.True(t, d.Scrubbed)
		assert.Equal(t, "10.244.1.5 [EMAIL]", string(rb.Cols[1].GetStringData().Data[0]))

		// Also verify RedactionOptions and IsTracepointDeploymentAllowed fail closed when Cloud pubkey is configured.
		viper.Set("jwt_signing_key", testSigningKey)
		viper.Set("p2_cloud_capability_pubkey", hex.EncodeToString(pub))
		viper.Set("vizier_id", clusterID)
		t.Cleanup(func() {
			viper.Set("jwt_signing_key", "")
			viper.Set("p2_cloud_capability_pubkey", "")
			viper.Set("vizier_id", "")
		})

		assert.False(t, controllers.IsTracepointDeploymentAllowed(&authcontext.AuthContext{AuthToken: forgedHS256}))
		validCloudTok := signUserJWTWithCloudCap(t, jwtpb.DATA_ACCESS_SENSITIVE, false, priv, clusterID)
		assert.True(t, controllers.IsTracepointDeploymentAllowed(&authcontext.AuthContext{AuthToken: validCloudTok}))

		dp, dpErr := controllers.CreateDataPrivacyManager("pl")
		require.NoError(t, dpErr)
		opts, optErr := dp.RedactionOptions(ctxWithJWT(forgedHS256))
		require.NoError(t, optErr)
		require.NotNil(t, opts)
		assert.True(t, opts.UsePxRedactPiiBestEffort)

		opts, optErr = dp.RedactionOptions(ctxWithJWT(validCloudTok))
		require.NoError(t, optErr)
		assert.Nil(t, opts)
	})

	t.Run("sensitive JWT with valid Cloud Ed25519 px_cloud_cap and org toggle off bypasses scrubber", func(t *testing.T) {
		rb := makeBatch()
		tok := signUserJWTWithCloudCap(t, jwtpb.DATA_ACCESS_SENSITIVE, false, priv, clusterID)
		d := guard.FilterVizierRowBatch(tok, "http_events", colNames, rb)
		assert.False(t, d.Scrubbed)
		assert.True(t, d.AuditedSensitiveAccess)
		assert.Contains(t, string(rb.Cols[1].GetStringData().Data[0]), "alice@example.com")
	})

	t.Run("remote scrubber error falls back to built-in PII redaction", func(t *testing.T) {
		errSrv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			http.Error(w, "unavailable", http.StatusInternalServerError)
		}))
		defer errSrv.Close()

		errGuard := p2filter.NewGuard([]byte(testSigningKey), p2filter.WithScrubberURL(errSrv.URL))
		rb := makeBatch()
		d := errGuard.FilterVizierRowBatch("", "http_events", colNames, rb)
		assert.True(t, d.Scrubbed)
		assert.Equal(t, "remote_scrubber_error_builtin_fallback", d.Reason)
		assert.Equal(t, "payments", string(rb.Cols[0].GetStringData().Data[0]))
		assert.Equal(t, "<REDACTED_IPV4> <REDACTED_EMAIL>", string(rb.Cols[1].GetStringData().Data[0]))
	})
}

type fakeMutationPlanner struct{}

func (fakeMutationPlanner) Plan(*plannerpb.QueryRequest) (*distributedpb.LogicalPlannerResult, error) {
	return nil, nil
}

func (fakeMutationPlanner) CompileMutations(*plannerpb.CompileMutationsRequest) (*plannerpb.CompileMutationsResponse, error) {
	return &plannerpb.CompileMutationsResponse{
		Status: &statuspb.Status{ErrCode: statuspb.OK},
		Mutations: []*plannerpb.CompileMutation{
			{
				Mutation: &plannerpb.CompileMutation_Trace{
					Trace: &logicalpb.TracepointDeployment{Name: "process_forest"},
				},
			},
		},
	}, nil
}

func (fakeMutationPlanner) GenerateOTelScript(*plannerpb.GenerateOTelScriptRequest) (*plannerpb.GenerateOTelScriptResponse, error) {
	return nil, nil
}

func (fakeMutationPlanner) Free() {}

type captureMDTPClient struct {
	metadatapb.MetadataTracepointServiceClient
	gotAuth string
}

func (c *captureMDTPClient) RegisterTracepoint(ctx context.Context, _ *metadatapb.RegisterTracepointRequest, _ ...grpc.CallOption) (*metadatapb.RegisterTracepointResponse, error) {
	if md, ok := metadata.FromOutgoingContext(ctx); ok {
		if vals := md.Get("authorization"); len(vals) > 0 {
			c.gotAuth = vals[0]
		}
	}
	return &metadatapb.RegisterTracepointResponse{
		Status: &statuspb.Status{ErrCode: statuspb.OK},
	}, nil
}

func signBoundES256JWT(t *testing.T, priv *ecdsa.PrivateKey, kid, sub, aud string) string {
	t.Helper()
	enc := base64.RawURLEncoding
	hdrBytes, err := json.Marshal(map[string]string{"alg": "ES256", "typ": "JWT", "kid": kid})
	require.NoError(t, err)
	now := time.Now().Unix()
	payBytes, err := json.Marshal(map[string]any{
		"sub": sub,
		"aud": []string{aud},
		"iat": now - 5,
		"exp": now + 600,
	})
	require.NoError(t, err)
	input := enc.EncodeToString(hdrBytes) + "." + enc.EncodeToString(payBytes)
	digest := sha256.Sum256([]byte(input))
	r, s, err := ecdsa.Sign(rand.Reader, priv, digest[:])
	require.NoError(t, err)
	sig := make([]byte, 64)
	r.FillBytes(sig[:32])
	s.FillBytes(sig[32:])
	return input + "." + enc.EncodeToString(sig)
}

func TestBoundSATracepointDeploymentAndMetadataForwarding(t *testing.T) {
	ecKey, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	require.NoError(t, err)

	enc := base64.RawURLEncoding
	xBuf := make([]byte, 32)
	yBuf := make([]byte, 32)
	ecKey.PublicKey.X.FillBytes(xBuf)
	ecKey.PublicKey.Y.FillBytes(yBuf)
	jwksBytes, err := json.Marshal(map[string]any{
		"keys": []map[string]string{{
			"kty": "EC",
			"crv": "P-256",
			"alg": "ES256",
			"use": "sig",
			"kid": "k8s-sa-key",
			"x":   enc.EncodeToString(xBuf),
			"y":   enc.EncodeToString(yBuf),
		}},
	})
	require.NoError(t, err)

	jwksFile := filepath.Join(t.TempDir(), "jwks.json")
	require.NoError(t, os.WriteFile(jwksFile, jwksBytes, 0o600))

	t.Setenv("PL_K8S_JWKS_FILE", jwksFile)
	t.Setenv("PL_K8S_BOUND_SA_AUDIENCE", "px-soc")
	viper.Set("jwt_signing_key", testSigningKey)
	defer viper.Set("jwt_signing_key", "")

	dxTok := signBoundES256JWT(t, ecKey, "k8s-sa-key", "system:serviceaccount:honey:dx-daemon", "px-soc")
	t.Setenv("PL_K8S_BOUND_SA_ALLOWED_SUBJECTS", "")
	assert.False(t, controllers.IsTracepointDeploymentAllowed(&authcontext.AuthContext{AuthToken: dxTok}))

	t.Setenv("PL_K8S_BOUND_SA_ALLOWED_SUBJECTS", "system:serviceaccount:honey:dx-daemon,system:serviceaccount:pl:pl-adaptive-export-service-account")
	aCtx := authcontext.New()
	aCtx.Path = "/px.api.vizierpb.VizierService/ExecuteScript"
	require.NoError(t, aCtx.UseJWTAuth(testSigningKey, dxTok, "vizier"))
	assert.True(t, controllers.IsTracepointDeploymentAllowed(aCtx))

	mdtp := &captureMDTPClient{}
	exec := controllers.NewMutationExecutor(fakeMutationPlanner{}, mdtp, nil, &distributedpb.DistributedState{})
	st, execErr := exec.Execute(authcontext.NewContext(context.Background(), aCtx), &vizierpb.ExecuteScriptRequest{QueryStr: "import px"}, nil)
	require.NoError(t, execErr)
	assert.Nil(t, st)
	require.True(t, strings.HasPrefix(mdtp.gotAuth, "bearer "))

	// Verify the outgoing metadata token is a valid internal HS256 query_broker JWT (not the raw ES256 SA token).
	mdAuthCtx := authcontext.New()
	require.NoError(t, mdAuthCtx.UseJWTAuth(testSigningKey, strings.TrimPrefix(mdtp.gotAuth, "bearer "), "vizier"))
	require.NotNil(t, mdAuthCtx.Claims.GetServiceClaims())
	assert.Equal(t, "query_broker", mdAuthCtx.Claims.GetServiceClaims().GetServiceID())

	// Everyday user JWT must still be denied on Execute() (fresh executor so activeTracepoints is empty).
	everydayTok := signUserJWT(t, jwtpb.DATA_ACCESS_EVERYDAY_DEBUG, true)
	userCtx := authcontext.New()
	require.NoError(t, userCtx.UseJWTAuth(testSigningKey, everydayTok, "withpixie.ai"))
	exec2 := controllers.NewMutationExecutor(fakeMutationPlanner{}, &captureMDTPClient{}, nil, &distributedpb.DistributedState{})
	_, deniedErr := exec2.Execute(authcontext.NewContext(context.Background(), userCtx), &vizierpb.ExecuteScriptRequest{QueryStr: "import px"}, nil)
	require.ErrorIs(t, deniedErr, controllers.ErrTracepointPermissionDenied)
}

type fakeTransferStream struct {
	carnotpb.ResultSinkService_TransferResultChunkServer
	ctx context.Context
}

func (f fakeTransferStream) Context() context.Context {
	return f.ctx
}

func TestBoundSATokenScopeRestriction(t *testing.T) {
	ecKey, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	require.NoError(t, err)

	enc := base64.RawURLEncoding
	xBuf := make([]byte, 32)
	yBuf := make([]byte, 32)
	ecKey.PublicKey.X.FillBytes(xBuf)
	ecKey.PublicKey.Y.FillBytes(yBuf)
	jwksBytes, err := json.Marshal(map[string]any{
		"keys": []map[string]string{{
			"kty": "EC",
			"crv": "P-256",
			"alg": "ES256",
			"use": "sig",
			"kid": "k8s-sa-scope-key",
			"x":   enc.EncodeToString(xBuf),
			"y":   enc.EncodeToString(yBuf),
		}},
	})
	require.NoError(t, err)

	jwksFile := filepath.Join(t.TempDir(), "jwks.json")
	require.NoError(t, os.WriteFile(jwksFile, jwksBytes, 0o600))

	t.Setenv("PL_K8S_JWKS_FILE", jwksFile)
	t.Setenv("PL_K8S_BOUND_SA_AUDIENCE", "px-soc")
	t.Setenv("PL_K8S_BOUND_SA_ALLOWED_SUBJECTS", "system:serviceaccount:honey:dx-daemon")

	dxTok := signBoundES256JWT(t, ecKey, "k8s-sa-scope-key", "system:serviceaccount:honey:dx-daemon", "px-soc")

	for _, allowedPath := range []string{
		"/px.api.vizierpb.VizierService/ExecuteScript",
		"/px.api.vizierpb.VizierService/HealthCheck",
	} {
		aCtx := authcontext.New()
		aCtx.Path = allowedPath
		assert.NoError(t, aCtx.UseJWTAuth(testSigningKey, dxTok, "vizier"), "path %s should allow bound SA token", allowedPath)
	}

	for _, deniedPath := range []string{
		"/px.api.vizierpb.VizierService/GenerateOTelScript",
		"/px.carnotpb.ResultSinkService/TransferResultChunk",
	} {
		aCtx := authcontext.New()
		aCtx.Path = deniedPath
		assert.Error(t, aCtx.UseJWTAuth(testSigningKey, dxTok, "vizier"), "path %s should reject bound SA token", deniedPath)
	}

	emptyPathCtx := authcontext.New()
	assert.Error(t, emptyPathCtx.UseJWTAuth(testSigningKey, dxTok, "vizier"), "empty Path must fail closed")

	prevDisableSSL := viper.GetBool("disable_ssl")
	prevSigningKey := viper.GetString("jwt_signing_key")
	viper.Set("disable_ssl", true)
	viper.Set("jwt_signing_key", testSigningKey)
	t.Cleanup(func() {
		viper.Set("disable_ssl", prevDisableSSL)
		viper.Set("jwt_signing_key", prevSigningKey)
	})

	srv, err := controllers.NewServerWithForwarderAndPlanner(nil, nil, nil, nil, nil, nil, nil, nil, nil)
	require.NoError(t, err)
	defer srv.Close()

	lis := bufconn.Listen(1024 * 1024)
	grpcSrv := pxserver.CreateGRPCServer(env.New("vizier"), &pxserver.GRPCServerOptions{})
	vizierpb.RegisterVizierServiceServer(grpcSrv, srv)
	carnotpb.RegisterResultSinkServiceServer(grpcSrv, srv)
	go func() {
		_ = grpcSrv.Serve(lis)
	}()
	defer grpcSrv.GracefulStop()

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	conn, err := grpc.DialContext(
		ctx,
		"bufnet",
		grpc.WithContextDialer(func(context.Context, string) (net.Conn, error) {
			return lis.Dial()
		}),
		grpc.WithTransportCredentials(insecure.NewCredentials()),
	)
	require.NoError(t, err)
	defer conn.Close()

	outCtx := metadata.AppendToOutgoingContext(ctx, "authorization", "bearer "+dxTok)

	vzClient := vizierpb.NewVizierServiceClient(conn)
	hcStream, err := vzClient.HealthCheck(outCtx, &vizierpb.HealthCheckRequest{})
	require.NoError(t, err)
	hcResp, err := hcStream.Recv()
	require.NoError(t, err)
	require.NotNil(t, hcResp)

	_, err = vzClient.GenerateOTelScript(outCtx, &vizierpb.GenerateOTelScriptRequest{})
	require.Error(t, err)
	assert.Equal(t, codes.Unauthenticated, status.Code(err))

	sinkClient := carnotpb.NewResultSinkServiceClient(conn)
	trStream, err := sinkClient.TransferResultChunk(outCtx)
	if err == nil {
		_, err = trStream.CloseAndRecv()
	}
	require.Error(t, err)
	assert.Equal(t, codes.Unauthenticated, status.Code(err))

	boundAuthCtx := authcontext.New()
	boundAuthCtx.Path = "/px.api.vizierpb.VizierService/ExecuteScript"
	require.NoError(t, boundAuthCtx.UseJWTAuth(testSigningKey, dxTok, "vizier"))
	boundSACtx := authcontext.NewContext(context.Background(), boundAuthCtx)

	_, err = srv.GenerateOTelScript(boundSACtx, &vizierpb.GenerateOTelScriptRequest{})
	require.Error(t, err)
	assert.Equal(t, codes.PermissionDenied, status.Code(err))

	err = srv.TransferResultChunk(fakeTransferStream{ctx: boundSACtx})
	require.Error(t, err)
	assert.Equal(t, codes.PermissionDenied, status.Code(err))
}

func TestDataPrivacyRedactionOptionsJWKSUnavailableFailsClosed(t *testing.T) {
	prevSigningKey := viper.GetString("jwt_signing_key")
	prevScrubberURL := viper.GetString("p2_scrubber_url")
	prevForceScrub := viper.GetBool("p2_scrub_force_on")
	prevDataAccess := viper.GetString("data_access")
	viper.Set("jwt_signing_key", testSigningKey)
	viper.Set("p2_scrubber_url", "")
	viper.Set("p2_scrub_force_on", false)
	viper.Set("data_access", "Full")
	t.Cleanup(func() {
		viper.Set("jwt_signing_key", prevSigningKey)
		viper.Set("p2_scrubber_url", prevScrubberURL)
		viper.Set("p2_scrub_force_on", prevForceScrub)
		viper.Set("data_access", prevDataAccess)
	})

	missingJWKS := filepath.Join(t.TempDir(), "missing-jwks.json")
	t.Setenv("PL_K8S_JWKS_FILE", missingJWKS)
	t.Setenv("PL_K8S_BOUND_SA_AUDIENCE", "px-soc")
	t.Setenv("PL_K8S_BOUND_SA_ALLOWED_SUBJECTS", "system:serviceaccount:honey:dx-daemon")

	ecKey, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	require.NoError(t, err)
	boundTok := signBoundES256JWT(t, ecKey, "k8s-sa-missing-key", "system:serviceaccount:honey:dx-daemon", "px-soc")

	dp, err := controllers.CreateDataPrivacyManager("pl")
	require.NoError(t, err)

	aCtx := authcontext.New()
	aCtx.AuthToken = boundTok
	opts, err := dp.RedactionOptions(authcontext.NewContext(context.Background(), aCtx))
	require.Error(t, err)
	assert.Nil(t, opts)
	assert.Equal(t, codes.Unavailable, status.Code(err))
	assert.Contains(t, err.Error(), "jwks_unavailable")

	// Invalid (non-JWT) tokens still fall back to redacted options with nil error.
	badCtx := authcontext.New()
	badCtx.AuthToken = "not-a-jwt"
	opts, err = dp.RedactionOptions(authcontext.NewContext(context.Background(), badCtx))
	require.NoError(t, err)
	require.NotNil(t, opts)
	assert.True(t, opts.UsePxRedactPiiBestEffort)
}
