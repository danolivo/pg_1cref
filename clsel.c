/*-------------------------------------------------------------------------
 *
 * clsel.c
 *	  The detour of clauselist_selectivity_ext(): take the clauses on 1C
 *	  reference fields out of the list, estimate them in groups, and pass the
 *	  rest on to the server's own function.
 *
 * Recognised clauses (plain clauses only; OR, NOT and nested AND trees are
 * left alone, and a nested AND comes back here as a list of its own):
 *
 *	 join			A.ref = B.ref, A.kind = B.kind, A.type = B.type (the same
 *					column role of a field on both sides), A.ref = T._idrref
 *	 restriction	ref = const, ref <> empty, ref = ANY (array);
 *					kind or type = const, = ANY (array)
 *
 * Groups: one per (field of A, field of B or target T) for join clauses, one
 * per field of A for restrictions.  In a parameterized-scan list (varRelid
 * set) a restriction group on a field of the scanned relation merges into
 * the join group on the same field: get_parameterized_baserel_size() puts
 * the relation's restrictions and the join clauses into one list.
 *
 * Each group's estimate depends only on its own clauses and the base
 * relations of their Vars (see the spec, 6.4).  A group that cannot be
 * estimated stays in the list for the original function, and so do the
 * clauses an estimator releases (a filled reference constant, say).
 *
 * Copyright (c) 2026, Andrei Lepikhov
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "catalog/pg_type_d.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "parser/parsetree.h"
#include "utils/array.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/selfuncs.h"

#include "pg_1cref.h"

static Var *
strip_var(Node *n)
{
	while (n && IsA(n, RelabelType))
		n = (Node *) ((RelabelType *) n)->arg;
	if (n && IsA(n, Var) && ((Var *) n)->varlevelsup == 0)
		return (Var *) n;
	return NULL;
}

static Node *
strip_relabel(Node *n)
{
	while (n && IsA(n, RelabelType))
		n = (Node *) ((RelabelType *) n)->arg;
	return n;
}

/* the role of a Var's column, with the field it belongs to */
static ColRole
column_role(QState *qs, Var *v, PlanField **pf)
{
	RelFields  *rf;
	ListCell   *lc;

	*pf = NULL;
	if (v == NULL || v->varattno <= 0 || (rf = p1c_find_rel(qs, v->varno)) == NULL)
		return ROLE_NONE;
	if (rf->idatt != 0 && v->varattno == rf->idatt)
		return ROLE_ID;
	foreach(lc, rf->fields)
	{
		PlanField  *f = lfirst(lc);

		if (f->f.refatt == v->varattno)
		{
			*pf = f;
			return ROLE_REF;
		}
		if (f->f.kindatt == v->varattno)
		{
			*pf = f;
			return ROLE_KIND;
		}
		if (f->f.typeatt == v->varattno)
		{
			*pf = f;
			return ROLE_TYPE;
		}
	}
	return ROLE_NONE;
}

/* decode one restriction constant into the item */
static void
add_value(ClauseItem *it, Datum value, int *cap)
{
	bytea	   *b = DatumGetByteaPP(value);

	if (it->role == ROLE_REF)
	{
		if (p1c_is_empty_ref(b))
			it->has_empty = true;
		else
			it->has_filled = true;
		return;
	}
	if (it->nkeys >= *cap)
	{
		*cap = Max(4, *cap * 2);
		it->keys = it->keys ? repalloc(it->keys, sizeof(int64) * *cap)
			: palloc(sizeof(int64) * *cap);
	}
	it->keys[it->nkeys++] = it->role == ROLE_KIND ? p1c_kind_key(b) : p1c_type_key(b);
}

/*
 * Recognise one list member.  For a join clause, (rti_a, fa) is the
 * reference side and (rti_b, fb) the other one (fb NULL for a target); for
 * a restriction rti_b is 0.  Sides of A.x = B.x are ordered by range table
 * index, so A.x = B.x and B.x = A.x land in the same group.
 */
bool
p1c_classify_item(QState *qs, Node *member, ClauseItem *it,
				  Index *rti_a, PlanField **fa, Index *rti_b, PlanField **fb)
{
	Node	   *clause = member;
	RegProcedure fn;
	int			cap = 0;

	memset(it, 0, sizeof(ClauseItem));
	it->member = member;
	*rti_b = 0;
	*fb = NULL;

	if (IsA(clause, RestrictInfo))
		clause = (Node *) ((RestrictInfo *) clause)->clause;

	if (IsA(clause, OpExpr) && list_length(((OpExpr *) clause)->args) == 2)
	{
		OpExpr	   *op = (OpExpr *) clause;
		Var		   *l = strip_var(linitial(op->args));
		Var		   *r = strip_var(lsecond(op->args));
		PlanField  *pl,
				   *pr;
		ColRole		rl,
					rr;

		if (op->opno != p1c_bytea_eq_opr && op->opno != p1c_bytea_ne_opr)
			return false;
		fn = op->opno == p1c_bytea_eq_opr ? F_BYTEAEQ : F_BYTEANE;

		if (l && r)
		{
			if (fn != F_BYTEAEQ || l->varno == r->varno)
				return false;
			rl = column_role(qs, l, &pl);
			rr = column_role(qs, r, &pr);
			if (rl == ROLE_NONE || rr == ROLE_NONE)
				return false;
			it->join = true;
			it->op = OP_EQ;
			it->role = ROLE_REF;
			if (rl == ROLE_ID && rr == ROLE_REF)
			{
				*rti_a = r->varno;
				*fa = pr;
				*rti_b = l->varno;
				return true;
			}
			if (rr == ROLE_ID && rl == ROLE_REF)
			{
				*rti_a = l->varno;
				*fa = pl;
				*rti_b = r->varno;
				return true;
			}
			if (rl != rr || rl == ROLE_ID)
				return false;
			it->role = rl;
			if (l->varno < r->varno)
			{
				*rti_a = l->varno;
				*fa = pl;
				*rti_b = r->varno;
				*fb = pr;
			}
			else
			{
				*rti_a = r->varno;
				*fa = pr;
				*rti_b = l->varno;
				*fb = pl;
			}
			return true;
		}
		else
		{
			Var		   *v = l ? l : r;
			Node	   *c = strip_relabel(l ? lsecond(op->args) : linitial(op->args));

			if (v == NULL || c == NULL || !IsA(c, Const) || ((Const *) c)->constisnull)
				return false;
			it->role = column_role(qs, v, &pl);
			if (it->role == ROLE_NONE || it->role == ROLE_ID)
				return false;
			add_value(it, ((Const *) c)->constvalue, &cap);
			if (fn == F_BYTEANE)
			{
				/* only "reference <> empty": 1C's "field is filled" */
				if (it->role != ROLE_REF || !it->has_empty)
					return false;
				it->op = OP_NE;
			}
			else
				it->op = OP_EQ;
			it->rti = v->varno;
			*rti_a = v->varno;
			*fa = pl;
			return true;
		}
	}
	else if (IsA(clause, ScalarArrayOpExpr))
	{
		ScalarArrayOpExpr *sa = (ScalarArrayOpExpr *) clause;
		Var		   *v = strip_var(linitial(sa->args));
		Node	   *c = strip_relabel(lsecond(sa->args));
		PlanField  *pf;
		ArrayType  *arr;
		Datum	   *elems;
		bool	   *nulls;
		int			n;

		if (!sa->useOr || sa->opno != p1c_bytea_eq_opr || v == NULL ||
			c == NULL || !IsA(c, Const) || ((Const *) c)->constisnull)
			return false;
		it->role = column_role(qs, v, &pf);
		if (it->role == ROLE_NONE || it->role == ROLE_ID)
			return false;
		arr = DatumGetArrayTypeP(((Const *) c)->constvalue);
		if (ARR_ELEMTYPE(arr) != BYTEAOID)
			return false;
		deconstruct_array(arr, BYTEAOID, -1, false, TYPALIGN_INT, &elems, &nulls, &n);
		for (int i = 0; i < n; i++)
		{
			if (!nulls[i])
				add_value(it, elems[i], &cap);
		}
		it->op = OP_ANY;
		it->rti = v->varno;
		*rti_a = v->varno;
		*fa = pf;
		return true;
	}
	return false;
}

static ClauseGroup *
get_group(List **groups, Index rti_a, PlanField *fa, Index rti_b, PlanField *fb,
		  bool to_target)
{
	ListCell   *lc;
	ClauseGroup *g;

	foreach(lc, *groups)
	{
		g = lfirst(lc);
		if (g->rti_a == rti_a && g->fa == fa && g->rti_b == rti_b &&
			g->fb == fb && g->to_target == to_target)
			return g;
	}
	g = palloc0(sizeof(ClauseGroup));
	g->rti_a = rti_a;
	g->fa = fa;
	g->rti_b = rti_b;
	g->fb = fb;
	g->to_target = to_target;
	*groups = lappend(*groups, g);
	return g;
}

static void
classify(QState *qs, Node *member, List **groups)
{
	ClauseItem	it;
	ClauseItem *copy;
	Index		rti_a,
				rti_b;
	PlanField  *fa,
			   *fb;
	ClauseGroup *g;

	if (!p1c_classify_item(qs, member, &it, &rti_a, &fa, &rti_b, &fb))
		return;
	g = get_group(groups, rti_a, fa, rti_b, fb, it.join && fb == NULL);
	if (it.join)
		g->nroles[it.role]++;
	else
		g->nrestr[it.role]++;
	copy = palloc(sizeof(ClauseItem));
	memcpy(copy, &it, sizeof(ClauseItem));
	g->items = lappend(g->items, copy);
}

/*
 * In a parameterized-scan list, merge the restriction group on a field of
 * the scanned relation into the join group on the same field.
 */
static List *
merge_restrictions(List *groups, int varRelid)
{
	ListCell   *lc;

	if (varRelid <= 0)
		return groups;
	foreach(lc, groups)
	{
		ClauseGroup *rg = lfirst(lc);
		ListCell   *lc2;

		if (rg->rti_b != 0 || rg->rti_a != (Index) varRelid)
			continue;
		foreach(lc2, groups)
		{
			ClauseGroup *jg = lfirst(lc2);

			if (jg == rg || jg->rti_b == 0)
				continue;
			if ((jg->rti_a == rg->rti_a && jg->fa == rg->fa) ||
				(!jg->to_target && jg->rti_b == rg->rti_a && jg->fb == rg->fa))
			{
				jg->items = list_concat(jg->items, rg->items);
				for (int i = 0; i < NROLES; i++)
					jg->nrestr[i] += rg->nrestr[i];
				groups = foreach_delete_current(groups, lc);
				break;
			}
		}
	}
	return groups;
}

/* ------------------------------------------------------------------------
 * Trace
 * ------------------------------------------------------------------------
 */
static const char *
rel_label(PlannerInfo *root, Index rti)
{
	return planner_rt_fetch(rti, root)->eref->aliasname;
}

static void
append_roles(StringInfo s, const int *n)
{
	static const char *const names[] = {"", "ref", "kind", "type", "id"};
	bool		any = false;

	for (int i = ROLE_REF; i <= ROLE_TYPE; i++)
	{
		if (n[i] == 0)
			continue;
		appendStringInfo(s, "%s%s", any ? " " : "", names[i]);
		if (n[i] > 1)
			appendStringInfo(s, "x%d", n[i]);
		any = true;
	}
}

static void
trace_group(QState *qs, ClauseGroup *g, int varRelid, Selectivity s)
{
	PlannerInfo *root = qs->root;
	StringInfoData buf;
	ListCell   *lc;
	MemoryContext old;
	RelFields  *ra = p1c_find_rel(qs, g->rti_a);

	initStringInfo(&buf);
	appendStringInfo(&buf, "%s.%s", rel_label(root, g->rti_a),
					 get_attname(ra->relid, g->fa->f.refatt, false));
	if (g->to_target)
		appendStringInfo(&buf, " -> %s", rel_label(root, g->rti_b));
	else if (g->rti_b != 0)
	{
		RelFields  *rb = p1c_find_rel(qs, g->rti_b);

		appendStringInfo(&buf, " = %s.%s", rel_label(root, g->rti_b),
						 get_attname(rb->relid, g->fb->f.refatt, false));
	}
	appendStringInfoString(&buf, ":");
	if (g->rti_b != 0)
	{
		appendStringInfoString(&buf, " join ");
		append_roles(&buf, g->nroles);
	}
	if (g->nrestr[ROLE_REF] + g->nrestr[ROLE_KIND] + g->nrestr[ROLE_TYPE] > 0)
	{
		appendStringInfoString(&buf, g->rti_b != 0 ? ", restriction " : " restriction ");
		append_roles(&buf, g->nrestr);
	}
	if (varRelid > 0)
		appendStringInfo(&buf, "; param scan of %s", rel_label(root, varRelid));
	if (s < 0)
		appendStringInfo(&buf, " -> fallback (%s)", g->detail ? g->detail : "?");
	else
		appendStringInfo(&buf, " -> %.4g%s%s%s", s,
						 g->detail ? " (" : "", g->detail ? g->detail : "",
						 g->detail ? ")" : "");
	if (g->released != NIL)
		appendStringInfo(&buf, "; %d clause(s) left to the server",
						 list_length(g->released));

	foreach(lc, qs->seen)
	{
		if (strcmp((char *) lfirst(lc), buf.data) == 0)
		{
			pfree(buf.data);
			return;
		}
	}
	old = MemoryContextSwitchTo(p1c_qctx);
	qs->seen = lappend(qs->seen, pstrdup(buf.data));
	MemoryContextSwitchTo(old);
	elog(NOTICE, "%s: %s", MODULE_NAME, buf.data);
	pfree(buf.data);
}

/* ------------------------------------------------------------------------
 * The detour
 * ------------------------------------------------------------------------
 */
Selectivity
p1c_clauselist(PlannerInfo *root, List *clauses, int varRelid,
			   JoinType jointype, SpecialJoinInfo *sjinfo,
			   bool use_extended_stats)
{
	QState	   *qs;
	List	   *groups = NIL;
	List	   *taken = NIL;
	List	   *rest = NIL;
	ListCell   *lc;
	Selectivity s = 1.0;

	if (!p1c_enabled || root == NULL || clauses == NIL ||
		(qs = p1c_get_qstate(root, false)) == NULL)
		return p1c_orig_clauselist(root, clauses, varRelid, jointype, sjinfo,
								   use_extended_stats);

	p1c_bytea_operators();
	foreach(lc, clauses)
		classify(qs, (Node *) lfirst(lc), &groups);
	if (groups == NIL)
		return p1c_orig_clauselist(root, clauses, varRelid, jointype, sjinfo,
								   use_extended_stats);
	groups = merge_restrictions(groups, varRelid);

	foreach(lc, groups)
	{
		ClauseGroup *g = lfirst(lc);
		Selectivity gs;
		ListCell   *lc2;

		if (p1c_debug_group_sel >= 0)
			gs = p1c_debug_group_sel;
		else
			gs = p1c_estimate_group(qs, g, varRelid, jointype, sjinfo);

		if (p1c_trace)
			trace_group(qs, g, varRelid, gs);
		if (gs < 0)
			continue;
		s *= gs;
		foreach(lc2, g->items)
		{
			Node	   *m = ((ClauseItem *) lfirst(lc2))->member;

			if (!list_member_ptr(g->released, m))
				taken = lappend(taken, m);
		}
	}

	if (taken == NIL)
		return p1c_orig_clauselist(root, clauses, varRelid, jointype, sjinfo,
								   use_extended_stats);

	foreach(lc, clauses)
	{
		if (!list_member_ptr(taken, lfirst(lc)))
			rest = lappend(rest, lfirst(lc));
	}
	if (rest != NIL)
		s *= p1c_orig_clauselist(root, rest, varRelid, jointype, sjinfo,
								 use_extended_stats);
	CLAMP_PROBABILITY(s);
	return s;
}
