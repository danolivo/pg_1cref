/*-------------------------------------------------------------------------
 *
 * empty.c
 *	  What the restrictions of a table leave of the empty reference.
 *
 * 1C writes an unfilled reference as the empty value, sixteen zero bytes,
 * not as NULL, and its queries often filter it out ("ref <> empty") or
 * pick it alone ("ref = empty").  Such a filter changes the distribution
 * the join estimate must use: the server already counts it in the rows of
 * the table, so the join selectivity has to be the one among the rows that
 * pass, not among all rows of the column.
 *
 * p1c_empty_state() looks at the restrictions of one column of a base
 * relation and tells whether the empty value can pass them:
 *
 *	 P1C_EMPTY_ANY	  no restriction says anything about it
 *	 P1C_EMPTY_NONE   it cannot pass: only filled values (and no NULLs) remain
 *	 P1C_EMPTY_ONLY   only it can pass
 *
 * A restriction is "column op constant", "constant op column" or "column op
 * ANY/ALL (constant array)" with an immutable operator on bytea; the
 * operator is evaluated on the empty value itself, so <>, <, >, = and
 * IN-lists all work the same way.  Anything else is ignored.  The other
 * forms of references (multi-kind, composite) will ask the same question.
 *
 * Only the estimate is corrected here; the query is not changed.  For
 * "x.ref = y.ref AND x.ref = empty" the server itself puts "y.ref = empty"
 * on the other side through the equivalence class.  For "x.ref <> empty"
 * it does not: equivalence classes carry equalities only, so y keeps its
 * empty rows.  Every row that passes the join has y.ref = x.ref, so
 * "y.ref <> empty" could be added to y, and the same holds for any
 * restriction that rejects the empty value (NONE state) and for an inner
 * join with a key column, which never holds the empty value.  Such a
 * derived filter would drop the empty rows of y in its scan instead of
 * carrying them through the plan up to this join: fewer rows to hash,
 * sort or join with other tables before, and correct row counts on the
 * way.
 *
 * TODO: derive such filters.  It needs a rewrite of the query tree before
 * planning (no planner hook sits between the distribution of restrictions
 * and the size estimates of base relations), so it waits for a workload in
 * which enough joins would benefit.
 *
 * Copyright (c) 2026, Andrei Lepikhov
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "catalog/pg_proc.h"
#include "catalog/pg_type_d.h"
#include "fmgr.h"
#include "nodes/pathnodes.h"
#include "utils/array.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/typcache.h"
#include "varatt.h"

#include "pg_1cref.h"

#define REF_LEN		16

static bytea *empty_value = NULL;

static Datum
empty_datum(void)
{
	if (empty_value == NULL)
	{
		empty_value = MemoryContextAllocZero(TopMemoryContext, VARHDRSZ + REF_LEN);
		SET_VARSIZE(empty_value, VARHDRSZ + REF_LEN);
	}
	return PointerGetDatum(empty_value);
}

static Node *
strip(Node *n)
{
	while (n != NULL && IsA(n, RelabelType))
		n = (Node *) ((RelabelType *) n)->arg;
	return n;
}

static bool
is_column(Node *n, Index varno, AttrNumber att)
{
	Var		   *v;

	n = strip(n);
	if (n == NULL || !IsA(n, Var))
		return false;
	v = (Var *) n;
	return v->varno == varno && v->varattno == att && v->varlevelsup == 0;
}

/* the function of an immutable strict operator on (bytea, bytea), or 0 */
static Oid
bytea_op_func(Oid opno)
{
	Oid			left,
				right,
				func;

	op_input_types(opno, &left, &right);
	if (left != BYTEAOID || right != BYTEAOID)
		return InvalidOid;
	func = get_opcode(opno);
	if (!OidIsValid(func) || func_volatile(func) != PROVOLATILE_IMMUTABLE ||
		!func_strict(func))
		return InvalidOid;
	return func;
}

static bool
eval(Oid func, Oid collid, bool column_left, Datum c)
{
	Datum		r;

	r = column_left ? OidFunctionCall2Coll(func, collid, empty_datum(), c)
		: OidFunctionCall2Coll(func, collid, c, empty_datum());
	return DatumGetBool(r);
}

static bool
is_equality(Oid opno)
{
	TypeCacheEntry *tc = lookup_type_cache(BYTEAOID, TYPECACHE_EQ_OPR);

	return opno == tc->eq_opr;
}

static bool
is_empty_const(Const *c)
{
	bytea	   *b = DatumGetByteaPP(c->constvalue);

	if (VARSIZE_ANY_EXHDR(b) != REF_LEN)
		return false;
	for (int i = 0; i < REF_LEN; i++)
		if (VARDATA_ANY(b)[i] != 0)
			return false;
	return true;
}

/* what one restriction says about the empty value */
static P1cEmpty
clause_state(Node *clause, Index varno, AttrNumber att)
{
	if (IsA(clause, OpExpr))
	{
		OpExpr	   *op = (OpExpr *) clause;
		Node	   *l,
				   *r;
		Const	   *c;
		bool		column_left;
		Oid			func;

		if (list_length(op->args) != 2)
			return P1C_EMPTY_ANY;
		l = linitial(op->args);
		r = lsecond(op->args);
		if (is_column(l, varno, att) && IsA(strip(r), Const))
		{
			column_left = true;
			c = (Const *) strip(r);
		}
		else if (is_column(r, varno, att) && IsA(strip(l), Const))
		{
			column_left = false;
			c = (Const *) strip(l);
		}
		else
			return P1C_EMPTY_ANY;
		if (c->constisnull || !OidIsValid(func = bytea_op_func(op->opno)))
			return P1C_EMPTY_ANY;
		if (!eval(func, op->inputcollid, column_left, c->constvalue))
			return P1C_EMPTY_NONE;
		/* "= empty" lets nothing else pass */
		if (is_equality(op->opno) && is_empty_const(c))
			return P1C_EMPTY_ONLY;
		return P1C_EMPTY_ANY;
	}
	if (IsA(clause, ScalarArrayOpExpr))
	{
		ScalarArrayOpExpr *sa = (ScalarArrayOpExpr *) clause;
		Node	   *arr = strip(lsecond(sa->args));
		ArrayType  *a;
		Datum	   *elems;
		bool	   *nulls;
		int			n;
		Oid			func;
		bool		passes,
					all_empty = true;

		if (!is_column(linitial(sa->args), varno, att) || !IsA(arr, Const) ||
			((Const *) arr)->constisnull ||
			!OidIsValid(func = bytea_op_func(sa->opno)))
			return P1C_EMPTY_ANY;
		a = DatumGetArrayTypeP(((Const *) arr)->constvalue);
		if (ARR_ELEMTYPE(a) != BYTEAOID)
			return P1C_EMPTY_ANY;
		deconstruct_array(a, BYTEAOID, -1, false, TYPALIGN_INT, &elems, &nulls, &n);
		passes = !sa->useOr;
		for (int i = 0; i < n; i++)
		{
			bool		b;

			if (nulls[i])
				return P1C_EMPTY_ANY;	/* NULL in the list: leave it */
			b = eval(func, sa->inputcollid, true, elems[i]);
			if (sa->useOr)
				passes = passes || b;
			else
				passes = passes && b;
			{
				Const		tmp;

				tmp.constvalue = elems[i];
				tmp.constisnull = false;
				all_empty = all_empty && is_empty_const(&tmp);
			}
		}
		if (!passes)
			return P1C_EMPTY_NONE;
		if (sa->useOr && is_equality(sa->opno) && n > 0 && all_empty)
			return P1C_EMPTY_ONLY;
		return P1C_EMPTY_ANY;
	}
	return P1C_EMPTY_ANY;
}

P1cEmpty
p1c_empty_state(RelOptInfo *rel, Index varno, AttrNumber att)
{
	ListCell   *lc;
	P1cEmpty	state = P1C_EMPTY_ANY;

	if (rel == NULL || rel->reloptkind != RELOPT_BASEREL)
		return P1C_EMPTY_ANY;
	foreach(lc, rel->baserestrictinfo)
	{
		RestrictInfo *ri = lfirst_node(RestrictInfo, lc);

		switch (clause_state((Node *) ri->clause, varno, att))
		{
			case P1C_EMPTY_NONE:
				return P1C_EMPTY_NONE;	/* contradicts "only": nothing passes */
			case P1C_EMPTY_ONLY:
				state = P1C_EMPTY_ONLY;
				break;
			case P1C_EMPTY_ANY:
				break;
		}
	}
	return state;
}
