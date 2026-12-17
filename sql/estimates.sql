--
-- Clause groups, their estimates, and the plumbing of the detour.  Where a
-- group falls back, the server's own estimate shows up in the output: this
-- expected file is for the Tantor SE 1C 18 binary.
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

-- estimated and actual rows of the top node
CREATE FUNCTION est_act(q text, OUT est float8, OUT act float8) LANGUAGE plpgsql AS $$
DECLARE p json;
BEGIN
	EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, SUMMARY OFF, BUFFERS OFF, FORMAT JSON) ' || q INTO p;
	est := (p->0->'Plan'->>'Plan Rows')::float8;
	act := (p->0->'Plan'->>'Actual Rows')::float8;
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
	$$SELECT 1 FROM _document21 d WHERE d._number < 10$$),
 (9, 'semi join, target inside',
	$$SELECT 1 FROM _accumrg20 r
	  WHERE EXISTS (SELECT 1 FROM _document22 d WHERE d._idrref = r._recorderrref)$$),
 (10, 'anti join, target inside',
	$$SELECT 1 FROM _accumrg20 r
	  WHERE NOT EXISTS (SELECT 1 FROM _document22 d WHERE d._idrref = r._recorderrref)$$),
 (11, 'filled constant: kind implied, the reference left to the server',
	$$SELECT 1 FROM _accumrg20 r
	  WHERE r._recordertref = '\x00000015' AND r._recorderrref = '\x00000000000000000000000000000007'$$),
 (12, 'empty reference',
	$$SELECT 1 FROM _accumrg20 r WHERE r._recorderrref = '\x00000000000000000000000000000000'$$),
 (13, 'recorder -> the other target',
	$$SELECT 1 FROM _document22 d JOIN _accumrg20 r ON r._recorderrref = d._idrref$$),
 (14, 'composite = composite, one side restricted to filled',
	$$SELECT 1 FROM _accumrg20 r JOIN _inforg30 i
	  ON r._fld22_type = i._fld31_type AND r._fld22_rtref = i._fld31_rtref
	 AND r._fld22_rrref = i._fld31_rrref
	  WHERE i._fld31_rrref <> '\x00000000000000000000000000000000'$$),
 (15, 'semi join reference = reference',
	$$SELECT 1 FROM _inforg30 i
	  WHERE EXISTS (SELECT 1 FROM _accumrg20 r WHERE r._fld22_type = i._fld31_type
	    AND r._fld22_rtref = i._fld31_rtref AND r._fld22_rrref = i._fld31_rrref)$$);

INSERT INTO q VALUES
 (16, 'reference = reference, then the same reference -> target (one EC)',
	$$SELECT 1 FROM _accumrg20 r JOIN _inforg30 i
	  ON r._fld22_type = i._fld31_type AND r._fld22_rtref = i._fld31_rtref
	 AND r._fld22_rrref = i._fld31_rrref
	  JOIN _document22 d ON d._idrref = i._fld31_rrref$$),
 (17, 'semi join, target outside',
	$$SELECT 1 FROM _document22 d
	  WHERE EXISTS (SELECT 1 FROM _accumrg20 r WHERE r._recorderrref = d._idrref)$$);

-- A temporary table of one filled reference: no MCV list, no histogram
CREATE TEMP TABLE tt1 (_q_000_f_000rref bytea);
INSERT INTO tt1 VALUES (ref(7));
ANALYZE tt1;

INSERT INTO q VALUES
 (18, 'kind only, next to another column: left to the server',
	$$SELECT 1 FROM _accumrg20 r WHERE r._recordertref = '\x00000015'
	  AND r._fld21rref = '\x00000000000000000000000000000007'$$),
 (19, 'one filled reference of a temporary table = a register reference',
	$$SELECT 1 FROM tt1 t JOIN _accumrg20 r ON r._fld21rref = t._q_000_f_000rref$$);

-- The groups found while planning each query, and their estimates
SET pg_1cref.trace = on;
SELECT id, descr, rows_of(sql) > 0 AS planned FROM q ORDER BY id;
RESET pg_1cref.trace;

-- Estimated and actual rows
SELECT id, descr, e.est, e.act FROM q, est_act(q.sql) e ORDER BY id;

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

-- The planner starts over after removing a useless outer join: the removed
-- target (_document22, nothing of it is used) must not be looked up any more
-- when the reference = reference group asks for |T(22)|
CREATE TABLE _inforg40 (_fld41tref bytea, _fld41rref bytea);
INSERT INTO _inforg40 SELECT code(22), ref(100001 + i % 10000) FROM generate_series(1, 2000) i;
SELECT pg_1cref_build('_inforg40');
ANALYZE _inforg40;
SELECT rows_of($$SELECT 1 FROM _accumrg20 r
  JOIN _inforg40 k ON r._recordertref = k._fld41tref AND r._recorderrref = k._fld41rref
  LEFT JOIN _document22 d ON d._idrref = r._recorderrref$$) > 0 AS planned;
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SELECT rows_of($$SELECT 1 FROM _inforg40 k
  JOIN _accumrg20 r ON r._recordertref = k._fld41tref AND r._recorderrref = k._fld41rref
  LEFT JOIN _document22 d ON d._idrref = r._recorderrref$$) > 0 AS planned_param;
RESET enable_hashjoin;
RESET enable_mergejoin;
DROP TABLE _inforg40;

-- Switched off: no groups, no trace
SET pg_1cref.enabled = off;
SET pg_1cref.trace = on;
SELECT rows_of(sql) > 0 FROM q WHERE id = 1;
RESET pg_1cref.trace;
RESET pg_1cref.enabled;

-- Statistics are cached per backend and follow ANALYZE in the same session
SELECT rows_of(sql) FROM q WHERE id = 12;
UPDATE _accumrg20 SET _recorderrref = ref(0) WHERE _lineno <= 2500;
ANALYZE _accumrg20;
SELECT rows_of(sql) FROM q WHERE id = 12;

DROP TABLE q, tt1;
DROP FUNCTION rows_of(text), est_act(text);
DROP TABLE _document21, _document22, _accumrg20, _inforg30;
