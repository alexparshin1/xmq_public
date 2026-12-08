-- Recreates the diagnostic node row for the profile ~/bench-persist-1.2.2 on thinker11,
-- whose node id is the one in that profile's xmq_node.id (copied from bench-1.2.2).
BEGIN;
CREATE TEMP TABLE t AS SELECT * FROM xmq_node WHERE node_id = '19860b06-f681-4f3d-8f49-45482e5ebec8';
UPDATE t SET node_id = '986acf6f-b610-4fd9-ae1d-3c640ae3994a', name = 'bench-persist';
INSERT INTO xmq_node SELECT * FROM t;
UPDATE xmq_node SET
    host_port = 'thinker11:8883', state = 'Standalone', last_error = NULL,
    redis_uri = 'redis://theater:6379/1', database_uri = 'postgresql://xmq:secret@theater/xmq',
    cluster_enabled = 0, cluster_links = 0,
    persist_enabled = 1, persist_ack_after_store = 0, persist_clean_start = 1,
    persist_max_redis_connections = 2, persist_max_queued_writes = 1000,
    web_listener_port = 18883, web_encrypted = 1,
    limits_send_threads = 0, limits_receive_threads = 0, limits_delivery_threads = 0,
    listeners_json = '{"listener":[{"id":1,"name":"Not Encrypted","bind_ip":"0.0.0.0","port":1883,"threads":4,"protocol":"MQTT","enable":true}],"ssl_keys":{"keyfile":"/home/alexeyp/.local/etc/xmq/certs/node.key","certfile":"/home/alexeyp/.local/etc/xmq/certs/node.crt","verify_depth":"0"}}'
WHERE node_id = '986acf6f-b610-4fd9-ae1d-3c640ae3994a';
COMMIT;
