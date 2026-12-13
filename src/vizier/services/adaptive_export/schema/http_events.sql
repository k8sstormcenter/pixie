CREATE TABLE IF NOT EXISTS http_events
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
    major_version Int64,
    minor_version Int64,
    content_type Int64,
    req_headers String,
    req_method String,
    req_path String,
    req_body String,
    req_body_size Int64,
    resp_headers String,
    resp_status Int64,
    resp_message String,
    resp_body String,
    resp_body_size Int64,
    latency Int64,
    hostname String,
    event_time DateTime64(9, 'UTC') DEFAULT toDateTime64(time_, 9)
)
ENGINE = ReplacingMergeTree
PARTITION BY toYYYYMM(event_time)
ORDER BY (hostname, event_time, time_, upid, trace_role, remote_port, local_port, latency, req_method, req_path)
