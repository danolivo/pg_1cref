/*-------------------------------------------------------------------------
 *
 * estimate.c
 *	  The function the detour of clauselist_selectivity_ext() jumps to.
 *
 * This is where the estimation of clauses on 1C strict references will go:
 * a strict reference compared with the id of its target table, or with
 * another strict reference.  The clauses are only classified so far; every
 * list goes to the server's own function unchanged.
 *
 * Copyright (c) 2026, Andrei Lepikhov
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "catalog/pg_type_d.h"
#include "nodes/pathnodes.h"
#include "parser/parsetree.h"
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
		l = linitial(op->args);
		r = lsecond(op->args);
		if (is_pseudo_const(l) || is_pseudo_const(r))
			return (is_strict_ref(root, l) || is_strict_ref(root, r)) ?
				CLAUSE_REF_CONST : CLAUSE_OTHER;
		if (is_strict_ref(root, l) || is_strict_ref(root, r))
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

	if (!p1c_enabled || root == NULL || root->simple_rte_array == NULL)
		return p1c_orig_clauselist(root, clauses, varRelid, jointype, sjinfo,
								   use_extended_stats);

	if (!OidIsValid(bytea_eq_opr))
		bytea_eq_opr = lookup_type_cache(BYTEAOID, TYPECACHE_EQ_OPR)->eq_opr;

	foreach(lc, clauses)
	{
		switch (classify(root, (Node *) lfirst(lc)))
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
				/* to be estimated: reference = target id, reference = reference */
				break;
		}
	}

	return p1c_orig_clauselist(root, clauses, varRelid, jointype, sjinfo,
							   use_extended_stats);
}
