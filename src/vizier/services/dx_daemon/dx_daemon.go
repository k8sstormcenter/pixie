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
	"bytes"
	"encoding/json"
	"fmt"
	"net/http"
	"os"
	"time"

	log "github.com/sirupsen/logrus"
)

const (
	defaultExportURL = "http://adaptive-export:8080/rows"
	beatInterval     = 30 * time.Second
)

func beat(client *http.Client, url string, node string) error {
	body, err := json.Marshal([]map[string]string{{"node": node}})
	if err != nil {
		return err
	}
	resp, err := client.Post(url, "application/json", bytes.NewReader(body))
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusNoContent {
		return fmt.Errorf("adaptive export answered %s", resp.Status)
	}
	return nil
}

func main() {
	url := os.Getenv("DX_EXPORT_URL")
	if url == "" {
		url = defaultExportURL
	}
	node := os.Getenv("NODE_NAME")
	client := &http.Client{Timeout: 10 * time.Second}
	log.WithField("url", url).WithField("node", node).Info("Starting dx daemon")
	for {
		if err := beat(client, url, node); err != nil {
			log.WithError(err).Warn("Row not sent")
		}
		time.Sleep(beatInterval)
	}
}
