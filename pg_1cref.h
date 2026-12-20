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
 * Reference columns of a table as the estimator sees them (refcache.c):
 * single-kind references and the key.  Targets are not known: 1C's typing
 * of its own queries is trusted instead.
 * ------------------------------------------------------------------------
 */
typedef struct RefCols
{
	AttrNumber	key;			/* "_idrref" as the object id, or 0 */
	int			n;				/* single-kind reference columns */
	AttrNumber	refs[FLEXIBLE_ARRAY_MEMBER];
} RefCols;

extern const RefCols *p1c_ref_cols(Oid relid);
extern bool p1c_is_ref(const RefCols *c, AttrNumber att);

/* empty.c: what the restrictions of a column leave of the empty reference */
typedef enum P1cEmpty
{
	P1C_EMPTY_ANY,				/* nothing known */
	P1C_EMPTY_NONE,				/* filtered out: only filled values remain */
	P1C_EMPTY_ONLY				/* only the empty value remains */
} P1cEmpty;

extern P1cEmpty p1c_empty_state(RelOptInfo *rel, Index varno, AttrNumber att);

/* join.c */
extern double p1c_join_clause_sel(PlannerInfo *root, OpExpr *clause,
								  JoinType jointype, SpecialJoinInfo *sjinfo);
extern double p1c_param_clause_sel(PlannerInfo *root, OpExpr *clause,
								   int varRelid);

/* ------------------------------------------------------------------------
 * Settings (pg_1cref.c)
 * ------------------------------------------------------------------------
 */
extern bool p1c_enabled;

/* ------------------------------------------------------------------------
 * Detour of clauselist_selectivity_ext() (detour.c, estimate.c)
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
 * Index correlation past equality-fixed leading columns (indexcorr.c)
 * ------------------------------------------------------------------------
 */
extern void p1c_indexcorr_init(void);

/* ------------------------------------------------------------------------
 * Disk cost of parallel index and bitmap heap scans (parallelio.c)
 * ------------------------------------------------------------------------
 */
extern void p1c_parallelio_init(void);

#endif							/* PG_1CREF_H */
