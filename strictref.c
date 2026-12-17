/*-------------------------------------------------------------------------
 *
 * strictref.c
 *	  Strict references: single-kind reference fields whose target table is
 *	  named by 1C's own description of the database (table "dbschema").
 *
 * dbschema holds one row: the structure of the infobase as a text of nested
 * lists in braces (UTF-8 with a BOM, about 11 MB on a large ERP database):
 *
 *	 {0,{<n>, <table>, <table>, ...}}
 *	 table:  {"AccumRg50748","N",50748,"",{<nfields>,<field>,...},
 *			  {<nsub>,<subtable>,...},{<indexes>},...}
 *	 subtable (tabular section): {"VT77527","I",0,"Document1328",{...},...}
 *	 field:  {"Fld50749",0,{<ntypes>,<type>,...},"",0}
 *	 type:   {"R",0,0,"Reference298",3}
 *
 * A field of exactly one type "R" with a target and flag 3 is a reference
 * to one kind of object: column "_" + lower(name) + "rref", target table
 * "_" + lower(target).  Flag 2 marks the table's own id, flag 4 (no target)
 * a reference to several kinds.  A tabular section also refers to its owner
 * by "_<owner>_idrref", which dbschema does not list as a field.  The format
 * is not documented; it is read here as it was found on a real database.
 *
 * When a configuration extension adds to a borrowed object, the platform
 * moves the object's data to a table with the same name plus "x1"; dbschema
 * keeps the old name.  A table "<name>x1" is looked up under "<name>", and a
 * target "<name>" resolves to "<name>x1" when that table exists.
 *
 * Two caches, both per backend and never invalidated: the structure of
 * permanent tables changes rarely, and what the planner knows about it is
 * refreshed by a restart.
 *
 *	 - the index of dbschema: base table name -> (column, target name), read
 *	   once, when the first permanent table is asked about;
 *	 - the strict references of a table by its OID: (attnum, target OID),
 *	   built from the index and the catalog on first use.
 *
 * Temporary tables are not described in dbschema and are not cached.
 *
 * Copyright (c) 2026, Andrei Lepikhov
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <ctype.h>

#include "access/table.h"
#include "access/tableam.h"
#include "catalog/catalog.h"
#include "catalog/namespace.h"
#include "catalog/pg_class_d.h"
#include "catalog/pg_type_d.h"
#include "executor/tuptable.h"
#include "fmgr.h"
#include "funcapi.h"
#include "utils/builtins.h"
#include "utils/catcache.h"
#include "utils/hsearch.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "storage/lmgr.h"
#include "utils/snapmgr.h"

#include "pg_1cref.h"

PG_FUNCTION_INFO_V1(pg_1cref_strict_refs);

/* the index of dbschema */
typedef struct SchemaRef
{
	char	   *column;
	char	   *target;			/* base name of the target table */
} SchemaRef;

typedef struct SchemaEntry
{
	char		name[NAMEDATALEN];	/* key: base name of the table */
	int			nrefs;
	SchemaRef  *refs;
} SchemaEntry;

/* strict references of a table */
typedef struct StrictEntry
{
	Oid			relid;			/* key */
	StrictRefs *refs;
} StrictEntry;

static MemoryContext strict_cxt = NULL;
static HTAB *schema_index = NULL;
static bool schema_loaded = false;
static Oid	schema_nsp = InvalidOid;
static HTAB *strict_cache = NULL;
static StrictRefs no_refs = {0};

/* ------------------------------------------------------------------------
 * Reading the text of dbschema
 * ------------------------------------------------------------------------
 */
typedef struct Cursor
{
	const char *p;
	const char *end;			/* the text is NUL-terminated at end */
	bool		error;
	int			depth;			/* of skipped lists */
} Cursor;

#define MAX_SKIP_DEPTH	64

static void
skip_ws(Cursor *c)
{
	while (c->p < c->end && isspace((unsigned char) *c->p))
		c->p++;
}

static bool
at(Cursor *c, char ch)
{
	skip_ws(c);
	return !c->error && c->p < c->end && *c->p == ch;
}

static void
expect(Cursor *c, char ch)
{
	if (at(c, ch))
		c->p++;
	else
		c->error = true;
}

/* a quoted string; "" inside stands for one quote; truncated to buflen - 1 */
static void
read_str(Cursor *c, char *buf, int buflen)
{
	int			n = 0;

	buf[0] = '\0';
	if (!at(c, '"'))
	{
		c->error = true;
		return;
	}
	c->p++;
	while (c->p < c->end)
	{
		if (*c->p == '"')
		{
			if (c->p + 1 < c->end && c->p[1] == '"')
			{
				if (n < buflen - 1)
					buf[n++] = '"';
				c->p += 2;
				continue;
			}
			c->p++;
			buf[n] = '\0';
			return;
		}
		if (n < buflen - 1)
			buf[n++] = *c->p;
		c->p++;
	}
	c->error = true;
}

/* a number */
static long
read_num(Cursor *c)
{
	char	   *e;
	long		v;

	skip_ws(c);
	if (c->error || c->p >= c->end)
	{
		c->error = true;
		return 0;
	}
	v = strtol(c->p, &e, 10);
	if (e == c->p)
		c->error = true;
	else
		c->p = e;
	return v;
}

static void skip_value(Cursor *c);

/* the remaining elements of a list, and its closing brace */
static void
skip_rest(Cursor *c)
{
	while (!c->error && at(c, ','))
	{
		c->p++;
		skip_value(c);
	}
	expect(c, '}');
}

static void
skip_value(Cursor *c)
{
	char		dummy[1];

	skip_ws(c);
	if (c->error || c->p >= c->end)
	{
		c->error = true;
		return;
	}
	if (*c->p == '"')
		read_str(c, dummy, 1);
	else if (*c->p == '{')
	{
		if (++c->depth > MAX_SKIP_DEPTH)
		{
			c->error = true;
			return;
		}
		c->p++;
		if (at(c, '}'))
			c->p++;
		else
		{
			skip_value(c);
			skip_rest(c);
		}
		c->depth--;
	}
	else
	{
		while (c->p < c->end && *c->p != ',' && *c->p != '}')
			c->p++;
	}
}

/* lower(prefix || s || suffix), truncated to NAMEDATALEN - 1 bytes */
static void
lower_into(char *dst, const char *prefix, const char *s, const char *suffix)
{
	char		buf[NAMEDATALEN * 3];

	snprintf(buf, sizeof(buf), "%s%s%s", prefix, s, suffix);
	for (char *q = buf; *q; q++)
		*q = pg_ascii_tolower((unsigned char) *q);
	strlcpy(dst, buf, NAMEDATALEN);
}

/* {"R",0,0,"Reference298",3}: true if it is a reference to one kind */
static bool
read_type(Cursor *c, char *target)
{
	char		letter[8];
	long		flag;

	target[0] = '\0';
	expect(c, '{');
	read_str(c, letter, sizeof(letter));
	expect(c, ',');
	skip_value(c);				/* length */
	expect(c, ',');
	skip_value(c);				/* precision */
	expect(c, ',');
	read_str(c, target, NAMEDATALEN);
	expect(c, ',');
	flag = read_num(c);
	skip_rest(c);
	return !c->error && strcmp(letter, "R") == 0 && target[0] != '\0' && flag == 3;
}

/* {"Fld50749",0,{1,{"R",0,0,"Reference298",3}},"",0} */
static void
read_field(Cursor *c, List **refs)
{
	char		name[NAMEDATALEN];
	char		target[NAMEDATALEN];
	long		ntypes;
	bool		strict = false;

	expect(c, '{');
	read_str(c, name, sizeof(name));
	expect(c, ',');
	skip_value(c);
	expect(c, ',');
	expect(c, '{');
	ntypes = read_num(c);
	for (long i = 0; i < ntypes && !c->error; i++)
	{
		expect(c, ',');
		if (read_type(c, target) && ntypes == 1)
			strict = true;
	}
	skip_rest(c);				/* the list of types */
	skip_rest(c);				/* the field */
	if (strict && !c->error)
	{
		SchemaRef  *r = palloc(sizeof(SchemaRef));

		r->column = palloc(NAMEDATALEN);
		r->target = palloc(NAMEDATALEN);
		lower_into(r->column, "_", name, "rref");
		lower_into(r->target, "_", target, "");
		*refs = lappend(*refs, r);
	}
}

static void
add_table(const char *base, List *refs)
{
	SchemaEntry *e;
	bool		found;
	ListCell   *lc;
	int			i = 0;

	if (refs == NIL)
		return;
	e = hash_search(schema_index, base, HASH_ENTER, &found);
	if (found)
		return;					/* the first description wins */
	e->nrefs = list_length(refs);
	e->refs = MemoryContextAlloc(strict_cxt, sizeof(SchemaRef) * e->nrefs);
	foreach(lc, refs)
	{
		SchemaRef  *r = lfirst(lc);

		e->refs[i].column = MemoryContextStrdup(strict_cxt, r->column);
		e->refs[i].target = MemoryContextStrdup(strict_cxt, r->target);
		i++;
	}
}

/* a table and its tabular sections */
static void
read_table(Cursor *c, int depth)
{
	char		name[NAMEDATALEN];
	char		kind[8];
	char		owner[NAMEDATALEN];
	char		base[NAMEDATALEN];
	List	   *refs = NIL;
	long		n;

	if (depth > 2)
	{
		c->error = true;
		return;
	}
	expect(c, '{');
	read_str(c, name, sizeof(name));
	expect(c, ',');
	read_str(c, kind, sizeof(kind));
	expect(c, ',');
	skip_value(c);
	expect(c, ',');
	read_str(c, owner, sizeof(owner));
	expect(c, ',');

	expect(c, '{');
	n = read_num(c);
	for (long i = 0; i < n && !c->error; i++)
	{
		expect(c, ',');
		read_field(c, &refs);
	}
	skip_rest(c);

	if (owner[0] != '\0')
	{
		/* a tabular section: "_<owner>_<name>", refers to its owner */
		SchemaRef  *r = palloc(sizeof(SchemaRef));
		char		mid[NAMEDATALEN * 2];

		snprintf(mid, sizeof(mid), "%s_%s", owner, name);
		lower_into(base, "_", mid, "");
		r->column = palloc(NAMEDATALEN);
		r->target = palloc(NAMEDATALEN);
		lower_into(r->column, "_", owner, "_idrref");
		lower_into(r->target, "_", owner, "");
		refs = lappend(refs, r);
	}
	else
		lower_into(base, "_", name, "");
	if (!c->error)
		add_table(base, refs);

	/* tabular sections */
	expect(c, ',');
	expect(c, '{');
	n = read_num(c);
	for (long i = 0; i < n && !c->error; i++)
	{
		expect(c, ',');
		read_table(c, depth + 1);
	}
	skip_rest(c);
	skip_rest(c);				/* the rest of the table */
}

static void
parse_schema(const char *text, int len)
{
	Cursor		c;
	long		n;

	c.p = text;
	c.end = text + len;
	c.error = false;
	c.depth = 0;
	if (len >= 3 && memcmp(text, "\xef\xbb\xbf", 3) == 0)
		c.p += 3;
	expect(&c, '{');
	skip_value(&c);
	expect(&c, ',');
	expect(&c, '{');
	n = read_num(&c);
	for (long i = 0; i < n && !c.error; i++)
	{
		expect(&c, ',');
		read_table(&c, 1);
	}
	if (c.error)
		ereport(WARNING,
				(errmsg("%s: cannot read dbschema at offset %ld, strict references stop there",
						MODULE_NAME, (long) (c.p - text))));
}

/*
 * Read dbschema of namespace nsp into the index.  Returns false when it
 * cannot be read now (no active snapshot, the table is locked by someone
 * else): the caller tries again later.  A namespace without dbschema is not
 * a 1C database; the index stays empty and that is final only for it.
 */
static bool
load_schema(Oid nsp)
{
	Oid			relid;
	Relation	rel;
	TupleDesc	desc;
	AttrNumber	att;
	TableScanDesc scan;
	TupleTableSlot *slot;
	MemoryContext tmp,
				old;

	relid = get_relname_relid("dbschema", nsp);
	if (!OidIsValid(relid) || get_rel_relkind(relid) != RELKIND_RELATION)
		return true;			/* nothing to read here */
	if (!ActiveSnapshotSet())
		return false;

	/* do not wait in the planner: a configuration update may hold it */
	if (!ConditionalLockRelationOid(relid, AccessShareLock))
		return false;

	tmp = AllocSetContextCreate(CurrentMemoryContext, MODULE_NAME " dbschema",
								ALLOCSET_DEFAULT_SIZES);
	old = MemoryContextSwitchTo(tmp);
	rel = table_open(relid, NoLock);
	desc = RelationGetDescr(rel);
	att = InvalidAttrNumber;
	for (int i = 0; i < desc->natts; i++)
	{
		Form_pg_attribute a = TupleDescAttr(desc, i);

		if (!a->attisdropped && a->atttypid == BYTEAOID &&
			strcmp(NameStr(a->attname), "serializeddata") == 0)
			att = a->attnum;
	}
	if (att != InvalidAttrNumber)
	{
		scan = table_beginscan(rel, GetActiveSnapshot(), 0, NULL);
		slot = table_slot_create(rel, NULL);
		if (table_scan_getnextslot(scan, ForwardScanDirection, slot))
		{
			bool		isnull;
			Datum		d = slot_getattr(slot, att, &isnull);

			if (!isnull)
			{
				bytea	   *b = DatumGetByteaPP(d);
				int			len = VARSIZE_ANY_EXHDR(b);
				char	   *text = palloc(len + 1);

				memcpy(text, VARDATA_ANY(b), len);
				text[len] = '\0';
				parse_schema(text, len);
			}
		}
		ExecDropSingleTupleTableSlot(slot);
		table_endscan(scan);
	}
	table_close(rel, AccessShareLock);
	MemoryContextSwitchTo(old);
	MemoryContextDelete(tmp);
	schema_loaded = true;
	schema_nsp = nsp;
	return true;
}

/* ------------------------------------------------------------------------
 * Strict references of a table
 * ------------------------------------------------------------------------
 */
static void
init_caches(void)
{
	HASHCTL		ctl;

	if (CacheMemoryContext == NULL)
		CreateCacheMemoryContext();
	strict_cxt = AllocSetContextCreate(CacheMemoryContext, MODULE_NAME " strict references",
									   ALLOCSET_DEFAULT_SIZES);
	ctl.keysize = NAMEDATALEN;
	ctl.entrysize = sizeof(SchemaEntry);
	ctl.hcxt = strict_cxt;
	schema_index = hash_create(MODULE_NAME " dbschema index", 4096, &ctl,
							   HASH_ELEM | HASH_STRINGS | HASH_CONTEXT);
	ctl.keysize = sizeof(Oid);
	ctl.entrysize = sizeof(StrictEntry);
	strict_cache = hash_create(MODULE_NAME " strict references", 1024, &ctl,
							   HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
}

/* "<name>x1" with a digit before "x1" -> "<name>" */
static void
base_name(const char *relname, char *base)
{
	size_t		len = strlen(relname);

	strlcpy(base, relname, NAMEDATALEN);
	if (len > 3 && relname[len - 2] == 'x' && relname[len - 1] == '1' &&
		isdigit((unsigned char) relname[len - 3]))
		base[len - 2] = '\0';
}

static Oid
resolve_target(const char *target, Oid nsp)
{
	char		buf[NAMEDATALEN];
	Oid			relid;

	snprintf(buf, sizeof(buf), "%sx1", target);
	relid = get_relname_relid(buf, nsp);
	return OidIsValid(relid) ? relid : get_relname_relid(target, nsp);
}

/*
 * The strict references of a permanent table, or NULL when they cannot be
 * had now (the description could not be read yet): not to be cached.
 */
static StrictRefs *
build_refs(Oid relid, const char *relname, Oid nsp)
{
	char		base[NAMEDATALEN];
	SchemaEntry *e;
	StrictRefs *r;

	if (!schema_loaded)
	{
		if (!load_schema(nsp))
			return NULL;
		if (!schema_loaded)
			return &no_refs;	/* no dbschema in this namespace */
	}
	if (nsp != schema_nsp)
		return &no_refs;
	base_name(relname, base);
	e = hash_search(schema_index, base, HASH_FIND, NULL);
	if (e == NULL)
		return &no_refs;

	r = MemoryContextAllocZero(strict_cxt,
							   offsetof(StrictRefs, refs) + sizeof(StrictRef) * e->nrefs);
	for (int i = 0; i < e->nrefs; i++)
	{
		AttrNumber	att = get_attnum(relid, e->refs[i].column);
		Oid			target;

		if (att <= 0 || get_atttype(relid, att) != BYTEAOID)
			continue;
		target = resolve_target(e->refs[i].target, nsp);
		if (!OidIsValid(target))
			continue;
		r->refs[r->n].att = att;
		r->refs[r->n].target = target;
		r->n++;
	}
	return r;
}

/*
 * The strict references of a table.  Cached attnums and target OIDs are not
 * revalidated: a caller must look anything up by them tolerantly.
 */
const StrictRefs *
p1c_strict_refs(Oid relid)
{
	StrictEntry *se;
	StrictRefs *r;
	char	   *relname;
	Oid			nsp;
	bool		found;

	if (strict_cxt == NULL)
		init_caches();
	se = hash_search(strict_cache, &relid, HASH_FIND, NULL);
	if (se != NULL)
		return se->refs;

	relname = get_rel_name(relid);
	if (relname == NULL)
		return &no_refs;		/* no such relation */
	nsp = get_rel_namespace(relid);
	if (isAnyTempNamespace(nsp))
		return &no_refs;		/* not described; not cached either */
	if (IsCatalogNamespace(nsp) || IsToastNamespace(nsp))
		r = &no_refs;
	else
		r = build_refs(relid, relname, nsp);
	if (r == NULL)
		return &no_refs;

	se = hash_search(strict_cache, &relid, HASH_ENTER, &found);
	se->refs = r;
	return r;
}

/*
 * pg_1cref_strict_refs(rel regclass) returns setof
 *	 (attname text, attnum int2, target regclass)
 */
Datum
pg_1cref_strict_refs(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	Oid			relid = PG_GETARG_OID(0);
	const StrictRefs *r;

	InitMaterializedSRF(fcinfo, 0);
	r = p1c_strict_refs(relid);
	for (int i = 0; i < r->n; i++)
	{
		Datum		values[3];
		bool		nulls[3] = {false, false, false};
		char	   *attname = get_attname(relid, r->refs[i].att, true);

		if (attname == NULL)
			continue;			/* dropped since it was cached */
		values[0] = CStringGetTextDatum(attname);
		values[1] = Int16GetDatum(r->refs[i].att);
		values[2] = ObjectIdGetDatum(r->refs[i].target);
		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
	}
	return (Datum) 0;
}
