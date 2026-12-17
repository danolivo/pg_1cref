/* pg_1cref--0.1.sql */

-- complain if script is sourced in psql, rather than via CREATE EXTENSION
\echo Use "CREATE EXTENSION pg_1cref" to load this file. \quit

--
-- State of the detour of clauselist_selectivity_ext() in this backend:
-- 'active', 'not installed' (the library is not loaded), or the reason it
-- could not be installed.
--
CREATE FUNCTION pg_1cref_status()
RETURNS text
AS 'MODULE_PATHNAME', 'pg_1cref_status'
LANGUAGE C STRICT VOLATILE;

--
-- Reference fields the module recognises in a table.
--
CREATE FUNCTION pg_1cref_fields(rel regclass,
                                OUT field text, OUT form text,
                                OUT ref text, OUT kind text, OUT type text)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'pg_1cref_fields'
LANGUAGE C STRICT VOLATILE;

--
-- Strict references of a table: single-kind reference columns whose target
-- table is named in 1C's description of the database (table dbschema).
-- Read once per backend; a change of structure is seen after a reconnect.
--
CREATE FUNCTION pg_1cref_strict_refs(rel regclass,
                                     OUT attname text, OUT attnum int2,
                                     OUT target regclass)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'pg_1cref_strict_refs'
LANGUAGE C STRICT VOLATILE;
