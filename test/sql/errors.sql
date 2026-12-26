-- errors: option validation and runtime error paths
\set VERBOSITY terse

-- unknown option rejected by the validator
CREATE SERVER bad1 FOREIGN DATA WRAPPER etcd_fdw OPTIONS (bogus 'x');

-- non-positive timeout rejected
CREATE SERVER bad2 FOREIGN DATA WRAPPER etcd_fdw OPTIONS (connect_timeout_ms '0');

-- malformed numbers and empty lists rejected
CREATE SERVER bad3 FOREIGN DATA WRAPPER etcd_fdw OPTIONS (max_retries 'abc');
CREATE SERVER bad4 FOREIGN DATA WRAPPER etcd_fdw OPTIONS (request_timeout_ms '10s');
CREATE SERVER bad5 FOREIGN DATA WRAPPER etcd_fdw OPTIONS (endpoints ' , ');

-- use_tls refuses plaintext endpoints, also if set in different places
CREATE SERVER bad6 FOREIGN DATA WRAPPER etcd_fdw
  OPTIONS (endpoints 'https://a:2379,http://b:2379', use_tls 'true');
CREATE SERVER mixed FOREIGN DATA WRAPPER etcd_fdw OPTIONS (endpoints 'http://etcd:2379');
ALTER SERVER mixed OPTIONS (ADD use_tls 'true');
ALTER FOREIGN DATA WRAPPER etcd_fdw OPTIONS (ADD use_tls 'true');
CREATE FOREIGN TABLE m_kv (key text COLLATE "C") SERVER mixed OPTIONS (prefix '/x/');
SELECT * FROM m_kv;
ALTER FOREIGN DATA WRAPPER etcd_fdw OPTIONS (DROP use_tls);

-- options naming server-side files need pg_read_server_files
CREATE ROLE regress_etcd_owner;
ALTER SERVER mixed OWNER TO regress_etcd_owner;
SET ROLE regress_etcd_owner;
ALTER SERVER mixed OPTIONS (ADD cafile '/etc/passwd');
ALTER SERVER mixed OPTIONS (ADD certfile '/etc/passwd');
ALTER SERVER mixed OPTIONS (ADD keyfile '/etc/passwd');
RESET ROLE;
GRANT pg_read_server_files TO regress_etcd_owner;
SET ROLE regress_etcd_owner;
ALTER SERVER mixed OPTIONS (ADD cafile '/nonexistent');
RESET ROLE;
DROP FOREIGN TABLE m_kv;
DROP SERVER mixed;
DROP ROLE regress_etcd_owner;

-- unreachable endpoint surfaces a connection error (no retries: fail fast)
CREATE SERVER unreach FOREIGN DATA WRAPPER etcd_fdw
  OPTIONS (endpoints 'http://127.0.0.1:1', connect_timeout_ms '500',
           request_timeout_ms '500', max_retries '0');
CREATE FOREIGN TABLE u_kv (key text COLLATE "C") SERVER unreach OPTIONS (prefix '/x/');
SELECT * FROM u_kv;
DROP FOREIGN TABLE u_kv;
DROP SERVER unreach;

-- a table without a "key" column is not updatable
CREATE FOREIGN TABLE nokey (value text) SERVER etcd OPTIONS (prefix '/test/nokey/');
INSERT INTO nokey VALUES ('x');
DROP FOREIGN TABLE nokey;

\set VERBOSITY default
