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
-- Create group statistics on every reference field of an existing table
-- (single-kind fields need none).  Fields that already have one are
-- skipped.  Returns the number of objects created.
--
CREATE FUNCTION pg_1cref_build(rel regclass)
RETURNS integer
AS 'MODULE_PATHNAME', 'pg_1cref_build'
LANGUAGE C STRICT VOLATILE;

--
-- pg_1cref_build() over all user tables of the database the caller owns
-- (permanent ones; temporary tables of the current session too).  Runs in
-- one transaction: every table that gets an object stays locked
-- (ShareUpdateExclusiveLock) until commit.
--
CREATE FUNCTION pg_1cref_build_all()
RETURNS integer AS $$
  SELECT coalesce(sum(@extschema@.pg_1cref_build(c.oid)), 0)::integer
  FROM pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace
  WHERE c.relkind IN ('r', 'p')
    AND n.nspname NOT IN ('pg_catalog', 'information_schema')
    AND n.nspname NOT LIKE 'pg\_toast%'
    AND (c.relpersistence <> 't' OR n.oid = pg_my_temp_schema())
    AND pg_has_role(c.relowner, 'USAGE');
$$ LANGUAGE sql VOLATILE;

--
-- Group statistics objects created by the module on permanent tables.
--
CREATE VIEW pg_1cref_objects AS
  SELECT s.oid AS statoid,
         sn.nspname AS statschema, s.stxname AS statname,
         s.stxrelid::regclass AS rel,
         pg_get_statisticsobjdef_expressions(s.oid) AS expression
  FROM pg_statistic_ext s
  JOIN pg_namespace sn ON sn.oid = s.stxnamespace
  JOIN pg_description d ON d.objoid = s.oid AND d.classoid = 'pg_statistic_ext'::regclass
  WHERE d.description = 'pg_1cref - reference group statistics';

--
-- Drop all group statistics objects created by the module on permanent
-- tables.  Returns the number of dropped objects.
--
CREATE FUNCTION pg_1cref_remove()
RETURNS integer AS $$
DECLARE
  r record;
  n integer := 0;
BEGIN
  FOR r IN SELECT statschema, statname FROM @extschema@.pg_1cref_objects LOOP
    EXECUTE format('DROP STATISTICS %I.%I', r.statschema, r.statname);
    n := n + 1;
  END LOOP;
  RETURN n;
END;
$$ LANGUAGE plpgsql VOLATILE;
