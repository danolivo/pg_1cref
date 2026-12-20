/*-------------------------------------------------------------------------
 *
 * indexcorr.c
 *	  Index correlation from the first column not fixed by an equality.
 *
 * btcostestimate() takes the ordering correlation of a btree index from its
 * first column only (times 0.75 for a multi-column index).  In 1C every
 * index starts with the data separator, a column that holds one value: its
 * correlation is 1, so every 1C index looks well ordered and the heap side
 * of an index scan gets a discount (csquared = 0.5625) whatever the real
 * order of the column that follows.
 *
 * That value is an ANALYZE artifact: a one-valued column always gets
 * correlation 1 (compare_scalars() breaks ties by tuple position).
 *
 * Three rules, chosen by pg_1cref.index_correlation:
 *
 *	 skip_dense		(also 'on') skip leading key columns that are one-valued,
 *					or fixed by an equality while the fixed prefix stays dense
 *					on the heap (prefix selectivity * tuples per page >= 1:
 *					nearly every page holds some of its rows), and take the correlation of the first other
 *					column, times 0.75 if more key columns follow.  A dense
 *					fixed subset is visited in the order of the next column;
 *					a sparse one is packed (or not) as its own column says.
 *	 skip_constant	skip leading key columns with n_distinct = 1
 *					and take the correlation of the first other column, times
 *					0.75 if more key columns follow it: the server's rule
 *					without the artifact.  It does not depend on the clauses.
 *	 first_unfixed	take the correlation of the first key column not fixed by
 *					an equality in the scan's index clauses.  Kept for
 *					comparison only: the order of the next column says nothing
 *					about how densely the rows of the fixed prefix are packed,
 *					so for a prefix scattered over the table it underestimates
 *					heap pages many times (see the test).
 *
 * Correlation stands in for clustering here, as in the server: neither rule
 * models the heap blocks of a small group fetched by a parameterized probe.
 *
 * It wraps IndexOptInfo->amcostestimate of btree indexes from
 * get_relation_info_hook: get_relation_info() fills the pointer before it
 * calls the hook, and cost_index() takes the correlation from the
 * amcostestimate output.  Only the correlation output is changed.
 *
 * Off by default.
 *
 * Copyright (c) 2026, Andrei Lepikhov
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/stratnum.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_statistic.h"
#include "nodes/makefuncs.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "optimizer/plancat.h"
#include "parser/parsetree.h"
#include "utils/guc.h"
#include "utils/index_selfuncs.h"
#include "utils/lsyscache.h"
#include "utils/selfuncs.h"

#include "pg_1cref.h"

typedef enum
{
	P1C_CORR_OFF,
	P1C_CORR_SKIP_DENSE,
	P1C_CORR_SKIP_CONSTANT,
	P1C_CORR_FIRST_UNFIXED
} P1cCorrMode;

static const struct config_enum_entry corr_modes[] = {
	{"off", P1C_CORR_OFF, false},
	{"skip_dense", P1C_CORR_SKIP_DENSE, false},
	{"skip_constant", P1C_CORR_SKIP_CONSTANT, false},
	{"first_unfixed", P1C_CORR_FIRST_UNFIXED, false},
	{"on", P1C_CORR_SKIP_DENSE, true},
	{NULL, 0, false}
};

static int	p1c_index_correlation = P1C_CORR_OFF;
static get_relation_info_hook_type prev_get_relation_info_hook = NULL;

/*
 * The equality that fixes index column col among the scan's index clauses,
 * or NULL.
 */
static RestrictInfo *
column_fixed(IndexOptInfo *index, List *indexclauses, int col)
{
	ListCell   *lc;

	foreach(lc, indexclauses)
	{
		IndexClause *iclause = lfirst_node(IndexClause, lc);
		ListCell   *lc2;

		if (iclause->indexcol != col)
			continue;
		foreach(lc2, iclause->indexquals)
		{
			RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc2);
			OpExpr	   *op = (OpExpr *) rinfo->clause;

			if (!IsA(op, OpExpr))
				continue;		/* = ANY, row comparison, IS NULL */
			if (get_op_opfamily_strategy(op->opno, index->opfamily[col]) ==
				BTEqualStrategyNumber)
				return rinfo;
		}
	}
	return NULL;
}

/*
 * Would the rows of the fixed prefix, extended by equality rinfo, still be
 * on nearly every heap page: prefix selectivity times tuples per page >= 1.
 * Columns are combined by product (independence); for a clause on an outer
 * value the selectivity is that of an unknown value (1/n_distinct).  On
 * success *prefix_sel takes the clause in.
 */
static bool
fixed_dense(PlannerInfo *root, IndexOptInfo *index, RestrictInfo *rinfo,
			Selectivity *prefix_sel)
{
	RelOptInfo *rel = index->rel;
	Selectivity sel;

	if (rel->pages <= 0 || rel->tuples <= 0)
		return false;
	sel = *prefix_sel *
		clause_selectivity(root, (Node *) rinfo, rel->relid, JOIN_INNER, NULL);
	if (sel * rel->tuples / rel->pages < 1.0)
		return false;
	*prefix_sel = sel;
	return true;
}

/*
 * Correlation of index column col as btcostestimate() reads it for column 0,
 * or 0 when there are no statistics; *ndistinct is stadistinct, or 0.  false
 * for an expression column.
 */
static bool
column_stats(PlannerInfo *root, IndexOptInfo *index, int col,
			 double *corr, double *ndistinct)
{
	AttrNumber	attnum = index->indexkeys[col];
	Var		   *var;
	VariableStatData vardata;
	Oid			sortop;
	AttStatsSlot sslot;

	if (attnum == 0)
		return false;

	var = makeVar(index->rel->relid, attnum,
				  get_atttype(planner_rt_fetch(index->rel->relid, root)->relid, attnum),
				  -1, InvalidOid, 0);
	examine_variable(root, (Node *) var, 0, &vardata);

	*corr = 0.0;
	*ndistinct = HeapTupleIsValid(vardata.statsTuple) ?
		((Form_pg_statistic) GETSTRUCT(vardata.statsTuple))->stadistinct : 0.0;
	sortop = get_opfamily_member(index->opfamily[col],
								 index->opcintype[col],
								 index->opcintype[col],
								 BTLessStrategyNumber);
	if (HeapTupleIsValid(vardata.statsTuple) && OidIsValid(sortop) &&
		get_attstatsslot(&sslot, vardata.statsTuple,
						 STATISTIC_KIND_CORRELATION, sortop,
						 ATTSTATSSLOT_NUMBERS))
	{
		Assert(sslot.nnumbers == 1);
		*corr = sslot.numbers[0];
		if (index->reverse_sort[col])
			*corr = -*corr;
		free_attstatsslot(&sslot);
	}
	ReleaseVariableStats(vardata);
	return true;
}

static void
p1c_btcostestimate(PlannerInfo *root, IndexPath *path, double loop_count,
				   Cost *indexStartupCost, Cost *indexTotalCost,
				   Selectivity *indexSelectivity, double *indexCorrelation,
				   double *indexPages)
{
	IndexOptInfo *index = path->indexinfo;
	int			ncols = index->nkeycolumns;
	int			col;
	double		corr = 0.0;
	double		nd = 0.0;

	btcostestimate(root, path, loop_count, indexStartupCost, indexTotalCost,
				   indexSelectivity, indexCorrelation, indexPages);

	if (p1c_index_correlation == P1C_CORR_OFF || ncols < 2)
		return;

	if (p1c_index_correlation == P1C_CORR_FIRST_UNFIXED)
	{
		for (col = 0; col < ncols; col++)
			if (column_fixed(index, path->indexclauses, col) == NULL)
				break;
		/* nothing fixed: btcostestimate's answer; all fixed: order is moot */
		if (col == 0 || col == ncols ||
			!column_stats(root, index, col, &corr, &nd))
			return;
	}
	else
	{
		/*
		 * Skip one-valued leading columns and, for skip_dense, leading columns
		 * fixed by an equality while the fixed prefix stays dense; stop at an
		 * expression column.  One-valued columns add nothing to the prefix.
		 */
		Selectivity prefix_sel = 1.0;

		for (col = 0; col < ncols; col++)
		{
			RestrictInfo *rinfo;

			if (!column_stats(root, index, col, &corr, &nd))
				return;
			if (nd == 1.0)
				continue;
			if (p1c_index_correlation == P1C_CORR_SKIP_DENSE &&
				(rinfo = column_fixed(index, path->indexclauses, col)) != NULL &&
				fixed_dense(root, index, rinfo, &prefix_sel))
				continue;
			break;
		}
		/* nothing skipped, or everything: btcostestimate's answer stands */
		if (col == 0 || col == ncols)
			return;
	}

	elog(DEBUG2, "pg_1cref index_correlation: %s, loop_count %.0f, column %d, correlation %.3f -> %.3f",
		 get_rel_name(index->indexoid), loop_count, col + 1, *indexCorrelation,
		 (col < ncols - 1) ? corr * 0.75 : corr);

	*indexCorrelation = (col < ncols - 1) ? corr * 0.75 : corr;
}

static void
p1c_indexcorr_get_relation_info(PlannerInfo *root, Oid relationObjectId,
								bool inhparent, RelOptInfo *rel)
{
	ListCell   *lc;

	if (prev_get_relation_info_hook)
		prev_get_relation_info_hook(root, relationObjectId, inhparent, rel);

	/*
	 * Wrap every btree index that still has the stock estimator: the GUC is
	 * read at costing time, so a SET between planning steps is honoured.
	 */
	foreach(lc, rel->indexlist)
	{
		IndexOptInfo *index = (IndexOptInfo *) lfirst(lc);

		if (index->relam == BTREE_AM_OID &&
			index->amcostestimate == btcostestimate)
			index->amcostestimate = p1c_btcostestimate;
	}
}

void
p1c_indexcorr_init(void)
{
	DefineCustomEnumVariable(MODULE_NAME ".index_correlation",
							 "Where a btree index's correlation comes from: off, skip_dense (on), skip_constant, first_unfixed.",
							 "The server takes it from the first key column, which in 1C is the "
							 "one-valued data separator with an artificial correlation of 1.",
							 &p1c_index_correlation,
							 P1C_CORR_OFF,
							 corr_modes,
							 PGC_USERSET,
							 0,
							 NULL, NULL, NULL);

	prev_get_relation_info_hook = get_relation_info_hook;
	get_relation_info_hook = p1c_indexcorr_get_relation_info;
}
