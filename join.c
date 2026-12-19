/*-------------------------------------------------------------------------
 *
 * join.c
 *	  Selectivity of a join clause on 1C references.
 *
 * A single-kind reference holds the id of one object of one table, or the
 * empty value (sixteen zero bytes), which is the id of no object and equals
 * only other empty values.  Which table is not looked up: 1C compares a
 * single-kind reference without a type check only with the id of the table
 * it refers to, or with another reference of the same type (refcache.c).
 * Two forms of a join clause follow:
 *
 *	 A.f = T._idrref	   reference -> its target: a declared foreign key, as
 *						   the core treats one, except that empty references
 *						   match nothing
 *	 A.f = B.g			   two references to one table: empty matches empty;
 *						   filled values come from one domain and are matched
 *						   as the core matches two columns, without the empty
 *						   value
 *
 * A reference may be in a temporary table: 1C builds them with the same
 * column names, and they have statistics once 1C runs ANALYZE on them.  A
 * temporary table has no key (refcache.c).  Without statistics on a
 * reference the clause is left to the server.
 *
 * In a parameterized scan the rows per value of the outer side are estimated
 * apart from the join (probe_sel()).
 *
 * A restriction of a column on the empty value ("ref <> empty") is taken
 * into account (empty.c): the distribution is then the one of the rows that
 * pass.
 *
 * _idrref of a 1C table is the object id.  It is unique in practice, though
 * the unique index often includes the data separator (_fld2488, _idrref), so
 * the planner does not see it as unique; it is taken as the key here, with
 * its n_distinct as the number of objects when known.
 *
 * The statistics of each side come from examine_variable(), as for any core
 * estimator: null fraction, MCV list, histogram, n_distinct.  The empty
 * share is its MCV frequency; if it is not in the list but the histogram
 * starts with it, the share of an average non-MCV value; otherwise none.
 *
 * Copyright (c) 2026, Andrei Lepikhov
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <math.h>

#include "access/htup_details.h"
#include "catalog/pg_statistic.h"
#include "varatt.h"
#include "nodes/pathnodes.h"
#include "optimizer/pathnode.h"
#include "utils/catcache.h"
#include "utils/hsearch.h"
#include "utils/inval.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/selfuncs.h"
#include "utils/syscache.h"

#include "pg_1cref.h"

#define REF_LEN		16

/* the distribution of one side of the clause */
typedef struct Side
{
	VariableStatData vd;
	Oid			relid;			/* table of the column */
	AttrNumber	att;
	bool		inh;			/* statistics with inheritance children */
	bool		is_ref;			/* a single-kind reference */
	bool		is_key;			/* the object id of its table */

	double		nullfrac;
	double		empty;			/* share of empty references */
	double		filled;			/* share of filled values */
	double		nd_filled;		/* distinct filled values */
	double		nd_key;			/* distinct ids of a key side */
	double		tuples;			/* rows of the table */
	double		rows;			/* rows after its own restrictions */

	/* MCV list without the empty value, sorted by value */
	int			nmcv;
	bytea	  **mcv;
	double	   *mcvfreq;
	int		   *mcvrank;		/* position in the list by frequency */
	double		mcvsum;
	double		fscale;			/* MCV frequencies are of all rows; the share
								 * among the rows a restriction leaves */
} Side;

/* an MCV frequency of a side among the rows its restrictions leave */
#define FREQ(s, k)	((s)->mcvfreq[k] * (s)->fscale)
#define MCVSUM(s)	((s)->mcvsum * (s)->fscale)

static bool
is_empty_ref(Datum d)
{
	bytea	   *b = DatumGetByteaPP(d);
	const char *p = VARDATA_ANY(b);

	if (VARSIZE_ANY_EXHDR(b) != REF_LEN)
		return false;
	for (int i = 0; i < REF_LEN; i++)
		if (p[i] != 0)
			return false;
	return true;
}

static int
bytea_cmp(const void *a, const void *b)
{
	bytea	   *x = *(bytea *const *) a;
	bytea	   *y = *(bytea *const *) b;
	int			lx = VARSIZE_ANY_EXHDR(x),
				ly = VARSIZE_ANY_EXHDR(y);
	int			c = memcmp(VARDATA_ANY(x), VARDATA_ANY(y), Min(lx, ly));

	return c != 0 ? c : (lx > ly) - (lx < ly);
}

/* the MCV list sorted by value, for a merge of two lists */
typedef struct McvPair
{
	bytea	   *v;				/* first: bytea_cmp() reads it */
	double		f;
	int			rank;
} McvPair;

/*
 * The statistics of a column, parsed once: null fraction, the empty share if
 * it is an MCV, whether the histogram starts with the empty value, and the
 * MCV list without it, sorted by value.  Planning a 1C query asks about the
 * same columns many times (every parameterized path re-estimates its
 * clauses), and an MCV list of a few thousand values is worth parsing once.
 *
 * The cache is per backend.  An entry is dropped when its pg_statistic row
 * is invalidated (ANALYZE, a dropped table).  1C sessions create, analyze
 * and drop temporary tables all the time, and every backend receives the
 * invalidations of all of them, so the callback must cost nothing for rows
 * the cache does not hold: it looks the hash value up in an index of the
 * hash values the cache holds and only notes a match.  Noted entries, and
 * the whole cache past STAT_CACHE_LIMIT, are freed at the start of the next
 * estimate, never in the middle of one, so a Side may point into an entry.
 * (Scanning the cache on every invalidation cost up to a second of planning
 * on a busy 1C load.)
 */
typedef struct StatKey
{
	Oid			relid;
	AttrNumber	att;
	bool		inh;
} StatKey;

typedef struct ColStats
{
	StatKey		key;			/* hash key: zeroed, then filled */
	uint32		hash;			/* syscache hash of the pg_statistic row */
	bool		broken;			/* parsing failed half-way */
	MemoryContext cxt;			/* holds the arrays below */
	double		nullfrac;
	double		empty_mcv;		/* -1: the empty value is not an MCV */
	bool		hist_empty;		/* the histogram starts with it */
	double		mcvsum;
	double		mcvmin;			/* the rarest MCV */
	int			nmcv;
	bytea	  **mcv;
	double	   *mcvfreq;
	int		   *mcvrank;
} ColStats;

#define STAT_CACHE_LIMIT	(32 * 1024 * 1024)
#define MAX_PENDING			256

/* how many entries of the cache have a hash value */
typedef struct HashCount
{
	uint32		hash;
	int			n;
} HashCount;

static MemoryContext stat_cxt = NULL;
static HTAB *stat_cache = NULL;
static HTAB *stat_hashes = NULL;
static uint32 pending[MAX_PENDING];	/* invalidated hash values we hold */
static int	npending = 0;
static bool stat_reset = false;

static void
stat_inval(Datum arg, int cacheid, uint32 hashvalue)
{
	if (stat_cache == NULL)
		return;
	if (hashvalue == 0)
	{
		stat_reset = true;
		return;
	}
	if (hash_search(stat_hashes, &hashvalue, HASH_FIND, NULL) == NULL)
		return;
	if (npending < MAX_PENDING)
		pending[npending++] = hashvalue;
	else
		stat_reset = true;
}

static void
count_hash(uint32 hash, int delta)
{
	bool		found;
	HashCount  *h = hash_search(stat_hashes, &hash, HASH_ENTER, &found);

	if (!found)
		h->n = 0;
	h->n += delta;
	if (h->n <= 0)
		hash_search(stat_hashes, &hash, HASH_REMOVE, NULL);
}

static void
drop_entry(ColStats *e)
{
	count_hash(e->hash, -1);
	MemoryContextDelete(e->cxt);
	hash_search(stat_cache, &e->key, HASH_REMOVE, NULL);
}

/* free what was invalidated since the last estimate; before any lookup */
static void
stat_cache_begin(void)
{
	if (stat_cxt == NULL)
	{
		if (CacheMemoryContext == NULL)
			CreateCacheMemoryContext();
		stat_cxt = AllocSetContextCreate(CacheMemoryContext, "pg_1cref statistics",
										 ALLOCSET_DEFAULT_SIZES);
		CacheRegisterSyscacheCallback(STATRELATTINH, stat_inval, (Datum) 0);
	}
	if (stat_cache != NULL &&
		(stat_reset || MemoryContextMemAllocated(stat_cxt, true) > STAT_CACHE_LIMIT))
	{
		MemoryContextReset(stat_cxt);
		stat_cache = NULL;
		stat_hashes = NULL;
	}
	else if (npending > 0)
	{
		HASH_SEQ_STATUS st;
		ColStats   *e;

		hash_seq_init(&st, stat_cache);
		while ((e = hash_seq_search(&st)) != NULL)
		{
			for (int i = 0; i < npending; i++)
			{
				if (e->hash == pending[i])
				{
					drop_entry(e);	/* removing the current one is allowed */
					break;
				}
			}
		}
	}
	npending = 0;
	stat_reset = false;
	if (stat_cache == NULL)
	{
		HASHCTL		ctl;

		ctl.keysize = sizeof(StatKey);
		ctl.entrysize = sizeof(ColStats);
		ctl.hcxt = stat_cxt;
		stat_cache = hash_create("pg_1cref statistics", 256, &ctl,
								 HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
		ctl.keysize = sizeof(uint32);
		ctl.entrysize = sizeof(HashCount);
		ctl.hcxt = stat_cxt;
		stat_hashes = hash_create("pg_1cref statistics hashes", 256, &ctl,
								  HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
	}
}

static void
parse_stats(ColStats *e, HeapTuple st)
{
	AttStatsSlot sl;
	McvPair    *p;
	MemoryContext old = MemoryContextSwitchTo(e->cxt);

	e->nullfrac = ((Form_pg_statistic) GETSTRUCT(st))->stanullfrac;
	e->empty_mcv = -1;
	e->mcvmin = 1.0;
	if (get_attstatsslot(&sl, st, STATISTIC_KIND_MCV, InvalidOid,
						 ATTSTATSSLOT_VALUES | ATTSTATSSLOT_NUMBERS))
	{
		e->mcv = palloc(sizeof(bytea *) * Max(sl.nvalues, 1));
		e->mcvfreq = palloc(sizeof(double) * Max(sl.nvalues, 1));
		e->mcvrank = palloc(sizeof(int) * Max(sl.nvalues, 1));
		p = palloc(sizeof(McvPair) * Max(sl.nvalues, 1));
		for (int i = 0; i < sl.nvalues; i++)
		{
			if (is_empty_ref(sl.values[i]))
			{
				e->empty_mcv = sl.numbers[i];
				continue;
			}
			p[e->nmcv].v = DatumGetByteaPCopy(sl.values[i]);
			p[e->nmcv].f = sl.numbers[i];
			p[e->nmcv].rank = e->nmcv;
			e->mcvsum += sl.numbers[i];
			e->mcvmin = Min(e->mcvmin, sl.numbers[i]);
			e->nmcv++;
		}
		free_attstatsslot(&sl);
		qsort(p, e->nmcv, sizeof(McvPair), bytea_cmp);
		for (int i = 0; i < e->nmcv; i++)
		{
			e->mcv[i] = p[i].v;
			e->mcvfreq[i] = p[i].f;
			e->mcvrank[i] = p[i].rank;
		}
		pfree(p);
	}
	if (e->empty_mcv < 0 &&
		get_attstatsslot(&sl, st, STATISTIC_KIND_HISTOGRAM, InvalidOid,
						 ATTSTATSSLOT_VALUES))
	{
		e->hist_empty = (sl.nvalues > 0 && is_empty_ref(sl.values[0]));
		free_attstatsslot(&sl);
	}
	MemoryContextSwitchTo(old);
}

static ColStats *
col_stats(Side *s, HeapTuple st)
{
	StatKey		key;
	ColStats   *e;
	bool		found;

	memset(&key, 0, sizeof(key));
	key.relid = s->relid;
	key.att = s->att;
	key.inh = s->inh;
	e = hash_search(stat_cache, &key, HASH_ENTER, &found);
	if (found && !e->broken)
		return e;
	if (found)
	{
		/* an error left it half-built; no Side points into it */
		count_hash(e->hash, -1);
		MemoryContextDelete(e->cxt);
	}

	memset((char *) e + sizeof(StatKey), 0, sizeof(ColStats) - sizeof(StatKey));
	e->hash = GetSysCacheHashValue3(STATRELATTINH, ObjectIdGetDatum(s->relid),
									Int16GetDatum(s->att), BoolGetDatum(s->inh));
	e->cxt = AllocSetContextCreate(stat_cxt, "pg_1cref column statistics",
								   ALLOCSET_SMALL_SIZES);
	count_hash(e->hash, 1);
	e->broken = true;			/* until parsed */
	parse_stats(e, st);
	e->broken = false;
	return e;
}

/*
 * Fill the distribution of a side from its statistics.  False if there are
 * none: the clause is then left to the server.  A key side needs no column
 * statistics: its distinct count is n_distinct if known, else the row count
 * (the id is unique in practice).
 */
static bool
load_side(PlannerInfo *root, Side *s)
{
	HeapTuple	st = s->vd.statsTuple;
	bool		isdefault;
	double		nd;
	ColStats   *cs;

	if (s->vd.rel == NULL || s->vd.rel->tuples <= 0)
		return false;
	s->tuples = s->vd.rel->tuples;
	s->rows = s->vd.rel->rows;
	nd = get_variable_numdistinct(&s->vd, &isdefault);
	if (s->is_key)
	{
		s->nd_key = isdefault ? s->tuples : Max(1.0, Min(nd, s->tuples));
		return true;
	}
	if (!HeapTupleIsValid(st) || isdefault)
		return false;

	cs = col_stats(s, st);
	s->nullfrac = cs->nullfrac;
	s->nmcv = cs->nmcv;
	s->mcv = cs->mcv;
	s->mcvfreq = cs->mcvfreq;
	s->mcvrank = cs->mcvrank;
	s->mcvsum = cs->mcvsum;
	if (cs->empty_mcv >= 0)
		s->empty = cs->empty_mcv;
	else if (cs->hist_empty && nd > s->nmcv)
	{
		/*
		 * The empty value is the least one: the histogram starts with it.
		 * Its share is then a guess, that of an average non-MCV value, and
		 * not more than that of the rarest MCV.
		 */
		s->empty = Max(0.0, 1.0 - s->nullfrac - s->mcvsum) / (nd - s->nmcv);
		if (s->nmcv > 0)
			s->empty = Min(s->empty, cs->mcvmin);
	}
	s->filled = Max(0.0, 1.0 - s->nullfrac - s->empty);
	s->nd_filled = Max(1.0, nd - (s->empty > 0 ? 1 : 0));

	/*
	 * A restriction on the column itself ("ref <> empty", "ref = empty")
	 * is already counted in the rows of the table; the selectivity of the
	 * join must be the one among the rows it leaves.
	 */
	switch (p1c_empty_state(s->vd.rel, ((Var *) s->vd.var)->varno, s->att))
	{
		case P1C_EMPTY_NONE:
			if (s->filled <= 0)
				return false;	/* the statistics disagree: leave it */
			s->fscale = 1.0 / s->filled;
			s->nullfrac = 0;
			s->empty = 0;
			s->filled = 1.0;
			break;
		case P1C_EMPTY_ONLY:
			s->nullfrac = 0;
			s->empty = 1.0;
			s->filled = 0;
			s->nmcv = 0;
			s->mcvsum = 0;
			break;
		case P1C_EMPTY_ANY:
			break;
	}
	return true;
}

/*
 * Join selectivity of the filled values of two columns over one domain,
 * as eqjoinsel_inner() computes it, the empty value taken out of both.
 */
static double
filled_inner(Side *a, Side *b)
{
	double		match_prod = 0,
				match_a = 0,
				match_b = 0;
	int			nmatch = 0;
	int			i = 0,
				j = 0;
	double		other_a,
				other_b,
				unmatch_a,
				unmatch_b,
				sel_a,
				sel_b;

	if (a->nmcv == 0 || b->nmcv == 0)
		return a->filled * b->filled / Max(a->nd_filled, b->nd_filled);

	while (i < a->nmcv && j < b->nmcv)
	{
		int			c = bytea_cmp(&a->mcv[i], &b->mcv[j]);

		if (c == 0)
		{
			match_prod += FREQ(a, i) * FREQ(b, j);
			match_a += FREQ(a, i);
			match_b += FREQ(b, j);
			nmatch++;
			i++;
			j++;
		}
		else if (c < 0)
			i++;
		else
			j++;
	}
	unmatch_a = MCVSUM(a) - match_a;
	unmatch_b = MCVSUM(b) - match_b;
	other_a = Max(0.0, a->filled - MCVSUM(a));
	other_b = Max(0.0, b->filled - MCVSUM(b));

	sel_a = match_prod;
	if (b->nd_filled > b->nmcv)
		sel_a += unmatch_a * other_b / (b->nd_filled - b->nmcv);
	if (b->nd_filled > nmatch)
		sel_a += other_a * (other_b + unmatch_b) / (b->nd_filled - nmatch);
	sel_b = match_prod;
	if (a->nd_filled > a->nmcv)
		sel_b += unmatch_b * other_a / (a->nd_filled - a->nmcv);
	if (a->nd_filled > nmatch)
		sel_b += other_b * (other_a + unmatch_a) / (a->nd_filled - nmatch);
	return Min(sel_a, sel_b);
}

/* distinct filled values that survive the side's own restrictions */
static double
nd_filled_rows(Side *s)
{
	return Max(1.0, Min(s->nd_filled, s->filled * s->rows));
}

/*
 * Semi join selectivity of the filled values: the share of the outer side
 * o whose filled value has a partner among the filled values of i, as
 * eqjoinsel_semi() computes it, the empty value taken out of both.
 */
static double
filled_semi(Side *o, Side *i)
{
	double		nd_o = o->nd_filled,
				nd_i = nd_filled_rows(i);	/* clamped to i's rows */
	double		matchfreq = 0,
				uncertain;
	int			nmatch = 0;
	int			a = 0,
				b = 0;
	int			clamped;

	if (o->nmcv == 0 || i->nmcv == 0)
		return (nd_o <= nd_i) ? o->filled : o->filled * nd_i / nd_o;

	/* of i's MCVs, only as many of the most common as i can still hold */
	clamped = (int) Min((double) i->nmcv, nd_i);
	while (a < o->nmcv && b < i->nmcv)
	{
		int			c = bytea_cmp(&o->mcv[a], &i->mcv[b]);

		if (c == 0)
		{
			if (i->mcvrank[b] < clamped)
			{
				matchfreq += FREQ(o, a);
				nmatch++;
			}
			a++;
			b++;
		}
		else if (c < 0)
			a++;
		else
			b++;
	}
	matchfreq = Min(matchfreq, o->filled);
	uncertain = o->filled - matchfreq;
	nd_o -= nmatch;
	nd_i -= nmatch;
	if (nd_o <= nd_i || nd_i < 0)
		return matchfreq + uncertain;
	return matchfreq + uncertain * nd_i / nd_o;
}

/* does the inner side keep at least one empty value after its restrictions */
static double
has_empty(Side *s)
{
	return (s->empty * s->rows >= 1.0) ? 1.0 : s->empty * s->rows;
}

/*
 * Selectivity of a join clause with the reference on o (the outer side for
 * a semi join) and i.  Returns -1 when the clause is not one of ours.
 */
static double
clause_sel(Side *o, Side *i, JoinType jointype)
{
	bool		semi = (jointype == JOIN_SEMI || jointype == JOIN_ANTI);

	/* reference -> its target: a filled value is one id of the key */
	if (o->is_ref && i->is_key)
	{
		if (!semi)
			return o->filled / i->nd_key;
		/* filled rows of o find their target if it passed i's restrictions */
		return o->filled * Min(1.0, i->rows / i->tuples);
	}
	if (i->is_ref && o->is_key)
	{
		if (!semi)
			return i->filled / o->nd_key;
		/* ids of the target referred to by what is left of i */
		return Min(1.0, nd_filled_rows(i) / o->nd_key);
	}

	if (!o->is_ref || !i->is_ref)
		return -1;

	/* reference = reference */
	if (!semi)
		return o->empty * i->empty + filled_inner(o, i);
	return o->empty * has_empty(i) + filled_semi(o, i);
}

static void
init_side(Side *s, VariableStatData *vd)
{
	memset(s, 0, sizeof(Side));
	s->vd = *vd;				/* released by the caller through its own copy */
	s->fscale = 1.0;
}

/* fill identity of the side: table, column, reference or key */
static bool
identify(PlannerInfo *root, Side *s)
{
	Var		   *var;
	RangeTblEntry *rte;
	const RefCols *c;

	if (s->vd.var == NULL || !IsA(s->vd.var, Var))
		return false;
	var = (Var *) s->vd.var;
	if (var->varlevelsup != 0 || var->varno <= 0 ||
		var->varno >= root->simple_rel_array_size)
		return false;
	rte = root->simple_rte_array[var->varno];
	if (rte == NULL || rte->rtekind != RTE_RELATION)
		return false;
	s->relid = rte->relid;
	s->att = var->varattno;
	s->inh = rte->inh;
	c = p1c_ref_cols(s->relid);
	s->is_ref = p1c_is_ref(c, s->att);
	s->is_key = (s->att > 0 && s->att == c->key);
	return true;
}

/*
 * Does the model cover this pair?  Decided before any statistics are read:
 * most clauses with a reference on one side (a composite or multi-kind
 * reference on the other) are not ours.
 */
static bool
covered(Side *a, Side *b)
{
	return (a->is_ref && (b->is_ref || b->is_key)) ||
		(b->is_ref && a->is_key);
}

/* the relation of a set of relids, base or join, or NULL */
static RelOptInfo *
input_rel(PlannerInfo *root, Relids relids)
{
	int			relid;

	if (bms_get_singleton_member(relids, &relid))
		return find_base_rel_noerr(root, relid);
	return find_join_rel(root, relids);
}

/*
 * Rows of the scanned table per value of the outer side, in a
 * parameterized scan.
 *
 * Which values the outer side sends is not known: its own restrictions
 * and joins decide that, and the statistics of its column do not describe
 * them.  So a filled value is taken as a typical one, as the server takes
 * an unknown parameter (var_eq_non_const(): non-null share / n_distinct),
 * and the frequencies of common values are not matched: the join estimate
 * does match them, and on a filtered outer side it overstates the rows of
 * a probe several times.  The path and the join then differ, as they do in
 * the server.  What the module adds is the empty value:
 *
 *	 reference <- key	 an id of the target finds the rows referring to
 *						 it: filled / ids of the target (a foreign key);
 *						 not referred ids find nothing
 *	 reference = reference	an empty value finds the empties, a filled one
 *						 a typical share: e_out * e_scan +
 *						 f_out * f_scan / n_distinct of filled values
 *
 * Without empty values the second form is the server's estimate.
 */
static double
probe_sel(Side *scan, Side *outer)
{
	if (scan->is_ref && outer->is_key)
		return scan->filled / outer->nd_key;
	if (scan->is_ref && outer->is_ref)
		return outer->empty * scan->empty +
			outer->filled * scan->filled / scan->nd_filled;
	return -1;
}

/*
 * Selectivity of "a = b" for a join (varRelid = 0), or -1 to leave it to
 * the server.
 */
double
p1c_join_clause_sel(PlannerInfo *root, OpExpr *clause, JoinType jointype,
					SpecialJoinInfo *sjinfo)
{
	VariableStatData vd1,
				vd2;
	bool		reversed;
	Side		s1,
				s2;
	double		sel = -1;

	get_join_variables(root, clause->args, sjinfo, &vd1, &vd2, &reversed);
	init_side(&s1, &vd1);
	init_side(&s2, &vd2);

	stat_cache_begin();
	if (identify(root, &s1) && identify(root, &s2) && covered(&s1, &s2) &&
		load_side(root, &s1) && load_side(root, &s2))
	{
		/* for a semi join the outer side comes first, as in eqjoinsel() */
		Side	   *o = reversed ? &s2 : &s1;
		Side	   *i = reversed ? &s1 : &s2;

		/*
		 * The inner side of a semi join is the whole min_righthand: as in
		 * eqjoinsel_semi(), it holds no more values than its rows.
		 */
		if (jointype == JOIN_SEMI || jointype == JOIN_ANTI)
		{
			RelOptInfo *irel = input_rel(root, sjinfo->min_righthand);

			if (irel != NULL && irel->rows > 0)
				i->rows = Min(i->rows, irel->rows);
		}
		sel = clause_sel(o, i, jointype);
	}

	ReleaseVariableStats(vd1);
	ReleaseVariableStats(vd2);
	if (sel < 0)
		return -1;
	CLAMP_PROBABILITY(sel);
	return sel;
}

/*
 * Selectivity of "a = b" in a parameterized scan of relation varRelid: rows
 * of the scanned table per one value of the other side.  -1 to leave it to
 * the server.
 */
double
p1c_param_clause_sel(PlannerInfo *root, OpExpr *clause, int varRelid)
{
	VariableStatData vd1,
				vd2;
	Side		s1,
				s2;
	Side	   *scan,
			   *outer;
	double		sel = -1;

	/* both sides with their own statistics, as for a join */
	examine_variable(root, linitial(clause->args), 0, &vd1);
	examine_variable(root, lsecond(clause->args), 0, &vd2);
	init_side(&s1, &vd1);
	init_side(&s2, &vd2);

	stat_cache_begin();
	if (identify(root, &s1) && identify(root, &s2) && covered(&s1, &s2))
	{
		Var		   *v1 = (Var *) s1.vd.var;
		Var		   *v2 = (Var *) s2.vd.var;

		if (v1->varno == varRelid)
		{
			scan = &s1;
			outer = &s2;
		}
		else if (v2->varno == varRelid)
		{
			scan = &s2;
			outer = &s1;
		}
		else
			scan = outer = NULL;

		/* a scan of the target by its key is estimated well by the server */
		if (scan != NULL && !scan->is_key &&
			load_side(root, scan) && load_side(root, outer))
			sel = probe_sel(scan, outer);
	}

	ReleaseVariableStats(vd1);
	ReleaseVariableStats(vd2);
	if (sel < 0)
		return -1;
	CLAMP_PROBABILITY(sel);
	return sel;
}
