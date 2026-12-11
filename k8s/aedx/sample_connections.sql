CREATE TABLE IF NOT EXISTS sample_connections
(
    time_ DateTime64(9),
    upid String,
    pod String,
    remote_addr String,
    remote_port Int64,
    bytes_sent Int64,
    bytes_recv Int64
)
ENGINE = ReplacingMergeTree
ORDER BY (time_, upid, remote_addr, remote_port)
