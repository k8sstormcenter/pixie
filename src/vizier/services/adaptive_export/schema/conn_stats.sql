CREATE TABLE IF NOT EXISTS conn_stats
(
    time_ DateTime64(9, 'UTC'),
    upid String,
    namespace String,
    pod String,
    remote_addr String,
    remote_port Int64,
    trace_role Int64,
    addr_family Int64,
    protocol Int64,
    ssl UInt8,
    conn_open Int64,
    conn_close Int64,
    conn_active Int64,
    bytes_sent Int64,
    bytes_recv Int64,
    hostname String,
    event_time DateTime64(9, 'UTC') DEFAULT toDateTime64(time_, 9)
)
ENGINE = ReplacingMergeTree
PARTITION BY toYYYYMM(event_time)
ORDER BY (hostname, event_time, time_, upid, remote_addr, remote_port, trace_role)
