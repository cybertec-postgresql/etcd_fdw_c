-- correctness: cases where pushdown or the write path must not change results
\set VERBOSITY terse
CREATE FOREIGN TABLE c_kv (key text COLLATE "C", value text)
  SERVER etcd OPTIONS (prefix '/test/corr/', strip_prefix 'true');
CREATE FOREIGN TABLE c_all (key text COLLATE "C", value text, mod_revision bigint, lease bigint)
  SERVER etcd OPTIONS (prefix '/test/corr/', strip_prefix 'true');
CREATE FOREIGN TABLE c_full (key text COLLATE "C", value text)
  SERVER etcd OPTIONS (prefix '/test/corr/');
DELETE FROM c_kv;
INSERT INTO c_kv SELECT chr(96 + g), (10 - g)::text FROM generate_series(1, 7) g;

-- LIMIT is only pushed down if nothing above the scan drops or reorders rows
SELECT key, value FROM c_kv ORDER BY value LIMIT 2;
SELECT count(*) FROM (SELECT * FROM c_kv LIMIT 4294967297) s;
SELECT count(*) FROM (SELECT * FROM c_kv ORDER BY 'x'::text FETCH FIRST 1 ROW WITH TIES) s;
CREATE TEMP TABLE c_probe (k text COLLATE "C", n name, b char(5));
INSERT INTO c_probe VALUES ('f', 'f', 'f'), ('g', 'g', 'g');
ANALYZE c_probe;
SET enable_nestloop = off;
SELECT count(*) FROM (SELECT key FROM c_kv JOIN c_probe ON k = key LIMIT 2) s;
RESET enable_nestloop;

-- parameterized scans: only for bytewise equality, only within the prefix
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SELECT key FROM c_probe JOIN c_kv ON key = n ORDER BY key;
SELECT key FROM c_probe JOIN c_kv ON key::bpchar = b ORDER BY key;
CREATE FOREIGN TABLE c_other (key text COLLATE "C", value text)
  SERVER etcd OPTIONS (prefix '/test/corr_other/');
INSERT INTO c_other VALUES ('/test/corr_other/x', 'not in c_full');
INSERT INTO c_probe VALUES ('/test/corr_other/x'), ('/test/corr/a'), ('');
SELECT c_full.* FROM c_probe JOIN c_full ON key = k;
DELETE FROM c_other;
DROP FOREIGN TABLE c_other;
RESET enable_hashjoin;
RESET enable_mergejoin;

-- the collation of the operator decides, not that of the column
CREATE COLLATION c_ci (provider = icu, locale = 'und-u-ks-level2', deterministic = false);
SELECT key FROM c_kv WHERE key = 'A' COLLATE c_ci;
SELECT key FROM c_kv WHERE key = ANY (ARRAY['A', 'B'] COLLATE c_ci) ORDER BY key;
SELECT count(*) FROM c_kv WHERE key < 'H' COLLATE "en-x-icu";
DROP COLLATION c_ci;

-- empty keys and ranges on a whole-keyspace table
CREATE FOREIGN TABLE c_any (key text COLLATE "C", value text)
  SERVER etcd OPTIONS (prefix '', use_remote_estimate 'true');
SELECT count(*) >= 7 AS ok FROM c_any;
SELECT key FROM c_any WHERE key IN ('', '/test/corr/a');
SELECT count(*) FROM c_any WHERE key = '';
SELECT count(*) FROM c_any WHERE key <= '';
DROP FOREIGN TABLE c_any;

-- INSERT: RETURNING, ON CONFLICT, duplicate keys, large batches, prefix
INSERT INTO c_kv VALUES ('r1', 'x'), ('r2', 'y') RETURNING key, value;
INSERT INTO c_kv VALUES ('r1', 'new'), ('r3', 'z') ON CONFLICT DO NOTHING RETURNING key;
INSERT INTO c_kv VALUES ('r2', 'first'), ('r2', 'last');
SELECT key, value FROM c_kv WHERE key LIKE 'r%' ORDER BY key;
INSERT INTO c_kv SELECT 'big' || g, repeat('x', 100000) FROM generate_series(1, 30) g;
SELECT count(*), sum(length(value)) FROM c_kv WHERE key LIKE 'big%';
DELETE FROM c_kv WHERE key LIKE 'big%';
INSERT INTO c_full VALUES ('/elsewhere', 'x');
UPDATE c_full SET key = '/elsewhere' WHERE key = '/test/corr/a';

-- UPDATE must not touch what the table does not show
CREATE FOREIGN TABLE c_key (key text COLLATE "C")
  SERVER etcd OPTIONS (prefix '/test/corr/', strip_prefix 'true');
CREATE FOREIGN TABLE c_lease (key text COLLATE "C", lease bigint)
  SERVER etcd OPTIONS (prefix '/test/corr/', strip_prefix 'true');
SELECT etcd_fdw_lease_grant('etcd', 60) AS lid \gset
INSERT INTO c_all (key, value, lease) VALUES ('l1', 'v1', :lid);
UPDATE c_kv SET value = 'v2' WHERE key = 'l1';
SELECT value, lease = :lid AS lease_kept FROM c_all WHERE key = 'l1';
UPDATE c_key SET key = 'l2' WHERE key = 'l1';
UPDATE c_key SET key = 'r1' WHERE key = 'l2';
UPDATE c_all SET key = 'r1' WHERE key = 'l2';
SELECT value FROM c_kv WHERE key = 'r1';
SELECT key, value, lease = :lid AS lease_kept FROM c_all WHERE key LIKE 'l_';
UPDATE c_lease SET lease = 0 WHERE key = 'l2';
SELECT value, lease FROM c_all WHERE key = 'l2';
SELECT etcd_fdw_lease_revoke('etcd', :lid);

-- values: empty is not NULL, and text must be valid in the database encoding
INSERT INTO c_kv VALUES ('empty', '');
SELECT value = '' AS is_empty FROM c_kv WHERE key = 'empty';
CREATE FOREIGN TABLE c_bin (key text COLLATE "C", value bytea)
  SERVER etcd OPTIONS (prefix '/test/corr/', strip_prefix 'true');
INSERT INTO c_bin VALUES ('bin', '\x610062');
SELECT value FROM c_bin WHERE key = 'bin';
SELECT value FROM c_kv WHERE key = 'bin';
SELECT key FROM c_kv WHERE key = 'bin';
ANALYZE c_kv;

-- unsupported column types
CREATE FOREIGN TABLE c_badtype (key text COLLATE "C", mod_revision text)
  SERVER etcd OPTIONS (prefix '/test/corr/');
SELECT * FROM c_badtype;
DROP FOREIGN TABLE c_badtype;

-- IMPORT: honours the server's prefix, and similar names do not collide
CREATE SERVER c_srv FOREIGN DATA WRAPPER etcd_fdw
  OPTIONS (endpoints 'http://etcd:2379/', prefix '/test/corr/');
INSERT INTO c_kv VALUES ('imp/a-b/k', 'dash'), ('imp/a_b/k', 'underscore');
CREATE SCHEMA c_imp;
IMPORT FOREIGN SCHEMA "imp/" FROM SERVER c_srv INTO c_imp;
SELECT key, value FROM c_imp.a_b;
SELECT key, value FROM c_imp.a_b_2;
\set VERBOSITY default
SET client_min_messages = warning;
DROP SCHEMA c_imp CASCADE;
DROP SERVER c_srv;

TRUNCATE c_kv;
DROP FOREIGN TABLE c_kv, c_all, c_full, c_key, c_lease, c_bin;
