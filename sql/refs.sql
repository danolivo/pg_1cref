--
-- Reference columns as the estimator sees them, by the 1C naming scheme:
-- single-kind references and the key.  Targets are not looked up.
--
CREATE TABLE _accumrg10 (
	_recordertref bytea, _recorderrref bytea,	-- multi-kind: not used
	_fld11rref bytea,							-- single-kind
	_fld12_type bytea, _fld12_rtref bytea, _fld12_rrref bytea,	-- composite: not used
	_document5_idrref bytea,					-- owner of a tabular section
	_n int);
SELECT * FROM pg_1cref_refs('_accumrg10') ORDER BY attnum;

-- A target: the key, and a reference to itself
CREATE TABLE _reference20 (_idrref bytea, _fld2488 numeric, _parentidrref bytea,
	_description text);
SELECT * FROM pg_1cref_refs('_reference20') ORDER BY attnum;

-- Change tracking of an exchange plan: _idrref is the changed object
CREATE TABLE _referencechngr21 (_nodetref bytea, _noderref bytea,
	_messageno numeric, _idrref bytea);
SELECT * FROM pg_1cref_refs('_referencechngr21') ORDER BY attnum;

-- A temporary table has no key
CREATE TEMP TABLE tt1 (_q_000_f_000rref bytea,
	_q_000_f_001tref bytea, _q_000_f_001rref bytea, _idrref bytea);
SELECT * FROM pg_1cref_refs('tt1') ORDER BY attnum;

-- The cache follows DDL
ALTER TABLE _accumrg10 ADD COLUMN _fld13rref bytea;
SELECT * FROM pg_1cref_refs('_accumrg10') ORDER BY attnum;
ALTER TABLE _accumrg10 ADD COLUMN _fld11tref bytea;	-- _fld11 becomes multi-kind
SELECT * FROM pg_1cref_refs('_accumrg10') ORDER BY attnum;

-- A temporary table dropped and created again under the same name
DROP TABLE tt1;
CREATE TEMP TABLE tt1 (_q_000_f_005rref bytea);
SELECT * FROM pg_1cref_refs('tt1') ORDER BY attnum;

-- Columns of other types are neither references nor keys
CREATE TABLE p1 (xrref text, _idrref int);
SELECT count(*) FROM pg_1cref_refs('p1');

DROP TABLE _accumrg10, _reference20, _referencechngr21, p1;
DROP TABLE tt1;
