/*-------------------------------------------------------------------------
 *
 * pg_1cref.h
 *	  Shared declarations of pg_1cref.
 *
 * Copyright (c) 2026, Andrei Lepikhov
 *
 *-------------------------------------------------------------------------
 */
#ifndef PG_1CREF_H
#define PG_1CREF_H

#include "nodes/pathnodes.h"
#include "utils/relcache.h"

#define MODULE_NAME		"pg_1cref"
#define REF_LEN			16		/* bytes of a reference id */

/* ------------------------------------------------------------------------
 * Reference fields (recognition.c)
 *
 * One logical 1C attribute holding a reference, in one of four storage
 * forms.  Column names are compared in lower case, as PostgreSQL stores them.
 * ------------------------------------------------------------------------
 */
typedef enum RefForm
{
	FORM_SINGLE,				/* <f>rref */
	FORM_MULTI,					/* <f>tref, <f>rref (or <f>_rtref, <f>_rrref) */
	FORM_COMPOSITE_SINGLE,		/* <f>_type, <f>_rrref, primitive columns */
	FORM_COMPOSITE_MULTI		/* <f>_type, <f>_rtref, <f>_rrref */
} RefForm;

typedef struct RefField
{
	AttrNumber	refatt;			/* the id column, "...rref" */
	AttrNumber	kindatt;		/* "...tref" / "..._rtref", or 0 */
	AttrNumber	typeatt;		/* "..._type", or 0 */
	RefForm		form;
	char	   *prefix;			/* field name for object names: "fld12" */
} RefField;

extern List *find_ref_fields(Relation rel);
extern const char *ref_form_name(RefForm form);
extern bool table_code(const char *relname, int32 *code);

/* ------------------------------------------------------------------------
 * Per-query state (pg_1cref.c)
 * ------------------------------------------------------------------------
 */
typedef struct PlanField
{
	RefField	f;
	Oid			grpstat;		/* group statistics object with built data */
} PlanField;

/* classification of one base relation of the query being planned */
typedef struct RelFields
{
	Index		rti;
	Oid			relid;
	RelOptInfo *rel;			/* the planner's entry this was built for */
	List	   *fields;			/* of PlanField */
	AttrNumber	idatt;			/* unique "_idrref", or 0 */
	bool		has_code;
	int32		code;			/* N of "_<word><N>" */
} RelFields;

typedef struct QState
{
	PlannerInfo *root;
	int			depth;
	List	   *rels;			/* of RelFields */
	RelFields **byrti;			/* the same, indexed by range table index */
	int			nbyrti;
	List	   *sides;			/* of SideDist (estimate.c), built on demand */
	List	   *pairs;			/* of PairCache (estimate.c), built on demand */
	List	   *seen;			/* trace lines already emitted, of char * */
} QState;

/* ------------------------------------------------------------------------
 * Recognised clauses and their groups (clsel.c, estimate.c)
 * ------------------------------------------------------------------------
 */
typedef enum ColRole
{
	ROLE_NONE = 0,
	ROLE_REF,
	ROLE_KIND,
	ROLE_TYPE,
	ROLE_ID						/* "_idrref" of a target */
} ColRole;

#define NROLES	(ROLE_ID + 1)

typedef enum ClauseOp
{
	OP_EQ,						/* col = const, or A.col = B.col */
	OP_NE,						/* ref <> empty */
	OP_ANY						/* col = ANY (const array) */
} ClauseOp;

/* one recognised clause */
typedef struct ClauseItem
{
	Node	   *member;			/* the list member, as given */
	ColRole		role;			/* role of the column on side A */
	bool		join;
	ClauseOp	op;
	Index		rti;			/* restriction: the relation */
	/* restriction values, decoded */
	int			nkeys;
	int64	   *keys;			/* kind or type keys (see estimate.c) */
	bool		has_empty;		/* ref: the empty value is among the constants */
	bool		has_filled;		/* ref: a non-empty value is among them */
} ClauseItem;

typedef struct ClauseGroup
{
	Index		rti_a;
	PlanField  *fa;
	Index		rti_b;			/* 0 for a restriction group */
	PlanField  *fb;				/* NULL for a target or a restriction */
	bool		to_target;		/* A.ref = T._idrref */
	List	   *items;			/* of ClauseItem */
	int			nroles[NROLES]; /* join clauses by column role */
	int			nrestr[NROLES]; /* restrictions by column role */
	/* set by the estimator */
	List	   *released;		/* list members left to the server */
	char	   *detail;			/* for the trace */
} ClauseGroup;

extern bool p1c_classify_item(QState *qs, Node *member, ClauseItem *it,
							  Index *rti_a, PlanField **fa,
							  Index *rti_b, PlanField **fb);
extern int64 p1c_kind_key(const bytea *b);
extern int64 p1c_type_key(const bytea *b);
extern bool p1c_is_empty_ref(const bytea *b);
extern Selectivity p1c_estimate_group(QState *qs, ClauseGroup *g, int varRelid,
									  JoinType jointype, SpecialJoinInfo *sjinfo);

extern bool p1c_enabled;
extern bool p1c_trace;
extern double p1c_debug_group_sel;
extern MemoryContext p1c_qctx;

extern Oid	p1c_bytea_eq_opr;
extern Oid	p1c_bytea_ne_opr;

extern QState *p1c_get_qstate(PlannerInfo *root, bool create);
extern void p1c_bytea_operators(void);
extern void p1c_stats_cleanup(void);
extern RelFields *p1c_find_rel(QState *qs, Index rti);
extern bool p1c_rel_alive(QState *qs, RelFields *rf);

/* ------------------------------------------------------------------------
 * Detour of clauselist_selectivity_ext() (detour.c, clsel.c)
 * ------------------------------------------------------------------------
 */
typedef Selectivity (*clauselist_selectivity_fn) (PlannerInfo *root,
												  List *clauses,
												  int varRelid,
												  JoinType jointype,
												  SpecialJoinInfo *sjinfo,
												  bool use_extended_stats);

extern clauselist_selectivity_fn p1c_orig_clauselist;
extern const char *p1c_detour_status;

extern void p1c_install_detour(void);
extern Selectivity p1c_clauselist(PlannerInfo *root, List *clauses,
								  int varRelid, JoinType jointype,
								  SpecialJoinInfo *sjinfo,
								  bool use_extended_stats);

/* ------------------------------------------------------------------------
 * Group statistics objects (groupstats.c)
 * ------------------------------------------------------------------------
 */
extern void p1c_groupstats_init(void);
extern bool p1c_is_group_expr(Node *expr, const RefField *f);

#endif							/* PG_1CREF_H */
