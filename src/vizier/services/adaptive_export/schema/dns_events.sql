CREATE TABLE IF NOT EXISTS dns_events
(
    time_ DateTime64(9, 'UTC'),
    upid String,
    namespace String,
    pod String,
    remote_addr String,
    remote_port Int64,
    local_addr String,
    local_port Int64,
    trace_role Int64,
    encrypted UInt8,
    req_header String,
    req_body String,
    resp_header String,
    resp_body String,
    latency Int64,
    hostname String,
    event_time DateTime64(9, 'UTC') DEFAULT toDateTime64(time_, 9)
)
ENGINE = ReplacingMergeTree
PARTITION BY toYYYYMM(event_time)
ORDER BY (hostname, event_time, time_, upid, trace_role, remote_port, local_port, latency, req_body)
