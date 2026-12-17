/*-------------------------------------------------------------------------
 *
 * groupstats.c
 *	  Group statistics objects on 1C reference fields.
 *
 * One single-expression statistics object per reference field (except the
 * single-kind form, whose column statistics suffice).  The expression is the
 * group key of a row: type, kind and one byte "empty / filled":
 *
 *	 (<type> || <kind> || CASE WHEN <ref> = <16 zero bytes> THEN '\x00'
 *							   WHEN <ref> IS NOT NULL THEN '\x01' END)
 *
 * with the type and kind parts present when the field has those columns.  A
 * NULL reference gives a NULL key.  The domain is a few dozen values, so the
 * MCV list of the expression is the complete distribution of groups.  No
 * query clause contains the expression, so the core never applies the
 * object by itself; only pg_1cref reads it.
 *
 * The creation machinery is taken from pg_refstats: new tables and new
 * columns are remembered by object_access_hook and processed by
 * ProcessUtility_hook after the command that created them, in a
 * subtransaction that turns any error into a WARNING (the command itself
 * must never fail for 1C).  Objects on permanent tables carry a comment and
 * an AUTO dependency on the extension; objects on temporary tables live in
 * the session's temporary schema and carry neither.
 *
 * The SQL text avoids backslashes (1C runs with standard_conforming_strings
 * = off) and qualifies every operator and function with pg_catalog.
 *
 * Copyright (c) 2026, Andrei Lepikhov
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/relation.h"
#include "access/xact.h"
#include "catalog/catalog.h"
#include "catalog/dependency.h"
#include "catalog/namespace.h"
#include "catalog/objectaccess.h"
#include "catalog/objectaddress.h"
#include "catalog/pg_class.h"
#include "catalog/pg_extension.h"
#include "catalog/pg_statistic_ext.h"
#include "catalog/pg_type_d.h"
#include "commands/comment.h"
#include "commands/defrem.h"
#include "commands/extension.h"
#include "executor/spi.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "nodes/nodeFuncs.h"
#include "storage/lmgr.h"
#include "tcop/utility.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/syscache.h"
#include "utils/varlena.h"

#include "pg_1cref.h"

#define STAT_COMMENT	MODULE_NAME " - reference group statistics"
#define STAT_LABEL		"1cgrp"

PG_FUNCTION_INFO_V1(pg_1cref_build);

/* GUCs */
static bool create_statistics = true;
static bool permanent_tables = true;
static bool temp_tables = true;

static object_access_hook_type prev_object_access_hook = NULL;
static ProcessUtility_hook_type prev_ProcessUtility_hook = NULL;

typedef struct Candidate
{
	Oid			relid;
	int			nestlevel;
} Candidate;

static List *candidates = NIL;	/* in TopMemoryContext */

/* ------------------------------------------------------------------------
 * The group expression
 * ------------------------------------------------------------------------
 */
static bool
collect_attnos_walker(Node *node, Bitmapset **attnos)
{
	if (node == NULL)
		return false;
	if (IsA(node, Var))
	{
		Var		   *v = (Var *) node;

		if (v->varlevelsup == 0 && v->varattno > 0)
			*attnos = bms_add_member(*attnos, v->varattno);
		return false;
	}
	return expression_tree_walker(node, collect_attnos_walker, attnos);
}

static Bitmapset *
field_attnos(const RefField *f)
{
	Bitmapset  *s = bms_make_singleton(f->refatt);

	if (f->kindatt)
		s = bms_add_member(s, f->kindatt);
	if (f->typeatt)
		s = bms_add_member(s, f->typeatt);
	return s;
}

/*
 * Is expr the group expression of field f?  Identified by its result type
 * and by the columns it reads: exactly the field's columns.
 */
bool
p1c_is_group_expr(Node *expr, const RefField *f)
{
	Bitmapset  *attnos = NULL;
	Bitmapset  *want;
	bool		result;

	if (expr == NULL || exprType(expr) != BYTEAOID)
		return false;
	(void) collect_attnos_walker(expr, &attnos);
	want = field_attnos(f);
	result = bms_equal(attnos, want);
	bms_free(attnos);
	bms_free(want);
	return result;
}

/* the SQL text of the group expression, without outer parentheses */
static char *
group_expr_sql(TupleDesc desc, const RefField *f)
{
	StringInfoData s;
	const char *ref = quote_identifier(NameStr(TupleDescAttr(desc, f->refatt - 1)->attname));

	initStringInfo(&s);
	if (f->typeatt)
		appendStringInfo(&s, "%s OPERATOR(pg_catalog.||) ",
						 quote_identifier(NameStr(TupleDescAttr(desc, f->typeatt - 1)->attname)));
	if (f->kindatt)
		appendStringInfo(&s, "%s OPERATOR(pg_catalog.||) ",
						 quote_identifier(NameStr(TupleDescAttr(desc, f->kindatt - 1)->attname)));
	appendStringInfo(&s,
					 "CASE WHEN %s OPERATOR(pg_catalog.=) pg_catalog.decode('%0*d', 'hex') "
					 "THEN pg_catalog.decode('00', 'hex') "
					 "WHEN %s IS NOT NULL THEN pg_catalog.decode('01', 'hex') END",
					 ref, REF_LEN * 2, 0, ref);
	return s.data;
}

/* ------------------------------------------------------------------------
 * Creating objects
 * ------------------------------------------------------------------------
 */
static bool
is_our_statistics(Oid statoid)
{
	char	   *comment = GetComment(statoid, StatisticExtRelationId, 0);

	return comment != NULL && strcmp(comment, STAT_COMMENT) == 0;
}

/* does the relation already have a single-expression object on this field? */
static bool
field_has_statistics(Relation rel, const RefField *f)
{
	List	   *stats = RelationGetStatExtList(rel);
	ListCell   *lc;
	bool		found = false;

	foreach(lc, stats)
	{
		HeapTuple	tup;
		Form_pg_statistic_ext form;
		Datum		d;
		bool		isnull;

		tup = SearchSysCache1(STATEXTOID, ObjectIdGetDatum(lfirst_oid(lc)));
		if (!HeapTupleIsValid(tup))
			continue;
		form = (Form_pg_statistic_ext) GETSTRUCT(tup);
		d = SysCacheGetAttr(STATEXTOID, tup, Anum_pg_statistic_ext_stxexprs, &isnull);
		if (!isnull && form->stxkeys.dim1 == 0)
		{
			List	   *exprs = (List *) stringToNode(TextDatumGetCString(d));

			if (list_length(exprs) == 1 && p1c_is_group_expr(linitial(exprs), f))
				found = true;
		}
		ReleaseSysCache(tup);
		if (found)
			break;
	}
	list_free(stats);
	return found;
}

/* a free name in the namespace: <rel>_<field>_1cgrp, 1cgrp1, ... */
static char *
choose_stat_name(const char *relname, const char *prefix, Oid nspid)
{
	char		label[NAMEDATALEN];
	int			pass = 0;

	strlcpy(label, STAT_LABEL, sizeof(label));
	for (;;)
	{
		char	   *name = makeObjectName(relname, prefix, label);

		if (!SearchSysCacheExists2(STATEXTNAMENSP, CStringGetDatum(name),
								   ObjectIdGetDatum(nspid)))
			return name;
		pfree(name);
		snprintf(label, sizeof(label), "%s%d", STAT_LABEL, ++pass);
	}
}

static bool
create_group_statistics(Relation rel, const RefField *f)
{
	bool		is_temp = RelationUsesLocalBuffers(rel);
	Oid			nspid = RelationGetNamespace(rel);
	char	   *nspname;
	char	   *relname;
	char	   *expr;
	char	   *statname;
	StringInfoData sql;
	int			ret;
	Oid			statoid;

	if (f->form == FORM_SINGLE || field_has_statistics(rel, f))
		return false;

	/* copy names now: CommandCounterIncrement() may rebuild the relcache entry */
	nspname = get_namespace_name(nspid);
	relname = pstrdup(RelationGetRelationName(rel));
	expr = group_expr_sql(RelationGetDescr(rel), f);
	statname = choose_stat_name(relname, f->prefix, nspid);

	initStringInfo(&sql);
	appendStringInfo(&sql, "CREATE STATISTICS %s ON (%s) FROM %s",
					 quote_qualified_identifier(nspname, statname), expr,
					 quote_qualified_identifier(nspname, relname));

	if (SPI_connect() != SPI_OK_CONNECT)
		elog(ERROR, "SPI_connect failed");
	ret = SPI_execute(sql.data, false, 0);
	if (ret != SPI_OK_UTILITY)
		elog(ERROR, "%s: SPI_execute returned %d for \"%s\"", MODULE_NAME, ret, sql.data);
	SPI_finish();
	CommandCounterIncrement();

	statoid = get_statistics_object_oid(list_make2(makeString(nspname),
												   makeString(statname)),
										false);
	if (!is_temp)
	{
		Oid			extoid = get_extension_oid(MODULE_NAME, true);
		ObjectAddress obj;

		ObjectAddressSet(obj, StatisticExtRelationId, statoid);
		CreateComments(statoid, StatisticExtRelationId, 0, STAT_COMMENT);
		if (OidIsValid(extoid))
		{
			ObjectAddress ext;

			ObjectAddressSet(ext, ExtensionRelationId, extoid);
			recordDependencyOn(&obj, &ext, DEPENDENCY_AUTO);
		}
		CommandCounterIncrement();
	}

	elog(DEBUG1, "%s: created statistics %s.%s", MODULE_NAME, nspname, statname);
	pfree(sql.data);
	return true;
}

/*
 * Process one relation as its owner, inside a security-restricted operation
 * with GUC changes local to it.  Returns the number of objects created.
 */
static int
process_relation(Oid relid, bool forced, bool temp_ok)
{
	Relation	rel;
	List	   *fields;
	ListCell   *lc;
	int			created = 0;
	bool		is_temp;
	Oid			save_userid;
	int			save_sec_context;
	int			save_nestlevel;

	rel = try_relation_open(relid, AccessShareLock);
	if (rel == NULL)
		return 0;
	if ((rel->rd_rel->relkind != RELKIND_RELATION &&
		 rel->rd_rel->relkind != RELKIND_PARTITIONED_TABLE) ||
		IsCatalogNamespace(RelationGetNamespace(rel)) ||
		IsToastNamespace(RelationGetNamespace(rel)))
	{
		relation_close(rel, AccessShareLock);
		return 0;
	}

	is_temp = RelationUsesLocalBuffers(rel);
	if (!forced &&
		((is_temp && (!temp_tables || !temp_ok)) || (!is_temp && !permanent_tables)))
	{
		relation_close(rel, AccessShareLock);
		return 0;
	}

	fields = find_ref_fields(rel);
	if (fields == NIL)
	{
		relation_close(rel, AccessShareLock);
		return 0;
	}

	/* the lock CREATE STATISTICS takes anyway; serializes concurrent builds */
	LockRelationOid(relid, ShareUpdateExclusiveLock);

	GetUserIdAndSecContext(&save_userid, &save_sec_context);
	SetUserIdAndSecContext(rel->rd_rel->relowner,
						   save_sec_context | SECURITY_RESTRICTED_OPERATION);
	save_nestlevel = NewGUCNestLevel();
	RestrictSearchPath();

	foreach(lc, fields)
	{
		if (create_group_statistics(rel, (RefField *) lfirst(lc)))
			created++;
	}

	AtEOXact_GUC(false, save_nestlevel);
	SetUserIdAndSecContext(save_userid, save_sec_context);

	/* build_all() walks every table: don't keep locks where nothing changed */
	if (created == 0)
		UnlockRelationOid(relid, ShareUpdateExclusiveLock);
	relation_close(rel, AccessShareLock);
	return created;
}

/* Tantor's in-memory catalog for temporary tables: don't add catalog rows */
static bool
temp_tables_allowed(void)
{
	const char *memcat = GetConfigOption("enable_temp_memory_catalog", true, false);

	return !(memcat != NULL && strcmp(memcat, "on") == 0);
}

/* cheap pre-check: a table we handle, with at least one field needing an object */
static bool
relation_needs_work(Oid relid, bool temp_ok)
{
	char		relkind = get_rel_relkind(relid);
	char		persistence;
	Relation	rel;
	List	   *fields;
	ListCell   *lc;
	bool		result = false;

	if (relkind != RELKIND_RELATION && relkind != RELKIND_PARTITIONED_TABLE)
		return false;
	persistence = get_rel_persistence(relid);
	if (persistence == RELPERSISTENCE_TEMP ? (!temp_tables || !temp_ok) : !permanent_tables)
		return false;

	rel = try_relation_open(relid, AccessShareLock);
	if (rel == NULL)
		return false;
	fields = find_ref_fields(rel);
	foreach(lc, fields)
	{
		if (((RefField *) lfirst(lc))->form != FORM_SINGLE)
			result = true;
	}
	relation_close(rel, AccessShareLock);
	return result;
}

/* never break the command that created the table: errors become warnings */
static void
process_relation_safely(Oid relid, bool temp_ok)
{
	MemoryContext oldcontext = CurrentMemoryContext;
	ResourceOwner oldowner = CurrentResourceOwner;

	BeginInternalSubTransaction(NULL);
	MemoryContextSwitchTo(oldcontext);

	PG_TRY();
	{
		(void) process_relation(relid, false, temp_ok);
		ReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(oldcontext);
		CurrentResourceOwner = oldowner;
	}
	PG_CATCH();
	{
		ErrorData  *edata;
		char	   *relname;

		MemoryContextSwitchTo(oldcontext);
		edata = CopyErrorData();
		FlushErrorState();
		RollbackAndReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(oldcontext);
		CurrentResourceOwner = oldowner;

		relname = get_rel_name(relid);
		ereport(WARNING,
				(errmsg("%s: could not create statistics on table \"%s\": %s",
						MODULE_NAME, relname ? relname : "?", edata->message),
				 errhint("The table itself was created.")));
		FreeErrorData(edata);
	}
	PG_END_TRY();
}

/* ------------------------------------------------------------------------
 * Hooks
 * ------------------------------------------------------------------------
 */
static void
xact_callback(XactEvent event, void *arg)
{
	switch (event)
	{
		case XACT_EVENT_COMMIT:
		case XACT_EVENT_PARALLEL_COMMIT:
		case XACT_EVENT_PREPARE:
		case XACT_EVENT_ABORT:
		case XACT_EVENT_PARALLEL_ABORT:
			list_free_deep(candidates);
			candidates = NIL;
			break;
		default:
			break;
	}
}

static void
subxact_callback(SubXactEvent event, SubTransactionId mySubid,
				 SubTransactionId parentSubid, void *arg)
{
	int			level = GetCurrentTransactionNestLevel();
	ListCell   *lc;

	foreach(lc, candidates)
	{
		Candidate  *c = (Candidate *) lfirst(lc);

		if (c->nestlevel < level)
			continue;
		if (event == SUBXACT_EVENT_ABORT_SUB)
		{
			candidates = foreach_delete_current(candidates, lc);
			pfree(c);
		}
		else if (event == SUBXACT_EVENT_COMMIT_SUB)
			c->nestlevel = level - 1;
	}
}

/*
 * Remember relations created by the current command, and relations that got
 * or lost a column.  Nothing can be done here: the object is not complete.
 */
static void
p1c_object_access(ObjectAccessType access, Oid classId, Oid objectId,
				  int subId, void *arg)
{
	ListCell   *lc;

	if (prev_object_access_hook)
		(*prev_object_access_hook) (access, classId, objectId, subId, arg);

	if (classId != RelationRelationId)
		return;
	if (access != OAT_POST_CREATE && !(access == OAT_DROP && subId > 0))
		return;
	if (!create_statistics || !IsNormalProcessingMode())
		return;

	foreach(lc, candidates)
	{
		if (((Candidate *) lfirst(lc))->relid == objectId)
			return;
	}
	{
		MemoryContext oldctx = MemoryContextSwitchTo(TopMemoryContext);
		Candidate  *c = palloc(sizeof(Candidate));

		c->relid = objectId;
		c->nestlevel = GetCurrentTransactionNestLevel();
		candidates = lappend(candidates, c);
		MemoryContextSwitchTo(oldctx);
	}
}

/*
 * CREATE STATISTICS naming an object we created ourselves on the same table:
 * what a restore from pg_dump does after CREATE TABLE has fired the module.
 * Let the explicit definition win: drop ours, so the command succeeds.
 */
static void
yield_to_explicit_statistics(CreateStatsStmt *stmt)
{
	char	   *schemaname;
	char	   *statname;
	Oid			nspid;
	Oid			statoid;
	Oid			relid;
	RangeVar   *rv;
	HeapTuple	tup;
	bool		same;

	if (stmt->defnames == NIL || stmt->if_not_exists ||
		list_length(stmt->relations) != 1 || list_length(stmt->exprs) != 1)
		return;
	rv = (RangeVar *) linitial(stmt->relations);
	if (!IsA(rv, RangeVar))
		return;

	/* restores qualify names, and never restore temporary tables */
	DeconstructQualifiedName(stmt->defnames, &schemaname, &statname);
	if (schemaname == NULL || strcmp(schemaname, "pg_temp") == 0)
		return;
	nspid = get_namespace_oid(schemaname, true);
	if (!OidIsValid(nspid))
		return;
	statoid = GetSysCacheOid2(STATEXTNAMENSP, Anum_pg_statistic_ext_oid,
							  CStringGetDatum(statname), ObjectIdGetDatum(nspid));
	if (!OidIsValid(statoid) || !is_our_statistics(statoid))
		return;

	LockDatabaseObject(StatisticExtRelationId, statoid, 0, AccessExclusiveLock);
	relid = RangeVarGetRelid(rv, ShareUpdateExclusiveLock, true);
	tup = SearchSysCache1(STATEXTOID, ObjectIdGetDatum(statoid));
	same = HeapTupleIsValid(tup) && OidIsValid(relid) &&
		((Form_pg_statistic_ext) GETSTRUCT(tup))->stxrelid == relid &&
		is_our_statistics(statoid) &&
		object_ownercheck(RelationRelationId, relid, GetUserId());
	if (HeapTupleIsValid(tup))
		ReleaseSysCache(tup);

	if (same)
	{
		ObjectAddress obj;

		ObjectAddressSet(obj, StatisticExtRelationId, statoid);
		performDeletion(&obj, DROP_RESTRICT, PERFORM_DELETION_INTERNAL);
		CommandCounterIncrement();
	}
	else
		UnlockDatabaseObject(StatisticExtRelationId, statoid, 0, AccessExclusiveLock);
}

static void
p1c_ProcessUtility(PlannedStmt *pstmt, const char *queryString,
				   bool readOnlyTree, ProcessUtilityContext context,
				   ParamListInfo params, QueryEnvironment *queryEnv,
				   DestReceiver *dest, QueryCompletion *qc)
{
	List	   *todo;
	ListCell   *lc;

	if (IsA(pstmt->utilityStmt, CreateStatsStmt) && IsNormalProcessingMode())
		yield_to_explicit_statistics((CreateStatsStmt *) pstmt->utilityStmt);

	if (prev_ProcessUtility_hook)
		(*prev_ProcessUtility_hook) (pstmt, queryString, readOnlyTree, context,
									 params, queryEnv, dest, qc);
	else
		standard_ProcessUtility(pstmt, queryString, readOnlyTree, context,
								params, queryEnv, dest, qc);

	if (candidates == NIL)
		return;

	/* take the list over: our own CREATE STATISTICS comes through here too */
	todo = candidates;
	candidates = NIL;

	if (!IsTransactionState() || !create_statistics ||
		!IsNormalProcessingMode() || IsBinaryUpgrade || creating_extension)
	{
		list_free_deep(todo);
		return;
	}

	PG_TRY();
	{
		bool		temp_ok = temp_tables_allowed();

		foreach(lc, todo)
		{
			Oid			relid = ((Candidate *) lfirst(lc))->relid;

			if (relation_needs_work(relid, temp_ok))
				process_relation_safely(relid, temp_ok);
		}
	}
	PG_FINALLY();
	{
		list_free_deep(todo);
	}
	PG_END_TRY();
}

/*
 * pg_1cref_build(rel regclass) returns integer
 *
 * Create group statistics on all reference fields of an existing table,
 * regardless of the automatic-mode settings.  Fields that already have an
 * object are skipped.  Returns the number of objects created.
 */
Datum
pg_1cref_build(PG_FUNCTION_ARGS)
{
	Oid			relid = PG_GETARG_OID(0);
	char		relkind = get_rel_relkind(relid);

	if (relkind == '\0')
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_TABLE),
				 errmsg("relation with OID %u does not exist", relid)));
	if (!object_ownercheck(RelationRelationId, relid, GetUserId()))
		aclcheck_error(ACLCHECK_NOT_OWNER, get_relkind_objtype(relkind),
					   get_rel_name(relid));

	PG_RETURN_INT32(process_relation(relid, true, true));
}

void
p1c_groupstats_init(void)
{
	DefineCustomBoolVariable(MODULE_NAME ".create_statistics",
							 "Create group statistics on reference fields of new tables.",
							 NULL,
							 &create_statistics,
							 true,
							 PGC_USERSET,
							 0,
							 NULL, NULL, NULL);
	DefineCustomBoolVariable(MODULE_NAME ".permanent_tables",
							 "Create group statistics on permanent (and unlogged) tables.",
							 NULL,
							 &permanent_tables,
							 true,
							 PGC_USERSET,
							 0,
							 NULL, NULL, NULL);
	DefineCustomBoolVariable(MODULE_NAME ".temp_tables",
							 "Create group statistics on temporary tables.",
							 "Has no effect while Tantor's enable_temp_memory_catalog is on.",
							 &temp_tables,
							 true,
							 PGC_USERSET,
							 0,
							 NULL, NULL, NULL);

	prev_object_access_hook = object_access_hook;
	object_access_hook = p1c_object_access;
	prev_ProcessUtility_hook = ProcessUtility_hook;
	ProcessUtility_hook = p1c_ProcessUtility;

	RegisterXactCallback(xact_callback, NULL);
	RegisterSubXactCallback(subxact_callback, NULL);
}
