--
-- Recognition of reference fields and group statistics objects.
-- The server must run with shared_preload_libraries = 'pg_1cref'.
--
CREATE EXTENSION pg_1cref;
SELECT pg_1cref_status();

-- 16-byte references, 4-byte kind codes, the all-zero empty reference
CREATE FUNCTION ref(i int) RETURNS bytea IMMUTABLE LANGUAGE sql
	AS $$ SELECT decode(lpad(to_hex(i), 32, '0'), 'hex') $$;
CREATE FUNCTION code(i int) RETURNS bytea IMMUTABLE LANGUAGE sql
	AS $$ SELECT decode(lpad(to_hex(i), 8, '0'), 'hex') $$;

-- The four forms in one register:
--   _recorder  multi-kind (tref + rref)
--   _fld11     single-kind (rref only): no object
--   _fld12     composite multi-kind (_type, _rtref, _rrref, primitive _n)
--   _fld13     composite single-kind (_type, _rrref, primitive _s)
-- and an owner reference of a tabular section, which is single-kind.
CREATE TABLE _accumrg10 (
	_recordertref bytea, _recorderrref bytea,
	_fld11rref bytea,
	_fld12_type bytea, _fld12_rtref bytea, _fld12_rrref bytea, _fld12_n numeric,
	_fld13_type bytea, _fld13_rrref bytea, _fld13_s text,
	_document5_idrref bytea,
	_lineno int);
SELECT * FROM pg_1cref_fields('_accumrg10') ORDER BY ref;

-- Objects of permanent tables carry the comment and depend on the extension
SELECT statname, rel, expression FROM pg_1cref_objects ORDER BY statname;
SELECT count(*) FROM pg_depend d JOIN pg_1cref_objects o ON d.objid = o.statoid
WHERE d.classid = 'pg_statistic_ext'::regclass AND d.refclassid = 'pg_extension'::regclass;

-- Targets: no reference fields, no objects
CREATE TABLE _document1 (_idrref bytea PRIMARY KEY, _number int);
SELECT count(*) FROM pg_1cref_fields('_document1');
SELECT count(*) FROM pg_statistic_ext WHERE stxrelid = '_document1'::regclass;

-- The expression is the group key; ANALYZE builds its complete distribution
INSERT INTO _accumrg10 (_recordertref, _recorderrref, _fld11rref,
	_fld12_type, _fld12_rtref, _fld12_rrref, _fld13_type, _fld13_rrref, _lineno)
SELECT code(1 + i % 2),
	   CASE WHEN i % 4 = 0 THEN ref(0) ELSE ref(1000 + i) END,
	   ref(i % 3),
	   CASE i % 5 WHEN 0 THEN '\x01'::bytea WHEN 1 THEN '\x03'::bytea ELSE '\x08'::bytea END,
	   CASE WHEN i % 5 < 2 THEN code(0) ELSE code(7) END,
	   CASE WHEN i % 5 < 2 OR i % 10 = 2 THEN ref(0) ELSE ref(i) END,
	   CASE WHEN i % 2 = 0 THEN '\x08'::bytea ELSE '\x01'::bytea END,
	   CASE WHEN i % 4 = 0 THEN ref(i) ELSE ref(0) END,
	   i
FROM generate_series(1, 2000) i;
INSERT INTO _accumrg10 (_lineno) VALUES (0);	-- NULL everywhere
ANALYZE _accumrg10;
SELECT e.statistics_name, e.null_frac, e.most_common_vals, e.most_common_freqs
FROM pg_stats_ext_exprs e
WHERE e.tablename = '_accumrg10'
  AND e.statistics_name IN (SELECT statname FROM pg_1cref_objects)
ORDER BY 1;

-- A column added later gets its object; the old ones stay
ALTER TABLE _accumrg10 ADD COLUMN _fld14tref bytea, ADD COLUMN _fld14rref bytea;
SELECT statname FROM pg_1cref_objects ORDER BY 1;

-- Dropping the type column of a composite field drops its object (core);
-- the field becomes multi-kind and gets a new object on the remaining columns
ALTER TABLE _accumrg10 DROP COLUMN _fld12_type;
SELECT statname, expression FROM pg_1cref_objects WHERE statname LIKE '%fld12%';

-- Temporary tables, as 1C builds them: objects in the temporary schema,
-- no comment, no dependency on the extension
CREATE TEMP TABLE tt1 (
	_q_000_f_000_type bytea, _q_000_f_000_rtref bytea, _q_000_f_000_rrref bytea,
	_q_000_f_001tref bytea, _q_000_f_001rref bytea,
	_q_000_f_002rref bytea);
SELECT s.stxname, s.stxnamespace = pg_my_temp_schema() AS in_temp_schema,
	   obj_description(s.oid, 'pg_statistic_ext') AS comment,
	   (SELECT count(*) FROM pg_depend d
		 WHERE d.classid = 'pg_statistic_ext'::regclass AND d.objid = s.oid
		   AND d.refclassid = 'pg_extension'::regclass) AS ext_deps
FROM pg_statistic_ext s WHERE s.stxrelid = 'tt1'::regclass ORDER BY 1;

-- Switched off for temporary tables only
SET pg_1cref.temp_tables = off;
CREATE TEMP TABLE tt2 (atref bytea, arref bytea);
CREATE TABLE p2 (atref bytea, arref bytea);
SELECT c.relname, count(s.oid)
FROM pg_class c LEFT JOIN pg_statistic_ext s ON s.stxrelid = c.oid
WHERE c.relname IN ('tt2', 'p2') GROUP BY 1 ORDER BY 1;
-- a manual build works regardless
SELECT pg_1cref_build('tt2');
RESET pg_1cref.temp_tables;

-- CREATE TABLE AS and SELECT INTO
CREATE TABLE p3 AS SELECT _recordertref, _recorderrref FROM _accumrg10 LIMIT 0;
SELECT _q_000_f_001tref, _q_000_f_001rref INTO TEMP tt3 FROM tt1;
SELECT c.relname, count(s.oid)
FROM pg_class c LEFT JOIN pg_statistic_ext s ON s.stxrelid = c.oid
WHERE c.relname IN ('p3', 'tt3') GROUP BY 1 ORDER BY 1;

-- Rolled back: nothing stays
BEGIN;
CREATE TABLE p4 (xtref bytea, xrref bytea);
ROLLBACK;
SELECT count(*) FROM pg_statistic_ext WHERE stxname LIKE 'p4%';

-- remove / build_all
SELECT pg_1cref_remove();
SELECT count(*) FROM pg_1cref_objects;
SELECT pg_1cref_build_all();
SELECT pg_1cref_build_all();	-- nothing left to do
SELECT statname FROM pg_1cref_objects ORDER BY 1;

-- A restore from pg_dump recreates the object explicitly under the same
-- name: ours yields
CREATE STATISTICS public._accumrg10_recorder_1cgrp
	ON ((_recordertref || CASE WHEN _recorderrref = ref(0) THEN '\x00'::bytea
							   WHEN _recorderrref IS NOT NULL THEN '\x01'::bytea END))
	FROM public._accumrg10;
SELECT count(*) FROM pg_statistic_ext WHERE stxname = '_accumrg10_recorder_1cgrp';
SELECT count(*) FROM pg_1cref_objects WHERE statname = '_accumrg10_recorder_1cgrp';

DROP TABLE p2, p3;
DROP TABLE tt1, tt2, tt3;
