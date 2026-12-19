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

package suites

import (
	"fmt"
	"time"

	pb "px.dev/pixie/src/e2e_test/perf_tool/experimentpb"
)

// ExperimentSuite is a group of experiments, represented as a function that returns multiple named experiment specs.
type ExperimentSuite func() map[string]*pb.ExperimentSpec

// ExperimentSuiteRegistry contains all the ExperimentSuite, keyed by name.
var ExperimentSuiteRegistry = map[string]ExperimentSuite{
	"nightly":         nightlyExperimentSuite,
	"http-grid":       httpGridSuite,
	"k8ssandra":       k8ssandraExperimentSuite,
	"clickhouse-exec": clickhouseExecSuite,
	"process-storm":   processStormSuite,
}

func nightlyExperimentSuite() map[string]*pb.ExperimentSpec {
	defaultMetricPeriod := 30 * time.Second
	preDur := 5 * time.Minute
	dur := 5 * time.Minute
	httpNumConns := 100
	exps := map[string]*pb.ExperimentSpec{
		"http-loadtest/100/100":               HTTPLoadTestExperiment(httpNumConns, 100, defaultMetricPeriod, preDur, dur),
		"http-loadtest/100/3000":              HTTPLoadTestExperiment(httpNumConns, 3000, defaultMetricPeriod, preDur, dur),
		"sock-shop":                           SockShopExperiment(defaultMetricPeriod, preDur, dur),
		"online-boutique":                     OnlineBoutiqueExperiment(defaultMetricPeriod, preDur, dur),
		"kafka":                               KafkaExperiment(defaultMetricPeriod, preDur, dur),
		"app-overhead/http-loadtest/100/3000": HTTPLoadApplicationOverheadExperiment(httpNumConns, 3000, defaultMetricPeriod),
	}
	for _, e := range exps {
		addTags(e, "suite/nightly")
	}
	return exps
}

// Added separate experiment suite for k8ssandra because the perf tool does not currently install the cert-manager
// automatically, which is required for px-k8ssandra.
// To run this experiment, we have to spin up a cluster, install the cert-manager, and
// run the perf tool with --use-local-cluster.
// Tags are added to properly display results in the perf dashboard.
// TODO(@benkilimnik): move to nightly once cert-manager is installed automatically or perf tool workflow changes.
func k8ssandraExperimentSuite() map[string]*pb.ExperimentSpec {
	defaultMetricPeriod := 30 * time.Second
	preDur := 5 * time.Minute
	dur := 40 * time.Minute
	exps := map[string]*pb.ExperimentSpec{
		"px-k8ssandra": K8ssandraExperiment(defaultMetricPeriod, preDur, dur),
	}
	for _, e := range exps {
		addTags(e, "suite/k8ssandra")
	}
	return exps
}

// clickhouseExecSuite covers the two sides of Pixie's ClickHouse integration
// under load: the write/export path and the read/query path. Both experiments
// share the same metric shape (process/heap/clickhouse-operator) so results
// can be compared directly.
//
// The ClickHouse operator metrics are scraped via the prometheus recorder
// named "clickhouse-operator" -- point the CLI at the correct cluster with:
//
//	--prom_recorder_override clickhouse-operator=/path/to/kubeconfig:my-ctx
func clickhouseExecSuite() map[string]*pb.ExperimentSpec {
	defaultMetricPeriod := 30 * time.Second
	preDur := 5 * time.Minute
	// preDur := 2 * time.Minute
	dur := 20 * time.Minute
	// dur := 5 * time.Minute
	httpNumConns := 100
	httpTargetRPS := 3000

	// Tight cadence on the export script to apply real pressure.
	exportPeriod := 5 * time.Second
	exportWindow := 30 * time.Second

	clickhouseDSN := "pixie:pixie_password@clickhouse.forensic.austrianopencloudcommunity.org:9000/default"
	clickhouseTable := "http_events"

	exps := map[string]*pb.ExperimentSpec{
		"clickhouse-export": ClickHouseExportExperiment(
			httpNumConns, httpTargetRPS,
			defaultMetricPeriod,
			exportPeriod, exportWindow,
			clickhouseDSN, clickhouseTable,
			preDur, dur,
		),
	}
	for _, e := range exps {
		addTags(e, "suite/clickhouse-exec")
	}
	return exps
}

func httpGridSuite() map[string]*pb.ExperimentSpec {
	defaultMetricPeriod := 30 * time.Second
	preDur := 5 * time.Minute
	dur := 40 * time.Minute

	conns := []int{
		10,
		100,
		250,
		500,
	}
	rps := []int{
		100,
		1000,
		2500,
		5000,
	}
	type param struct {
		numConns  int
		targetRPS int
	}
	combos := make([]*param, 0, len(conns)*len(rps))
	for _, numConns := range conns {
		for _, targetRPS := range rps {
			combos = append(combos, &param{
				numConns:  numConns,
				targetRPS: targetRPS,
			})
		}
	}

	exps := make(map[string]*pb.ExperimentSpec)
	for _, p := range combos {
		name := fmt.Sprintf("http-loadtest/%d/%d", p.numConns, p.targetRPS)
		exps[name] = HTTPLoadTestExperiment(p.numConns, p.targetRPS, defaultMetricPeriod, preDur, dur)
	}

	for _, e := range exps {
		addTags(e, "suite/http-grid")
	}
	return exps
}

func processStormSuite() map[string]*pb.ExperimentSpec {
	defaultMetricPeriod := 30 * time.Second
	preDur := 5 * time.Minute
	dur := 5 * time.Minute
	numWorkers := 16
	httpNumConns := 100
	httpTargetRPS := 1000

	exps := map[string]*pb.ExperimentSpec{
		"process-storm/16w": ProcessStormExperiment(
			numWorkers, httpNumConns, httpTargetRPS, defaultMetricPeriod, preDur, dur,
		),
		"process-storm/soak-50m-withheld5pct": ProcessStormWithheldSoakExperiment(
			numWorkers, 200, 5, httpNumConns, httpTargetRPS, defaultMetricPeriod, preDur, 50*time.Minute,
		),
		"process-storm/storm-5m-1000rps-settle-30m": ProcessStormBurstAndSettleExperiment(
			numWorkers, 1000, httpNumConns, httpTargetRPS, defaultMetricPeriod,
			preDur, 2*time.Minute, 5*time.Minute, 30*time.Minute,
		),
	}
	for _, e := range exps {
		addTags(e, "suite/process-storm")
	}
	return exps
}
