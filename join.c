/*-------------------------------------------------------------------------
 *
 * join.c
 *	  Selectivity of a join clause on 1C strict references.
 *
 * A strict reference A.f names one target table T (strictref.c).  A filled
 * value is the id of exactly one row of T; the empty value (sixteen zero
 * bytes) is the id of no row and equals only other empty values.  Three
 * forms of a join clause follow:
 *
 *	 A.f = T._idrref	   reference -> its target: a declared foreign key, as
 *						   the core treats one, except that empty references
 *						   match nothing
 *	 A.f = B.g, same T	   empty matches empty; filled values come from one
 *						   domain and are matched as the core matches two
 *						   columns, without the empty value
 *	 A.f = B.g, T1 <> T2   filled values of two tables never coincide (ids are
 *						   unique across the infobase): only empties match
 *
 * _idrref of a 1C table is the object id.  It is unique in practice, though
 * the unique index often includes the data separator (_fld2488, _idrref), so
 * the planner does not see it as unique; it is taken as the key here.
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
#include "utils/lsyscache.h"
#include "utils/selfuncs.h"

#include "pg_1cref.h"

#define REF_LEN		16

/* the distribution of one side of the clause */
typedef struct Side
{
	VariableStatData vd;
	Oid			relid;			/* table of the column */
	AttrNumber	att;
	Oid			target;			/* target if a strict reference, else 0 */
	bool		is_key;			/* the column is _idrref of its table */

	double		nullfrac;
	double		empty;			/* share of empty references */
	double		filled;			/* share of filled values */
	double		nd_filled;		/* distinct filled values */
	double		tuples;			/* rows of the table */
	double		rows;			/* rows after its own restrictions */

	/* MCV list without the empty value */
	int			nmcv;
	bytea	  **mcv;
	double	   *mcvfreq;
	double		mcvsum;
} Side;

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
} McvPair;

static void
sort_mcv(Side *s)
{
	McvPair    *p;

	if (s->nmcv < 2)
		return;
	p = palloc(sizeof(McvPair) * s->nmcv);
	for (int i = 0; i < s->nmcv; i++)
	{
		p[i].v = s->mcv[i];
		p[i].f = s->mcvfreq[i];
	}
	qsort(p, s->nmcv, sizeof(McvPair), bytea_cmp);
	for (int i = 0; i < s->nmcv; i++)
	{
		s->mcv[i] = p[i].v;
		s->mcvfreq[i] = p[i].f;
	}
	pfree(p);
}

/*
 * Fill the distribution of a side from its statistics.  False if there are
 * none: the clause is then left to the server.
 */
static bool
load_side(PlannerInfo *root, Side *s)
{
	HeapTuple	st = s->vd.statsTuple;
	AttStatsSlot sl;
	bool		isdefault;
	double		nd;
	double		empty_mcv = -1;

	if (!HeapTupleIsValid(st) || s->vd.rel == NULL)
		return false;
	s->nullfrac = ((Form_pg_statistic) GETSTRUCT(st))->stanullfrac;
	s->tuples = s->vd.rel->tuples;
	s->rows = s->vd.rel->rows;
	nd = get_variable_numdistinct(&s->vd, &isdefault);
	if (isdefault || s->tuples <= 0)
		return false;

	if (get_attstatsslot(&sl, st, STATISTIC_KIND_MCV, InvalidOid,
						 ATTSTATSSLOT_VALUES | ATTSTATSSLOT_NUMBERS))
	{
		s->mcv = palloc(sizeof(bytea *) * sl.nvalues);
		s->mcvfreq = palloc(sizeof(double) * sl.nvalues);
		for (int i = 0; i < sl.nvalues; i++)
		{
			if (is_empty_ref(sl.values[i]))
			{
				empty_mcv = sl.numbers[i];
				continue;
			}
			/* keep a private copy: the slot is freed below */
			s->mcv[s->nmcv] = DatumGetByteaPCopy(sl.values[i]);
			s->mcvfreq[s->nmcv] = sl.numbers[i];
			s->mcvsum += sl.numbers[i];
			s->nmcv++;
		}
		free_attstatsslot(&sl);
	}

	if (empty_mcv >= 0)
		s->empty = empty_mcv;
	else if (get_attstatsslot(&sl, st, STATISTIC_KIND_HISTOGRAM, InvalidOid,
							  ATTSTATSSLOT_VALUES))
	{
		/* the empty value is the least one: the histogram starts with it */
		if (sl.nvalues > 0 && is_empty_ref(sl.values[0]) && nd > s->nmcv)
			s->empty = Max(0.0, 1.0 - s->nullfrac - s->mcvsum) / (nd - s->nmcv);
		free_attstatsslot(&sl);
	}

	s->filled = Max(0.0, 1.0 - s->nullfrac - s->empty);
	s->nd_filled = Max(1.0, nd - (s->empty > 0 ? 1 : 0));
	sort_mcv(s);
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
			match_prod += a->mcvfreq[i] * b->mcvfreq[j];
			match_a += a->mcvfreq[i];
			match_b += b->mcvfreq[j];
			nmatch++;
			i++;
			j++;
		}
		else if (c < 0)
			i++;
		else
			j++;
	}
	unmatch_a = a->mcvsum - match_a;
	unmatch_b = b->mcvsum - match_b;
	other_a = Max(0.0, a->filled - a->mcvsum);
	other_b = Max(0.0, b->filled - b->mcvsum);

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

	/* reference -> its target */
	if (o->target != InvalidOid && i->is_key && i->relid == o->target)
	{
		if (!semi)
			return o->filled / i->tuples;
		/* filled rows of o find their target if it passed i's restrictions */
		return o->filled * Min(1.0, i->rows / i->tuples);
	}
	if (i->target != InvalidOid && o->is_key && o->relid == i->target)
	{
		if (!semi)
			return i->filled / o->tuples;
		/* rows of the target referred to by what is left of i */
		return Min(1.0, nd_filled_rows(i) / o->tuples);
	}

	if (o->target == InvalidOid || i->target == InvalidOid)
		return -1;

	/* reference = reference */
	if (o->target != i->target)
		return semi ? o->empty * has_empty(i) : o->empty * i->empty;

	if (!semi)
		return o->empty * i->empty + filled_inner(o, i);
	return o->empty * has_empty(i) +
		o->filled * Min(1.0, nd_filled_rows(i) / o->nd_filled);
}

static void
init_side(Side *s, VariableStatData *vd)
{
	memset(s, 0, sizeof(Side));
	s->vd = *vd;				/* released by the caller through its own copy */
}

/* fill identity of the side: table, column, target, key */
static bool
identify(PlannerInfo *root, Side *s)
{
	Var		   *var;
	RangeTblEntry *rte;
	const StrictRefs *refs;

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
	refs = p1c_strict_refs(s->relid);
	for (int k = 0; k < refs->n; k++)
		if (refs->refs[k].att == s->att)
			s->target = refs->refs[k].target;
	s->is_key = (s->att > 0 && get_attnum(s->relid, "_idrref") == s->att);
	return true;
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

	if (identify(root, &s1) && identify(root, &s2) &&
		(s1.target != InvalidOid || s2.target != InvalidOid) &&
		load_side(root, &s1) && load_side(root, &s2))
	{
		/* for a semi join the outer side comes first, as in eqjoinsel() */
		if (reversed)
			sel = clause_sel(&s2, &s1, jointype);
		else
			sel = clause_sel(&s1, &s2, jointype);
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

	if (identify(root, &s1) && identify(root, &s2) &&
		(s1.target != InvalidOid || s2.target != InvalidOid))
	{
		Var		   *v1 = (Var *) s1.vd.var;

		if (v1->varno == varRelid)
		{
			scan = &s1;
			outer = &s2;
		}
		else
		{
			scan = &s2;
			outer = &s1;
		}

		/* a scan of the target by its key is estimated well by the server */
		if (!scan->is_key && load_side(root, scan) && load_side(root, outer))
		{
			if (scan->target != InvalidOid && outer->is_key &&
				outer->relid == scan->target)
			{
				/* a filled id from the target: rows that refer to it */
				sel = scan->filled / scan->nd_filled;
			}
			else if (scan->target != InvalidOid && outer->target != InvalidOid)
			{
				double		oe = outer->empty,
							of = outer->filled;

				if (oe + of > 0)
				{
					/* an empty value meets the empties, a filled one its object */
					sel = oe * scan->empty;
					if (scan->target == outer->target)
						sel += of * scan->filled / scan->nd_filled;
					sel /= (oe + of);
				}
			}
		}
	}

	ReleaseVariableStats(vd1);
	ReleaseVariableStats(vd2);
	if (sel < 0)
		return -1;
	CLAMP_PROBABILITY(sel);
	return sel;
}
