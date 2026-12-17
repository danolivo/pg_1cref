--
-- Clause groups and the plumbing of the detour.  No estimator is
-- implemented yet: every group falls back to the server's own estimate,
-- unless pg_1cref.debug_group_sel forces one.  Absolute estimates of the
-- server are not printed, so the output does not depend on its estimator.
--
SET max_parallel_workers_per_gather = 0;

CREATE TABLE _document21 (_idrref bytea PRIMARY KEY, _number int);
INSERT INTO _document21 SELECT ref(i), i FROM generate_series(1, 50) i;
CREATE TABLE _document22 (_idrref bytea PRIMARY KEY);
INSERT INTO _document22 SELECT ref(100000 + i) FROM generate_series(1, 10000) i;

-- a register: the recorder points to _document21 or _document22, _fld21 is a
-- single-kind reference to _document21, _fld22 a composite field
CREATE TABLE _accumrg20 (_recordertref bytea, _recorderrref bytea,
	_fld21rref bytea, _fld22_type bytea, _fld22_rtref bytea, _fld22_rrref bytea,
	_lineno int);
INSERT INTO _accumrg20
SELECT CASE WHEN i <= 10000 THEN code(21) ELSE code(22) END,
	   CASE WHEN i <= 5000 THEN ref(1 + i % 50)
			WHEN i <= 10000 THEN ref(0)
			ELSE ref(100001 + i % 10000) END,
	   CASE WHEN i % 5 = 0 THEN ref(0) ELSE ref(1 + i % 50) END,
	   CASE WHEN i % 10 = 1 THEN '\x08'::bytea ELSE '\x01'::bytea END,
	   CASE WHEN i % 10 = 1 THEN code(22) ELSE code(0) END,
	   CASE WHEN i % 10 = 1 THEN ref(100001 + i % 10000) ELSE ref(0) END,
	   i
FROM generate_series(1, 25000) i;
CREATE INDEX ON _accumrg20 (_recorderrref);

-- an information register with a composite field of the same kinds
CREATE TABLE _inforg30 (_fld31_type bytea, _fld31_rtref bytea, _fld31_rrref bytea);
INSERT INTO _inforg30
SELECT CASE i % 3 WHEN 0 THEN '\x01'::bytea ELSE '\x08'::bytea END,
	   CASE i % 3 WHEN 0 THEN code(0) ELSE code(22) END,
	   CASE i % 3 WHEN 1 THEN ref(100001 + i % 10000) ELSE ref(0) END
FROM generate_series(1, 3000) i;
VACUUM ANALYZE _document21, _document22, _accumrg20, _inforg30;

CREATE FUNCTION rows_of(q text) RETURNS float8 LANGUAGE plpgsql AS $$
DECLARE p json;
BEGIN
	EXECUTE 'EXPLAIN (FORMAT JSON) ' || q INTO p;
	RETURN (p->0->'Plan'->>'Plan Rows')::float8;
END $$;

-- the same estimate with the module switched off
CREATE FUNCTION rows_off(q text) RETURNS float8 LANGUAGE plpgsql AS $$
DECLARE r float8;
BEGIN
	PERFORM set_config('pg_1cref.enabled', 'off', true);
	r := rows_of(q);
	PERFORM set_config('pg_1cref.enabled', 'on', true);
	RETURN r;
END $$;

CREATE TABLE q (id int, descr text, sql text);
INSERT INTO q VALUES
 (1, 'recorder -> target, kind restricted',
	$$SELECT 1 FROM _document21 d JOIN _accumrg20 r ON r._recorderrref = d._idrref
	  WHERE r._recordertref = '\x00000015'$$),
 (2, 'single-kind reference -> target',
	$$SELECT 1 FROM _document21 d JOIN _accumrg20 r ON r._fld21rref = d._idrref$$),
 (3, 'composite = composite, type, kind and id compared',
	$$SELECT 1 FROM _accumrg20 r JOIN _inforg30 i
	  ON r._fld22_type = i._fld31_type AND r._fld22_rtref = i._fld31_rtref
	 AND r._fld22_rrref = i._fld31_rrref$$),
 (4, 'composite = composite, id only',
	$$SELECT 1 FROM _accumrg20 r JOIN _inforg30 i ON r._fld22_rrref = i._fld31_rrref$$),
 (5, 'restrictions: filled references of a type',
	$$SELECT 1 FROM _accumrg20 r
	  WHERE r._fld22_type = '\x08' AND r._fld22_rrref <> '\x00000000000000000000000000000000'$$),
 (6, 'restriction: kind IN list',
	$$SELECT 1 FROM _accumrg20 r WHERE r._recordertref IN ('\x00000015', '\x00000016')$$),
 (7, 'OR: not taken',
	$$SELECT 1 FROM _accumrg20 r
	  WHERE r._fld22_rrref = '\x00000000000000000000000000000000' OR r._fld22_type = '\x01'$$),
 (8, 'no reference columns: not taken',
	$$SELECT 1 FROM _document21 d WHERE d._number < 10$$);

-- The groups found while planning each query
SET pg_1cref.trace = on;
SELECT id, descr, rows_of(sql) > 0 AS planned FROM q ORDER BY id;
RESET pg_1cref.trace;

-- Every group falls back: the estimates are exactly the server's own
SELECT id, rows_of(sql) = rows_off(sql) AS unchanged FROM q ORDER BY id;

-- The plumbing: a forced group selectivity replaces the group's clauses,
-- restrictions included, and nothing else
SET pg_1cref.debug_group_sel = 0.01;
SELECT id, rows_of(sql) FROM q WHERE id IN (2, 4, 6) ORDER BY id;
RESET pg_1cref.debug_group_sel;

-- A parameterized scan: the relation's restriction and the join clause come
-- in one list and form one group
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SET pg_1cref.trace = on;
EXPLAIN (COSTS OFF)
SELECT 1 FROM _document21 d JOIN _accumrg20 r ON r._recorderrref = d._idrref
WHERE r._recordertref = '\x00000015' AND d._number < 3;
RESET pg_1cref.trace;
RESET enable_hashjoin;
RESET enable_mergejoin;

-- Switched off: no groups, no trace
SET pg_1cref.enabled = off;
SET pg_1cref.trace = on;
SELECT rows_of(sql) > 0 FROM q WHERE id = 1;
RESET pg_1cref.trace;
RESET pg_1cref.enabled;

DROP TABLE q;
DROP FUNCTION rows_of(text), rows_off(text);
DROP TABLE _document21, _document22, _accumrg20, _inforg30;
