/*-------------------------------------------------------------------------
 *
 * refcache.c
 *	  Reference columns of a table, as the estimator sees them.
 *
 * For each table the planner asks about, the module keeps the attnums of
 * its single-kind reference columns ("<f>rref" without a kind column,
 * recognition.c) and of its key, the object id "_idrref".  Nothing is
 * known about the target of a reference: 1C compares two single-kind
 * references without a type check only when their types are equal, and a
 * reference with an id only when the id is of the referenced table.  The
 * estimator trusts that (join.c).
 *
 * Two exceptions to the naming scheme:
 *
 *	 - the change-tracking tables of exchange plans ("_...ChngR<N>") hold
 *	   the id of the changed object in "_idrref": there it is a reference,
 *	   not a key;
 *	 - a temporary table has no key: an "_idrref" column there is whatever
 *	   the query put into it.
 *
 * The cache is per backend and lazy: an entry is built from the relcache at
 * the first question about the table and dropped by the relcache
 * invalidation of that table, so DDL and DROP of temporary tables are seen
 * at once.  A relcache reset drops everything.
 *
 * Copyright (c) 2026, Andrei Lepikhov
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/relation.h"
#include "catalog/catalog.h"
#include "catalog/pg_class.h"
#include "catalog/pg_type_d.h"
#include "fmgr.h"
#include "funcapi.h"
#include "utils/builtins.h"
#include "utils/catcache.h"
#include "utils/hsearch.h"
#include "utils/inval.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"

#include "pg_1cref.h"

PG_FUNCTION_INFO_V1(pg_1cref_refs);

typedef struct RefEntry
{
	Oid			relid;			/* hash key */
	RefCols    *cols;
} RefEntry;

static MemoryContext ref_cxt = NULL;
static HTAB *ref_cache = NULL;
static bool callback_registered = false;
static RefCols no_refs = {0, 0};

static void
free_cols(RefCols *c)
{
	if (c != NULL && c != &no_refs)
		pfree(c);
}

static void
ref_cache_callback(Datum arg, Oid relid)
{
	if (ref_cache == NULL)
		return;
	if (OidIsValid(relid))
	{
		RefEntry   *e = hash_search(ref_cache, &relid, HASH_FIND, NULL);

		if (e != NULL)
		{
			free_cols(e->cols);
			hash_search(ref_cache, &relid, HASH_REMOVE, NULL);
		}
	}
	else
	{
		/* everything: the hash lives in ref_cxt and goes with it */
		MemoryContextReset(ref_cxt);
		ref_cache = NULL;
	}
}

static void
init_cache(void)
{
	HASHCTL		ctl;

	if (ref_cxt == NULL)
	{
		if (CacheMemoryContext == NULL)
			CreateCacheMemoryContext();
		ref_cxt = AllocSetContextCreate(CacheMemoryContext, "pg_1cref references",
										ALLOCSET_DEFAULT_SIZES);
	}
	if (!callback_registered)
	{
		CacheRegisterRelcacheCallback(ref_cache_callback, (Datum) 0);
		callback_registered = true;
	}
	ctl.keysize = sizeof(Oid);
	ctl.entrysize = sizeof(RefEntry);
	ctl.hcxt = ref_cxt;
	ref_cache = hash_create("pg_1cref references", 1024, &ctl,
							HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
}

/* the change-tracking table of an exchange plan: "_...chngr<N>[x<M>]" */
static bool
is_change_table(const char *relname)
{
	char		lower[NAMEDATALEN];
	int			i;

	for (i = 0; relname[i] != '\0' && i < NAMEDATALEN - 1; i++)
		lower[i] = pg_ascii_tolower((unsigned char) relname[i]);
	lower[i] = '\0';
	return lower[0] == '_' && strstr(lower, "chngr") != NULL;
}

/* a live bytea column "_idrref", or 0 */
static AttrNumber
id_column(TupleDesc desc)
{
	for (int i = 0; i < desc->natts; i++)
	{
		Form_pg_attribute a = TupleDescAttr(desc, i);

		if (!a->attisdropped && a->atttypid == BYTEAOID &&
			pg_strcasecmp(NameStr(a->attname), "_idrref") == 0)
			return a->attnum;
	}
	return 0;
}

/*
 * Build the entry of an open relation in ref_cxt.  &no_refs for a table
 * without reference columns or key.
 */
static RefCols *
build_cols(Relation rel)
{
	List	   *fields;
	ListCell   *lc;
	AttrNumber	id;
	bool		change;
	bool		temp;
	int			n = 0;
	RefCols    *c;

	if ((rel->rd_rel->relkind != RELKIND_RELATION &&
		 rel->rd_rel->relkind != RELKIND_PARTITIONED_TABLE) ||
		IsCatalogRelation(rel))
		return &no_refs;

	fields = find_ref_fields(rel);
	id = id_column(RelationGetDescr(rel));
	change = is_change_table(RelationGetRelationName(rel));
	temp = rel->rd_rel->relpersistence == RELPERSISTENCE_TEMP;

	foreach(lc, fields)
		if (((RefField *) lfirst(lc))->form == FORM_SINGLE)
			n++;
	if (change && id != 0)
		n++;
	if (n == 0 && (id == 0 || change || temp))
	{
		list_free_deep(fields);
		return &no_refs;
	}

	c = MemoryContextAllocZero(ref_cxt, offsetof(RefCols, refs) +
							   sizeof(AttrNumber) * Max(n, 1));
	c->key = (change || temp) ? 0 : id;
	if (change && id != 0)
		c->refs[c->n++] = id;
	foreach(lc, fields)
	{
		RefField   *f = lfirst(lc);

		if (f->form == FORM_SINGLE)
			c->refs[c->n++] = f->refatt;
		pfree(f->prefix);
	}
	list_free_deep(fields);
	return c;
}

/*
 * The reference columns and the key of a relation.  The result lives until
 * the next relcache invalidation: use it before anything that may accept
 * invalidation messages (a lock, a catalog read).
 */
const RefCols *
p1c_ref_cols(Oid relid)
{
	RefEntry   *e;
	Relation	rel;
	RefCols    *c;
	bool		found;

	if (ref_cache == NULL)
		init_cache();
	e = hash_search(ref_cache, &relid, HASH_FIND, NULL);
	if (e != NULL)
		return e->cols;

	/* the planner holds a lock on the relations of the query */
	rel = RelationIdGetRelation(relid);
	if (!RelationIsValid(rel))
		return &no_refs;
	c = build_cols(rel);
	RelationClose(rel);

	/* building may have accepted invalidations and reset the cache */
	if (ref_cache == NULL)
		init_cache();
	e = hash_search(ref_cache, &relid, HASH_ENTER, &found);
	if (found)
		free_cols(e->cols);
	e->cols = c;
	return c;
}

bool
p1c_is_ref(const RefCols *c, AttrNumber att)
{
	for (int i = 0; i < c->n; i++)
		if (c->refs[i] == att)
			return true;
	return false;
}

/*
 * pg_1cref_refs(rel regclass) returns setof
 *	 (attname text, attnum int2, role text)
 * role: 'key' or 'reference'
 */
Datum
pg_1cref_refs(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	Oid			relid = PG_GETARG_OID(0);
	Relation	rel;
	const RefCols *c;
	AttrNumber	key;
	int			n;
	AttrNumber *refs;

	InitMaterializedSRF(fcinfo, 0);

	rel = relation_open(relid, AccessShareLock);
	c = p1c_ref_cols(relid);
	/* a private copy: the output below reads the catalog */
	key = c->key;
	n = c->n;
	refs = palloc(sizeof(AttrNumber) * Max(n, 1));
	memcpy(refs, c->refs, sizeof(AttrNumber) * n);

	for (int i = -1; i < n; i++)
	{
		AttrNumber	att = (i < 0) ? key : refs[i];
		Datum		values[3];
		bool		nulls[3] = {false, false, false};

		if (att == 0)
			continue;
		values[0] = CStringGetTextDatum(NameStr(TupleDescAttr(RelationGetDescr(rel), att - 1)->attname));
		values[1] = Int16GetDatum(att);
		values[2] = CStringGetTextDatum(i < 0 ? "key" : "reference");
		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
	}
	relation_close(rel, AccessShareLock);
	return (Datum) 0;
}
