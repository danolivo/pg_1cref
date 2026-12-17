/*-------------------------------------------------------------------------
 *
 * recognition.c
 *	  Reference fields of 1C:Enterprise tables, recognised by column names.
 *
 * Taken from pg_refsel (kind_column(), type_column(), table_code()) and
 * pg_refstats (prefixes for object names).  A reference is a bytea column
 * whose name ends in "rref", except "_idrref" (the object's own id).  Its
 * kind column is "<x>_rtref" for "<x>_rrref" and "<x>tref" for "<x>rref";
 * the type column of a composite field is "<x>_type" for "<x>_rrref".  The
 * rule was checked against the platform's own schema description (DBSchema)
 * on a 12 874-table database.
 *
 * Copyright (c) 2026, Andrei Lepikhov
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <ctype.h>

#include "catalog/pg_type_d.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"

#include "pg_1cref.h"

#define REF_SUFFIX		"rref"
#define KIND_SUFFIX		"tref"
#define CREF_SUFFIX		"_rrref"
#define CKIND_SUFFIX	"_rtref"
#define TYPE_SUFFIX		"_type"
#define ID_COLUMN		"_idrref"

static bool
ends_with(const char *s, const char *suffix)
{
	size_t		ls = strlen(s),
				lx = strlen(suffix);

	return ls > lx && pg_strcasecmp(s + ls - lx, suffix) == 0;
}

/* a live bytea column with this name, or 0 */
static AttrNumber
bytea_column(TupleDesc desc, const char *name)
{
	for (int i = 0; i < desc->natts; i++)
	{
		Form_pg_attribute a = TupleDescAttr(desc, i);

		if (!a->attisdropped && a->atttypid == BYTEAOID &&
			pg_strcasecmp(NameStr(a->attname), name) == 0)
			return a->attnum;
	}
	return 0;
}

/* the column named <base><suffix>, where base is name minus strip_len chars */
static AttrNumber
sibling_column(TupleDesc desc, const char *name, size_t strip_len,
			   const char *suffix)
{
	char		buf[NAMEDATALEN];
	size_t		len = strlen(name);

	if (len <= strip_len)
		return 0;
	snprintf(buf, sizeof(buf), "%.*s%s", (int) (len - strip_len), name, suffix);
	return bytea_column(desc, buf);
}

/* "_fld12_rrref" -> "fld12", "_recorderrref" -> "recorder" */
static char *
field_prefix(const char *name)
{
	size_t		len = strlen(name);
	char	   *p;

	if (ends_with(name, CREF_SUFFIX))
		len -= strlen(CREF_SUFFIX);
	else
		len -= strlen(REF_SUFFIX);
	while (*name == '_' && len > 0)
	{
		name++;
		len--;
	}
	p = pnstrdup(name, len);
	while (len > 0 && p[len - 1] == '_')
		p[--len] = '\0';
	for (char *c = p; *c; c++)
		*c = pg_ascii_tolower((unsigned char) *c);
	if (*p == '\0')
		p = pstrdup("ref");
	return p;
}

/*
 * All reference fields of a relation, as a list of palloc'd RefField.
 */
List *
find_ref_fields(Relation rel)
{
	TupleDesc	desc = RelationGetDescr(rel);
	List	   *result = NIL;

	for (int i = 0; i < desc->natts; i++)
	{
		Form_pg_attribute a = TupleDescAttr(desc, i);
		const char *name = NameStr(a->attname);
		RefField   *f;

		if (a->attisdropped || a->atttypid != BYTEAOID ||
			pg_strcasecmp(name, ID_COLUMN) == 0 || !ends_with(name, REF_SUFFIX))
			continue;

		f = palloc0(sizeof(RefField));
		f->refatt = a->attnum;
		if (ends_with(name, CREF_SUFFIX))
		{
			f->kindatt = sibling_column(desc, name, strlen(CREF_SUFFIX), CKIND_SUFFIX);
			f->typeatt = sibling_column(desc, name, strlen(CREF_SUFFIX), TYPE_SUFFIX);
		}
		else
			f->kindatt = sibling_column(desc, name, strlen(REF_SUFFIX), KIND_SUFFIX);

		if (f->typeatt != 0)
			f->form = f->kindatt != 0 ? FORM_COMPOSITE_MULTI : FORM_COMPOSITE_SINGLE;
		else
			f->form = f->kindatt != 0 ? FORM_MULTI : FORM_SINGLE;
		f->prefix = field_prefix(name);
		result = lappend(result, f);
	}
	return result;
}

const char *
ref_form_name(RefForm form)
{
	switch (form)
	{
		case FORM_SINGLE:
			return "single-kind";
		case FORM_MULTI:
			return "multi-kind";
		case FORM_COMPOSITE_SINGLE:
			return "composite single-kind";
		case FORM_COMPOSITE_MULTI:
			return "composite multi-kind";
	}
	return "?";
}

/* N from a table name "_<letters><N>" or "_<letters><N>x<M>" */
bool
table_code(const char *relname, int32 *code)
{
	const char *p = relname;
	long		n;
	char	   *end;

	if (*p++ != '_' || !isalpha((unsigned char) *p))
		return false;
	while (isalpha((unsigned char) *p))
		p++;
	if (!isdigit((unsigned char) *p))
		return false;
	errno = 0;
	n = strtol(p, &end, 10);
	if (errno != 0 || n < 0 || n > PG_INT32_MAX)
		return false;
	/* a restructured table keeps its number and gets a suffix: _document12x1 */
	if (*end == 'x' && isdigit((unsigned char) end[1]))
	{
		end++;
		while (isdigit((unsigned char) *end))
			end++;
	}
	if (*end != '\0')
		return false;
	*code = (int32) n;
	return true;
}
