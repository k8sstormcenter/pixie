CREATE TABLE IF NOT EXISTS sample_alerts
(
    seq UInt64,
    hostname String,
    event_time_ns Int64,
    rule_id String,
    message String,
    base_runtime_metadata String,
    runtime_k8s_details String,
    runtime_process_details String,
    cloud_metadata String,
    mitre_tactic String,
    mitre_technique String
)
ENGINE = ReplacingMergeTree
ORDER BY (hostname, event_time_ns, seq)
