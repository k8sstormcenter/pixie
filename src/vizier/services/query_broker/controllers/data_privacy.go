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

	"github.com/spf13/pflag"
	"github.com/spf13/viper"

	"px.dev/pixie/src/carnot/planner/distributedpb"
	pixie "px.dev/pixie/src/operator/apis/px.dev/v1alpha1"
	"px.dev/pixie/src/shared/p2filter"
	"px.dev/pixie/src/shared/services/authcontext"
)

const (
	defaultP2AllowedServices  = "dx,adaptive_export,query_broker,cloud_conn"
	defaultP2CallerTokenFile  = "/var/run/secrets/px-soc/token"
	defaultK8sBoundSASubjects = "system:serviceaccount:honey:dx-daemon,system:serviceaccount:pl:pl-adaptive-export-service-account"
)

func init() {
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
		"system:serviceaccount:pl:pl-adaptive-export-service-account",
		"system:serviceaccount:honey:dx-daemon",
	}
	return append(base, p2AllowedK8sSubjects()...)
}

func newConfiguredP2Guard() *p2filter.Guard {
	return p2filter.NewGuardFromConfig(p2filter.Config{
		SigningKey:                []byte(viper.GetString("jwt_signing_key")),
		ForceScrub:                viper.GetBool("p2_scrub_force_on"),
		ScrubberURL:               viper.GetString("p2_scrubber_url"),
		ScrubberCAFile:            viper.GetString("p2_scrubber_ca_file"),
		ScrubberTLSSkipVerify:     viper.GetBool("p2_scrubber_tls_skip_verify"),
		AllowedServices:           p2AllowedServices(),
		CallerTokenFile:           p2CallerTokenFile(),
		CloudCapabilityPubKey:     viper.GetString("p2_cloud_capability_pubkey"),
		CloudCapabilityPubKeyFile: viper.GetString("p2_cloud_capability_pubkey_file"),
		ClusterID:                 viper.GetString("vizier_id"),
		K8sAllowedSubjects:        p2AllowedK8sSubjects(),
		K8sAudience:               os.Getenv("PL_K8S_BOUND_SA_AUDIENCE"),
		K8sJWKSFile:               os.Getenv("PL_K8S_JWKS_FILE"),
	})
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
	guard := newConfiguredP2Guard()
	if !guard.Evaluate(rawJWT).Scrubbed {
		return dp.clusterFloorRedactionOptions(), nil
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
