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
	"fmt"
	"os"
	"strings"
	"sync"

	"github.com/prometheus/client_golang/prometheus"
	"github.com/prometheus/client_golang/prometheus/promauto"
	log "github.com/sirupsen/logrus"
	"github.com/spf13/pflag"
	"github.com/spf13/viper"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/status"

	"px.dev/pixie/src/carnot/planner/distributedpb"
	pixie "px.dev/pixie/src/operator/apis/px.dev/v1alpha1"
	"px.dev/pixie/src/shared/p2filter"
	"px.dev/pixie/src/shared/services/authcontext"
)

const (
	defaultP2AllowedServices  = "dx,adaptive_export,query_broker,cloud_conn"
	defaultP2CallerTokenFile  = "/var/run/secrets/px-soc/token"
	defaultK8sBoundSASubjects = ""
)

var p2AuthFailuresTotal *prometheus.CounterVec

func init() {
	p2AuthFailuresTotal = promauto.NewCounterVec(
		prometheus.CounterOpts{
			Name: "vizier_p2_auth_failures_total",
			Help: "Total number of P2 auth verification failures grouped by reason.",
		},
		[]string{"reason"},
	)
	pflag.String("data_access", "Full", "The data access level for queries. Options are 'Full' or 'Restricted' or 'PIIRestricted")
	pflag.Bool("p2_scrub_force_on", false, "Force P2 PII scrubbing on for all queries regardless of user role or org toggle.")
	pflag.String("p2_scrubber_url", "", "Optional cluster-internal HTTP endpoint for extended P2 payload scrubbing; falls back to built-in P2 redaction when unset.")
	pflag.String("p2_allowed_services", defaultP2AllowedServices, "Comma-separated list of internal service IDs allowed to read unredacted payloads when P2 force-scrub is disabled.")
	pflag.String("p2_caller_token_file", defaultP2CallerTokenFile, "Path to projected K8s ServiceAccount token sent as Bearer auth to the remote P2 scrubber; falls back to forwarding caller JWT when absent or empty.")
	pflag.String("p2_cloud_capability_pubkey", "", "Optional inline PEM/base64/hex Ed25519 public key from Pixie Cloud used to verify px_cloud_cap assertions.")
	pflag.String("p2_cloud_capability_pubkey_file", "", "Optional path to PEM/base64/hex Ed25519 public key file from Pixie Cloud used to verify px_cloud_cap assertions.")
	pflag.String("vizier_id", "", "Optional Vizier cluster ID used to bind px_cloud_cap cluster_id assertions.")
	pflag.String("p2_scrubber_ca_file", "", "Optional PEM root CA certificate file for verifying the HTTPS remote P2 scrubber.")
	pflag.Bool("p2_scrubber_tls_skip_verify", false, "Allow TLS 1.2+ self-signed certificate on remote P2 scrubber when p2_scrubber_ca_file is unset.")

	_ = viper.BindEnv("p2_scrub_force_on", "PL_P2_SCRUB_FORCE_ON")
	_ = viper.BindEnv("p2_scrubber_url", "PL_P2_SCRUBBER_URL")
	_ = viper.BindEnv("p2_allowed_services", "PL_P2_ALLOWED_SERVICES")
	_ = viper.BindEnv("p2_caller_token_file", "PL_P2_CALLER_TOKEN_FILE")
	_ = viper.BindEnv("p2_cloud_capability_pubkey", "PL_CLOUD_CAPABILITY_PUBKEY", "PL_P2_CLOUD_CAPABILITY_PUBKEY")
	_ = viper.BindEnv("p2_cloud_capability_pubkey_file", "PL_CLOUD_CAPABILITY_PUBKEY_FILE", "PL_P2_CLOUD_CAPABILITY_PUBKEY_FILE")
	_ = viper.BindEnv("vizier_id", "PL_VIZIER_ID")
	_ = viper.BindEnv("p2_scrubber_ca_file", "PL_P2_SCRUBBER_CA_FILE")
	_ = viper.BindEnv("p2_scrubber_tls_skip_verify", "PL_P2_SCRUBBER_TLS_SKIP_VERIFY")
}

func p2AllowedServices() []string {
	raw := viper.GetString("p2_allowed_services")
	if strings.TrimSpace(raw) == "" {
		raw = defaultP2AllowedServices
	}
	parts := strings.Split(raw, ",")
	out := make([]string, 0, len(parts))
	for _, p := range parts {
		if id := strings.TrimSpace(p); id != "" {
			out = append(out, id)
		}
	}
	return out
}

func p2CallerTokenFile() string {
	if !viper.IsSet("p2_caller_token_file") {
		return defaultP2CallerTokenFile
	}
	return viper.GetString("p2_caller_token_file")
}

func p2AllowedK8sSubjects() []string {
	raw := strings.TrimSpace(os.Getenv("PL_K8S_BOUND_SA_ALLOWED_SUBJECTS"))
	if raw == "" {
		raw = defaultK8sBoundSASubjects
	}
	parts := strings.Split(raw, ",")
	out := make([]string, 0, len(parts))
	for _, p := range parts {
		if sub := strings.TrimSpace(p); sub != "" {
			out = append(out, sub)
		}
	}
	return out
}

func allowedTracepointMutationSubjects() []string {
	base := []string{
		"adaptive_export",
		"dx",
		"query_broker",
	}
	return append(base, p2AllowedK8sSubjects()...)
}

var (
	cachedP2GuardMu  sync.Mutex
	cachedP2GuardKey string
	cachedP2Guard    *p2filter.Guard
)

func configuredP2GuardConfig() (p2filter.Config, string) {
	signingKey := viper.GetString("jwt_signing_key")
	forceScrub := viper.GetBool("p2_scrub_force_on")
	scrubberURL := viper.GetString("p2_scrubber_url")
	scrubberCAFile := viper.GetString("p2_scrubber_ca_file")
	scrubberTLSSkipVerify := viper.GetBool("p2_scrubber_tls_skip_verify")
	allowedServices := p2AllowedServices()
	callerTokenFile := p2CallerTokenFile()
	cloudPubKey := viper.GetString("p2_cloud_capability_pubkey")
	cloudPubKeyFile := viper.GetString("p2_cloud_capability_pubkey_file")
	clusterID := viper.GetString("vizier_id")
	k8sAllowedSubjects := p2AllowedK8sSubjects()
	k8sAudience := os.Getenv("PL_K8S_BOUND_SA_AUDIENCE")
	k8sJWKSFile := os.Getenv("PL_K8S_JWKS_FILE")

	cfg := p2filter.Config{
		SigningKey:                []byte(signingKey),
		ForceScrub:                forceScrub,
		ScrubberURL:               scrubberURL,
		ScrubberCAFile:            scrubberCAFile,
		ScrubberTLSSkipVerify:     scrubberTLSSkipVerify,
		AllowedServices:           allowedServices,
		CallerTokenFile:           callerTokenFile,
		CloudCapabilityPubKey:     cloudPubKey,
		CloudCapabilityPubKeyFile: cloudPubKeyFile,
		ClusterID:                 clusterID,
		K8sAllowedSubjects:        k8sAllowedSubjects,
		K8sAudience:               k8sAudience,
		K8sJWKSFile:               k8sJWKSFile,
	}
	key := fmt.Sprintf(
		"%s\x00%t\x00%s\x00%s\x00%t\x00%s\x00%s\x00%s\x00%s\x00%s\x00%s\x00%s\x00%s",
		signingKey,
		forceScrub,
		scrubberURL,
		scrubberCAFile,
		scrubberTLSSkipVerify,
		strings.Join(allowedServices, ","),
		callerTokenFile,
		cloudPubKey,
		cloudPubKeyFile,
		clusterID,
		strings.Join(k8sAllowedSubjects, ","),
		k8sAudience,
		k8sJWKSFile,
	)
	return cfg, key
}

func sharedConfiguredP2Guard() *p2filter.Guard {
	cfg, key := configuredP2GuardConfig()
	cachedP2GuardMu.Lock()
	defer cachedP2GuardMu.Unlock()
	if cachedP2Guard == nil || cachedP2GuardKey != key {
		cachedP2Guard = p2filter.NewGuardFromConfig(cfg)
		cachedP2GuardKey = key
	}
	return cachedP2Guard
}

func newConfiguredP2Guard() *p2filter.Guard {
	cfg, _ := configuredP2GuardConfig()
	return p2filter.NewGuardFromConfig(cfg)
}

type vizierCachedDataPrivacy struct {
	dataAccess pixie.DataAccessLevel
}

func (dp *vizierCachedDataPrivacy) clusterFloorRedactionOptions() *distributedpb.RedactionOptions {
	if dp.dataAccess == pixie.DataAccessFull {
		return nil
	}
	return &distributedpb.RedactionOptions{
		UseFullRedaction:         dp.dataAccess == pixie.DataAccessRestricted,
		UsePxRedactPiiBestEffort: dp.dataAccess == pixie.DataAccessPIIRestricted,
	}
}

// RedactionOptions returns the planner RedactionOptions for the query.
// When p2_scrubber_url is configured, this returns the cluster-level Vizier CRD
// data_access floor so raw columns reach query_broker's p2filter.Guard for
// extended P2 scrubbing. When p2_scrubber_url is unset, this falls back to
// Pixie's built-in P2 redaction (UsePxRedactPiiBestEffort) for callers that do
// not present an authorized sensitive-access or allowlisted service JWT.
func (dp *vizierCachedDataPrivacy) RedactionOptions(ctx context.Context) (*distributedpb.RedactionOptions, error) {
	if strings.TrimSpace(viper.GetString("p2_scrubber_url")) != "" {
		return dp.clusterFloorRedactionOptions(), nil
	}

	rawJWT := ""
	if ctx != nil {
		if aCtx, err := authcontext.FromContext(ctx); err == nil && aCtx != nil {
			rawJWT = aCtx.AuthToken
		}
	}
	guard := sharedConfiguredP2Guard()
	decision := guard.Evaluate(rawJWT)
	if !decision.Scrubbed {
		return dp.clusterFloorRedactionOptions(), nil
	}
	switch decision.Reason {
	case "jwks_unavailable":
		p2AuthFailuresTotal.WithLabelValues("jwks_unavailable").Inc()
		log.WithField("reason", decision.Reason).Warn("Kubernetes JWKS unavailable during P2 auth check; failing closed with Unavailable")
		return nil, status.Errorf(codes.Unavailable, "p2filter: unable to verify service token: %s", decision.Reason)
	case "invalid_token":
		p2AuthFailuresTotal.WithLabelValues("invalid_token").Inc()
	}
	return &distributedpb.RedactionOptions{
		UseFullRedaction:         dp.dataAccess == pixie.DataAccessRestricted,
		UsePxRedactPiiBestEffort: true,
	}, nil
}

// CreateDataPrivacyManager creates a privacy manager for the namespace.
func CreateDataPrivacyManager(ns string) (DataPrivacy, error) {
	dataAccessStr := viper.GetString("data_access")
	dataAccess := pixie.DataAccessLevel(dataAccessStr)
	switch dataAccess {
	case pixie.DataAccessFull, pixie.DataAccessRestricted, pixie.DataAccessPIIRestricted:
		return &vizierCachedDataPrivacy{
			dataAccess: dataAccess,
		}, nil
	default:
		return nil, fmt.Errorf("Invalid DataAccess: '%s'", dataAccessStr)
	}
}
