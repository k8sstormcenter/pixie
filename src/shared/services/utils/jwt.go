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

package utils

import (
	"errors"
	"strings"
	"time"

	"github.com/lestrrat-go/jwx/jwa"
	"github.com/lestrrat-go/jwx/jwk"
	"github.com/lestrrat-go/jwx/jwt"
	log "github.com/sirupsen/logrus"

	"px.dev/pixie/src/shared/services/jwtpb"
)

// DefaultJWTAcceptableSkew is the clock-skew leeway permitted when validating
// JWT iat/nbf/exp timestamps across multi-node clusters.
const DefaultJWTAcceptableSkew = 60 * time.Second

func init() {
	// Flatten the audience array to a single string value to maintain
	// backward compatibility.
	jwt.Settings(jwt.WithFlattenAudience(true))
}

// ProtoToToken maps protobuf claims to map claims.
func ProtoToToken(pb *jwtpb.JWTClaims) (jwt.Token, error) {
	builder := jwt.NewBuilder()

	// Standard claims.
	builder.
		Audience([]string{pb.Audience}).
		Expiration(time.Unix(pb.ExpiresAt, 0)).
		IssuedAt(time.Unix(pb.IssuedAt, 0)).
		Issuer(pb.Issuer).
		JwtID(pb.JTI).
		NotBefore(time.Unix(pb.NotBefore, 0)).
		Subject(pb.Subject)

	// Custom claims.
	builder.
		Claim("Scopes", strings.Join(pb.Scopes, ","))

	switch m := pb.CustomClaims.(type) {
	case *jwtpb.JWTClaims_UserClaims:
		builder.
			Claim("UserID", m.UserClaims.UserID).
			Claim("OrgID", m.UserClaims.OrgID).
			Claim("Email", m.UserClaims.Email).
			Claim("IsAPIUser", m.UserClaims.IsAPIUser).
			Claim("DataAccessRole", int32(m.UserClaims.DataAccessRole)).
			Claim("OrgP2ScrubbingEnabled", m.UserClaims.OrgP2ScrubbingEnabled)
	case *jwtpb.JWTClaims_ServiceClaims:
		builder.Claim("ServiceID", m.ServiceClaims.ServiceID)
	case *jwtpb.JWTClaims_ClusterClaims:
		builder.Claim("ClusterID", m.ClusterClaims.ClusterID)
	default:
		log.WithField("type", m).Error("Could not find claims type")
	}

	return builder.Build()
}

// TokenToProto tkes a Token and converts it to a protobuf.
func TokenToProto(token jwt.Token) (*jwtpb.JWTClaims, error) {
	p := &jwtpb.JWTClaims{}

	// Standard claims.
	if len(token.Audience()) == 0 {
		return nil, errors.New("JWT has no audience")
	}
	p.Audience = token.Audience()[0]
	p.ExpiresAt = token.Expiration().Unix()
	p.IssuedAt = token.IssuedAt().Unix()
	p.Issuer = token.Issuer()
	p.JTI = token.JwtID()
	p.NotBefore = token.NotBefore().Unix()
	p.Subject = token.Subject()

	// Custom claims.
	p.Scopes = GetScopes(token)
	switch {
	case HasUserClaims(token):
		p.CustomClaims = &jwtpb.JWTClaims_UserClaims{
			UserClaims: &jwtpb.UserJWTClaims{
				UserID:                GetUserID(token),
				OrgID:                 GetOrgID(token),
				Email:                 GetEmail(token),
				IsAPIUser:             GetIsAPIUser(token),
				DataAccessRole:        GetDataAccessRole(token),
				OrgP2ScrubbingEnabled: GetOrgP2ScrubbingEnabled(token),
			},
		}
	case HasServiceClaims(token):
		p.CustomClaims = &jwtpb.JWTClaims_ServiceClaims{
			ServiceClaims: &jwtpb.ServiceJWTClaims{
				ServiceID: GetServiceID(token),
			},
		}
	case HasClusterClaims(token):
		p.CustomClaims = &jwtpb.JWTClaims_ClusterClaims{
			ClusterClaims: &jwtpb.ClusterJWTClaims{
				ClusterID: GetClusterID(token),
			},
		}
	}

	return p, nil
}

// SignToken signs the token using the given signing key.
func SignToken(token jwt.Token, signingKey string) (string, error) {
	key, err := jwk.New([]byte(signingKey))
	if err != nil {
		return "", err
	}
	signed, err := jwt.Sign(token, jwa.HS256, key)
	if err != nil {
		return "", err
	}
	return string(signed), nil
}

// ParseToken parses the claim and validates that it was signed given signing key,
// and has the expected audience.
func ParseToken(tokenString string, signingKey string, audience string) (jwt.Token, error) {
	key, err := jwk.New([]byte(signingKey))
	if err != nil {
		return nil, err
	}
	return jwt.Parse([]byte(tokenString),
		jwt.WithVerify(jwa.HS256, key),
		jwt.WithAudience(audience),
		jwt.WithValidate(true),
		jwt.WithAcceptableSkew(DefaultJWTAcceptableSkew),
	)
}

// SignJWTClaims signs the claim using the given signing key.
func SignJWTClaims(claims *jwtpb.JWTClaims, signingKey string) (string, error) {
	token, err := ProtoToToken(claims)
	if err != nil {
		return "", err
	}
	return SignToken(token, signingKey)
}

// GetScopes fetches the Scopes from the custom claims.
func GetScopes(t jwt.Token) []string {
	claims := t.PrivateClaims()
	scopes, ok := claims["Scopes"]
	if !ok || scopes == nil {
		return []string{}
	}
	switch v := scopes.(type) {
	case string:
		if v == "" {
			return []string{}
		}
		return strings.Split(v, ",")
	case []string:
		return append([]string(nil), v...)
	case []interface{}:
		out := make([]string, 0, len(v))
		for _, item := range v {
			if s, ok := item.(string); ok && s != "" {
				out = append(out, s)
			}
		}
		return out
	default:
		return []string{}
	}
}

// GetUserID fetches the UserID from the custom claims.
func GetUserID(t jwt.Token) string {
	claims := t.PrivateClaims()
	userID, ok := claims["UserID"].(string)
	if !ok {
		return ""
	}
	return userID
}

// GetOrgID fetches the OrgID from the custom claims.
func GetOrgID(t jwt.Token) string {
	claims := t.PrivateClaims()
	orgID, ok := claims["OrgID"].(string)
	if !ok {
		return ""
	}
	return orgID
}

// GetEmail fetches the Email from the custom claims.
func GetEmail(t jwt.Token) string {
	claims := t.PrivateClaims()
	email, ok := claims["Email"].(string)
	if !ok {
		return ""
	}
	return email
}

// GetIsAPIUser fetches the IsAPIUser from the custom claims.
func GetIsAPIUser(t jwt.Token) bool {
	claims := t.PrivateClaims()
	isAPIUser, ok := claims["IsAPIUser"].(bool)
	if !ok {
		return false
	}
	return isAPIUser
}

// GetDataAccessRole fetches the DataAccessRole from the custom claims.
// Defaults to DATA_ACCESS_EVERYDAY_DEBUG (fail-closed) when absent or invalid.
func GetDataAccessRole(t jwt.Token) jwtpb.DataAccessRole {
	claims := t.PrivateClaims()
	raw, ok := claims["DataAccessRole"]
	if !ok || raw == nil {
		return jwtpb.DATA_ACCESS_EVERYDAY_DEBUG
	}
	switch v := raw.(type) {
	case jwtpb.DataAccessRole:
		if v == jwtpb.DATA_ACCESS_SENSITIVE {
			return jwtpb.DATA_ACCESS_SENSITIVE
		}
	case float64:
		if int32(v) == int32(jwtpb.DATA_ACCESS_SENSITIVE) {
			return jwtpb.DATA_ACCESS_SENSITIVE
		}
	case int:
		if int32(v) == int32(jwtpb.DATA_ACCESS_SENSITIVE) {
			return jwtpb.DATA_ACCESS_SENSITIVE
		}
	case int32:
		if v == int32(jwtpb.DATA_ACCESS_SENSITIVE) {
			return jwtpb.DATA_ACCESS_SENSITIVE
		}
	case int64:
		if int32(v) == int32(jwtpb.DATA_ACCESS_SENSITIVE) {
			return jwtpb.DATA_ACCESS_SENSITIVE
		}
	case string:
		if v == "DATA_ACCESS_SENSITIVE" || v == "sensitive_data_access" {
			return jwtpb.DATA_ACCESS_SENSITIVE
		}
	}
	return jwtpb.DATA_ACCESS_EVERYDAY_DEBUG
}

// GetOrgP2ScrubbingEnabled fetches the OrgP2ScrubbingEnabled flag from the custom claims.
// Defaults to false when absent or invalid.
func GetOrgP2ScrubbingEnabled(t jwt.Token) bool {
	claims := t.PrivateClaims()
	raw, ok := claims["OrgP2ScrubbingEnabled"]
	if !ok || raw == nil {
		return false
	}
	enabled, ok := raw.(bool)
	if !ok {
		return false
	}
	return enabled
}

// GetServiceID fetches the ServiceID from the custom claims.
func GetServiceID(t jwt.Token) string {
	claims := t.PrivateClaims()
	serviceID, ok := claims["ServiceID"]
	if !ok {
		return ""
	}
	return serviceID.(string)
}

// GetClusterID fetches the ClusterID from the custom claims.
func GetClusterID(t jwt.Token) string {
	claims := t.PrivateClaims()
	clusterID, ok := claims["ClusterID"]
	if !ok {
		return ""
	}
	return clusterID.(string)
}

// HasUserClaims checks if the custom claims include UserClaims.
func HasUserClaims(t jwt.Token) bool {
	claims := t.PrivateClaims()
	_, ok := claims["UserID"]
	return ok
}

// HasServiceClaims checks if the custom claims include ServiceClaims.
func HasServiceClaims(t jwt.Token) bool {
	claims := t.PrivateClaims()
	_, ok := claims["ServiceID"]
	return ok
}

// HasClusterClaims checks if the custom claims include ClusterClaims.
func HasClusterClaims(t jwt.Token) bool {
	claims := t.PrivateClaims()
	_, ok := claims["ClusterID"]
	return ok
}
