--
-- Recognition of reference fields.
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
--   _fld11     single-kind (rref only)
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

-- Targets: the id is not a reference field
CREATE TABLE _document1 (_idrref bytea PRIMARY KEY, _number int);
SELECT count(*) FROM pg_1cref_fields('_document1');

-- Columns of other types are not reference fields
CREATE TABLE p1 (xtref text, xrref bytea, y_type int, y_rrref bytea);
SELECT * FROM pg_1cref_fields('p1') ORDER BY ref;

-- Temporary tables, as 1C builds them
CREATE TEMP TABLE tt1 (
	_q_000_f_000_type bytea, _q_000_f_000_rtref bytea, _q_000_f_000_rrref bytea,
	_q_000_f_001tref bytea, _q_000_f_001rref bytea,
	_q_000_f_002rref bytea);
SELECT * FROM pg_1cref_fields('tt1') ORDER BY ref;

-- A field changes form with its columns
ALTER TABLE _accumrg10 DROP COLUMN _fld12_type;
SELECT * FROM pg_1cref_fields('_accumrg10') WHERE field LIKE '%fld12%';

DROP TABLE _accumrg10, _document1, p1;
DROP TABLE tt1;
