/*-------------------------------------------------------------------------
 *
 * estimate.c
 *	  The function the detour of clauselist_selectivity_ext() jumps to.
 *
 * This is where the estimation of clauses on 1C reference fields will go.
 * For now it passes every clause list on to the server's own function
 * unchanged, so a server with the module loaded plans exactly as one
 * without it; what remains is the cost of the detour itself and of the
 * group statistics objects.
 *
 * Copyright (c) 2026, Andrei Lepikhov
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "pg_1cref.h"

Selectivity
p1c_clauselist(PlannerInfo *root, List *clauses, int varRelid,
			   JoinType jointype, SpecialJoinInfo *sjinfo,
			   bool use_extended_stats)
{
	return p1c_orig_clauselist(root, clauses, varRelid, jointype, sjinfo,
							   use_extended_stats);
}
