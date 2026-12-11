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

package main

import (
	"context"
	"net/http"
	"os"
	"time"

	log "github.com/sirupsen/logrus"
)

const (
	defaultExportURL     = "http://adaptive-export:8080/rows"
	defaultAlertsKeyFile = "/etc/dx-alerts/key.pem"
	defaultRulesFile     = "/etc/dx-rules/rules.json"
	defaultTokenFile     = "/etc/aedx-rows/token"
	exportTimeout        = 30 * time.Second
	retryInterval        = 5 * time.Second
)

func setting(name string, fallback string) string {
	value := os.Getenv(name)
	if value == "" {
		value = fallback
	}
	if value == "" {
		log.WithField("name", name).Fatal("Setting is missing")
	}
	return value
}

func main() {
	rules, err := loadRules(setting("DX_RULES_FILE", defaultRulesFile))
	if err != nil {
		log.WithError(err).Fatal("Rules not readable")
	}
	p, err := newDirectPEM(setting("DX_PEM_ADDR", ""), setting("PL_JWT_SIGNING_KEY", ""))
	if err != nil {
		log.WithError(err).Fatal("PEM not set up")
	}
	s, err := newAlertStream(setting("DX_ALERTS_ADDR", ""), setting("DX_ALERTS_KEY_FILE", defaultAlertsKeyFile))
	if err != nil {
		log.WithError(err).Fatal("Alert stream not set up")
	}
	e := &adaptiveExport{
		client:    &http.Client{Timeout: exportTimeout},
		url:       setting("DX_EXPORT_URL", defaultExportURL),
		tokenFile: setting("DX_EXPORT_TOKEN_FILE", defaultTokenFile),
	}
	log.WithField("export", e.url).Info("Starting dx daemon")
	for {
		err := s.run(context.Background(), deliverTo(rules, p, e))
		log.WithError(err).Warn("Alert stream ended")
		time.Sleep(retryInterval)
	}
}
