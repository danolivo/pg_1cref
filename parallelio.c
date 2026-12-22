/*-------------------------------------------------------------------------
 *
 * parallelio.c
 *	  Divide the disk cost of parallel index and bitmap heap scans among
 *	  the workers that read concurrently.
 *
 * cost_index() and cost_bitmap_heap_scan() divide only the CPU part of a
 * partial path's cost by the parallel divisor; the disk part stays whole
 * on every participant ("the disk run cost can't be amortized", a comment
 * written for sequential scans and copied to index scans).  The inner side
 * of a Nested Loop over a partial outer path, a plain parameterized index
 * path, is charged per outer row of one participant, so its disk cost is
 * divided by the number of workers implicitly.  Comparing the two, the
 * planner favours a parallel Nested Loop with many index probes over a
 * parallel index scan feeding a hash join, although both read in parallel.
 *
 * With pg_1cref.parallel_io_concurrency = k > 0, the partial index and
 * bitmap heap paths of a base relation are costed again in
 * set_rel_pathlist_hook with the page costs divided by
 * min(parallel divisor, k): k is how many concurrent reads the storage
 * serves.  The CPU part is divided by cost_index() as before.  Parallel
 * sequential scans are left alone: they read ahead, through the OS or a
 * read stream, already in a single process.
 *
 * Temporary tables are not recosted: their pages are in local buffers, with
 * no disk reads to overlap.  Nor are dense scans, whose index clauses select
 * at least pg_1cref.parallel_io_max_selectivity of the table (default 0.5):
 * they revisit heap pages, which the model counts once while every tuple
 * pins its buffer again, and divided, their disk part would make them beat
 * parallel sequential scans that are many times faster.  Full index scans
 * fall here, and so do scans whose only index clause is always true.
 *
 * Limits.  The page costs are taken from the GUCs, so a tablespace with
 * its own random_page_cost or seq_page_cost is costed as before.  Partial
 * paths are pruned when they are added, with the old costs: a partial index
 * path without useful pathkeys that lost to a cheaper partial path is gone
 * by the time the hook runs.  In a parallel bitmap heap scan only the leader
 * scans the index, so the cost of the bitmap itself is kept.
 *
 * Off by default.
 *
 * Copyright (c) 2026, Andrei Lepikhov
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "catalog/pg_class.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/paths.h"
#include "parser/parsetree.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"

#include "pg_1cref.h"

static int	p1c_parallel_io_concurrency = 0;
static double p1c_parallel_io_max_selectivity = 0.5;
static set_rel_pathlist_hook_type prev_set_rel_pathlist_hook = NULL;

/* as get_parallel_divisor() in costsize.c, which is static */
static double
parallel_divisor(Path *path)
{
	double		divisor = path->parallel_workers;

	if (parallel_leader_participation)
	{
		double		leader = 1.0 - 0.3 * path->parallel_workers;

		if (leader > 0)
			divisor += leader;
	}
	return divisor;
}

/* cost the partial path again with page costs divided by k_eff */
static bool
recost(PlannerInfo *root, RelOptInfo *rel, Path *path)
{
	double		k_eff;
	Selectivity sel;
	double		save_random = random_page_cost;
	double		save_seq = seq_page_cost;
	Cost		old_total = path->total_cost;

	if (!IsA(path, IndexPath) && !IsA(path, BitmapHeapPath))
		return false;
	if (path->parallel_workers <= 0 || path->param_info != NULL)
		return false;

	/*
	 * Leave temporary tables alone: their pages live in local buffers, and
	 * there is no disk read for the workers to overlap.
	 */
	if (get_rel_persistence(planner_rt_fetch(rel->relid, root)->relid) ==
		RELPERSISTENCE_TEMP)
		return false;

	/*
	 * Leave dense scans alone too, those whose index clauses select at least
	 * parallel_io_max_selectivity of the table.  Such a scan revisits heap
	 * pages, which the model counts once while every tuple pins its buffer
	 * again, and with the disk part divided it beats a parallel sequential
	 * scan that runs many times faster.  A full index scan is the extreme
	 * case, and so is one whose only index clause is always true, like the
	 * data-area separator that leads every 1C index: the presence of index
	 * clauses says nothing, their selectivity does.
	 */
	if (IsA(path, IndexPath))
		sel = ((IndexPath *) path)->indexselectivity;
	else
	{
		Cost		bitmap_cost;

		cost_bitmap_tree_node(((BitmapHeapPath *) path)->bitmapqual,
							  &bitmap_cost, &sel);
	}
	if (sel >= p1c_parallel_io_max_selectivity)
		return false;

	k_eff = Min(parallel_divisor(path), (double) p1c_parallel_io_concurrency);
	if (k_eff <= 1.0)
		return false;

	PG_TRY();
	{
		random_page_cost = save_random / k_eff;
		seq_page_cost = save_seq / k_eff;

		if (IsA(path, IndexPath))
			cost_index((IndexPath *) path, root, 1.0, true);
		else
		{
			BitmapHeapPath *bpath = (BitmapHeapPath *) path;

			cost_bitmap_heap_scan(path, root, rel, NULL, bpath->bitmapqual, 1.0);
		}
	}
	PG_FINALLY();
	{
		random_page_cost = save_random;
		seq_page_cost = save_seq;
	}
	PG_END_TRY();

	elog(DEBUG2, "pg_1cref parallel_io: %s %s, workers %d, k %.2f, cost %.2f -> %.2f",
		 IsA(path, IndexPath) ?
		 get_rel_name(((IndexPath *) path)->indexinfo->indexoid) : "bitmap heap",
		 get_rel_name(planner_rt_fetch(rel->relid, root)->relid),
		 path->parallel_workers, k_eff, old_total, path->total_cost);
	return true;
}

static void
p1c_parallelio_set_rel_pathlist(PlannerInfo *root, RelOptInfo *rel,
								Index rti, RangeTblEntry *rte)
{
	List	   *paths;
	ListCell   *lc;
	bool		changed = false;

	if (prev_set_rel_pathlist_hook)
		prev_set_rel_pathlist_hook(root, rel, rti, rte);

	if (p1c_parallel_io_concurrency <= 0 || rel->partial_pathlist == NIL ||
		(rel->reloptkind != RELOPT_BASEREL &&
		 rel->reloptkind != RELOPT_OTHER_MEMBER_REL))
		return;

	foreach(lc, rel->partial_pathlist)
		changed |= recost(root, rel, (Path *) lfirst(lc));
	if (!changed)
		return;

	/* sort and prune the partial paths again on the new costs */
	paths = rel->partial_pathlist;
	rel->partial_pathlist = NIL;
	foreach(lc, paths)
		add_partial_path(rel, (Path *) lfirst(lc));
	list_free(paths);
}

void
p1c_parallelio_init(void)
{
	DefineCustomIntVariable(MODULE_NAME ".parallel_io_concurrency",
							"Divide the disk cost of parallel index and bitmap heap scans among up to this many concurrent readers.",
							"0 keeps the server's costing, which divides only their CPU cost among the workers.",
							&p1c_parallel_io_concurrency,
							0, 0, 1024,
							PGC_USERSET,
							0,
							NULL, NULL, NULL);

	DefineCustomRealVariable(MODULE_NAME ".parallel_io_max_selectivity",
							 "Recost only parallel index and bitmap heap scans that select less than this fraction of the table.",
							 "Denser scans revisit heap pages, which the model counts once.",
							 &p1c_parallel_io_max_selectivity,
							 0.5, 0.0, 1.0,
							 PGC_USERSET,
							 0,
							 NULL, NULL, NULL);

	prev_set_rel_pathlist_hook = set_rel_pathlist_hook;
	set_rel_pathlist_hook = p1c_parallelio_set_rel_pathlist;
}
