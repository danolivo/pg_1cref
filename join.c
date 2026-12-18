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
 * In a parameterized scan the selectivity is the same as for the join: the
 * rows of the scanned side per row of the outer one.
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
	int			rank;
} McvPair;

static void
sort_mcv(Side *s)
{
	McvPair    *p;

	s->mcvrank = palloc(sizeof(int) * Max(s->nmcv, 1));
	for (int i = 0; i < s->nmcv; i++)
		s->mcvrank[i] = i;
	if (s->nmcv < 2)
		return;
	p = palloc(sizeof(McvPair) * s->nmcv);
	for (int i = 0; i < s->nmcv; i++)
	{
		p[i].v = s->mcv[i];
		p[i].f = s->mcvfreq[i];
		p[i].rank = i;
	}
	qsort(p, s->nmcv, sizeof(McvPair), bytea_cmp);
	for (int i = 0; i < s->nmcv; i++)
	{
		s->mcv[i] = p[i].v;
		s->mcvfreq[i] = p[i].f;
		s->mcvrank[i] = p[i].rank;
	}
	pfree(p);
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
	AttStatsSlot sl;
	bool		isdefault;
	double		nd;
	double		empty_mcv = -1;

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
	s->nullfrac = ((Form_pg_statistic) GETSTRUCT(st))->stanullfrac;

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
		/*
		 * The empty value is the least one: the histogram starts with it.
		 * Its share is then a guess, that of an average non-MCV value, and
		 * not more than that of the rarest MCV.
		 */
		if (sl.nvalues > 0 && is_empty_ref(sl.values[0]) && nd > s->nmcv)
		{
			s->empty = Max(0.0, 1.0 - s->nullfrac - s->mcvsum) / (nd - s->nmcv);
			for (int i = 0; i < s->nmcv; i++)
				s->empty = Min(s->empty, s->mcvfreq[i]);
		}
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
				matchfreq += o->mcvfreq[a];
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
	c = p1c_ref_cols(s->relid);
	s->is_ref = p1c_is_ref(c, s->att);
	s->is_key = (s->att > 0 && s->att == c->key);
	return true;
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
		(s1.is_ref || s2.is_ref) &&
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

	if (identify(root, &s1) && identify(root, &s2) &&
		(s1.is_ref || s2.is_ref))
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

		/*
		 * Rows of the scanned table per value of the outer side: the join
		 * selectivity, so that a parameterized path and the join agree.  A
		 * scan of the target by its key is estimated well by the server.
		 */
		if (scan != NULL && !scan->is_key &&
			load_side(root, scan) && load_side(root, outer))
			sel = clause_sel(scan, outer, JOIN_INNER);
	}

	ReleaseVariableStats(vd1);
	ReleaseVariableStats(vd2);
	if (sel < 0)
		return -1;
	CLAMP_PROBABILITY(sel);
	return sel;
}
