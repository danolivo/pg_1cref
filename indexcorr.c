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
 * Within one index scan, leading columns fixed by an equality (to a
 * constant, or to an outer value in a parameterized scan) are constant, and
 * the order of the heap visits is the order of the first column that is
 * not fixed.  This module takes the correlation of that column instead,
 * with the same 0.75 factor when more columns follow it.  Nothing here is
 * specific to 1C.
 *
 * It wraps IndexOptInfo->amcostestimate of btree indexes from
 * get_relation_info_hook: get_relation_info() fills the pointer before it
 * calls the hook, and cost_index() takes the correlation from the
 * amcostestimate output.  Only the correlation output is changed.
 *
 * Off by default: pg_1cref.index_correlation.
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
#include "optimizer/plancat.h"
#include "parser/parsetree.h"
#include "utils/guc.h"
#include "utils/index_selfuncs.h"
#include "utils/lsyscache.h"
#include "utils/selfuncs.h"

#include "pg_1cref.h"

static bool p1c_index_correlation = false;
static get_relation_info_hook_type prev_get_relation_info_hook = NULL;

/* is index column col fixed by an equality among the scan's index clauses */
static bool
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
				return true;
		}
	}
	return false;
}

/*
 * Correlation of index column col as btcostestimate() reads it for column 0,
 * or 0 when there are no statistics.  false for an expression column.
 */
static bool
column_correlation(PlannerInfo *root, IndexOptInfo *index, int col,
				   double *corr)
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
	int			col;
	double		corr;

	btcostestimate(root, path, loop_count, indexStartupCost, indexTotalCost,
				   indexSelectivity, indexCorrelation, indexPages);

	if (!p1c_index_correlation || index->nkeycolumns < 2)
		return;

	for (col = 0; col < index->nkeycolumns; col++)
		if (!column_fixed(index, path->indexclauses, col))
			break;

	/* nothing fixed: btcostestimate's answer; all fixed: order is moot */
	if (col == 0 || col == index->nkeycolumns)
		return;

	if (!column_correlation(root, index, col, &corr))
		return;

	*indexCorrelation = (col < index->nkeycolumns - 1) ? corr * 0.75 : corr;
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
	DefineCustomBoolVariable(MODULE_NAME ".index_correlation",
							 "Take a btree index's correlation from its first column not fixed by an equality.",
							 "By default the server takes it from the first column, which in 1C is "
							 "the one-valued data separator.",
							 &p1c_index_correlation,
							 false,
							 PGC_USERSET,
							 0,
							 NULL, NULL, NULL);

	prev_get_relation_info_hook = get_relation_info_hook;
	get_relation_info_hook = p1c_indexcorr_get_relation_info;
}
