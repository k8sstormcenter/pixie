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

package docker

import (
	"bufio"
	"context"
	"fmt"
	"net/netip"
	"os"
	"regexp"
	"time"

	"github.com/moby/moby/api/types/container"
	"github.com/moby/moby/api/types/mount"
	"github.com/moby/moby/api/types/network"
	"github.com/moby/moby/client"
	"github.com/olivere/elastic/v7"
	log "github.com/sirupsen/logrus"
)

// selfContainerID returns the current Docker container ID by parsing
// /proc/self/mountinfo. Docker bind-mounts /etc/hostname from
// /var/lib/docker/containers/<id>/hostname, exposing the container ID.
// Returns empty string if not running inside a Docker container.
func selfContainerID() string {
	f, err := os.Open("/proc/self/mountinfo")
	if err != nil {
		return ""
	}
	defer f.Close()

	re := regexp.MustCompile(`/containers/([a-f0-9]{64})/hostname`)
	scanner := bufio.NewScanner(f)
	for scanner.Scan() {
		if m := re.FindStringSubmatch(scanner.Text()); m != nil {
			return m[1]
		}
	}
	return ""
}

func ensureImage(ctx context.Context, cli *client.Client, image string) error {
	if _, err := cli.ImageInspect(ctx, image); err == nil {
		return nil
	}
	resp, err := cli.ImagePull(ctx, image, client.ImagePullOptions{})
	if err != nil {
		return fmt.Errorf("failed to pull image %s: %w", image, err)
	}
	defer resp.Close()
	if err := resp.Wait(ctx); err != nil {
		return fmt.Errorf("failed while pulling image %s: %w", image, err)
	}
	return nil
}

func retryWithTimeout(maxWait time.Duration, fn func() error) error {
	deadline := time.Now().Add(maxWait)
	delay := 100 * time.Millisecond
	var lastErr error
	for {
		lastErr = fn()
		if lastErr == nil {
			return nil
		}
		remaining := time.Until(deadline)
		if remaining <= 0 {
			return lastErr
		}
		if delay > remaining {
			delay = remaining
		}
		time.Sleep(delay)
		if delay < 2*time.Second {
			delay *= 2
			if delay > 2*time.Second {
				delay = 2 * time.Second
			}
		}
	}
}

func removeContainer(cli *client.Client, containerID string) error {
	_, err := cli.ContainerRemove(context.Background(), containerID, client.ContainerRemoveOptions{
		Force:         true,
		RemoveVolumes: true,
	})
	return err
}

func connectElastic(esURL string, esUser string, esPass string) (*elastic.Client, error) {
	es, err := elastic.NewClient(elastic.SetURL(esURL),
		elastic.SetBasicAuth(esUser, esPass),
		elastic.SetSniff(false))
	if err != nil {
		return nil, err
	}
	return es, nil
}

// SetupElastic starts up an embedded elastic server on some free ports.
func SetupElastic() (*elastic.Client, func(), error) {
	cleanup := func() {}
	cli, err := client.New(client.FromEnv)
	if err != nil {
		return nil, cleanup, fmt.Errorf("Could not connect to docker: %s", err)
	}

	ctx := context.Background()
	const (
		esPass = "password"
		image  = "elasticsearch:7.6.0"
	)
	if err := ensureImage(ctx, cli, image); err != nil {
		_ = cli.Close()
		return nil, cleanup, err
	}

	exposedPort := network.MustParsePort("9200/tcp")
	swappiness := int64(0)
	created, err := cli.ContainerCreate(ctx, client.ContainerCreateOptions{
		Image: image,
		Config: &container.Config{
			Image: image,
			Env: []string{
				"discovery.type=single-node",
				fmt.Sprintf("ELASTIC_PASSWORD=%s", esPass),
				"xpack.security.http.ssl.enabled=false",
				"xpack.security.transport.ssl.enabled=false",
				"indices.lifecycle.poll_interval=5s",
				"path.data=/opt/elasticsearch/volatile/data",
				"path.logs=/opt/elasticsearch/volatile/logs",
				"ES_JAVA_OPTS=-Xms128m -Xmx128m -server",
				"ES_HEAP_SIZE=128m",
			},
			ExposedPorts: network.PortSet{exposedPort: struct{}{}},
		},
		HostConfig: &container.HostConfig{
			AutoRemove:    true,
			RestartPolicy: container.RestartPolicy{Name: container.RestartPolicyDisabled},
			PortBindings: network.PortMap{
				exposedPort: {{HostIP: netip.IPv4Unspecified()}},
			},
			// Tmpfs is much faster than the default docker mounts.
			Mounts: []mount.Mount{
				{
					Target: "/opt/elasticsearch/volatile/data",
					Type:   mount.TypeTmpfs,
					TmpfsOptions: &mount.TmpfsOptions{
						SizeBytes: 100 * 1024 * 1024,
						Mode:      0o777,
					},
				},
				{
					Target: "/opt/elasticsearch/volatile/logs",
					Type:   mount.TypeTmpfs,
					TmpfsOptions: &mount.TmpfsOptions{
						SizeBytes: 100 * 1024 * 1024,
						Mode:      0o777,
					},
				},
				{
					Target: "/tmp",
					Type:   mount.TypeTmpfs,
					TmpfsOptions: &mount.TmpfsOptions{
						SizeBytes: 100 * 1024 * 1024,
						Mode:      0o777,
					},
				},
			},
			Resources: container.Resources{
				NanoCPUs:         1e9,
				Memory:           1024 * 1024 * 1024,
				MemorySwap:       0,
				MemorySwappiness: &swappiness,
			},
		},
	})
	if err != nil {
		_ = cli.Close()
		return nil, cleanup, err
	}
	containerID := created.ID

	if _, err := cli.ContainerStart(ctx, containerID, client.ContainerStartOptions{}); err != nil {
		if rmErr := removeContainer(cli, containerID); rmErr != nil {
			log.WithError(rmErr).Error("Failed to purge pool")
		}
		_ = cli.Close()
		return nil, cleanup, err
	}

	inspect, err := cli.ContainerInspect(ctx, containerID, client.ContainerInspectOptions{})
	if err != nil {
		if rmErr := removeContainer(cli, containerID); rmErr != nil {
			log.WithError(rmErr).Error("Failed to purge pool")
		}
		_ = cli.Close()
		return nil, cleanup, err
	}

	// When running inside a container (e.g. CI), the ES container is on
	// a different Docker network and we can't reach it via host port mapping.
	// Detect this and connect ES to our network instead.
	var esHost, esPort string
	if inspect.Container.NetworkSettings != nil {
		for _, net := range inspect.Container.NetworkSettings.Networks {
			if net != nil && net.Gateway.IsValid() {
				esHost = net.Gateway.String()
				break
			}
		}
		if bindings := inspect.Container.NetworkSettings.Ports[exposedPort]; len(bindings) > 0 {
			esPort = bindings[0].HostPort
		}
	}
	selfID := selfContainerID()
	log.Infof("selfContainerID: %q", selfID)
	if selfID != "" {
		selfContainer, err := cli.ContainerInspect(ctx, selfID, client.ContainerInspectOptions{})
		if err != nil {
			_ = removeContainer(cli, containerID)
			_ = cli.Close()
			return nil, cleanup, fmt.Errorf("failed to inspect self container %s: %w", selfID, err)
		}
		if selfContainer.Container.NetworkSettings != nil {
			for netName, net := range selfContainer.Container.NetworkSettings.Networks {
				if netName == "host" || net == nil {
					continue
				}
				if _, err := cli.NetworkConnect(ctx, net.NetworkID, client.NetworkConnectOptions{
					Container: containerID,
				}); err != nil {
					_ = removeContainer(cli, containerID)
					_ = cli.Close()
					return nil, cleanup, fmt.Errorf("failed to connect ES to network %s: %w", netName, err)
				}
				// Re-inspect to get the ES container's IP on our network.
				updated, err := cli.ContainerInspect(ctx, containerID, client.ContainerInspectOptions{})
				if err != nil {
					_ = removeContainer(cli, containerID)
					_ = cli.Close()
					return nil, cleanup, fmt.Errorf("failed to re-inspect ES container: %w", err)
				}
				if updated.Container.NetworkSettings != nil {
					if esNet, ok := updated.Container.NetworkSettings.Networks[netName]; ok && esNet != nil && esNet.IPAddress.IsValid() {
						esHost = esNet.IPAddress.String()
						esPort = "9200"
						log.Infof("esHost set to %s:%s via network %s", esHost, esPort, netName)
					}
				}
				break
			}
		}
	}
	if esHost == "" {
		esHost = "localhost"
	}

	var esClient *elastic.Client
	err = retryWithTimeout(10*time.Minute, func() error {
		var err error
		esClient, err = connectElastic(fmt.Sprintf("http://%s:%s",
			esHost, esPort), "elastic", esPass)
		if err != nil {
			log.WithError(err).Errorf("Failed to connect to elasticsearch.")
		}
		return err
	})
	if err != nil {
		if purgeErr := removeContainer(cli, containerID); purgeErr != nil {
			log.WithError(purgeErr).Error("Failed to purge pool")
		}
		_ = cli.Close()
		return nil, cleanup, fmt.Errorf("Cannot start elasticsearch: %s", err)
	}

	log.Info("Successfully connected to elastic.")

	cleanup = func() {
		esClient.Stop()
		if err := removeContainer(cli, containerID); err != nil {
			log.WithError(err).Error("Failed to purge pool")
		}
		_ = cli.Close()
	}

	return esClient, cleanup, nil
}
