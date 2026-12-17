/*-------------------------------------------------------------------------
 *
 * estimate.c
 *	  Selectivity of a group of clauses on one 1C reference field.
 *
 * Every row of a reference field falls into one group: undefined, a
 * primitive type, an empty reference of kind N, a filled reference of kind
 * N, or NULL.  The distribution of groups of a base relation comes from the
 * field's group statistics object (groupstats.c), whose MCV list is the
 * complete distribution of (type, kind, empty/filled); for a single-kind
 * field without kind and type columns, from the reference column's own
 * statistics.  It is then conditioned on the relation's own restrictions on
 * the field, since the core multiplies those into the relation's rows by
 * itself.
 *
 *	 A.ref = T._idrref	FK semantics: P(filled, kind N) / |T|, and for semi
 *						and anti joins with T alone inside, times T.rows
 *	 A.ref = B.ref		empty groups match exactly, by the compared
 *						columns; filled references of a kind as in eqjoinsel:
 *						MCV matching, the rest uniform over
 *						max(nd_A(N), nd_B(N)), n_distinct clamped to |T(N)|
 *	 restrictions		the probability of the allowed groups
 *
 * Filled reference constants are left to the server: skew of filled values
 * is out of scope, and the core may know the value from its MCV list.
 *
 * Copyright (c) 2026, Andrei Lepikhov
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/genam.h"
#include "access/htup_details.h"
#include "access/table.h"
#include "catalog/pg_class.h"
#include "catalog/pg_statistic.h"
#include "catalog/pg_type_d.h"
#include "nodes/makefuncs.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "parser/parsetree.h"
#include "statistics/statistics.h"
#include "utils/fmgroids.h"
#include "utils/hsearch.h"
#include "utils/inval.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/selfuncs.h"
#include "utils/syscache.h"

#include "pg_1cref.h"

#define NO_TYPE			(-1)	/* the field has no type column */
#define NO_KIND			(-1)	/* the field has no kind column */
#define KIND_OTHER		(-2)	/* groups beyond the group object's MCV list */
#define ODD_KEY_BASE	1000	/* a value of unexpected length: base + len */

/* ------------------------------------------------------------------------
 * Keys
 * ------------------------------------------------------------------------
 */

/* a 4-byte kind as an unsigned number; a value of another length never matches */
int64
p1c_kind_key(const bytea *b)
{
	const unsigned char *p = (const unsigned char *) VARDATA_ANY(b);
	int			len = VARSIZE_ANY_EXHDR(b);

	if (len != 4)
		return -(ODD_KEY_BASE + len);
	return ((int64) p[0] << 24) | ((int64) p[1] << 16) | ((int64) p[2] << 8) | p[3];
}

/* a 1-byte type code; a value of another length gets a key of its own */
int64
p1c_type_key(const bytea *b)
{
	int			len = VARSIZE_ANY_EXHDR(b);

	if (len != 1)
		return ODD_KEY_BASE + len;
	return ((const unsigned char *) VARDATA_ANY(b))[0];
}

bool
p1c_is_empty_ref(const bytea *b)
{
	const char *p = VARDATA_ANY(b);

	if (VARSIZE_ANY_EXHDR(b) != REF_LEN)
		return false;
	for (int i = 0; i < REF_LEN; i++)
		if (p[i] != 0)
			return false;
	return true;
}

/* ------------------------------------------------------------------------
 * Distribution of one side
 * ------------------------------------------------------------------------
 */
typedef struct GroupStat
{
	int64		type;			/* type key, or NO_TYPE */
	int64		kind;			/* kind key, NO_KIND or KIND_OTHER */
	bool		filled;
	double		freq;			/* share of all rows */
} GroupStat;

/* the side conditioned on its relation's restrictions on the field */
typedef struct Cond
{
	bool		restricted;
	double		prob;			/* P(restrictions), 1 when there are none */
	double	   *w;				/* per group: share among the rows passing */
	double		filled;			/* sum of w over filled groups */
	double		kept_filled;	/* unconditional filled share they allow */
} Cond;

typedef struct SideDist
{
	Index		rti;
	PlanField  *pf;
	bool		ok;
	const char *why;			/* when not ok */
	double		nullfrac;
	int			ngroups;
	GroupStat  *groups;
	double		filled;			/* unconditional share of filled values */
	/* filled values, from the reference column's statistics */
	double		nd_filled;
	int			nmcv;
	bytea	  **mcv_vals;		/* sorted */
	double	   *mcv_freqs;
	/* conditioned on baserestrictinfo, built on demand */
	bool		base_done;
	Cond		base;
	/* n_distinct of filled values split between kinds, built on demand */
	int			nalloc;
	int64	   *alloc_kind;
	double	   *alloc_nd;		/* sums to nd_filled */
} SideDist;

typedef struct PairCache
{
	Index		rti_a;
	PlanField  *fa;
	Index		rti_b;
	PlanField  *fb;
	bool		ck;
	bool		ct;
	double		s;				/* S of an inner join */
	double		s_empty;		/* its part from empty groups */
	char	   *detail;
} PairCache;

static int
cmp_bytea(const bytea *x, const bytea *y)
{
	int			lx = VARSIZE_ANY_EXHDR(x),
				ly = VARSIZE_ANY_EXHDR(y);
	int			c = memcmp(VARDATA_ANY(x), VARDATA_ANY(y), Min(lx, ly));

	return c != 0 ? c : (lx > ly) - (lx < ly);
}

typedef struct McvPair
{
	bytea	   *val;
	double		freq;
} McvPair;

static int
cmp_mcv_pair(const void *a, const void *b)
{
	return cmp_bytea(((const McvPair *) a)->val, ((const McvPair *) b)->val);
}

/* the group of a key "type || kind || flag" of field f */
static void
parse_key(const bytea *b, const RefField *f, GroupStat *g)
{
	const unsigned char *p = (const unsigned char *) VARDATA_ANY(b);
	int			len = VARSIZE_ANY_EXHDR(b);
	int			want = (f->typeatt ? 1 : 0) + (f->kindatt ? 4 : 0) + 1;

	g->type = f->typeatt ? ODD_KEY_BASE : NO_TYPE;
	g->kind = f->kindatt ? KIND_OTHER : NO_KIND;
	g->filled = len > 0 && p[len - 1] != 0;
	if (len == want)
	{
		int			off = 0;

		if (f->typeatt)
			g->type = p[off++];
		if (f->kindatt)
			g->kind = ((int64) p[off] << 24) | ((int64) p[off + 1] << 16) |
				((int64) p[off + 2] << 8) | p[off + 3];
	}
	else
	{
		/* a type value of unexpected length (zero-length _type was seen) */
		if (f->kindatt && len >= 5)
			g->kind = ((int64) p[len - 5] << 24) | ((int64) p[len - 4] << 16) |
				((int64) p[len - 3] << 8) | p[len - 2];
		if (f->typeatt)
			g->type = ODD_KEY_BASE + Max(0, len - (f->kindatt ? 4 : 0) - 1);
	}
}

/* ------------------------------------------------------------------------
 * Statistics of a field, cached per backend
 *
 * Reading them is not free: with default_statistics_target = 2500 the MCV
 * list of a reference column has up to 2500 values, and deconstructing,
 * copying and sorting it for every side of every query measured at about
 * 0.3 ms per side.  1C plans its hottest statements hundreds of thousands
 * of times per run, so the work is done once per backend and kept until
 * the statistics change.
 *
 * Invalidation is targeted: the hash values of the pg_statistic row of the
 * reference column and of the pg_statistic_ext_data row of the group object
 * are remembered, and the syscache callbacks for those caches mark matching
 * entries stale; a relcache invalidation of the table (DDL, CREATE or DROP
 * STATISTICS) does the same for its entries.  A stale entry's memory is not
 * freed in the callback: a query being planned may still point into it.  It
 * goes to a graveyard that is emptied when the next top-level planning
 * starts.
 * ------------------------------------------------------------------------
 */
typedef struct StatKey
{
	Oid			relid;
	AttrNumber	refatt;
	Oid			grpstat;
} StatKey;

typedef struct StatEntry
{
	StatKey		key;
	bool		valid;
	MemoryContext cxt;
	uint32		hash_col;		/* STATRELATTINH hash of the column's stats */
	uint32		hash_grp;		/* STATEXTDATASTXOID hash of the object's data */
	/* the reference column */
	bool		have_col;
	double		colnull;
	double		stadistinct;
	double		mcvsum;
	double		pz;				/* share of the empty value, < 0 if not in MCV */
	bool		have_hist;		/* a histogram of non-MCV values exists */
	bool		hist_empty;		/* and its first bound is the empty value */
	int			nall;			/* MCV values, the empty one included */
	int			nmcv;			/* filled MCV values, sorted */
	bytea	  **mcv_vals;
	double	   *mcv_freqs;
	/* the group object */
	bool		have_grp;
	double		grpnull;
	int			ngroups;
	GroupStat  *groups;
} StatEntry;

static HTAB *stat_cache = NULL;
static MemoryContext stat_cache_cxt = NULL;
static List *stat_graveyard = NIL;	/* contexts of stale entries */

static void
stat_relcache_cb(Datum arg, Oid relid)
{
	HASH_SEQ_STATUS st;
	StatEntry  *e;

	hash_seq_init(&st, stat_cache);
	while ((e = hash_seq_search(&st)) != NULL)
		if (relid == InvalidOid || e->key.relid == relid)
			e->valid = false;
}

static void
stat_col_cb(Datum arg, int cacheid, uint32 hashvalue)
{
	HASH_SEQ_STATUS st;
	StatEntry  *e;

	hash_seq_init(&st, stat_cache);
	while ((e = hash_seq_search(&st)) != NULL)
		if (hashvalue == 0 || e->hash_col == hashvalue)
			e->valid = false;
}

static void
stat_grp_cb(Datum arg, int cacheid, uint32 hashvalue)
{
	HASH_SEQ_STATUS st;
	StatEntry  *e;

	hash_seq_init(&st, stat_cache);
	while ((e = hash_seq_search(&st)) != NULL)
		if (hashvalue == 0 || (OidIsValid(e->key.grpstat) && e->hash_grp == hashvalue))
			e->valid = false;
}

/* free the memory of stale entries; called when top-level planning starts */
void
p1c_stats_cleanup(void)
{
	ListCell   *lc;

	foreach(lc, stat_graveyard)
		MemoryContextDelete((MemoryContext) lfirst(lc));
	list_free(stat_graveyard);
	stat_graveyard = NIL;
}

/* the group distribution from the field's group statistics object */
static void
load_group_object(StatEntry *e, const RefField *f)
{
	HeapTuple	tup;
	AttStatsSlot sl;
	double		sum = 0;
	int			n = 0;

	tup = statext_expressions_load(e->key.grpstat, false, 0);
	if (!HeapTupleIsValid(tup))
		return;
	e->grpnull = ((Form_pg_statistic) GETSTRUCT(tup))->stanullfrac;
	if (get_attstatsslot(&sl, tup, STATISTIC_KIND_MCV, InvalidOid,
						 ATTSTATSSLOT_VALUES | ATTSTATSSLOT_NUMBERS))
	{
		e->groups = MemoryContextAlloc(e->cxt, sizeof(GroupStat) * (sl.nvalues + 1));
		for (int i = 0; i < sl.nvalues; i++)
		{
			parse_key(DatumGetByteaPP(sl.values[i]), f, &e->groups[n]);
			e->groups[n].freq = sl.numbers[i];
			sum += sl.numbers[i];
			n++;
		}
		free_attstatsslot(&sl);
	}
	else
		e->groups = MemoryContextAlloc(e->cxt, sizeof(GroupStat));

	/*
	 * Values outside the MCV list: groups seen once in the sample, or more
	 * groups than the statistics target.  Count them as filled values of
	 * some other kind: they match nothing known.
	 */
	if (1.0 - e->grpnull - sum > 1e-6)
	{
		e->groups[n].type = f->typeatt ? ODD_KEY_BASE : NO_TYPE;
		e->groups[n].kind = f->kindatt ? KIND_OTHER : NO_KIND;
		e->groups[n].filled = true;
		e->groups[n].freq = 1.0 - e->grpnull - sum;
		n++;
	}
	e->ngroups = n;
	e->have_grp = (n > 0);
	heap_freetuple(tup);
}

/* the reference column's statistics: null share, n_distinct, MCV */
static void
load_column(StatEntry *e)
{
	HeapTuple	tup;
	AttStatsSlot sl;
	Form_pg_statistic st;

	e->pz = -1;
	tup = SearchSysCache3(STATRELATTINH, ObjectIdGetDatum(e->key.relid),
						  Int16GetDatum(e->key.refatt), BoolGetDatum(false));
	if (!HeapTupleIsValid(tup))
		return;
	st = (Form_pg_statistic) GETSTRUCT(tup);
	e->have_col = true;
	e->colnull = st->stanullfrac;
	e->stadistinct = st->stadistinct;
	if (get_attstatsslot(&sl, tup, STATISTIC_KIND_MCV, InvalidOid,
						 ATTSTATSSLOT_VALUES | ATTSTATSSLOT_NUMBERS))
	{
		McvPair    *items = palloc(sizeof(McvPair) * Max(sl.nvalues, 1));
		MemoryContext old = MemoryContextSwitchTo(e->cxt);

		for (int i = 0; i < sl.nvalues; i++)
		{
			bytea	   *b = DatumGetByteaPP(sl.values[i]);

			e->mcvsum += sl.numbers[i];
			e->nall++;
			if (p1c_is_empty_ref(b))
				e->pz = sl.numbers[i];
			else
			{
				items[e->nmcv].val = (bytea *) PG_DETOAST_DATUM_COPY(sl.values[i]);
				items[e->nmcv].freq = sl.numbers[i];
				e->nmcv++;
			}
		}
		qsort(items, e->nmcv, sizeof(McvPair), cmp_mcv_pair);
		e->mcv_vals = palloc(sizeof(bytea *) * Max(e->nmcv, 1));
		e->mcv_freqs = palloc(sizeof(double) * Max(e->nmcv, 1));
		for (int i = 0; i < e->nmcv; i++)
		{
			e->mcv_vals[i] = items[i].val;
			e->mcv_freqs[i] = items[i].freq;
		}
		MemoryContextSwitchTo(old);
		pfree(items);
		free_attstatsslot(&sl);
	}

	/*
	 * The empty value is sixteen zero bytes, the least value of the column:
	 * when the sample held it outside the MCV list, it is the histogram's
	 * first bound.
	 */
	if (get_attstatsslot(&sl, tup, STATISTIC_KIND_HISTOGRAM, InvalidOid,
						 ATTSTATSSLOT_VALUES))
	{
		if (sl.nvalues > 0)
		{
			e->have_hist = true;
			e->hist_empty = p1c_is_empty_ref(DatumGetByteaPP(sl.values[0]));
		}
		free_attstatsslot(&sl);
	}
	ReleaseSysCache(tup);
}

static StatEntry *
stat_entry(Oid relid, const RefField *f, Oid grpstat)
{
	StatKey		key;
	StatEntry  *e;
	bool		found;

	if (stat_cache == NULL)
	{
		HASHCTL		ctl;

		stat_cache_cxt = AllocSetContextCreate(TopMemoryContext, MODULE_NAME " statistics cache",
											   ALLOCSET_DEFAULT_SIZES);
		ctl.keysize = sizeof(StatKey);
		ctl.entrysize = sizeof(StatEntry);
		ctl.hcxt = stat_cache_cxt;
		stat_cache = hash_create(MODULE_NAME " statistics", 256, &ctl,
								 HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
		CacheRegisterRelcacheCallback(stat_relcache_cb, (Datum) 0);
		CacheRegisterSyscacheCallback(STATRELATTINH, stat_col_cb, (Datum) 0);
		CacheRegisterSyscacheCallback(STATEXTDATASTXOID, stat_grp_cb, (Datum) 0);
	}

	memset(&key, 0, sizeof(key));
	key.relid = relid;
	key.refatt = f->refatt;
	key.grpstat = grpstat;
	e = hash_search(stat_cache, &key, HASH_ENTER, &found);
	if (found && e->valid)
		return e;
	if (found)
	{
		MemoryContext old = MemoryContextSwitchTo(stat_cache_cxt);

		stat_graveyard = lappend(stat_graveyard, e->cxt);
		MemoryContextSwitchTo(old);
	}
	memset(((char *) e) + sizeof(StatKey), 0, sizeof(StatEntry) - sizeof(StatKey));
	e->cxt = AllocSetContextCreate(stat_cache_cxt, MODULE_NAME " field statistics",
								   ALLOCSET_SMALL_SIZES);
	/* valid first: an invalidation arriving while reading marks it stale */
	e->valid = true;
	e->hash_col = GetSysCacheHashValue3(STATRELATTINH, ObjectIdGetDatum(relid),
										Int16GetDatum(f->refatt), BoolGetDatum(false));
	load_column(e);
	if (OidIsValid(grpstat))
	{
		e->hash_grp = GetSysCacheHashValue2(STATEXTDATASTXOID, ObjectIdGetDatum(grpstat),
											BoolGetDatum(false));
		load_group_object(e, f);
	}
	return e;
}

/* build the distribution of (rti, field); false if it cannot be had */
static bool
build_side(PlannerInfo *root, SideDist *d)
{
	RelOptInfo *rel = find_base_rel(root, d->rti);
	Oid			relid = planner_rt_fetch(d->rti, root)->relid;
	StatEntry  *e = stat_entry(relid, &d->pf->f, d->pf->grpstat);
	double		tuples = Max(rel->tuples, 1.0);
	double		nd,
				pz;

	if (!e->have_col)
	{
		d->why = "no statistics on the reference column";
		return false;
	}
	/* n_distinct as get_variable_numdistinct() takes it */
	if (e->stadistinct > 0)
		nd = e->stadistinct;
	else if (e->stadistinct < 0)
		nd = -e->stadistinct * tuples;
	else
	{
		d->why = "no n_distinct for the reference column";
		return false;
	}
	nd = Max(1.0, Min(nd, tuples));

	/*
	 * The empty value outside the MCV list: a non-MCV value's share if the
	 * histogram shows it, none otherwise.  Guessing it present without that
	 * evidence turns the only value of a small column into the empty one: a
	 * temporary table of one filled reference (no MCV list, no histogram)
	 * would be all empty, and its join with a register estimated at zero.
	 */
	if (e->pz >= 0)
		pz = e->pz;
	else if (e->have_hist && e->hist_empty && nd > e->nall)
		pz = Max(0.0, 1.0 - e->colnull - e->mcvsum) / (nd - e->nall);
	else
		pz = 0;
	d->nd_filled = Max(1.0, nd - (pz > 0 ? 1 : 0));
	d->nmcv = e->nmcv;
	d->mcv_vals = e->mcv_vals;
	d->mcv_freqs = e->mcv_freqs;

	if (OidIsValid(d->pf->grpstat))
	{
		if (!e->have_grp)
		{
			d->why = "group statistics are empty";
			return false;
		}
		d->nullfrac = e->grpnull;
		d->ngroups = e->ngroups;
		d->groups = e->groups;
	}
	else if (d->pf->f.form == FORM_SINGLE)
	{
		d->nullfrac = e->colnull;
		d->ngroups = 2;
		d->groups = palloc(sizeof(GroupStat) * 2);
		d->groups[0].type = NO_TYPE;
		d->groups[0].kind = NO_KIND;
		d->groups[0].filled = false;
		d->groups[0].freq = Min(pz, 1.0 - e->colnull);
		d->groups[1].type = NO_TYPE;
		d->groups[1].kind = NO_KIND;
		d->groups[1].filled = true;
		d->groups[1].freq = Max(0.0, 1.0 - e->colnull - d->groups[0].freq);
	}
	else
	{
		d->why = "no group statistics";
		return false;
	}

	for (int i = 0; i < d->ngroups; i++)
		if (d->groups[i].filled)
			d->filled += d->groups[i].freq;
	return true;
}

static SideDist *
get_side(QState *qs, Index rti, PlanField *pf)
{
	ListCell   *lc;
	SideDist   *d;
	MemoryContext old;

	foreach(lc, qs->sides)
	{
		d = lfirst(lc);
		if (d->rti == rti && d->pf == pf)
			return d;
	}
	old = MemoryContextSwitchTo(p1c_qctx);
	d = palloc0(sizeof(SideDist));
	d->rti = rti;
	d->pf = pf;
	d->ok = build_side(qs->root, d);
	qs->sides = lappend(qs->sides, d);
	MemoryContextSwitchTo(old);
	return d;
}

/* ------------------------------------------------------------------------
 * Restrictions
 * ------------------------------------------------------------------------
 */
static bool
item_allows(const ClauseItem *it, const GroupStat *g)
{
	switch (it->role)
	{
		case ROLE_REF:
			if (it->op == OP_NE)
				return g->filled;
			return g->filled ? it->has_filled : it->has_empty;
		case ROLE_KIND:
			for (int k = 0; k < it->nkeys; k++)
				if (it->keys[k] == g->kind)
					return true;
			return false;
		case ROLE_TYPE:
			for (int k = 0; k < it->nkeys; k++)
				if (it->keys[k] == g->type)
					return true;
			return false;
		default:
			return true;
	}
}

/* condition the side on a list of restriction items (ClauseItem *) */
static void
condition(const SideDist *d, List *items, Cond *c)
{
	double		sum = 0;

	c->restricted = (items != NIL);
	c->w = palloc(sizeof(double) * d->ngroups);
	c->kept_filled = 0;
	for (int i = 0; i < d->ngroups; i++)
	{
		bool		allowed = true;
		ListCell   *lc;

		foreach(lc, items)
		{
			if (!item_allows((ClauseItem *) lfirst(lc), &d->groups[i]))
			{
				allowed = false;
				break;
			}
		}
		c->w[i] = allowed ? d->groups[i].freq : 0;
		sum += c->w[i];
		if (allowed && d->groups[i].filled)
			c->kept_filled += d->groups[i].freq;
	}
	if (c->restricted)
	{
		c->prob = sum;
		for (int i = 0; i < d->ngroups; i++)
			c->w[i] = sum > 0 ? c->w[i] / sum : 0;
	}
	else
		c->prob = 1.0;
	c->filled = 0;
	for (int i = 0; i < d->ngroups; i++)
		if (d->groups[i].filled)
			c->filled += c->w[i];
}

/* the side conditioned on its relation's own restrictions on the field */
static Cond *
base_cond(QState *qs, SideDist *d)
{
	if (!d->base_done)
	{
		RelOptInfo *rel = find_base_rel(qs->root, d->rti);
		List	   *items = NIL;
		ListCell   *lc;
		MemoryContext old = MemoryContextSwitchTo(p1c_qctx);

		foreach(lc, rel->baserestrictinfo)
		{
			ClauseItem	it;
			Index		ra,
						rb;
			PlanField  *fa,
					   *fb;

			if (p1c_classify_item(qs, (Node *) lfirst(lc), &it, &ra, &fa, &rb, &fb) &&
				!it.join && ra == d->rti && fa == d->pf)
			{
				ClauseItem *copy = palloc(sizeof(ClauseItem));

				memcpy(copy, &it, sizeof(ClauseItem));
				items = lappend(items, copy);
			}
		}
		condition(d, items, &d->base);
		d->base_done = true;
		MemoryContextSwitchTo(old);
	}
	return &d->base;
}

/*
 * P of the restriction items of group g on side (rti, d), with filled
 * reference constants released to the server.  Next to "ref = filled
 * constant" the kind and type restrictions are implied: 1.  Returns -1 when
 * nothing is left to estimate.
 */
static double
restriction_prob(ClauseGroup *g, Index rti, SideDist *d)
{
	List	   *taken = NIL;
	ListCell   *lc;
	bool		filled_const = false;
	bool		any = false;
	Cond		c;

	foreach(lc, g->items)
	{
		ClauseItem *it = lfirst(lc);

		if (it->join || it->rti != rti)
			continue;
		any = true;
		if (it->role == ROLE_REF && it->op != OP_NE && it->has_filled)
		{
			g->released = lappend(g->released, it->member);
			if (it->op == OP_EQ)
				filled_const = true;
			continue;
		}
		taken = lappend(taken, it);
	}
	if (!any)
		return 1.0;
	if (taken == NIL)
		return -1;
	if (filled_const)
		return 1.0;
	condition(d, taken, &c);
	return c.prob;
}

/* ------------------------------------------------------------------------
 * Equivalences
 * ------------------------------------------------------------------------
 */
static Var *
strip_var(Node *n)
{
	while (n && IsA(n, RelabelType))
		n = (Node *) ((RelabelType *) n)->arg;
	if (n && IsA(n, Var) && ((Var *) n)->varlevelsup == 0)
		return (Var *) n;
	return NULL;
}

static bool
ec_has_pair(PlannerInfo *root, Index r1, AttrNumber a1, Index r2, AttrNumber a2)
{
	ListCell   *lc;

	foreach(lc, root->eq_classes)
	{
		EquivalenceClass *ec = lfirst(lc);
		ListCell   *lc2;
		bool		h1 = false,
					h2 = false;

		if (ec->ec_has_volatile || ec->ec_broken)
			continue;
		foreach(lc2, ec->ec_members)
		{
			Var		   *v = strip_var((Node *) ((EquivalenceMember *) lfirst(lc2))->em_expr);

			if (v == NULL)
				continue;
			if (v->varno == r1 && v->varattno == a1)
				h1 = true;
			if (v->varno == r2 && v->varattno == a2)
				h2 = true;
		}
		if (h1 && h2)
			return true;
	}
	return false;
}

/* is "r1.a1 = r2.a2" among the join clauses of r1 (outer joins: no EC)? */
static bool
joininfo_has_pair(PlannerInfo *root, Index r1, AttrNumber a1, Index r2, AttrNumber a2)
{
	RelOptInfo *rel = find_base_rel(root, r1);
	ListCell   *lc;

	foreach(lc, rel->joininfo)
	{
		RestrictInfo *ri = lfirst(lc);
		OpExpr	   *op = (OpExpr *) ri->clause;
		Var		   *l,
				   *r;

		if (!IsA(op, OpExpr) || list_length(op->args) != 2 ||
			get_opcode(op->opno) != F_BYTEAEQ)
			continue;
		l = strip_var(linitial(op->args));
		r = strip_var(lsecond(op->args));
		if (l == NULL || r == NULL)
			continue;
		if ((l->varno == r1 && l->varattno == a1 && r->varno == r2 && r->varattno == a2) ||
			(r->varno == r1 && r->varattno == a1 && l->varno == r2 && l->varattno == a2))
			return true;
	}
	return false;
}

static bool
pair_equated(PlannerInfo *root, Index ra, AttrNumber aa, Index rb, AttrNumber ab)
{
	if (aa == 0 || ab == 0)
		return false;
	return ec_has_pair(root, ra, aa, rb, ab) ||
		joininfo_has_pair(root, ra, aa, rb, ab) ||
		joininfo_has_pair(root, rb, ab, ra, aa);
}

/*
 * Was rti.att equated below this join to a member of another relation on
 * the same side?  Then the rows reaching here have passed that equality.
 * Returns the other member, preferring one that is a reference field.
 */
static Var *
equated_below(PlannerInfo *root, Index rti, AttrNumber att, Relids side,
			  QState *qs, PlanField **pf)
{
	ListCell   *lc;
	Var		   *found = NULL;

	*pf = NULL;
	foreach(lc, root->eq_classes)
	{
		EquivalenceClass *ec = lfirst(lc);
		ListCell   *lc2;
		bool		has = false;
		Var		   *other = NULL;
		PlanField  *opf = NULL;

		if (ec->ec_has_volatile || ec->ec_broken)
			continue;
		foreach(lc2, ec->ec_members)
		{
			Var		   *v = strip_var((Node *) ((EquivalenceMember *) lfirst(lc2))->em_expr);

			if (v == NULL)
				continue;
			if (v->varno == rti && v->varattno == att)
				has = true;
			else if (v->varno != rti && bms_is_member(v->varno, side) && opf == NULL)
			{
				RelFields  *rf = p1c_find_rel(qs, v->varno);
				ListCell   *lc3;

				other = v;
				if (rf != NULL)
				{
					foreach(lc3, rf->fields)
						if (((PlanField *) lfirst(lc3))->f.refatt == v->varattno)
							opf = lfirst(lc3);
				}
			}
		}
		if (has && other != NULL)
		{
			found = other;
			*pf = opf;
			if (opf != NULL)
				break;
		}
	}
	return found;
}

/* ------------------------------------------------------------------------
 * |T(N)|: rows of the table of kind N
 * ------------------------------------------------------------------------
 */
typedef struct CodeRel
{
	int32		code;
	Oid			relid;
} CodeRel;

/* resolved targets: code -> relid, InvalidOid when none */
typedef struct CodeHit
{
	int32		code;
	Oid			relid;
} CodeHit;

static CodeHit *code_hits = NULL;
static int	code_hits_n = 0;
static int	code_hits_cap = 0;

static CodeRel *code_map = NULL;
static int	code_map_n = 0;

static int
cmp_code(const void *a, const void *b)
{
	int32		x = ((const CodeRel *) a)->code,
				y = ((const CodeRel *) b)->code;

	return (x > y) - (x < y);
}

/*
 * Permanent tables named "_<word><N>", once per backend: 1C does not change
 * its schema during a run.  One pass over pg_class, names only; which of the
 * tables with a given N is the target (it has "_idrref"; of restructured
 * "x1" copies, the one with rows) is decided on first lookup of that N, so
 * that the backend does not fill its syscache with thousands of attribute
 * lookups it never needs.
 */
static void
build_code_map(void)
{
	Relation	rel;
	SysScanDesc scan;
	HeapTuple	tup;
	int			cap = 1024;
	CodeRel    *map = MemoryContextAlloc(TopMemoryContext, sizeof(CodeRel) * cap);
	int			n = 0;

	rel = table_open(RelationRelationId, AccessShareLock);
	scan = systable_beginscan(rel, InvalidOid, false, NULL, 0, NULL);
	while (HeapTupleIsValid(tup = systable_getnext(scan)))
	{
		Form_pg_class c = (Form_pg_class) GETSTRUCT(tup);
		int32		code;

		if (c->relkind != RELKIND_RELATION || c->relpersistence == RELPERSISTENCE_TEMP ||
			!table_code(NameStr(c->relname), &code))
			continue;
		if (n >= cap)
		{
			cap *= 2;
			map = repalloc(map, sizeof(CodeRel) * cap);
		}
		map[n].code = code;
		map[n].relid = c->oid;
		n++;
	}
	systable_endscan(scan);
	table_close(rel, AccessShareLock);
	qsort(map, n, sizeof(CodeRel), cmp_code);
	code_map = map;
	code_map_n = n;
}

static double
rel_tuples(Oid relid)
{
	HeapTuple	tup = SearchSysCache1(RELOID, ObjectIdGetDatum(relid));
	double		result = -1;

	if (HeapTupleIsValid(tup))
	{
		result = ((Form_pg_class) GETSTRUCT(tup))->reltuples;
		ReleaseSysCache(tup);
	}
	return result;
}

/* the target table of kind N, resolved once per backend; InvalidOid if none */
static Oid
resolve_code(int32 code)
{
	CodeRel		key;
	CodeRel    *hit;
	Oid			best = InvalidOid;
	double		best_tuples = -2;

	for (int i = 0; i < code_hits_n; i++)
		if (code_hits[i].code == code)
			return code_hits[i].relid;

	if (code_map == NULL)
		build_code_map();
	key.code = code;
	hit = bsearch(&key, code_map, code_map_n, sizeof(CodeRel), cmp_code);
	if (hit != NULL)
	{
		/* bsearch lands anywhere in the run of equal codes */
		while (hit > code_map && (hit - 1)->code == code)
			hit--;
		for (; hit < code_map + code_map_n && hit->code == code; hit++)
		{
			double		t;

			if (!SearchSysCacheExistsAttName(hit->relid, "_idrref"))
				continue;
			t = rel_tuples(hit->relid);
			if (t > best_tuples)
			{
				best = hit->relid;
				best_tuples = t;
			}
		}
	}

	if (code_hits_n >= code_hits_cap)
	{
		code_hits_cap = Max(64, code_hits_cap * 2);
		code_hits = code_hits ? repalloc(code_hits, sizeof(CodeHit) * code_hits_cap)
			: MemoryContextAlloc(TopMemoryContext, sizeof(CodeHit) * code_hits_cap);
	}
	code_hits[code_hits_n].code = code;
	code_hits[code_hits_n].relid = best;
	code_hits_n++;
	return best;
}

/* |T(N)|, or 0 when unknown */
static double
target_rows(QState *qs, int64 kind)
{
	ListCell   *lc;
	Oid			relid;

	if (kind <= 0 || kind > PG_INT32_MAX)
		return 0;
	foreach(lc, qs->rels)
	{
		RelFields  *rf = lfirst(lc);

		if (rf->idatt != 0 && rf->has_code && rf->code == kind &&
			p1c_rel_alive(qs, rf))
			return rf->rel->tuples;
	}
	relid = resolve_code((int32) kind);
	return OidIsValid(relid) ? Max(0.0, rel_tuples(relid)) : 0;
}

/* ------------------------------------------------------------------------
 * Filled values by kind
 * ------------------------------------------------------------------------
 */
typedef struct KindShare
{
	int64		kind;
	double		w;				/* conditioned share of rows */
	double		unc;			/* unconditional share */
} KindShare;

/*
 * Filled values of a side by kind.  A side without a kind column has one
 * pool of unknown kind (NO_KIND).
 */
static int
kind_shares(const SideDist *d, const Cond *c, KindShare **out)
{
	KindShare  *ks = palloc(sizeof(KindShare) * Max(d->ngroups, 1));
	int			n = 0;

	for (int i = 0; i < d->ngroups; i++)
	{
		const GroupStat *g = &d->groups[i];
		int			k;

		if (!g->filled)
			continue;
		for (k = 0; k < n; k++)
			if (ks[k].kind == g->kind)
				break;
		if (k == n)
		{
			ks[n].kind = g->kind;
			ks[n].w = 0;
			ks[n].unc = 0;
			n++;
		}
		ks[k].w += c->w[i];
		ks[k].unc += g->freq;
	}
	*out = ks;
	return n;
}

/*
 * Split n_distinct of the side's filled values between kinds.  In
 * proportion to the kinds' shares of filled rows, but no kind gets more
 * distinct values than its table has rows: the excess goes to the other
 * kinds, in proportion again (water-filling).  A plain proportional split
 * gives a kind of 50 documents a quarter of the distinct values when it
 * holds a quarter of the rows, and takes them from the kind that has them.
 */
static void
split_nd(QState *qs, SideDist *d)
{
	int			n = 0;
	double	   *cap;
	double	   *unc;
	bool	   *fixed;
	double		remaining = d->nd_filled;
	bool		changed = true;
	MemoryContext old = MemoryContextSwitchTo(p1c_qctx);

	d->alloc_kind = palloc(sizeof(int64) * Max(d->ngroups, 1));
	d->alloc_nd = palloc0(sizeof(double) * Max(d->ngroups, 1));
	cap = palloc(sizeof(double) * Max(d->ngroups, 1));
	unc = palloc0(sizeof(double) * Max(d->ngroups, 1));
	fixed = palloc0(sizeof(bool) * Max(d->ngroups, 1));
	MemoryContextSwitchTo(old);

	for (int i = 0; i < d->ngroups; i++)
	{
		int			k;

		if (!d->groups[i].filled)
			continue;
		for (k = 0; k < n; k++)
			if (d->alloc_kind[k] == d->groups[i].kind)
				break;
		if (k == n)
		{
			d->alloc_kind[n] = d->groups[i].kind;
			cap[n] = target_rows(qs, d->groups[i].kind);
			n++;
		}
		unc[k] += d->groups[i].freq;
	}

	while (changed)
	{
		double		total = 0;

		changed = false;
		for (int k = 0; k < n; k++)
			if (!fixed[k])
				total += unc[k];
		if (total <= 0)
			break;
		for (int k = 0; k < n; k++)
		{
			if (fixed[k])
				continue;
			if (cap[k] >= 1 && remaining * unc[k] / total > cap[k])
			{
				d->alloc_nd[k] = cap[k];
				remaining -= cap[k];
				fixed[k] = true;
				changed = true;
			}
		}
		if (!changed)
		{
			for (int k = 0; k < n; k++)
				if (!fixed[k])
					d->alloc_nd[k] = Max(0.0, remaining) * unc[k] / total;
		}
	}
	d->nalloc = n;
	pfree(cap);
	pfree(unc);
	pfree(fixed);
}

/*
 * n_distinct of the filled values of one kind, out of nd distinct filled
 * values of the side (nd may be less than nd_filled: MCV matches removed).
 */
static double
kind_nd(QState *qs, SideDist *d, const KindShare *k, double nd)
{
	double		r = nd;
	double		t;

	if (d->alloc_kind == NULL)
		split_nd(qs, d);
	for (int i = 0; i < d->nalloc; i++)
	{
		if (d->alloc_kind[i] == k->kind)
		{
			r = d->nd_filled > 0 ? nd * d->alloc_nd[i] / d->nd_filled : nd;
			break;
		}
	}
	t = target_rows(qs, k->kind);
	if (t >= 1)
		r = Min(r, t);
	return Max(1.0, r);
}

/* ------------------------------------------------------------------------
 * A.ref = B.ref
 * ------------------------------------------------------------------------
 */
static bool
empty_match(const GroupStat *a, const GroupStat *b, bool ck, bool ct)
{
	if (a->filled || b->filled)
		return false;
	if (ct && a->type != b->type)
		return false;
	if (ck && a->kind != b->kind)
		return false;
	return true;
}

/* expected matches per pair of rows; *detail gets the parts */
static double
s_inner(QState *qs, SideDist *da, Cond *ca, SideDist *db, Cond *cb,
		bool ck, bool ct, double *s_empty, char **detail)
{
	double		se = 0,
				m = 0,
				ma = 0,
				mb = 0,
				u = 0,
				sa,
				sb;
	int			nm = 0,
				i = 0,
				j = 0;
	KindShare  *ka,
			   *kb;
	int			nka,
				nkb;
	bool		by_kind;

	/* empty groups, by the compared columns */
	for (int x = 0; x < da->ngroups; x++)
	{
		if (ca->w[x] <= 0)
			continue;
		for (int y = 0; y < db->ngroups; y++)
			if (cb->w[y] > 0 && empty_match(&da->groups[x], &db->groups[y], ck, ct))
				se += ca->w[x] * cb->w[y];
	}

	/*
	 * Filled values: MCV matching first, as eqjoinsel does.  MCV frequencies
	 * are unconditional; restricting a side to some kinds keeps the filled
	 * values of those kinds only, and the MCV values are assumed to spread
	 * over kinds like the rest.
	 */
	sa = (ca->restricted && da->filled > 0 && ca->prob > 0) ?
		ca->kept_filled / da->filled / ca->prob : 1.0;
	sb = (cb->restricted && db->filled > 0 && cb->prob > 0) ?
		cb->kept_filled / db->filled / cb->prob : 1.0;
	while (i < da->nmcv && j < db->nmcv)
	{
		int			c = cmp_bytea(da->mcv_vals[i], db->mcv_vals[j]);

		if (c == 0)
		{
			m += da->mcv_freqs[i] * sa * db->mcv_freqs[j] * sb;
			ma += da->mcv_freqs[i] * sa;
			mb += db->mcv_freqs[j] * sb;
			nm++;
			i++;
			j++;
		}
		else if (c < 0)
			i++;
		else
			j++;
	}
	ma = Min(ma, ca->filled);
	mb = Min(mb, cb->filled);

	/*
	 * The rest uniformly, within a kind: a filled reference meets only
	 * references of its own kind.  A side without a kind column is one pool.
	 */
	nka = kind_shares(da, ca, &ka);
	nkb = kind_shares(db, cb, &kb);
	by_kind = (da->pf->f.kindatt != 0 && db->pf->f.kindatt != 0);
	if (ca->filled > 0 && cb->filled > 0)
	{
		double		ra = 1.0 - ma / ca->filled,
					rb = 1.0 - mb / cb->filled;
		double		nda_all = Max(1.0, da->nd_filled - nm),
					ndb_all = Max(1.0, db->nd_filled - nm);

		if (by_kind)
		{
			for (int x = 0; x < nka; x++)
			{
				if (ka[x].w <= 0 || ka[x].kind == KIND_OTHER)
					continue;
				for (int y = 0; y < nkb; y++)
				{
					if (kb[y].kind != ka[x].kind || kb[y].w <= 0)
						continue;
					u += ka[x].w * ra * kb[y].w * rb /
						Max(kind_nd(qs, da, &ka[x], nda_all),
							kind_nd(qs, db, &kb[y], ndb_all));
				}
			}
		}
		else
		{
			/* one pool per side: n_distinct of the kinds kept */
			double		nda = da->filled > 0 ? nda_all * Min(1.0, ca->kept_filled / da->filled) : nda_all;
			double		ndb = db->filled > 0 ? ndb_all * Min(1.0, cb->kept_filled / db->filled) : ndb_all;

			u = (ca->filled - ma) * (cb->filled - mb) / Max(1.0, Max(nda, ndb));
		}
	}
	*detail = psprintf("empty %.4g + mcv %.4g + rest %.4g%s%s",
					   se, m, u, ck ? ", kinds" : "", ct ? ", types" : "");
	*s_empty = se;
	return se + m + u;
}

/*
 * Share of outer rows with at least one partner, as eqjoinsel_semi without
 * MCVs: an empty group finds a partner if the inner side has that group; a
 * filled value of kind N if it is among the inner side's distinct values.
 */
static double
s_semi(QState *qs, SideDist *dout, Cond *cout, SideDist *din, Cond *cin,
	   double rows_in, bool ck, bool ct, char **detail)
{
	double		se = 0,
				sf = 0;
	KindShare  *ko,
			   *ki;
	int			nko,
				nki;
	bool		by_kind = (dout->pf->f.kindatt != 0 && din->pf->f.kindatt != 0);

	for (int x = 0; x < dout->ngroups; x++)
	{
		if (cout->w[x] <= 0)
			continue;
		for (int y = 0; y < din->ngroups; y++)
		{
			if (cin->w[y] > 0 && empty_match(&dout->groups[x], &din->groups[y], ck, ct))
			{
				se += cout->w[x];
				break;
			}
		}
	}

	nko = kind_shares(dout, cout, &ko);
	nki = kind_shares(din, cin, &ki);
	for (int x = 0; x < nko; x++)
	{
		double		ndo,
					ndi = 0,
					pin = 0;

		if (ko[x].w <= 0)
			continue;
		ndo = kind_nd(qs, dout, &ko[x], dout->nd_filled);
		for (int y = 0; y < nki; y++)
		{
			if (by_kind && ki[y].kind != ko[x].kind)
				continue;
			ndi += kind_nd(qs, din, &ki[y], din->nd_filled);
			pin += ki[y].w;
		}
		if (pin <= 0)
			continue;
		ndi = Min(ndi, Max(1.0, rows_in * pin));
		sf += ko[x].w * Min(1.0, ndi / ndo);
	}
	*detail = psprintf("semi: empty %.4g + filled %.4g%s%s",
					   se, sf, ck ? ", kinds" : "", ct ? ", types" : "");
	return se + sf;
}

/*
 * S of an inner join between two reference fields, computed once per query:
 * the sides are conditioned on baserestrictinfo only, which does not change
 * during join planning.  Sides are ordered by range table index.
 */
static PairCache *
inner_pair(QState *qs, Index ra, PlanField *fa, Index rb, PlanField *fb,
		   bool ck, bool ct)
{
	ListCell   *lc;
	PairCache  *pc;
	MemoryContext old;
	SideDist   *da,
			   *db;

	if (ra > rb)
	{
		Index		ti = ra;
		PlanField  *tf = fa;

		ra = rb;
		fa = fb;
		rb = ti;
		fb = tf;
	}
	foreach(lc, qs->pairs)
	{
		pc = lfirst(lc);
		if (pc->rti_a == ra && pc->fa == fa && pc->rti_b == rb &&
			pc->fb == fb && pc->ck == ck && pc->ct == ct)
			return pc;
	}
	da = get_side(qs, ra, fa);
	db = get_side(qs, rb, fb);
	old = MemoryContextSwitchTo(p1c_qctx);
	pc = palloc0(sizeof(PairCache));
	pc->rti_a = ra;
	pc->fa = fa;
	pc->rti_b = rb;
	pc->fb = fb;
	pc->ck = ck;
	pc->ct = ct;
	if (da->ok && db->ok)
		pc->s = s_inner(qs, da, base_cond(qs, da), db, base_cond(qs, db),
						ck, ct, &pc->s_empty, &pc->detail);
	else
	{
		pc->s = -1;
		pc->detail = (char *) (!da->ok ? da->why : db->why);
	}
	qs->pairs = lappend(qs->pairs, pc);
	MemoryContextSwitchTo(old);
	return pc;
}

static Selectivity
est_ref_ref(QState *qs, ClauseGroup *g, int varRelid, JoinType jointype,
			SpecialJoinInfo *sjinfo)
{
	PlannerInfo *root = qs->root;
	SideDist   *da,
			   *db;
	Cond	   *ca,
			   *cb;
	bool		ck,
				ct;
	double		s,
				prob = 1.0;
	Index		rti_r = varRelid > 0 ? (Index) varRelid : 0;

	ck = g->nroles[ROLE_KIND] > 0 ||
		pair_equated(root, g->rti_a, g->fa->f.kindatt, g->rti_b, g->fb->f.kindatt);
	ct = g->nroles[ROLE_TYPE] > 0 ||
		pair_equated(root, g->rti_a, g->fa->f.typeatt, g->rti_b, g->fb->f.typeatt);

	/*
	 * Kind or type clauses without the reference clause: implied when the
	 * references are equated elsewhere, where the empty groups were matched
	 * by these columns (5.5).
	 */
	if (g->nroles[ROLE_REF] == 0)
	{
		if (pair_equated(root, g->rti_a, g->fa->f.refatt, g->rti_b, g->fb->f.refatt))
		{
			g->detail = "implied by the reference equality";
			return 1.0;
		}
		g->detail = "no reference equality";
		return -1;
	}

	da = get_side(qs, g->rti_a, g->fa);
	db = get_side(qs, g->rti_b, g->fb);
	if (!da->ok || !db->ok)
	{
		g->detail = (char *) (!da->ok ? da->why : db->why);
		return -1;
	}
	ca = base_cond(qs, da);
	cb = base_cond(qs, db);

	/* restrictions merged into the group in a parameterized-scan list */
	if (rti_r == g->rti_a || rti_r == g->rti_b)
	{
		prob = restriction_prob(g, rti_r, rti_r == g->rti_a ? da : db);
		if (prob < 0)
			prob = 1.0;
	}

	if (varRelid <= 0 && sjinfo != NULL &&
		(jointype == JOIN_SEMI || jointype == JOIN_ANTI))
	{
		SideDist   *dout,
				   *din;
		Cond	   *cout,
				   *cin;
		Index		rin;

		if (bms_is_member(g->rti_a, sjinfo->syn_lefthand) &&
			bms_is_member(g->rti_b, sjinfo->syn_righthand))
		{
			dout = da;
			cout = ca;
			din = db;
			cin = cb;
			rin = g->rti_b;
		}
		else if (bms_is_member(g->rti_b, sjinfo->syn_lefthand) &&
				 bms_is_member(g->rti_a, sjinfo->syn_righthand))
		{
			dout = db;
			cout = cb;
			din = da;
			cin = ca;
			rin = g->rti_a;
		}
		else
		{
			g->detail = "semi join sides unclear";
			return -1;
		}
		s = s_semi(qs, dout, cout, din, cin, find_base_rel(root, rin)->rows,
				   ck, ct, &g->detail);
	}
	else if (varRelid > 0 || jointype == JOIN_INNER || jointype == JOIN_LEFT ||
			 jointype == JOIN_FULL)
	{
		PairCache  *pc = inner_pair(qs, g->rti_a, g->fa, g->rti_b, g->fb, ck, ct);

		s = pc->s;
		g->detail = pc->detail;
	}
	else
	{
		g->detail = "join type";
		return -1;
	}
	if (prob != 1.0)
		g->detail = psprintf("P(restr) %.4g * %s", prob, g->detail);
	return prob * s;
}

/* ------------------------------------------------------------------------
 * A.ref = T._idrref
 * ------------------------------------------------------------------------
 */
static Selectivity
est_ref_target(QState *qs, ClauseGroup *g, int varRelid, JoinType jointype,
			   SpecialJoinInfo *sjinfo)
{
	PlannerInfo *root = qs->root;
	RelFields  *t = p1c_find_rel(qs, g->rti_b);
	RelOptInfo *trel = find_base_rel(root, g->rti_b);
	double		tt = Max(trel->tuples, 1.0);
	SideDist   *d;
	Cond	   *c;
	double		pnz = 0,
				prob = 1.0,
				sel;
	char	   *below = "";

	if (g->fa->f.kindatt != 0 && !t->has_code)
	{
		g->detail = "kind of the target unknown";
		return -1;
	}
	d = get_side(qs, g->rti_a, g->fa);
	if (!d->ok)
	{
		g->detail = (char *) d->why;
		return -1;
	}
	c = base_cond(qs, d);
	for (int i = 0; i < d->ngroups; i++)
	{
		if (d->groups[i].filled &&
			(g->fa->f.kindatt == 0 || d->groups[i].kind == t->code))
			pnz += c->w[i];
	}

	/*
	 * The reference was equated below this join to another member of its
	 * equivalence class.  The rows of A arriving here are the matches of
	 * that equality, not A's base rows.  The core assumes every one of them
	 * has a partner (P_nz = 1 for EC-matched FK keys); for 1C, where most
	 * matches of A.ref = B.ref are empty = empty, that is the worst case.
	 * When the other member is a reference field, take the filled share of
	 * that pair's matches instead, times the share of kind N among A's
	 * filled values.  Otherwise keep the core's assumption.
	 */
	if (varRelid <= 0 && sjinfo != NULL)
	{
		Relids		side = bms_is_member(g->rti_a, sjinfo->syn_lefthand) ?
			sjinfo->syn_lefthand : sjinfo->syn_righthand;
		PlanField  *mpf;
		Var		   *mv = equated_below(root, g->rti_a, g->fa->f.refatt, side, qs, &mpf);

		if (mv != NULL)
		{
			double		share = 1.0;

			if (mpf != NULL)
			{
				bool		ck = pair_equated(root, g->rti_a, g->fa->f.kindatt,
											  mv->varno, mpf->f.kindatt);
				bool		ct = ck && pair_equated(root, g->rti_a, g->fa->f.typeatt,
													mv->varno, mpf->f.typeatt);
				PairCache  *pc = inner_pair(qs, g->rti_a, g->fa, mv->varno, mpf, ck, ct);

				if (pc->s > 0)
				{
					double		fn = c->filled > 0 ? pnz / c->filled : 0;

					share = (pc->s - pc->s_empty) / pc->s * fn;
				}
			}
			below = psprintf(", equated below: P_nz %.4g -> %.4g", pnz, share);
			pnz = share;
		}
	}

	if (varRelid == (int) g->rti_a)
	{
		prob = restriction_prob(g, g->rti_a, d);
		if (prob < 0)
			prob = 1.0;
	}

	if (varRelid > 0 || jointype == JOIN_INNER || jointype == JOIN_LEFT ||
		jointype == JOIN_FULL)
		sel = pnz / tt;
	else if ((jointype == JOIN_SEMI || jointype == JOIN_ANTI) && sjinfo != NULL &&
			 bms_is_member(g->rti_a, sjinfo->syn_lefthand) &&
			 bms_membership(sjinfo->syn_righthand) == BMS_SINGLETON &&
			 bms_is_member(g->rti_b, sjinfo->syn_righthand))
		sel = pnz * trel->rows / tt;	/* A outside, exactly T inside */
	else if ((jointype == JOIN_SEMI || jointype == JOIN_ANTI) && sjinfo != NULL &&
			 bms_is_member(g->rti_b, sjinfo->syn_lefthand) &&
			 bms_is_member(g->rti_a, sjinfo->syn_righthand))
	{
		/*
		 * T outside: the share of T's ids referenced from A, as
		 * eqjoinsel_semi with T's ids unique: min(1, nd_A(N) / |T|), nd_A(N)
		 * clamped to the rows of A holding kind N.  The same pair of
		 * estimates (semi and inner) then reaches
		 * compute_semi_anti_join_factors() from one model.
		 */
		KindShare  *ks;
		int			nks = kind_shares(d, c, &ks);
		double		nda = 0;
		double		rows_a = find_base_rel(root, g->rti_a)->rows;

		for (int i = 0; i < nks; i++)
		{
			if (g->fa->f.kindatt == 0 || ks[i].kind == t->code)
				nda += kind_nd(qs, d, &ks[i], d->nd_filled);
		}
		nda = Min(nda, Max(1.0, rows_a * pnz));
		sel = Min(1.0, nda / tt);
		g->detail = psprintf("semi, T outside: nd_A %.0f, |T| %.0f", nda, tt);
		return sel;
	}
	else
	{
		g->detail = "join type";
		return -1;
	}
	g->detail = psprintf("%sP_nz %.4g, |T| %.0f%s",
						 prob != 1.0 ? psprintf("P(restr) %.4g * ", prob) : "",
						 pnz, tt, below);
	return prob * sel;
}

/* ------------------------------------------------------------------------
 * Restrictions alone
 * ------------------------------------------------------------------------
 */
static Selectivity
est_restriction(QState *qs, ClauseGroup *g)
{
	SideDist   *d;
	double		p;

	if (g->fa->f.form == FORM_SINGLE)
	{
		g->detail = "single-kind: column statistics";
		return -1;
	}

	/*
	 * One "column = constant" on the kind or the type, the reference itself
	 * not compared: the group statistics give what the server gets from that
	 * column's MCV list.  Taking it out of the list adds nothing and costs
	 * the server its way of combining it with the other clauses on the
	 * relation (extended statistics; Tantor damps the product of equality
	 * selectivities).  Kind and type together are estimated here, from their
	 * joint distribution; so is a list of kinds, a sum over disjoint groups.
	 */
	if (g->nrestr[ROLE_REF] == 0 && list_length(g->items) == 1 &&
		((ClauseItem *) linitial(g->items))->op == OP_EQ)
	{
		g->detail = "one constant, no reference clause";
		return -1;
	}
	d = get_side(qs, g->rti_a, g->fa);
	if (!d->ok)
	{
		g->detail = (char *) d->why;
		return -1;
	}
	p = restriction_prob(g, g->rti_a, d);
	if (p < 0)
	{
		g->detail = "filled constant";
		return -1;
	}
	g->detail = "groups";
	return p;
}

Selectivity
p1c_estimate_group(QState *qs, ClauseGroup *g, int varRelid,
				   JoinType jointype, SpecialJoinInfo *sjinfo)
{
	Selectivity s;

	if (g->rti_b == 0)
		s = est_restriction(qs, g);
	else if (g->to_target)
		s = est_ref_target(qs, g, varRelid, jointype, sjinfo);
	else
		s = est_ref_ref(qs, g, varRelid, jointype, sjinfo);
	if (s >= 0)
		CLAMP_PROBABILITY(s);
	return s;
}
