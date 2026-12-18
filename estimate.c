/*-------------------------------------------------------------------------
 *
 * estimate.c
 *	  The function the detour of clauselist_selectivity_ext() jumps to.
 *
 * Join clauses on 1C strict references (a strict reference compared with
 * the id of its target table, or with another strict reference) are
 * estimated by join.c; everything else is left to the server.
 *
 * For a join (varRelid = 0) the estimate is written into the clause's
 * RestrictInfo cache, norm_selec or outer_selec, and the whole list goes to
 * the server's function unchanged: clause_selectivity_ext() returns a cached
 * value as it is, and the server combines the clauses its own way.  Other
 * callers of clause_selectivity() (approx_tuple_count() in hash and merge
 * join costing) see the same value.
 *
 * In a parameterized scan (varRelid <> 0) a join clause is not cacheable:
 * its selectivity is per value of the outer side.  Our clauses are then
 * estimated here, and the rest of the list goes to the server.
 *
 * Copyright (c) 2026, Andrei Lepikhov
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "catalog/pg_type_d.h"
#include "nodes/pathnodes.h"
#include "parser/parsetree.h"
#include "utils/selfuncs.h"
#include "utils/typcache.h"

#include "pg_1cref.h"

typedef enum ClauseKind
{
	CLAUSE_OTHER,				/* not a clause on a strict reference */
	CLAUSE_REF_CONST,			/* strict reference = constant(s): declined */
	CLAUSE_REF_JOIN				/* strict reference = column of another relation */
} ClauseKind;

static Oid	bytea_eq_opr = InvalidOid;

static Node *
strip_relabel(Node *n)
{
	while (n && IsA(n, RelabelType))
		n = (Node *) ((RelabelType *) n)->arg;
	return n;
}

/* is this node a Var of a base table column that is a strict reference? */
static bool
is_strict_ref(PlannerInfo *root, Node *n)
{
	Var		   *var;
	RangeTblEntry *rte;
	const StrictRefs *refs;

	n = strip_relabel(n);
	if (n == NULL || !IsA(n, Var))
		return false;
	var = (Var *) n;
	if (var->varlevelsup != 0 || var->varattno <= 0 ||
		var->varno <= 0 || var->varno >= root->simple_rel_array_size)
		return false;
	rte = root->simple_rte_array[var->varno];
	if (rte == NULL || rte->rtekind != RTE_RELATION)
		return false;
	refs = p1c_strict_refs(rte->relid);
	for (int i = 0; i < refs->n; i++)
		if (refs->refs[i].att == var->varattno)
			return true;
	return false;
}

/* a constant for the purpose of the estimate: a Const or a parameter */
static bool
is_pseudo_const(Node *n)
{
	n = strip_relabel(n);
	return n != NULL && (IsA(n, Const) || IsA(n, Param));
}

static ClauseKind
classify(PlannerInfo *root, Node *clause)
{
	if (IsA(clause, RestrictInfo))
		clause = (Node *) ((RestrictInfo *) clause)->clause;

	if (IsA(clause, OpExpr))
	{
		OpExpr	   *op = (OpExpr *) clause;
		Node	   *l,
				   *r;

		if (op->opno != bytea_eq_opr || list_length(op->args) != 2)
			return CLAUSE_OTHER;
		l = strip_relabel(linitial(op->args));
		r = strip_relabel(lsecond(op->args));
		if (is_pseudo_const(l) || is_pseudo_const(r))
			return (is_strict_ref(root, l) || is_strict_ref(root, r)) ?
				CLAUSE_REF_CONST : CLAUSE_OTHER;
		/* two columns of two relations, at least one a strict reference */
		if (IsA(l, Var) && IsA(r, Var) &&
			((Var *) l)->varno != ((Var *) r)->varno &&
			(is_strict_ref(root, l) || is_strict_ref(root, r)))
			return CLAUSE_REF_JOIN;
		return CLAUSE_OTHER;
	}

	if (IsA(clause, ScalarArrayOpExpr))
	{
		ScalarArrayOpExpr *sa = (ScalarArrayOpExpr *) clause;

		if (sa->opno == bytea_eq_opr && sa->useOr &&
			list_length(sa->args) == 2 && is_strict_ref(root, linitial(sa->args)))
			return CLAUSE_REF_CONST;
	}
	return CLAUSE_OTHER;
}

Selectivity
p1c_clauselist(PlannerInfo *root, List *clauses, int varRelid,
			   JoinType jointype, SpecialJoinInfo *sjinfo,
			   bool use_extended_stats)
{
	ListCell   *lc;
	List	   *rest = NIL;
	Selectivity ours = 1.0;
	bool		took = false;

	if (!p1c_enabled || root == NULL || root->simple_rte_array == NULL)
		return p1c_orig_clauselist(root, clauses, varRelid, jointype, sjinfo,
								   use_extended_stats);

	if (!OidIsValid(bytea_eq_opr))
		bytea_eq_opr = lookup_type_cache(BYTEAOID, TYPECACHE_EQ_OPR)->eq_opr;

	foreach(lc, clauses)
	{
		Node	   *node = (Node *) lfirst(lc);
		RestrictInfo *rinfo = IsA(node, RestrictInfo) ? (RestrictInfo *) node : NULL;
		OpExpr	   *op;
		double		sel;

		switch (classify(root, node))
		{
			case CLAUSE_OTHER:
				break;

			case CLAUSE_REF_CONST:

				/*
				 * ref = C and ref = ANY (C1, ...) stay with the server.  The
				 * foreign key says nothing about how many rows refer to one
				 * particular object: that is the column's own distribution.
				 * The MCV list holds it for frequent values, the empty
				 * reference among them, and the average non-MCV frequency
				 * covers the rest; an IN list is a sum over disjoint values.
				 * The key adds only n_distinct <= |T|, an upper bound, while
				 * ANALYZE errs low on large registers, so the error of these
				 * estimates is one of statistics (exact n_distinct), not of
				 * the model.  Checking at plan time that C exists in T would
				 * cost an index probe per constant and proves little: 1C does
				 * not enforce its references.  A parameter is not known to be
				 * empty or filled, so it is left to the server as well.
				 */
				break;

			case CLAUSE_REF_JOIN:
				op = (OpExpr *) (rinfo ? (Node *) rinfo->clause : node);
				if (varRelid == 0)
				{
					Selectivity *cache;

					/*
					 * A join.  Without a SpecialJoinInfo the server takes the
					 * clause for a restriction; so do we.
					 */
					if (rinfo == NULL || sjinfo == NULL)
						break;
					cache = (jointype == JOIN_INNER) ?
						&rinfo->norm_selec : &rinfo->outer_selec;
					if (*cache >= 0)
						break;	/* estimated before, or redundant (> 1) */
					sel = p1c_join_clause_sel(root, op, jointype, sjinfo);
					if (sel >= 0)
						*cache = sel;
				}
				else
				{
					sel = p1c_param_clause_sel(root, op, varRelid);
					if (sel >= 0)
					{
						ours *= sel;
						took = true;
						continue;	/* not passed to the server */
					}
				}
				break;
		}
		rest = lappend(rest, node);
	}

	if (!took)
	{
		list_free(rest);
		return p1c_orig_clauselist(root, clauses, varRelid, jointype, sjinfo,
								   use_extended_stats);
	}
	ours *= p1c_orig_clauselist(root, rest, varRelid, jointype, sjinfo,
								use_extended_stats);
	list_free(rest);
	CLAMP_PROBABILITY(ours);
	return ours;
}
