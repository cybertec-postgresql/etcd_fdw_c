# Changelog

## Unreleased

Wrong results:

- `LIMIT` was pushed down even with a join or an `ORDER BY` that etcd cannot
  satisfy, `WITH TIES`, or a limit above 2^31.
- An explicit `COLLATE` in a key predicate was ignored by pushdown.
- Parameterized joins returned keys outside the table's prefix, and missed rows
  for `key = <name>` and `bpchar` comparisons.
- `key <= ''` on a whole-keyspace table returned every row.
- `EvalPlanQual` did not recheck pushed-down clauses.
- An empty value was read as `NULL`; it is now an empty string.

Writes:

- `INSERT ... ON CONFLICT DO NOTHING` overwrote existing keys.
- `INSERT ... RETURNING` returned no rows. Rows are no longer batched with
  `RETURNING`, `WITH CHECK OPTION` or row-level insert triggers.
- A batch with duplicate keys, or larger than etcd's request limit, failed.
- `UPDATE` through a table without a `value` or `lease` column erased the value
  or detached the lease; a rename without `mod_revision` was not atomic.
- Keys outside the table's prefix could be written.
- Renaming a key to one that already exists overwrote it; it now fails with
  SQLSTATE `23505`.
- A guarded write or a lease grant/revoke whose reply was lost was repeated. It
  now fails with SQLSTATE `08007`, because its outcome is unknown.

Connections:

- Failover could skip healthy endpoints after a 5xx.
- JWT tokens were not renewed after a change to etcd users or roles.
- Views use the user mapping of the view owner, as in other wrappers.
- Requests can be cancelled; a response over 1GB no longer breaks the connection.
- Options changed on the foreign-data wrapper reach cached connections.
- A bare `host:port` means `https://` if `use_tls` is set, and an endpoint that is
  explicitly not `https://` is refused.
- Setting `cafile`, `certfile` or `keyfile` requires the privileges of
  `pg_read_server_files`. Existing servers keep working, but a role without them
  can no longer alter the options of a server that uses these files.

Other:

- Columns of an unsupported type raise an error (they could crash the server),
  and so does text that is not valid in the database encoding.
- `use_remote_estimate`, `ANALYZE`, `TRUNCATE` and `IMPORT` work with an empty
  prefix, `use_remote_estimate` also with `IN`.
- `IMPORT FOREIGN SCHEMA` honours the server's `prefix` and copes with
  directories that map to the same table name.
- Malformed integer options and empty endpoint lists are rejected.

## 1.3

First public release.

etcd_fdw is a PostgreSQL foreign-data wrapper for etcd v3: it maps an etcd
key/value store to foreign tables you can read and write with plain SQL.

- Reads with key-predicate pushdown -- equality, range, prefix (`LIKE 'p%'`,
  `^@`), `IN`, `ORDER BY key` and `LIMIT` are translated to etcd `Range`
  (range/prefix/order require a `C`/`POSIX` key collation; anything else is
  rechecked locally).
- Parameterized joins: `key = outer.col` runs as one etcd key lookup per outer
  row.
- Writes: `INSERT` (with batching), `UPDATE` (including key rename), `DELETE`,
  `COPY` and `TRUNCATE`, with optimistic concurrency guarded on `mod_revision`.
- `IMPORT FOREIGN SCHEMA` and `ANALYZE`.
- Lease management from SQL: grant, ttl, keepalive, revoke.
- TLS and etcd RBAC authentication, with certificate-expiry monitoring
  functions and a view.
- High availability: multiple endpoints with automatic failover and bounded
  retries.

Supports PostgreSQL 14-18 and etcd 3.4 / 3.5 / 3.6.
