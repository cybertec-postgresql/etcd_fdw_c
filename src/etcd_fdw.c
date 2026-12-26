/*-------------------------------------------------------------------------
 *
 * etcd_fdw.c
 *	  Foreign-data wrapper for etcd v3 key/value stores.
 *
 * A foreign table maps to an etcd key prefix; rows are
 * (key, value, create_revision, mod_revision, version, lease).  Predicates on
 * the key column are pushed down to etcd Range requests where it is safe to do
 * so (see deparse.c); everything else is rechecked by PostgreSQL.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>

#include "access/htup_details.h"
#include "access/reloptions.h"
#include "access/stratnum.h"
#include "access/table.h"
#include "catalog/pg_operator.h"
#include "catalog/pg_opfamily.h"
#include "catalog/pg_type.h"
#include "executor/executor.h"
#include "fmgr.h"
#include "foreign/fdwapi.h"
#include "foreign/foreign.h"
#include "lib/stringinfo.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/appendinfo.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/paths.h"
#include "optimizer/planmain.h"
#include "optimizer/restrictinfo.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"

#include "compat.h"
#include "deparse.h"
#include "etcd_client.h"
#include "etcd_conn.h"
#include "etcd_fdw.h"
#include "etcd_json.h"
#include "options.h"

PG_MODULE_MAGIC;

void		_PG_init(void);

PG_FUNCTION_INFO_V1(etcd_fdw_handler);
PG_FUNCTION_INFO_V1(etcd_fdw_validator);

/* Per-scan execution state. */
typedef struct EtcdScanState
{
	EtcdFdwOptions *opts;
	EtcdConn   *conn;
	EtcdScanSpec *spec;

	/* column mapping, indexed by (attnum - 1) */
	EtcdColKind *colkind;		/* ETCD_COL_NONE also for unused columns */

	/* materialised result */
	EtcdKV	   *kvs;
	int			count;
	int			next_index;

	/*
	 * Per-fetch memory: every allocation produced while fetching a result set
	 * (the kvs array, decoded keys/values, response bodies) lives here and is
	 * reset before the next fetch.  Without this a parameterized nested-loop
	 * join would accumulate one fetch's worth of memory per outer tuple for
	 * the whole scan.
	 */
	MemoryContext fetch_cx;

	/* parameterized (join) scans: key computed from this expr at run time */
	ExprState  *param_expr;
	ExprContext *econtext;
	bool		fetched;

	int			prefix_len;
} EtcdScanState;

/* ----- helpers ----- */

static void
spec_to_request(EtcdScanSpec *spec, EtcdRangeRequest *req, bool count_only)
{
	MemSet(req, 0, sizeof(*req));
	req->key = spec->start;
	req->key_len = spec->start_len;
	if (!spec->single_key)
	{
		req->range_end = spec->end;
		req->range_end_len = spec->end_len;
	}
	req->count_only = count_only;
	req->sort_order = spec->sort_order;
	req->sort_target = ETCD_TARGET_KEY;
}

/* full etcd key from a user-facing key value */
static char *
full_key(EtcdFdwOptions *opts, const char *userkey, int userlen, int *outlen)
{
	int			prefix_len = opts->strip_prefix ? (int) strlen(opts->prefix) : 0;
	char	   *r = palloc(prefix_len + userlen + 1);

	memcpy(r, opts->prefix, prefix_len);
	memcpy(r + prefix_len, userkey, userlen);
	*outlen = prefix_len + userlen;
	r[*outlen] = '\0';
	return r;
}

/* Does a full etcd key belong to the table? */
static bool
key_in_table(EtcdFdwOptions *opts, const char *key, int keylen)
{
	int			prefix_len = (int) strlen(opts->prefix);

	return keylen >= prefix_len && memcmp(key, opts->prefix, prefix_len) == 0;
}

/*
 * Resolve the role of each column from its name, and make sure that its type is
 * one whose datums we can build and read.  Returns an array indexed by
 * (attnum - 1).
 */
static EtcdColKind *
build_colmap(Relation rel)
{
	TupleDesc	td = RelationGetDescr(rel);
	EtcdColKind *kinds = palloc0(sizeof(EtcdColKind) * td->natts);
	int			i;

	for (i = 0; i < td->natts; i++)
	{
		Form_pg_attribute attr = TupleDescAttr(td, i);
		const char *name = NameStr(attr->attname);
		const char *expected;
		Oid			typid;
		bool		ok;

		if (attr->attisdropped)
			continue;

		if (strcmp(name, "key") == 0)
			kinds[i] = ETCD_COL_KEY;
		else if (strcmp(name, "value") == 0)
			kinds[i] = ETCD_COL_VALUE;
		else if (strcmp(name, "create_revision") == 0)
			kinds[i] = ETCD_COL_CREATE_REVISION;
		else if (strcmp(name, "mod_revision") == 0)
			kinds[i] = ETCD_COL_MOD_REVISION;
		else if (strcmp(name, "version") == 0)
			kinds[i] = ETCD_COL_VERSION;
		else if (strcmp(name, "lease") == 0)
			kinds[i] = ETCD_COL_LEASE;
		else
			continue;

		typid = getBaseType(attr->atttypid);
		if (kinds[i] == ETCD_COL_KEY || kinds[i] == ETCD_COL_VALUE)
		{
			expected = "text, varchar or bytea";
			ok = typid == TEXTOID || typid == VARCHAROID || typid == BYTEAOID ||
				(typid == BPCHAROID && kinds[i] == ETCD_COL_VALUE);
		}
		else
		{
			expected = "bigint";
			ok = typid == INT8OID;
		}
		if (!ok)
			ereport(ERROR,
					(errcode(ERRCODE_FDW_INVALID_DATA_TYPE),
					 errmsg("etcd_fdw: column \"%s\" of foreign table \"%s\" has unsupported type %s",
							name, RelationGetRelationName(rel),
							format_type_be(attr->atttypid)),
					 errhint("Declare the column as %s.", expected)));
	}
	return kinds;
}

/*
 * Convert bytes from etcd to a text or bytea datum.  etcd stores arbitrary
 * bytes, so what goes into a text column must be checked against the database
 * encoding.  If it is not valid, raise an error, or return NULL if "lenient".
 */
static Datum
bytes_to_datum(Form_pg_attribute attr, const char *data, int len,
			   bool lenient, bool *isnull)
{
	*isnull = false;
	if (getBaseType(attr->atttypid) != BYTEAOID &&
		!pg_verifymbstr(data, len, true))
	{
		if (!lenient)
			ereport(ERROR,
					(errcode(ERRCODE_CHARACTER_NOT_IN_REPERTOIRE),
					 errmsg("etcd_fdw: data for column \"%s\" is not valid in encoding \"%s\"",
							NameStr(attr->attname), GetDatabaseEncodingName()),
					 errhint("Declare the column as bytea to read binary data.")));
		*isnull = true;
		return (Datum) 0;
	}
	/* text and bytea have the same representation */
	return PointerGetDatum(cstring_to_text_with_len(data, len));
}

/* Form the column values of one etcd key/value pair. */
static void
kv_to_values(EtcdFdwOptions *opts, TupleDesc td, const EtcdColKind *kinds,
			 const EtcdKV *kv, bool lenient, Datum *values, bool *nulls)
{
	int			i;

	for (i = 0; i < td->natts; i++)
	{
		Form_pg_attribute attr = TupleDescAttr(td, i);

		values[i] = (Datum) 0;
		nulls[i] = false;

		switch (kinds[i])
		{
			case ETCD_COL_KEY:
				{
					int			off = 0;

					if (opts->strip_prefix &&
						key_in_table(opts, kv->key, kv->key_len))
						off = (int) strlen(opts->prefix);
					values[i] = bytes_to_datum(attr, kv->key + off,
											   kv->key_len - off,
											   lenient, &nulls[i]);
					break;
				}
			case ETCD_COL_VALUE:
				values[i] = bytes_to_datum(attr, kv->value, kv->value_len,
										   lenient, &nulls[i]);
				break;
			case ETCD_COL_CREATE_REVISION:
				values[i] = Int64GetDatum(kv->create_revision);
				break;
			case ETCD_COL_MOD_REVISION:
				values[i] = Int64GetDatum(kv->mod_revision);
				break;
			case ETCD_COL_VERSION:
				values[i] = Int64GetDatum(kv->version);
				break;
			case ETCD_COL_LEASE:
				values[i] = Int64GetDatum(kv->lease);
				break;
			case ETCD_COL_NONE:
				nulls[i] = true;
				break;
		}
	}
}

/* ----- planner callbacks ----- */

static void
etcdGetForeignRelSize(PlannerInfo *root, RelOptInfo *baserel,
					  Oid foreigntableid)
{
	EtcdRelInfo *ri = palloc0(sizeof(EtcdRelInfo));
	Oid			userid = ETCD_REL_CHECKASUSER(root, baserel);

	ri->opts = etcd_get_options(foreigntableid,
								OidIsValid(userid) ? userid : GetUserId());
	etcd_deparse_analyze(root, baserel, foreigntableid, ri);
	baserel->fdw_private = ri;

	if (ri->spec->empty || ri->spec->single_key)
	{
		baserel->rows = 1;
	}
	else if (ri->spec->nkeys > 0)
	{
		baserel->rows = ri->spec->nkeys;
	}
	else if (ri->opts->use_remote_estimate)
	{
		EtcdConn   *conn = etcd_conn_get(ri->opts);
		EtcdRangeRequest req;
		EtcdRangeResult *r;

		spec_to_request(ri->spec, &req, true);
		r = etcd_client_range(conn, &req);
		baserel->rows = Max(r->count_total, 1);
	}
	else
	{
		baserel->rows = 1000;
	}
	baserel->tuples = baserel->rows;
}

static Node *
strip_relabel(Node *node)
{
	while (node && IsA(node, RelabelType))
		node = (Node *) ((RelabelType *) node)->arg;
	return node;
}

/* Is node the key column (possibly relabeled to another string type)? */
static bool
is_key_var(EtcdRelInfo *ri, RelOptInfo *baserel, Node *node)
{
	Var		   *var = (Var *) strip_relabel(node);

	return var != NULL && IsA(var, Var) &&
		ri->key_attno != 0 &&
		var->varno == baserel->relid &&
		var->varattno == ri->key_attno &&
		var->varlevelsup == 0;
}

/*
 * If the query's ORDER BY is a single key-column sort we can satisfy from
 * etcd's byte ordering, return the usable pathkeys and set *sort_order.
 */
static List *
get_usable_pathkeys(PlannerInfo *root, RelOptInfo *baserel, EtcdRelInfo *ri,
					EtcdSortOrder *sort_order)
{
	PathKey    *pk;
	EquivalenceClass *ec;
	ListCell   *lc;

	if (!ri->pushdown_safe_order)
		return NIL;
	if (list_length(root->query_pathkeys) != 1)
		return NIL;

	pk = (PathKey *) linitial(root->query_pathkeys);
	ec = pk->pk_eclass;

	if (!etcd_collation_is_byteordered(ec->ec_collation))
		return NIL;
	/* not bpchar, say, which has its own idea of trailing blanks */
	if (pk->pk_opfamily != TEXT_BTREE_FAM_OID &&
		pk->pk_opfamily != TEXT_PATTERN_BTREE_FAM_OID)
		return NIL;

	foreach(lc, ec->ec_members)
	{
		EquivalenceMember *em = (EquivalenceMember *) lfirst(lc);

		if (bms_equal(em->em_relids, baserel->relids) &&
			is_key_var(ri, baserel, (Node *) em->em_expr))
		{
			*sort_order = ETCD_PATHKEY_IS_DESC(pk)
				? ETCD_SORT_DESCEND : ETCD_SORT_ASCEND;
			return root->query_pathkeys;
		}
	}
	return NIL;
}

/*
 * If rinfo is "key = <expr-from-other-rels>" (deterministic-collation
 * equality), return the other-side expression (the run-time key source);
 * else NULL.
 */
static Expr *
key_eq_outer_expr(PlannerInfo *root, EtcdRelInfo *ri, RelOptInfo *baserel,
				  RestrictInfo *rinfo)
{
	OpExpr	   *op = (OpExpr *) rinfo->clause;
	Node	   *l,
			   *r,
			   *other;

	if (!IsA(op, OpExpr) || list_length(op->args) != 2)
		return NULL;

	/*
	 * Only plain text (or bytea) equality compares the bytes of two varlenas.
	 * Other operators named "=" that accept the key do not: text = name takes a
	 * fixed-length argument, and bpchar = bpchar ignores trailing blanks.
	 */
	if (op->opno != TextEqualOperator && op->opno != ByteaEqualOperator)
		return NULL;
	if (!etcd_collation_is_det_eq(op->inputcollid))
		return NULL;

	l = (Node *) linitial(op->args);
	r = (Node *) lsecond(op->args);
	if (is_key_var(ri, baserel, l))
		other = r;
	else if (is_key_var(ri, baserel, r))
		other = l;
	else
		return NULL;

	/* the other side must not reference our own relation */
	if (bms_is_member(baserel->relid, pull_varnos(root, other)))
		return NULL;
	if (contain_volatile_functions(other))
		return NULL;

	return (Expr *) other;
}

/* callback for generate_implied_equalities_for_column() */
static bool
ec_member_matches_key(PlannerInfo *root, RelOptInfo *rel,
					  EquivalenceClass *ec, EquivalenceMember *em, void *arg)
{
	return is_key_var((EtcdRelInfo *) arg, rel, (Node *) em->em_expr);
}

/*
 * Can etcd apply the query's LIMIT for this scan?  Only if every row we return
 * is certain to count towards it: the table is the only relation of the query
 * (a join may drop rows), nothing is filtered locally, and the rows arrive in
 * the requested order, if any.
 */
static bool
limit_is_pushable(PlannerInfo *root, EtcdRelInfo *ri, List *usable_pathkeys)
{
	/* limit_tuples is -1 if there is no usable limit, or grouping etc. */
	if (root->limit_tuples <= 0 || root->limit_tuples > INT_MAX)
		return false;
	if (root->parse->limitOption == LIMIT_OPTION_WITH_TIES)
		return false;
	if (bms_membership(root->all_baserels) != BMS_SINGLETON)
		return false;
	if (ri->local_conds != NIL || ri->spec->empty)
		return false;
	return root->query_pathkeys == NIL || usable_pathkeys != NIL;
}

static void
etcdGetForeignPaths(PlannerInfo *root, RelOptInfo *baserel,
					Oid foreigntableid)
{
	EtcdRelInfo *ri = (EtcdRelInfo *) baserel->fdw_private;
	Cost		startup_cost = 100.0;
	Cost		total_cost;
	List	   *usable_pathkeys = NIL;
	EtcdSortOrder sort_order = ETCD_SORT_ASCEND;
	List	   *join_clauses = NIL;
	List	   *added = NIL;	/* required_outer sets already considered */
	ListCell   *lc;

	total_cost = startup_cost + baserel->rows;

	/* multi-key IN scans do not return their rows in sorted order */
	if (ri->spec->nkeys == 0)
		usable_pathkeys = get_usable_pathkeys(root, baserel, ri, &sort_order);

	if (limit_is_pushable(root, ri, usable_pathkeys))
		ri->spec->limit = (int64) ceil(root->limit_tuples);

	/* plain (unordered) path */
	add_path(baserel, (Path *)
			 ETCD_CREATE_FOREIGNSCAN_PATH(root, baserel, NULL, baserel->rows,
										  startup_cost, total_cost,
										  NIL, baserel->lateral_relids,
										  NULL, NIL));

	/* ordered path, if ORDER BY key is satisfiable from etcd byte ordering */
	if (usable_pathkeys != NIL)
	{
		ri->spec->sort_order = sort_order;
		add_path(baserel, (Path *)
				 ETCD_CREATE_FOREIGNSCAN_PATH(root, baserel, NULL, baserel->rows,
											  startup_cost, total_cost - 1,
											  usable_pathkeys,
											  baserel->lateral_relids,
											  NULL, NIL));
	}

	/*
	 * Parameterized paths: for each "key = <outer expr>" relationship, offer a
	 * single-key lookup parameterized by the outer relation(s), so a nested
	 * loop fetches one etcd key per outer row instead of scanning the prefix.
	 * Such equalities usually live in equivalence classes (mergejoinable "="),
	 * so we collect candidate clauses from both joininfo and ECs.
	 */
	if (ri->key_attno == 0)
		return;

	foreach(lc, baserel->joininfo)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc);

		if (join_clause_is_movable_to(rinfo, baserel))
			join_clauses = lappend(join_clauses, rinfo);
	}
	if (baserel->has_eclass_joins)
		join_clauses = list_concat(join_clauses,
								   generate_implied_equalities_for_column(root,
																		  baserel,
																		  ec_member_matches_key,
																		  ri,
																		  baserel->lateral_referencers));

	/* add one parameterized path per distinct required_outer set */
	foreach(lc, join_clauses)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc);
		Relids		req;
		ListCell   *p;
		bool		dup = false;

		if (key_eq_outer_expr(root, ri, baserel, rinfo) == NULL)
			continue;
		req = bms_union(rinfo->clause_relids, baserel->lateral_relids);
		req = bms_del_member(req, baserel->relid);
		if (bms_is_empty(req))
			continue;

		foreach(p, added)
		{
			if (bms_equal((Relids) lfirst(p), req))
			{
				dup = true;
				break;
			}
		}
		if (dup)
			continue;
		added = lappend(added, req);

		add_path(baserel, (Path *)
				 ETCD_CREATE_FOREIGNSCAN_PATH(root, baserel, NULL, 1,
											  startup_cost, startup_cost + 1,
											  NIL, req, NULL, NIL));
	}
}

static ForeignScan *
etcdGetForeignPlan(PlannerInfo *root, RelOptInfo *baserel,
				   Oid foreigntableid, ForeignPath *best_path,
				   List *tlist, List *scan_clauses, Plan *outer_plan)
{
	EtcdRelInfo *ri = (EtcdRelInfo *) baserel->fdw_private;
	Index		scan_relid = baserel->relid;
	List	   *local_exprs = NIL;
	List	   *recheck_exprs = NIL;	/* clauses etcd handles, for EvalPlanQual */
	List	   *fdw_exprs = NIL;
	List	   *fdw_private;
	Bitmapset  *attrs_used = NULL;
	int			attno;
	ListCell   *lc;

	if (best_path->path.param_info != NULL)
	{
		/*
		 * Parameterized scan: find the "key = <outer expr>" clause, drive the
		 * lookup from it, and recheck every other clause locally (param mode
		 * ignores the analyze-time range, so we must not drop those).
		 */
		Expr	   *param_expr = NULL;

		foreach(lc, scan_clauses)
		{
			RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc);
			Expr	   *oexpr;

			oexpr = (param_expr == NULL)
				? key_eq_outer_expr(root, ri, baserel, rinfo) : NULL;
			if (oexpr != NULL)
			{
				param_expr = oexpr; /* handled via the param lookup */
				recheck_exprs = lappend(recheck_exprs, rinfo->clause);
			}
			else
				local_exprs = lappend(local_exprs, rinfo->clause);
		}

		if (param_expr != NULL)
		{
			ri->spec->param_key = true;
			fdw_exprs = list_make1(copyObject(param_expr));
		}
	}
	else
	{
		/* Keep only the clauses etcd did not handle for local recheck. */
		foreach(lc, scan_clauses)
		{
			RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc);

			if (list_member_ptr(ri->remote_conds, rinfo))
				recheck_exprs = lappend(recheck_exprs, rinfo->clause);
			else
				local_exprs = lappend(local_exprs, rinfo->clause);
		}
	}

	/*
	 * Note which columns are needed, so that a value which cannot be represented
	 * in its column is no obstacle to a query that does not look at it.
	 */
	pull_varattnos((Node *) baserel->reltarget->exprs, scan_relid, &attrs_used);
	pull_varattnos((Node *) local_exprs, scan_relid, &attrs_used);
	pull_varattnos((Node *) recheck_exprs, scan_relid, &attrs_used);
	ri->spec->used_attrs = NIL;
	attno = -1;
	while ((attno = bms_next_member(attrs_used, attno)) >= 0)
	{
		int			a = attno + FirstLowInvalidHeapAttributeNumber;

		if (a >= 0)				/* 0 is a whole-row reference */
			ri->spec->used_attrs = lappend_int(ri->spec->used_attrs, a);
	}

	fdw_private = etcd_serialize_spec(ri->spec);

	return make_foreignscan(tlist,
							local_exprs,
							scan_relid,
							fdw_exprs,
							fdw_private,
							NIL,
							recheck_exprs,
							outer_plan);
}

/* ----- execution callbacks ----- */

/* grow st->kvs and append one range result */
static void
append_result(EtcdScanState *st, int *cap, EtcdRangeResult *r)
{
	int			i;

	if (st->count + r->count > *cap)
	{
		*cap = Max(*cap * 2, st->count + r->count);
		st->kvs = st->kvs
			? repalloc(st->kvs, sizeof(EtcdKV) * (*cap))
			: palloc(sizeof(EtcdKV) * (*cap));
	}
	for (i = 0; i < r->count; i++)
		st->kvs[st->count++] = r->kvs[i];
}

/* fetch exactly one key and append it */
static void
fetch_single(EtcdScanState *st, int *cap, const char *key, int keylen)
{
	EtcdRangeRequest req;

	MemSet(&req, 0, sizeof(req));
	req.key = key;
	req.key_len = keylen;
	append_result(st, cap, etcd_client_range(st->conn, &req));
}

static void
execute_scan(EtcdScanState *st)
{
	EtcdScanSpec *spec = st->spec;
	int			cap = 0;
	char	   *start = spec->start;
	int			start_len = spec->start_len;
	int64		remaining = spec->limit;
	MemoryContext old;

	/*
	 * Discard the previous fetch and run this one entirely inside fetch_cx, so
	 * the result set (kvs array, decoded keys/values, response bodies) is
	 * reclaimed here on the next fetch instead of accumulating for the life of
	 * the scan.  Tuples for the prior fetch have already been emitted and
	 * copied out by the executor before a rescan triggers the next fetch.
	 */
	MemoryContextReset(st->fetch_cx);
	st->kvs = NULL;
	st->count = 0;

	if (spec->empty)
		return;

	old = MemoryContextSwitchTo(st->fetch_cx);

	/* parameterized join: evaluate the key expression for this outer tuple */
	if (spec->param_key)
	{
		Datum		d;
		bool		isnull;
		struct varlena *vl;
		char	   *fk;
		int			fklen;

		/*
		 * The parameter expression must be evaluated against the executor's
		 * own context (it owns the outer tuple), not fetch_cx.
		 */
		if (st->param_expr == NULL)
		{
			MemoryContextSwitchTo(old);
			return;
		}
		MemoryContextSwitchTo(old);
		d = ExecEvalExpr(st->param_expr, st->econtext, &isnull);
		if (isnull)
			return;				/* NULL never matches a key */
		MemoryContextSwitchTo(st->fetch_cx);
		vl = pg_detoast_datum_packed((struct varlena *) DatumGetPointer(d));
		fk = full_key(st->opts, VARDATA_ANY(vl), VARSIZE_ANY_EXHDR(vl), &fklen);
		/* a key outside our prefix (or an empty one) is not in the table */
		if (fklen > 0 && key_in_table(st->opts, fk, fklen))
			fetch_single(st, &cap, fk, fklen);
		MemoryContextSwitchTo(old);
		return;
	}

	/* "key IN (...)" : one get per requested key */
	if (spec->nkeys > 0)
	{
		int			i;

		for (i = 0; i < spec->nkeys; i++)
			fetch_single(st, &cap, spec->keys[i], spec->keylens[i]);
		MemoryContextSwitchTo(old);
		return;
	}

	/* single key or range, following etcd "more" for large ascending scans */
	for (;;)
	{
		EtcdRangeRequest req;
		EtcdRangeResult *r;

		spec_to_request(spec, &req, false);
		req.key = start;
		req.key_len = start_len;
		if (remaining > 0)
			req.limit = remaining;

		r = etcd_client_range(st->conn, &req);
		append_result(st, &cap, r);

		if (spec->single_key)
			break;
		if (remaining > 0)
		{
			remaining -= r->count;
			if (remaining <= 0)
				break;
		}
		/* continuation only makes sense for ascending unbounded scans */
		if (!r->more || spec->sort_order != ETCD_SORT_ASCEND)
			break;
		if (r->count == 0)
			break;

		/* resume strictly after the last returned key */
		{
			EtcdKV	   *last = &r->kvs[r->count - 1];

			start = palloc(last->key_len + 1);
			memcpy(start, last->key, last->key_len);
			start[last->key_len] = '\0';
			start_len = last->key_len + 1;
		}
	}

	MemoryContextSwitchTo(old);
}

static void
etcdBeginForeignScan(ForeignScanState *node, int eflags)
{
	EtcdScanState *st;
	Relation	rel = node->ss.ss_currentRelation;
	Oid			relid = RelationGetRelid(rel);
	ForeignScan *fsplan = (ForeignScan *) node->ss.ps.plan;
	Oid			userid = ETCD_SCAN_CHECKASUSER(fsplan, node->ss.ps.state);
	int			i;

	st = palloc0(sizeof(EtcdScanState));
	st->opts = etcd_get_options(relid,
								OidIsValid(userid) ? userid : GetUserId());
	st->conn = etcd_conn_get(st->opts);
	st->prefix_len = (int) strlen(st->opts->prefix);
	st->spec = etcd_deserialize_spec(fsplan->fdw_private);
	st->colkind = build_colmap(rel);
	if (!list_member_int(st->spec->used_attrs, 0))
	{
		for (i = 0; i < RelationGetNumberOfAttributes(rel); i++)
			if (!list_member_int(st->spec->used_attrs, i + 1))
				st->colkind[i] = ETCD_COL_NONE;
	}
	st->fetch_cx = AllocSetContextCreate(CurrentMemoryContext,
										 "etcd_fdw fetch",
										 ALLOCSET_DEFAULT_SIZES);
	node->fdw_state = st;

	/* parameterized join: prepare the run-time key expression */
	if (st->spec->param_key && fsplan->fdw_exprs != NIL)
	{
		st->econtext = node->ss.ps.ps_ExprContext;
		st->param_expr = ExecInitExpr((Expr *) linitial(fsplan->fdw_exprs),
									  (PlanState *) node);
	}

	if (eflags & EXEC_FLAG_EXPLAIN_ONLY)
		return;

	st->fetched = false;
	if (!st->spec->param_key)
	{
		execute_scan(st);
		st->fetched = true;
	}
	st->next_index = 0;
}

static TupleTableSlot *
etcdIterateForeignScan(ForeignScanState *node)
{
	EtcdScanState *st = (EtcdScanState *) node->fdw_state;
	TupleTableSlot *slot = node->ss.ss_ScanTupleSlot;

	/* parameterized scans fetch lazily so each outer tuple re-queries etcd */
	if (!st->fetched)
	{
		execute_scan(st);
		st->fetched = true;
		st->next_index = 0;
	}

	ExecClearTuple(slot);

	if (st->next_index >= st->count)
		return slot;

	kv_to_values(st->opts, slot->tts_tupleDescriptor, st->colkind,
				 &st->kvs[st->next_index++], false,
				 slot->tts_values, slot->tts_isnull);

	ExecStoreVirtualTuple(slot);
	return slot;
}

static void
etcdReScanForeignScan(ForeignScanState *node)
{
	EtcdScanState *st = (EtcdScanState *) node->fdw_state;

	/* parameterized scans must re-fetch with the new outer-tuple key */
	if (st->spec->param_key)
		st->fetched = false;
	st->next_index = 0;
}

static void
etcdEndForeignScan(ForeignScanState *node)
{
	EtcdScanState *st = (EtcdScanState *) node->fdw_state;

	/* Connections are cached and reused; only the per-fetch arena is ours. */
	if (st && st->fetch_cx)
	{
		MemoryContextDelete(st->fetch_cx);
		st->fetch_cx = NULL;
	}
}

static void
etcdExplainForeignScan(ForeignScanState *node, ExplainState *es)
{
	EtcdScanState *st = (EtcdScanState *) node->fdw_state;

	if (st && st->opts)
	{
		const char *base = (char *) linitial(st->opts->endpoints);

		ExplainPropertyText("etcd Endpoint", base, es);
		ExplainPropertyText("etcd Prefix",
							st->prefix_len > 0 ? st->opts->prefix
							: "(whole keyspace)", es);
		if (st->spec)
		{
			if (st->spec->empty)
				ExplainPropertyText("etcd Scan", "(provably empty)", es);
			else if (st->spec->param_key)
				ExplainPropertyText("etcd Scan", "parameterized key", es);
			else if (st->spec->nkeys > 0)
				ExplainPropertyInteger("etcd Scan keys", NULL,
									   st->spec->nkeys, es);
			else if (st->spec->single_key)
				ExplainPropertyText("etcd Scan", "single key", es);
			else
				ExplainPropertyText("etcd Scan", "range", es);
			if (st->spec->limit > 0)
				ExplainPropertyInteger("etcd Limit", NULL, st->spec->limit, es);
			ExplainPropertyText("etcd Order",
								st->spec->sort_order == ETCD_SORT_DESCEND
								? "DESC" : "ASC", es);
		}
	}
}

/* ----- modify (INSERT/UPDATE/DELETE) callbacks ----- */

typedef struct EtcdModifyState
{
	EtcdFdwOptions *opts;
	EtcdConn   *conn;

	AttrNumber	key_attno;		/* relation attnums (1-based), 0 if absent */
	AttrNumber	value_attno;
	AttrNumber	lease_attno;

	bool		do_nothing;		/* INSERT ... ON CONFLICT DO NOTHING */

	AttrNumber	junk_key;		/* planSlot junk attnos for row identity */
	AttrNumber	junk_modrev;

	/*
	 * Per-row scratch: each Exec callback resets this and works inside it, so a
	 * bulk INSERT/UPDATE/DELETE or COPY does not pile up one row's worth of
	 * key/value copies, base64 buffers and request/response trees in the
	 * long-lived per-query context for the whole statement.
	 */
	MemoryContext temp_cx;
} EtcdModifyState;

/* find a column's attnum (1-based) by name, 0 if missing; sets *typid */
static AttrNumber
find_attr(Relation rel, const char *name, Oid *typid)
{
	TupleDesc	td = RelationGetDescr(rel);
	int			i;

	for (i = 0; i < td->natts; i++)
	{
		Form_pg_attribute attr = TupleDescAttr(td, i);

		if (!attr->attisdropped && strcmp(NameStr(attr->attname), name) == 0)
		{
			if (typid)
				*typid = attr->atttypid;
			return attr->attnum;
		}
	}
	if (typid)
		*typid = InvalidOid;
	return 0;
}

/* extract raw bytes from a varlena slot attribute (text or bytea) */
static char *
attr_bytes(TupleTableSlot *slot, AttrNumber attno, int *len, bool *isnull)
{
	Datum		d = slot_getattr(slot, attno, isnull);
	struct varlena *vl;
	char	   *r;

	if (*isnull)
	{
		*len = 0;
		return NULL;
	}
	vl = pg_detoast_datum_packed((struct varlena *) DatumGetPointer(d));
	*len = VARSIZE_ANY_EXHDR(vl);
	r = palloc(*len + 1);
	memcpy(r, VARDATA_ANY(vl), *len);
	r[*len] = '\0';
	return r;
}

static void
etcdAddForeignUpdateTargets(PlannerInfo *root, Index rtindex,
							RangeTblEntry *target_rte, Relation target_relation)
{
	Oid			typid;
	AttrNumber	attno;
	Var		   *var;

	/* row identity: the key column */
	attno = find_attr(target_relation, "key", &typid);
	if (attno == 0)
		ereport(ERROR,
				(errcode(ERRCODE_FDW_ERROR),
				 errmsg("etcd_fdw: foreign table \"%s\" must have a \"key\" column to be updatable",
						RelationGetRelationName(target_relation))));
	var = makeVar(rtindex, attno, typid, -1,
				  TupleDescAttr(RelationGetDescr(target_relation), attno - 1)->attcollation,
				  0);
	add_row_identity_var(root, var, rtindex, "etcd_key");

	/* optimistic-concurrency guard: mod_revision, if present */
	attno = find_attr(target_relation, "mod_revision", &typid);
	if (attno != 0)
	{
		var = makeVar(rtindex, attno, typid, -1, InvalidOid, 0);
		add_row_identity_var(root, var, rtindex, "etcd_modrev");
	}
}

static List *
etcdPlanForeignModify(PlannerInfo *root, ModifyTable *plan,
					  Index resultRelation, int subplan_index)
{
	/* Everything is resolved at BeginForeignModify; nothing to stash. */
	return NIL;
}

/* Set up the state shared by all modification paths. */
static EtcdModifyState *
create_modify_state(ModifyTableState *mtstate, ResultRelInfo *rinfo)
{
	EtcdModifyState *st = palloc0(sizeof(EtcdModifyState));
	Relation	rel = rinfo->ri_RelationDesc;
	ModifyTable *plan = (ModifyTable *) mtstate->ps.plan;

	/* there is no plan in COPY FROM */
	if (plan != NULL && plan->onConflictAction != ONCONFLICT_NONE)
	{
		if (plan->onConflictAction != ONCONFLICT_NOTHING)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("etcd_fdw: only ON CONFLICT DO NOTHING is supported")));
		st->do_nothing = true;
	}

	(void) build_colmap(rel);	/* check the column types */
	st->opts = etcd_get_options(RelationGetRelid(rel),
								ETCD_RESULTREL_USERID(rinfo, mtstate->ps.state));
	st->conn = etcd_conn_get(st->opts);
	st->key_attno = find_attr(rel, "key", NULL);
	st->value_attno = find_attr(rel, "value", NULL);
	st->lease_attno = find_attr(rel, "lease", NULL);
	st->junk_key = InvalidAttrNumber;
	st->junk_modrev = InvalidAttrNumber;
	st->temp_cx = AllocSetContextCreate(CurrentMemoryContext,
										"etcd_fdw modify",
										ALLOCSET_SMALL_SIZES);
	return st;
}

static void
etcdBeginForeignModify(ModifyTableState *mtstate, ResultRelInfo *rinfo,
					   List *fdw_private, int subplan_index, int eflags)
{
	EtcdModifyState *st = create_modify_state(mtstate, rinfo);
	Plan	   *subplan = outerPlanState(mtstate)->plan;

	st->junk_key = ExecFindJunkAttributeInTlist(subplan->targetlist, "etcd_key");
	st->junk_modrev = ExecFindJunkAttributeInTlist(subplan->targetlist, "etcd_modrev");

	rinfo->ri_FdwState = st;
}

/*
 * Fill in a PUT operation from a (new) tuple slot.  etcd has no NULL: a NULL
 * value is stored as an empty one.
 */
static void
read_new_tuple(EtcdModifyState *st, TupleTableSlot *slot, EtcdOp *op)
{
	bool		isnull;
	char	   *ukey;
	int			ukeylen;

	slot_getallattrs(slot);

	if (st->key_attno == 0)
		ereport(ERROR,
				(errcode(ERRCODE_FDW_ERROR),
				 errmsg("etcd_fdw: table has no \"key\" column")));
	ukey = attr_bytes(slot, st->key_attno, &ukeylen, &isnull);
	if (isnull)
		ereport(ERROR,
				(errcode(ERRCODE_NOT_NULL_VIOLATION),
				 errmsg("etcd_fdw: \"key\" must not be NULL")));

	MemSet(op, 0, sizeof(EtcdOp));
	op->type = ETCD_OP_PUT;
	op->key = full_key(st->opts, ukey, ukeylen, &op->key_len);
	if (!key_in_table(st->opts, op->key, op->key_len))
		ereport(ERROR,
				(errcode(ERRCODE_CHECK_VIOLATION),
				 errmsg("etcd_fdw: new key is outside the key prefix of the foreign table"),
				 errdetail("The key must start with \"%s\".", st->opts->prefix)));

	op->value = "";
	if (st->value_attno != 0)
	{
		char	   *value = attr_bytes(slot, st->value_attno, &op->value_len,
									   &isnull);

		if (!isnull)
			op->value = value;
	}

	if (st->lease_attno != 0)
	{
		Datum		d = slot_getattr(slot, st->lease_attno, &isnull);

		if (!isnull)
			op->lease = DatumGetInt64(d);
	}
}

static TupleTableSlot *
etcdExecForeignInsert(EState *estate, ResultRelInfo *rinfo,
					  TupleTableSlot *slot, TupleTableSlot *planSlot)
{
	EtcdModifyState *st = (EtcdModifyState *) rinfo->ri_FdwState;
	EtcdOp		op;
	bool		inserted = true;
	MemoryContext old;

	MemoryContextReset(st->temp_cx);
	old = MemoryContextSwitchTo(st->temp_cx);

	read_new_tuple(st, slot, &op);
	if (st->do_nothing)
	{
		EtcdCompare cmp;

		/* put the key only if it does not exist */
		cmp.key = op.key;
		cmp.key_len = op.key_len;
		cmp.mod_revision = 0;
		inserted = etcd_client_txn(st->conn, &cmp, 1, &op, 1);
	}
	else
		etcd_client_put(st->conn, op.key, op.key_len, op.value, op.value_len,
						op.lease);

	MemoryContextSwitchTo(old);
	return inserted ? slot : NULL;
}

/* etcd's default --max-txn-ops is 128; stay safely under it. */
#define ETCD_INSERT_BATCH_SIZE 100

/*
 * etcd's default --max-request-bytes is 1.5MB, for a whole transaction.  Send a
 * batch in several transactions if its keys and values exceed this.
 */
#define ETCD_INSERT_BATCH_BYTES (1024 * 1024)

static int
etcdGetForeignModifyBatchSize(ResultRelInfo *rinfo)
{
	EtcdModifyState *st = (EtcdModifyState *) rinfo->ri_FdwState;
	TriggerDesc *trigdesc = rinfo->ri_TrigDesc;

	/*
	 * The executor does not process RETURNING or WITH CHECK OPTION for batched
	 * rows, and row triggers could look for rows that are still pending.  ON
	 * CONFLICT DO NOTHING needs a separate answer for each row.
	 */
	if (rinfo->ri_projectReturning != NULL ||
		rinfo->ri_WithCheckOptions != NIL ||
		(trigdesc && (trigdesc->trig_insert_before_row ||
					  trigdesc->trig_insert_after_row)) ||
		(st && st->do_nothing))
		return 1;

	return ETCD_INSERT_BATCH_SIZE;
}

static TupleTableSlot **
etcdExecForeignBatchInsert(EState *estate, ResultRelInfo *rinfo,
						   TupleTableSlot **slots, TupleTableSlot **planSlots,
						   int *numSlots)
{
	EtcdModifyState *st = (EtcdModifyState *) rinfo->ri_FdwState;
	int			n = *numSlots;
	EtcdOp	   *ops;
	int			nops = 0;
	Size		bytes = 0;
	int			i;
	MemoryContext old;

	MemoryContextReset(st->temp_cx);
	old = MemoryContextSwitchTo(st->temp_cx);

	ops = palloc(sizeof(EtcdOp) * n);

	for (i = 0; i < n; i++)
	{
		EtcdOp		op;
		Size		op_bytes;
		int			j;

		read_new_tuple(st, slots[i], &op);
		op_bytes = (Size) op.key_len + op.value_len;

		if (nops > 0 && bytes + op_bytes > ETCD_INSERT_BATCH_BYTES)
		{
			etcd_client_txn(st->conn, NULL, 0, ops, nops);
			nops = 0;
			bytes = 0;
		}

		/*
		 * etcd refuses a transaction that puts the same key twice.  INSERT
		 * overwrites existing keys, so the last row wins.
		 */
		for (j = 0; j < nops; j++)
			if (ops[j].key_len == op.key_len &&
				memcmp(ops[j].key, op.key, op.key_len) == 0)
				break;
		if (j == nops)
			nops++;
		else
			bytes -= (Size) ops[j].key_len + ops[j].value_len;
		ops[j] = op;
		bytes += op_bytes;
	}

	/* one etcd transaction applies all (remaining) puts atomically */
	etcd_client_txn(st->conn, NULL, 0, ops, nops);

	MemoryContextSwitchTo(old);
	return slots;
}

/* fetch the old row-identity key (full etcd key) and mod_revision from planSlot */
static void
read_old_identity(EtcdModifyState *st, TupleTableSlot *planSlot,
				  char **oldkey, int *oldkeylen,
				  int64 *modrev, bool *have_modrev)
{
	bool		isnull;
	Datum		d;
	struct varlena *vl;
	char	   *ukey;
	int			ukeylen;

	if (st->junk_key == InvalidAttrNumber)
		ereport(ERROR,
				(errcode(ERRCODE_FDW_ERROR),
				 errmsg("etcd_fdw: missing row identity for modify")));

	d = ExecGetJunkAttribute(planSlot, st->junk_key, &isnull);
	if (isnull)
		ereport(ERROR,
				(errcode(ERRCODE_FDW_ERROR),
				 errmsg("etcd_fdw: row identity \"key\" is NULL")));
	vl = pg_detoast_datum_packed((struct varlena *) DatumGetPointer(d));
	ukeylen = VARSIZE_ANY_EXHDR(vl);
	ukey = pnstrdup(VARDATA_ANY(vl), ukeylen);
	*oldkey = full_key(st->opts, ukey, ukeylen, oldkeylen);

	*have_modrev = false;
	*modrev = 0;
	if (st->junk_modrev != InvalidAttrNumber)
	{
		d = ExecGetJunkAttribute(planSlot, st->junk_modrev, &isnull);
		if (!isnull)
		{
			*modrev = DatumGetInt64(d);
			*have_modrev = true;
		}
	}
}

static void
concurrent_modify_error(void)
{
	ereport(ERROR,
			(errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
			 errmsg("etcd_fdw: row was modified concurrently in etcd"),
			 errhint("The key's mod_revision changed since it was read.")));
}

static TupleTableSlot *
etcdExecForeignUpdate(EState *estate, ResultRelInfo *rinfo,
					  TupleTableSlot *slot, TupleTableSlot *planSlot)
{
	EtcdModifyState *st = (EtcdModifyState *) rinfo->ri_FdwState;
	char	   *oldkey;
	int			oldkeylen;
	int64		modrev;
	bool		have_modrev;
	EtcdCompare cmps[2];
	int			ncmps = 0;
	EtcdOp		ops[2];
	int			nops = 1;
	MemoryContext old;

	MemoryContextReset(st->temp_cx);
	old = MemoryContextSwitchTo(st->temp_cx);

	read_old_identity(st, planSlot, &oldkey, &oldkeylen, &modrev, &have_modrev);
	read_new_tuple(st, slot, &ops[0]);

	if (oldkeylen == ops[0].key_len &&
		memcmp(oldkey, ops[0].key, oldkeylen) == 0)
	{
		/* a table without a value or lease column must not change them */
		ops[0].ignore_value = (st->value_attno == 0);
		ops[0].ignore_lease = (st->lease_attno == 0);
	}
	else
	{
		/* rename: put the new key and delete the old one */
		if (st->value_attno == 0 || st->lease_attno == 0)
		{
			/* carry over what the table does not show */
			EtcdRangeRequest req;
			EtcdRangeResult *r;

			MemSet(&req, 0, sizeof(req));
			req.key = oldkey;
			req.key_len = oldkeylen;
			r = etcd_client_range(st->conn, &req);
			if (r->count == 0)
			{
				if (have_modrev)
					concurrent_modify_error();
				MemoryContextSwitchTo(old);
				return NULL;	/* the row is gone */
			}
			if (st->value_attno == 0)
			{
				ops[0].value = r->kvs[0].value;
				ops[0].value_len = r->kvs[0].value_len;
			}
			if (st->lease_attno == 0)
				ops[0].lease = r->kvs[0].lease;

			/* make sure that is still current when we write it */
			if (!have_modrev)
			{
				modrev = r->kvs[0].mod_revision;
				have_modrev = true;
			}
		}

		MemSet(&ops[1], 0, sizeof(EtcdOp));
		ops[1].type = ETCD_OP_DELETE;
		ops[1].key = oldkey;
		ops[1].key_len = oldkeylen;
		nops = 2;

		/* the new key must not exist: do not overwrite another row */
		cmps[ncmps].key = ops[0].key;
		cmps[ncmps].key_len = ops[0].key_len;
		cmps[ncmps].mod_revision = 0;
		ncmps++;
	}

	if (have_modrev)
	{
		cmps[ncmps].key = oldkey;
		cmps[ncmps].key_len = oldkeylen;
		cmps[ncmps].mod_revision = modrev;
		ncmps++;
	}

	if (!etcd_client_txn(st->conn, cmps, ncmps, ops, nops))
	{
		/* etcd does not tell which comparison failed */
		if (nops == 2)
		{
			EtcdRangeRequest req;

			MemSet(&req, 0, sizeof(req));
			req.key = ops[0].key;
			req.key_len = ops[0].key_len;
			req.keys_only = true;
			if (etcd_client_range(st->conn, &req)->count > 0)
				ereport(ERROR,
						(errcode(ERRCODE_UNIQUE_VIOLATION),
						 errmsg("etcd_fdw: cannot rename a key to one that already exists")));
		}
		concurrent_modify_error();
	}

	MemoryContextSwitchTo(old);
	return slot;
}

static TupleTableSlot *
etcdExecForeignDelete(EState *estate, ResultRelInfo *rinfo,
					  TupleTableSlot *slot, TupleTableSlot *planSlot)
{
	EtcdModifyState *st = (EtcdModifyState *) rinfo->ri_FdwState;
	char	   *oldkey;
	int			oldkeylen;
	int64		modrev;
	bool		have_modrev;
	MemoryContext old;

	MemoryContextReset(st->temp_cx);
	old = MemoryContextSwitchTo(st->temp_cx);

	read_old_identity(st, planSlot, &oldkey, &oldkeylen, &modrev, &have_modrev);

	if (have_modrev)
	{
		EtcdCompare cmp;
		EtcdOp		op;

		cmp.key = oldkey;
		cmp.key_len = oldkeylen;
		cmp.mod_revision = modrev;
		MemSet(&op, 0, sizeof(op));
		op.type = ETCD_OP_DELETE;
		op.key = oldkey;
		op.key_len = oldkeylen;
		if (!etcd_client_txn(st->conn, &cmp, 1, &op, 1))
			concurrent_modify_error();
	}
	else
	{
		etcd_client_delete_range(st->conn, oldkey, oldkeylen, NULL, 0);
	}

	MemoryContextSwitchTo(old);
	return slot;
}

static void
etcdEndForeignModify(EState *estate, ResultRelInfo *rinfo)
{
	EtcdModifyState *st = (EtcdModifyState *) rinfo->ri_FdwState;

	/* connection is cached; only the per-row scratch context is ours */
	if (st && st->temp_cx)
	{
		MemoryContextDelete(st->temp_cx);
		st->temp_cx = NULL;
	}
}

/*
 * BeginForeignInsert / EndForeignInsert handle direct-insert paths that do not
 * go through PlanForeignModify, notably COPY FROM and partition tuple routing.
 */
static void
etcdBeginForeignInsert(ModifyTableState *mtstate, ResultRelInfo *rinfo)
{
	/* already set up by BeginForeignModify? reuse it */
	if (rinfo->ri_FdwState == NULL)
		rinfo->ri_FdwState = create_modify_state(mtstate, rinfo);
}

static void
etcdEndForeignInsert(EState *estate, ResultRelInfo *rinfo)
{
	EtcdModifyState *st = (EtcdModifyState *) rinfo->ri_FdwState;

	/* connection is cached; only the per-row scratch context is ours */
	if (st && st->temp_cx)
	{
		MemoryContextDelete(st->temp_cx);
		st->temp_cx = NULL;
	}
}

static int
etcdIsForeignRelUpdatable(Relation rel)
{
	/* updatable only if a key column exists */
	if (find_attr(rel, "key", NULL) == 0)
		return 0;
	return (1 << CMD_INSERT) | (1 << CMD_UPDATE) | (1 << CMD_DELETE);
}

/* TRUNCATE: delete the whole prefix range of each target table. */
static void
etcdExecForeignTruncate(List *rels, DropBehavior behavior, bool restart_seqs)
{
	ListCell   *lc;

	foreach(lc, rels)
	{
		Relation	rel = (Relation) lfirst(lc);
		EtcdFdwOptions *opts = etcd_get_options(RelationGetRelid(rel), GetUserId());
		EtcdConn   *conn = etcd_conn_get(opts);
		int			plen = (int) strlen(opts->prefix);
		int			endlen;
		char	   *end = etcd_prefix_range_end(opts->prefix, plen, &endlen);

		etcd_client_delete_range(conn, opts->prefix, plen, end, endlen);
	}
}

/* ----- IMPORT FOREIGN SCHEMA ----- */

/* sanitise an etcd path segment into a SQL identifier */
static char *
sanitize_ident(const char *seg, int len)
{
	StringInfoData s;
	int			i;

	initStringInfo(&s);
	for (i = 0; i < len; i++)
	{
		char		c = seg[i];

		if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')
			appendStringInfoChar(&s, c);
		else if (c >= 'A' && c <= 'Z')
			appendStringInfoChar(&s, c - 'A' + 'a');
		else
			appendStringInfoChar(&s, '_');
	}
	if (s.len == 0)
		appendStringInfoString(&s, "etcd");
	return s.data;
}

/*
 * Turn a path segment into a table name that is not in "used" yet: different
 * segments can be the same after sanitising or truncation.
 */
static char *
unique_table_name(const char *seg, List *used)
{
	char	   *base = sanitize_ident(seg, (int) strlen(seg));
	char	   *name = pnstrdup(base, NAMEDATALEN - 1);
	int			n = 1;

	for (;;)
	{
		ListCell   *lc;
		char		suffix[16];

		foreach(lc, used)
			if (strcmp((char *) lfirst(lc), name) == 0)
				break;
		if (lc == NULL)
			return name;

		snprintf(suffix, sizeof(suffix), "_%d", ++n);
		name = psprintf("%.*s%s", (int) (NAMEDATALEN - 1 - strlen(suffix)),
						base, suffix);
	}
}

static List *
etcdImportForeignSchema(ImportForeignSchemaStmt *stmt, Oid serverOid)
{
	List	   *commands = NIL;
	EtcdFdwOptions *opts;
	EtcdConn   *conn;
	EtcdRangeRequest req;
	EtcdRangeResult *r;
	const char *base_prefix;	/* as given, relative to the server's prefix */
	int			base_len;		/* length of the full prefix */
	char	   *range_end;
	int			range_end_len;
	List	   *dirs = NIL;		/* discovered child directory segments */
	List	   *tabnames = NIL;
	ListCell   *lc;
	int			i;

	/* remote_schema is interpreted as an etcd key prefix */
	base_prefix = stmt->remote_schema;
	if (base_prefix == NULL)
		base_prefix = "";

	/* opts->prefix includes the server's prefix, like that of a table */
	opts = etcd_get_server_options(serverOid, GetUserId(), base_prefix);
	base_len = (int) strlen(opts->prefix);
	conn = etcd_conn_get(opts);

	/* list all keys under the prefix (keys only) */
	MemSet(&req, 0, sizeof(req));
	req.key = opts->prefix;
	req.key_len = base_len;
	range_end = etcd_prefix_range_end(opts->prefix, base_len, &range_end_len);
	req.range_end = range_end;
	req.range_end_len = range_end_len;
	req.keys_only = true;
	req.sort_order = ETCD_SORT_ASCEND;
	req.sort_target = ETCD_TARGET_KEY;
	r = etcd_client_range(conn, &req);

	/* collect immediate child "directory" segments (split on '/') */
	for (i = 0; i < r->count; i++)
	{
		EtcdKV	   *kv = &r->kvs[i];
		const char *rem = kv->key + base_len;
		int			remlen = kv->key_len - base_len;
		int			j;

		if (remlen <= 0)
			continue;
		for (j = 0; j < remlen; j++)
			if (rem[j] == '/')
				break;
		if (j < remlen)
		{
			/* rem[0..j) is a child directory segment */
			char	   *seg = pnstrdup(rem, j);
			bool		seen = false;
			ListCell   *l2;

			foreach(l2, dirs)
				if (strcmp((char *) lfirst(l2), seg) == 0)
				{
					seen = true;
					break;
				}
			if (!seen)
				dirs = lappend(dirs, seg);
		}
	}

	/* emit one foreign table per discovered child directory */
	foreach(lc, dirs)
	{
		char	   *seg = (char *) lfirst(lc);
		char	   *tabname;
		StringInfoData cmd;

		if (!pg_verifymbstr(seg, strlen(seg), true))
		{
			ereport(WARNING,
					(errcode(ERRCODE_CHARACTER_NOT_IN_REPERTOIRE),
					 errmsg("etcd_fdw: skipping a key prefix that is not valid in encoding \"%s\"",
							GetDatabaseEncodingName())));
			continue;
		}
		tabname = unique_table_name(seg, tabnames);
		tabnames = lappend(tabnames, tabname);
		initStringInfo(&cmd);
		appendStringInfo(&cmd,
						 "CREATE FOREIGN TABLE %s (\n"
						 "  key text COLLATE \"C\",\n"
						 "  value text,\n"
						 "  create_revision bigint,\n"
						 "  mod_revision bigint,\n"
						 "  version bigint,\n"
						 "  lease bigint\n"
						 ") SERVER %s OPTIONS (prefix %s, strip_prefix 'true')",
						 quote_identifier(tabname),
						 quote_identifier(stmt->server_name),
						 quote_literal_cstr(psprintf("%s%s/", base_prefix, seg)));
		commands = lappend(commands, cmd.data);
	}

	return commands;
}

/* ----- ANALYZE ----- */

static int
etcd_acquire_sample_rows(Relation relation, int elevel,
						 HeapTuple *rows, int targrows,
						 double *totalrows, double *totaldeadrows)
{
	EtcdFdwOptions *opts = etcd_get_options(RelationGetRelid(relation), GetUserId());
	EtcdConn   *conn = etcd_conn_get(opts);
	TupleDesc	td = RelationGetDescr(relation);
	int			prefix_len = (int) strlen(opts->prefix);
	EtcdColKind *kinds = build_colmap(relation);
	EtcdRangeRequest req;
	EtcdRangeResult *r;
	int			numrows = 0;
	int			i;
	Datum	   *values = palloc(sizeof(Datum) * td->natts);
	bool	   *nulls = palloc(sizeof(bool) * td->natts);

	MemSet(&req, 0, sizeof(req));
	req.key = opts->prefix;
	req.key_len = prefix_len;
	{
		int			rel_len;
		char	   *re = etcd_prefix_range_end(opts->prefix, prefix_len, &rel_len);

		req.range_end = re;
		req.range_end_len = rel_len;
	}
	req.sort_order = ETCD_SORT_ASCEND;
	req.sort_target = ETCD_TARGET_KEY;
	r = etcd_client_range(conn, &req);

	for (i = 0; i < r->count; i++)
	{
		int			pos;

		/* one odd value should not make ANALYZE fail */
		kv_to_values(opts, td, kinds, &r->kvs[i], true, values, nulls);

		/* reservoir sampling */
		if (numrows < targrows)
			rows[numrows++] = heap_form_tuple(td, values, nulls);
		else
		{
			pos = (int) (((double) random() / ((double) RAND_MAX + 1)) * (i + 1));
			if (pos < targrows)
			{
				heap_freetuple(rows[pos]);
				rows[pos] = heap_form_tuple(td, values, nulls);
			}
		}
	}

	*totalrows = r->count;
	*totaldeadrows = 0;
	return numrows;
}

static bool
etcdAnalyzeForeignTable(Relation relation, AcquireSampleRowsFunc *func,
						BlockNumber *totalpages)
{
	*func = etcd_acquire_sample_rows;
	*totalpages = 1;			/* refined by the sampler's totalrows */
	return true;
}

/* ----- entry points ----- */

Datum
etcd_fdw_handler(PG_FUNCTION_ARGS)
{
	FdwRoutine *routine = makeNode(FdwRoutine);

	routine->GetForeignRelSize = etcdGetForeignRelSize;
	routine->GetForeignPaths = etcdGetForeignPaths;
	routine->GetForeignPlan = etcdGetForeignPlan;
	routine->BeginForeignScan = etcdBeginForeignScan;
	routine->IterateForeignScan = etcdIterateForeignScan;
	routine->ReScanForeignScan = etcdReScanForeignScan;
	routine->EndForeignScan = etcdEndForeignScan;
	routine->ExplainForeignScan = etcdExplainForeignScan;

	/* write path */
	routine->AddForeignUpdateTargets = etcdAddForeignUpdateTargets;
	routine->PlanForeignModify = etcdPlanForeignModify;
	routine->BeginForeignModify = etcdBeginForeignModify;
	routine->ExecForeignInsert = etcdExecForeignInsert;
	routine->ExecForeignUpdate = etcdExecForeignUpdate;
	routine->ExecForeignDelete = etcdExecForeignDelete;
	routine->EndForeignModify = etcdEndForeignModify;
	routine->BeginForeignInsert = etcdBeginForeignInsert;
	routine->EndForeignInsert = etcdEndForeignInsert;
	routine->GetForeignModifyBatchSize = etcdGetForeignModifyBatchSize;
	routine->ExecForeignBatchInsert = etcdExecForeignBatchInsert;
	routine->IsForeignRelUpdatable = etcdIsForeignRelUpdatable;
	routine->ExecForeignTruncate = etcdExecForeignTruncate;

	/* schema import + analyze */
	routine->ImportForeignSchema = etcdImportForeignSchema;
	routine->AnalyzeForeignTable = etcdAnalyzeForeignTable;

	PG_RETURN_POINTER(routine);
}

Datum
etcd_fdw_validator(PG_FUNCTION_ARGS)
{
	List	   *options_list = untransformRelOptions(PG_GETARG_DATUM(0));
	Oid			catalog = PG_GETARG_OID(1);

	etcd_validate_options(options_list, catalog);

	PG_RETURN_VOID();
}

void
_PG_init(void)
{
	etcd_json_init();			/* route cJSON through palloc before any use */
	etcd_conn_init();
}
