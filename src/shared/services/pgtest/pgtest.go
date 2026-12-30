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

package pgtest

import (
	"bufio"
	"context"
	"fmt"
	"net/netip"
	"os"
	"regexp"
	"time"

	"github.com/golang-migrate/migrate"
	"github.com/golang-migrate/migrate/database/postgres"
	bindata "github.com/golang-migrate/migrate/source/go_bindata"
	"github.com/jmoiron/sqlx"
	"github.com/moby/moby/api/types/container"
	"github.com/moby/moby/api/types/mount"
	"github.com/moby/moby/api/types/network"
	"github.com/moby/moby/client"
	log "github.com/sirupsen/logrus"
	"github.com/spf13/viper"

	"px.dev/pixie/src/shared/services/pg"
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

// SetupTestDB sets up a test database instance and applies migrations.
func SetupTestDB(schemaSource *bindata.AssetSource) (*sqlx.DB, func(), error) {
	var db *sqlx.DB

	cli, err := client.New(client.FromEnv)
	if err != nil {
		return nil, nil, fmt.Errorf("connect to docker failed: %w", err)
	}

	ctx := context.Background()
	const (
		dbName = "testdb"
		image  = "postgres:13.3"
	)
	if err := ensureImage(ctx, cli, image); err != nil {
		_ = cli.Close()
		return nil, nil, fmt.Errorf("failed to prepare postgres image: %w", err)
	}

	exposedPort := network.MustParsePort("5432/tcp")
	swappiness := int64(0)
	created, err := cli.ContainerCreate(ctx, client.ContainerCreateOptions{
		Image: image,
		Config: &container.Config{
			Image:        image,
			Env:          []string{"POSTGRES_PASSWORD=secret", "POSTGRES_DB=" + dbName},
			ExposedPorts: network.PortSet{exposedPort: struct{}{}},
		},
		HostConfig: &container.HostConfig{
			AutoRemove:    true,
			RestartPolicy: container.RestartPolicy{Name: container.RestartPolicyDisabled},
			PortBindings: network.PortMap{
				exposedPort: {{HostIP: netip.IPv4Unspecified()}},
			},
			Mounts: []mount.Mount{
				{
					Target: "/var/lib/postgresql/data",
					Type:   mount.TypeTmpfs,
					TmpfsOptions: &mount.TmpfsOptions{
						SizeBytes: 100 * 1024 * 1024,
					},
				},
			},
			Resources: container.Resources{
				NanoCPUs:         1e9,
				Memory:           512 * 1024 * 1024,
				MemorySwap:       0,
				MemorySwappiness: &swappiness,
			},
		},
	})
	if err != nil {
		_ = cli.Close()
		return nil, nil, fmt.Errorf("failed to create postgres container: %w", err)
	}
	containerID := created.ID

	if _, err := cli.ContainerStart(ctx, containerID, client.ContainerStartOptions{}); err != nil {
		if rmErr := removeContainer(cli, containerID); rmErr != nil {
			log.WithError(rmErr).Error("could not remove docker container")
		}
		_ = cli.Close()
		return nil, nil, fmt.Errorf("failed to start postgres container: %w", err)
	}

	inspect, err := cli.ContainerInspect(ctx, containerID, client.ContainerInspectOptions{})
	if err != nil {
		if rmErr := removeContainer(cli, containerID); rmErr != nil {
			log.WithError(rmErr).Error("could not remove docker container")
		}
		_ = cli.Close()
		return nil, nil, fmt.Errorf("failed to inspect postgres container: %w", err)
	}

	// When running inside a container (e.g. CI), the postgres container is on
	// a different Docker network and we can't reach it via host port mapping.
	// Detect this and connect postgres to our network instead.
	var pgHost, pgPort string
	if inspect.Container.NetworkSettings != nil {
		for _, net := range inspect.Container.NetworkSettings.Networks {
			if net != nil && net.Gateway.IsValid() {
				pgHost = net.Gateway.String()
				break
			}
		}
		if bindings := inspect.Container.NetworkSettings.Ports[exposedPort]; len(bindings) > 0 {
			pgPort = bindings[0].HostPort
		}
	}
	selfID := selfContainerID()
	log.Infof("selfContainerID: %q", selfID)
	if selfID != "" {
		selfContainer, err := cli.ContainerInspect(ctx, selfID, client.ContainerInspectOptions{})
		if err != nil {
			_ = removeContainer(cli, containerID)
			_ = cli.Close()
			return nil, nil, fmt.Errorf("failed to inspect self container %s: %w", selfID, err)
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
					return nil, nil, fmt.Errorf("failed to connect postgres to network %s: %w", netName, err)
				}
				// Re-inspect to get the postgres container's IP on our network.
				updated, err := cli.ContainerInspect(ctx, containerID, client.ContainerInspectOptions{})
				if err != nil {
					_ = removeContainer(cli, containerID)
					_ = cli.Close()
					return nil, nil, fmt.Errorf("failed to re-inspect postgres container: %w", err)
				}
				if updated.Container.NetworkSettings != nil {
					if pgNet, ok := updated.Container.NetworkSettings.Networks[netName]; ok && pgNet != nil && pgNet.IPAddress.IsValid() {
						pgHost = pgNet.IPAddress.String()
						pgPort = "5432"
						log.Infof("pgHost set to %s:%s via network %s", pgHost, pgPort, netName)
					}
				}
				break
			}
		}
	}
	if pgHost == "" {
		pgHost = "localhost"
	}
	viper.Set("postgres_port", pgPort)
	viper.Set("postgres_hostname", pgHost)
	viper.Set("postgres_db", dbName)
	viper.Set("postgres_username", "postgres")
	viper.Set("postgres_password", "secret")

	if err = retryWithTimeout(10*time.Minute, func() error {
		log.Info("trying to connect")
		db = pg.MustCreateDefaultPostgresDB()
		return db.Ping()
	}); err != nil {
		_ = removeContainer(cli, containerID)
		_ = cli.Close()
		return nil, nil, fmt.Errorf("failed to create postgres on docker: %w", err)
	}

	driver, err := postgres.WithInstance(db.DB, &postgres.Config{})
	if err != nil {
		_ = db.Close()
		_ = removeContainer(cli, containerID)
		_ = cli.Close()
		return nil, nil, fmt.Errorf("failed to get postgres driver: %w", err)
	}

	if schemaSource != nil {
		d, err := bindata.WithInstance(schemaSource)
		if err != nil {
			_ = db.Close()
			_ = removeContainer(cli, containerID)
			_ = cli.Close()
			return nil, nil, fmt.Errorf("failed to load schema: %w", err)
		}
		mg, err := migrate.NewWithInstance(
			"go-bindata",
			d, "postgres", driver)
		if err != nil {
			_ = db.Close()
			_ = removeContainer(cli, containerID)
			_ = cli.Close()
			return nil, nil, fmt.Errorf("failed to load migrations: %w", err)
		}

		if err = mg.Up(); err != nil {
			_ = db.Close()
			_ = removeContainer(cli, containerID)
			_ = cli.Close()
			return nil, nil, fmt.Errorf("migrations failed: %w", err)
		}
	}

	return db, func() {
		if db != nil {
			db.Close()
		}

		if err := removeContainer(cli, containerID); err != nil {
			log.WithError(err).Error("could not purge docker resource")
		}
		_ = cli.Close()
	}, nil
}
