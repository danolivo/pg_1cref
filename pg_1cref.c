/*-------------------------------------------------------------------------
 *
 * pg_1cref.c
 *	  FK-like selectivity for 1C:Enterprise reference clauses.
 *
 * Module entry point, settings, and the per-query state: get_relation_info
 * classifies the reference fields and target ids of every base relation of
 * the query being planned; the detour of clauselist_selectivity_ext()
 * (clsel.c) looks clauses up in that state.  The state is kept per
 * PlannerInfo and dropped when planner() returns at the nesting depth that
 * created it.  It is not put into root->fkey_list: the core would consume
 * such entries with its own FK formula, which knows nothing about empty
 * references.
 *
 * Copyright (c) 2026, Andrei Lepikhov
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <ctype.h>

#include "access/htup_details.h"
#include "access/relation.h"
#include "access/table.h"
#include "catalog/pg_statistic.h"
#include "catalog/pg_statistic_ext.h"
#include "catalog/pg_type_d.h"
#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "optimizer/plancat.h"
#include "optimizer/planner.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/syscache.h"
#include "utils/typcache.h"

#include "pg_1cref.h"

PG_MODULE_MAGIC_EXT(.name = "pg_1cref", .version = "0.1");

void		_PG_init(void);

PG_FUNCTION_INFO_V1(pg_1cref_status);
PG_FUNCTION_INFO_V1(pg_1cref_fields);

/* GUCs */
bool		p1c_enabled = true;
bool		p1c_trace = false;
double		p1c_debug_group_sel = -1.0;

static planner_hook_type prev_planner_hook = NULL;
static get_relation_info_hook_type prev_get_relation_info_hook = NULL;

MemoryContext p1c_qctx = NULL;
static List *qstates = NIL;
static int	planner_depth = 0;

/* ------------------------------------------------------------------------
 * Per-query state
 * ------------------------------------------------------------------------
 */
QState *
p1c_get_qstate(PlannerInfo *root, bool create)
{
	ListCell   *lc;
	QState	   *qs;

	foreach(lc, qstates)
	{
		qs = lfirst(lc);
		if (qs->root == root)
			return qs;
	}
	if (!create)
		return NULL;
	qs = MemoryContextAllocZero(p1c_qctx, sizeof(QState));
	qs->root = root;
	qs->depth = planner_depth;
	qstates = lappend(qstates, qs);
	return qs;
}

/*
 * Is the planner's entry for this relation still the one we classified?
 * query_planner() starts over after removing a useless outer join, a unique
 * semijoin or a self join: simple_rel_array is rebuilt without the removed
 * relation, so an entry from the first pass may refer to a relation that is
 * gone.
 */
bool
p1c_rel_alive(QState *qs, RelFields *rf)
{
	PlannerInfo *root = qs->root;

	return rf != NULL && rf->rti < (Index) root->simple_rel_array_size &&
		root->simple_rel_array[rf->rti] == rf->rel;
}

/* called for every Var of every clause list: O(1) */
RelFields *
p1c_find_rel(QState *qs, Index rti)
{
	RelFields  *rf = rti < (Index) qs->nbyrti ? qs->byrti[rti] : NULL;

	return p1c_rel_alive(qs, rf) ? rf : NULL;
}

/*
 * query_planner() restarted: everything derived from the first pass (the
 * classified relations and the side and pair caches) is stale.
 */
static void
reset_qstate(QState *qs)
{
	qs->rels = NIL;
	if (qs->byrti)
		memset(qs->byrti, 0, sizeof(RelFields *) * qs->nbyrti);
	qs->sides = NIL;
	qs->pairs = NIL;
}

Oid			p1c_bytea_eq_opr = InvalidOid;
Oid			p1c_bytea_ne_opr = InvalidOid;

/*
 * The OIDs of =(bytea,bytea) and <>(bytea,bytea), looked up once per
 * backend, so that the detour can dismiss a clause by comparing opno
 * instead of a syscache lookup of the operator's function.
 */
void
p1c_bytea_operators(void)
{
	if (OidIsValid(p1c_bytea_eq_opr))
		return;
	p1c_bytea_eq_opr = lookup_type_cache(BYTEAOID, TYPECACHE_EQ_OPR)->eq_opr;
	p1c_bytea_ne_opr = get_negator(p1c_bytea_eq_opr);
}

/* forget states created at this planner nesting depth or deeper */
static void
drop_qstates(int depth)
{
	List	   *keep = NIL;
	ListCell   *lc;

	if (depth <= 1)
	{
		qstates = NIL;
		MemoryContextReset(p1c_qctx);
		return;
	}
	foreach(lc, qstates)
	{
		QState	   *qs = lfirst(lc);

		if (qs->depth < depth)
			keep = lappend(keep, qs);
	}
	qstates = keep;
}

static PlannedStmt *
p1c_planner(Query *parse, const char *query_string, int cursorOptions,
			ParamListInfo boundParams)
{
	PlannedStmt *result;
	MemoryContext old;

	if (planner_depth == 0)
		p1c_stats_cleanup();
	planner_depth++;
	PG_TRY();
	{
		if (prev_planner_hook)
			result = prev_planner_hook(parse, query_string, cursorOptions, boundParams);
		else
			result = standard_planner(parse, query_string, cursorOptions, boundParams);
	}
	PG_FINALLY();
	{
		old = MemoryContextSwitchTo(p1c_qctx);
		drop_qstates(planner_depth);
		MemoryContextSwitchTo(old);
		planner_depth--;
	}
	PG_END_TRY();

	return result;
}

/* does the column hold a single value, according to its statistics? */
static bool
constant_column(Oid relid, AttrNumber att)
{
	HeapTuple	tup;
	bool		result = false;

	tup = SearchSysCache3(STATRELATTINH, ObjectIdGetDatum(relid),
						  Int16GetDatum(att), BoolGetDatum(false));
	if (HeapTupleIsValid(tup))
	{
		Form_pg_statistic st = (Form_pg_statistic) GETSTRUCT(tup);

		result = (st->stadistinct == 1.0 && st->stanullfrac == 0.0);
		ReleaseSysCache(tup);
	}
	return result;
}

/*
 * Is att unique?  A unique, unconditional, immediate index must consist of
 * att and, possibly, columns that hold a single value according to their
 * statistics: 1C builds UNIQUE (_fld<N>, _idrref) when the configuration
 * separates data areas.
 */
static bool
unique_on(RelOptInfo *rel, Oid relid, AttrNumber att)
{
	ListCell   *lc;

	foreach(lc, rel->indexlist)
	{
		IndexOptInfo *ix = lfirst(lc);
		bool		has = false,
					ok = true;

		if (!ix->unique || !ix->immediate || ix->indpred != NIL)
			continue;
		for (int k = 0; k < ix->nkeycolumns && ok; k++)
		{
			AttrNumber	key = ix->indexkeys[k];

			if (key == att)
				has = true;
			else if (key <= 0 || !constant_column(relid, key))
				ok = false;
		}
		if (has && ok)
			return true;
	}
	return false;
}

/*
 * Is the statistics object named like ours, "<...>_1cgrp" or "<...>_1cgrpN"?
 * The expression alone does not prove it: any bytea expression over the
 * same columns would match, and a hand-made one means something else.
 */
static bool
named_like_ours(Oid statoid)
{
	HeapTuple	tup = SearchSysCache1(STATEXTOID, ObjectIdGetDatum(statoid));
	const char *name;
	const char *p;
	bool		result = false;

	if (!HeapTupleIsValid(tup))
		return false;
	name = NameStr(((Form_pg_statistic_ext) GETSTRUCT(tup))->stxname);
	p = strstr(name, "_1cgrp");
	if (p != NULL)
	{
		p += strlen("_1cgrp");
		while (isdigit((unsigned char) *p))
			p++;
		result = (*p == '\0');
	}
	ReleaseSysCache(tup);
	return result;
}

/* the group statistics object of a field with built data, from rel->statlist */
static Oid
group_object(RelOptInfo *rel, const RefField *f)
{
	ListCell   *lc;

	if (f->form == FORM_SINGLE)
		return InvalidOid;
	foreach(lc, rel->statlist)
	{
		StatisticExtInfo *st = lfirst(lc);

		if (st->kind != STATS_EXT_EXPRESSIONS || st->inherit ||
			list_length(st->exprs) != 1 || !bms_is_empty(st->keys))
			continue;
		if (p1c_is_group_expr(linitial(st->exprs), f) && named_like_ours(st->statOid))
			return st->statOid;
	}
	return InvalidOid;
}

/* Classify the reference fields and the target id of a base relation. */
static void
p1c_get_relation_info(PlannerInfo *root, Oid relationObjectId,
					  bool inhparent, RelOptInfo *rel)
{
	Relation	r;
	RelFields  *rf;
	List	   *fields;
	ListCell   *lc;
	MemoryContext old;
	AttrNumber	idatt;

	if (prev_get_relation_info_hook)
		prev_get_relation_info_hook(root, relationObjectId, inhparent, rel);

	if (!p1c_enabled || planner_depth == 0 ||
		rel->reloptkind != RELOPT_BASEREL || inhparent)
		return;

	old = MemoryContextSwitchTo(p1c_qctx);
	rf = palloc0(sizeof(RelFields));
	rf->rti = rel->relid;
	rf->relid = relationObjectId;
	rf->rel = rel;

	r = table_open(relationObjectId, NoLock);	/* locked by the planner */
	fields = find_ref_fields(r);
	foreach(lc, fields)
	{
		PlanField  *pf = palloc0(sizeof(PlanField));

		pf->f = *(RefField *) lfirst(lc);
		pf->grpstat = group_object(rel, &pf->f);
		rf->fields = lappend(rf->fields, pf);
	}
	idatt = get_attnum(relationObjectId, "_idrref");
	if (idatt > 0 &&
		TupleDescAttr(RelationGetDescr(r), idatt - 1)->atttypid == BYTEAOID &&
		unique_on(rel, relationObjectId, idatt))
		rf->idatt = idatt;
	rf->has_code = table_code(RelationGetRelationName(r), &rf->code);
	table_close(r, NoLock);

	if (rf->fields != NIL || rf->idatt != 0)
	{
		QState	   *qs = p1c_get_qstate(root, true);

		/* this relation was classified before: the planner started over */
		if (rf->rti < (Index) qs->nbyrti && qs->byrti[rf->rti] != NULL)
			reset_qstate(qs);

		if (rf->rti >= (Index) qs->nbyrti)
		{
			int			n = Max(root->simple_rel_array_size, (int) rf->rti + 1);

			qs->byrti = qs->byrti ? repalloc0(qs->byrti, sizeof(RelFields *) * qs->nbyrti,
											  sizeof(RelFields *) * n)
				: palloc0(sizeof(RelFields *) * n);
			qs->nbyrti = n;
		}
		qs->byrti[rf->rti] = rf;
		qs->rels = lappend(qs->rels, rf);
	}
	MemoryContextSwitchTo(old);
}

/* ------------------------------------------------------------------------
 * SQL-callable functions
 * ------------------------------------------------------------------------
 */

/* pg_1cref_status() returns text: state of the detour in this backend */
Datum
pg_1cref_status(PG_FUNCTION_ARGS)
{
	PG_RETURN_TEXT_P(cstring_to_text(p1c_detour_status));
}

/*
 * pg_1cref_fields(rel regclass) returns setof
 *	 (field text, form text, ref text, kind text, type text)
 */
Datum
pg_1cref_fields(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	Oid			relid = PG_GETARG_OID(0);
	Relation	rel;
	TupleDesc	desc;
	List	   *fields;
	ListCell   *lc;

	InitMaterializedSRF(fcinfo, 0);

	rel = relation_open(relid, AccessShareLock);
	desc = RelationGetDescr(rel);
	fields = find_ref_fields(rel);
	foreach(lc, fields)
	{
		RefField   *f = lfirst(lc);
		Datum		values[5];
		bool		nulls[5] = {false, false, false, true, true};

		values[0] = CStringGetTextDatum(f->prefix);
		values[1] = CStringGetTextDatum(ref_form_name(f->form));
		values[2] = CStringGetTextDatum(NameStr(TupleDescAttr(desc, f->refatt - 1)->attname));
		if (f->kindatt)
		{
			values[3] = CStringGetTextDatum(NameStr(TupleDescAttr(desc, f->kindatt - 1)->attname));
			nulls[3] = false;
		}
		if (f->typeatt)
		{
			values[4] = CStringGetTextDatum(NameStr(TupleDescAttr(desc, f->typeatt - 1)->attname));
			nulls[4] = false;
		}
		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
	}
	relation_close(rel, AccessShareLock);
	return (Datum) 0;
}

void
_PG_init(void)
{
	DefineCustomBoolVariable(MODULE_NAME ".enabled",
							 "Estimate clauses on 1C references.",
							 "When off, every clause list goes to the server's own estimator unchanged.",
							 &p1c_enabled,
							 true,
							 PGC_USERSET,
							 0,
							 NULL, NULL, NULL);

	DefineCustomBoolVariable(MODULE_NAME ".trace",
							 "Report the clause groups found while planning a query.",
							 NULL,
							 &p1c_trace,
							 false,
							 PGC_USERSET,
							 0,
							 NULL, NULL, NULL);

	DefineCustomRealVariable(MODULE_NAME ".debug_group_sel",
							 "If >= 0, give every recognised clause group this selectivity.",
							 "For testing the plumbing only.",
							 &p1c_debug_group_sel,
							 -1.0, -1.0, 1.0,
							 PGC_USERSET,
							 GUC_NOT_IN_SAMPLE,
							 NULL, NULL, NULL);

	p1c_groupstats_init();

	MarkGUCPrefixReserved(MODULE_NAME);

	if (p1c_qctx == NULL)
		p1c_qctx = AllocSetContextCreate(TopMemoryContext, MODULE_NAME " query state",
										 ALLOCSET_SMALL_SIZES);

	prev_planner_hook = planner_hook;
	planner_hook = p1c_planner;
	prev_get_relation_info_hook = get_relation_info_hook;
	get_relation_info_hook = p1c_get_relation_info;

	p1c_install_detour();
}
