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
 * Strict references (strictref.c): single-kind reference fields with the
 * target table named by 1C's description of the database
 * ------------------------------------------------------------------------
 */
typedef struct StrictRef
{
	AttrNumber	att;			/* the "...rref" column */
	Oid			target;			/* the table it refers to */
} StrictRef;

typedef struct StrictRefs
{
	int			n;
	StrictRef	refs[FLEXIBLE_ARRAY_MEMBER];
} StrictRefs;

extern const StrictRefs *p1c_strict_refs(Oid relid);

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

#endif							/* PG_1CREF_H */
