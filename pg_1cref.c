/*-------------------------------------------------------------------------
 *
 * pg_1cref.c
 *	  FK-like selectivity for 1C:Enterprise reference clauses.
 *
 * Module entry point, settings and SQL-callable functions.  The pieces:
 *
 *	 recognition.c	reference fields of a table, by the 1C naming scheme
 *	 refcache.c		single-kind references and keys of a table, cached
 *	 detour.c		the runtime detour of clauselist_selectivity_ext()
 *	 estimate.c		the function the detour jumps to: picks the clauses
 *	 join.c			FK-like selectivity of a join clause on references
 *
 * Copyright (c) 2026, Andrei Lepikhov
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/relation.h"
#include "fmgr.h"
#include "funcapi.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/rel.h"

#include "pg_1cref.h"

PG_MODULE_MAGIC_EXT(.name = "pg_1cref", .version = "0.1");

void		_PG_init(void);

PG_FUNCTION_INFO_V1(pg_1cref_status);
PG_FUNCTION_INFO_V1(pg_1cref_fields);

/* GUCs */
bool		p1c_enabled = true;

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

	p1c_indexcorr_init();
	p1c_parallelio_init();

	MarkGUCPrefixReserved(MODULE_NAME);

	p1c_install_detour();
}
