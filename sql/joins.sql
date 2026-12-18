--
-- Join clauses on single-kind references, permanent and temporary tables:
-- estimates with the module and without, against the actual row counts.
--
-- the target: 1000 objects of kind 50
CREATE TABLE _reference50 (_idrref bytea, _fld2488 numeric);
INSERT INTO _reference50 SELECT ref(i), 0 FROM generate_series(1, 1000) i;
CREATE UNIQUE INDEX ON _reference50 (_fld2488, _idrref);	-- as 1C builds it
-- a register: half of _fld52 empty
CREATE TABLE _accumrg51 (_fld52rref bytea, _n int);
INSERT INTO _accumrg51
SELECT CASE WHEN i % 2 = 0 THEN ref(0) ELSE ref(1 + i % 1000) END, i
FROM generate_series(1, 20000) i;
CREATE INDEX ON _accumrg51 (_fld52rref);
-- another table referring to kind 50: a fifth empty
CREATE TABLE _inforg54 (_fld55rref bytea, _n int);
INSERT INTO _inforg54
SELECT CASE WHEN i % 5 = 0 THEN ref(0) ELSE ref(1 + i % 400) END, i
FROM generate_series(1, 3000) i;
VACUUM ANALYZE _reference50, _accumrg51, _inforg54;

-- temporary tables as 1C builds them: references to kind 50
CREATE TEMP TABLE tt1 (_q_000_f_000rref bytea);
INSERT INTO tt1
SELECT CASE WHEN i % 4 = 0 THEN ref(0) ELSE ref(1 + i % 200) END
FROM generate_series(1, 2000) i;
CREATE TEMP TABLE tt2 (_q_000_f_000rref bytea);
INSERT INTO tt2
SELECT CASE WHEN i % 10 = 0 THEN ref(0) ELSE ref(101 + i % 200) END
FROM generate_series(1, 1000) i;
-- a register with hot values: ids 1..10 hold 60% of the rows, a tenth empty;
-- a temporary table holding exactly the hot ids
CREATE TABLE _accumrg56 (_fld57rref bytea);
INSERT INTO _accumrg56
SELECT CASE WHEN i % 10 = 0 THEN ref(0)
			WHEN i % 10 <= 6 THEN ref(1 + (i / 10) % 10)
			ELSE ref(11 + i % 2000) END
FROM generate_series(1, 30000) i;
CREATE TEMP TABLE tt3 (_q_000_f_000rref bytea);
INSERT INTO tt3 SELECT ref(1 + i % 10) FROM generate_series(1, 50) i;
ANALYZE _accumrg56, tt1, tt2, tt3;

SELECT relname, attname, role FROM pg_class c, pg_1cref_refs(c.oid)
WHERE relname IN ('_accumrg51', '_inforg54', '_reference50', 'tt1') ORDER BY 1, 2;

-- estimated rows of the whole query, or of the scan of one table
CREATE FUNCTION est(q text, rel text DEFAULT NULL) RETURNS bigint LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
	EXECUTE 'EXPLAIN (FORMAT JSON) ' || q INTO p;
	IF rel IS NULL THEN
		RETURN (p->0->'Plan'->>'Plan Rows')::numeric;
	END IF;
	RETURN jsonb_path_query_first(p, '$.** ? (@."Relation Name" == $r)."Plan Rows"',
								  jsonb_build_object('r', rel))::numeric;
END $$;
CREATE FUNCTION act(q text) RETURNS bigint LANGUAGE plpgsql AS $$
DECLARE n bigint;
BEGIN
	EXECUTE 'SELECT count(*) FROM (' || q || ') s' INTO n;
	RETURN n;
END $$;

CREATE TABLE q (id int, descr text, sql text);
INSERT INTO q VALUES
 (1, 'reference -> target', $$SELECT 1 FROM _accumrg51 a JOIN _reference50 t ON a._fld52rref = t._idrref$$),
 (2, 'reference -> target, target filtered',
	$$SELECT 1 FROM _accumrg51 a JOIN _reference50 t ON a._fld52rref = t._idrref
	  WHERE t._idrref < '\x00000000000000000000000000000065'$$),
 (3, 'reference = reference, same target',
	$$SELECT 1 FROM _accumrg51 a JOIN _inforg54 b ON a._fld52rref = b._fld55rref$$),
 (4, 'temporary reference -> target',
	$$SELECT 1 FROM tt1 JOIN _reference50 t ON tt1._q_000_f_000rref = t._idrref$$),
 (5, 'semi: targets referred to',
	$$SELECT 1 FROM _reference50 t WHERE EXISTS (SELECT 1 FROM _accumrg51 a WHERE a._fld52rref = t._idrref)$$),
 (6, 'anti: targets not referred to',
	$$SELECT 1 FROM _reference50 t WHERE NOT EXISTS (SELECT 1 FROM _accumrg51 a WHERE a._fld52rref = t._idrref)$$),
 (7, 'semi: references with a target',
	$$SELECT 1 FROM _accumrg51 a WHERE EXISTS (SELECT 1 FROM _reference50 t WHERE t._idrref = a._fld52rref)$$),
 (8, 'anti: references without a target',
	$$SELECT 1 FROM _accumrg51 a WHERE NOT EXISTS (SELECT 1 FROM _reference50 t WHERE t._idrref = a._fld52rref)$$),
 (9, 'semi: reference = reference, same target',
	$$SELECT 1 FROM _inforg54 b WHERE EXISTS (SELECT 1 FROM _accumrg51 a WHERE a._fld52rref = b._fld55rref)$$),
 (10, 'reference = temporary reference',
	$$SELECT 1 FROM _accumrg51 a JOIN tt1 ON a._fld52rref = tt1._q_000_f_000rref$$),
 (11, 'temporary = temporary reference',
	$$SELECT 1 FROM tt1 JOIN tt2 ON tt1._q_000_f_000rref = tt2._q_000_f_000rref$$),
 (12, 'anti: temporary references without a target',
	$$SELECT 1 FROM tt1 WHERE NOT EXISTS (SELECT 1 FROM _reference50 t WHERE t._idrref = tt1._q_000_f_000rref)$$),
 (13, 'semi: reference = temporary reference, hot values',
	$$SELECT 1 FROM _accumrg56 a WHERE EXISTS (SELECT 1 FROM tt3 WHERE tt3._q_000_f_000rref = a._fld57rref)$$),
 (14, 'anti: reference = temporary reference, hot values',
	$$SELECT 1 FROM _accumrg56 a WHERE NOT EXISTS (SELECT 1 FROM tt3 WHERE tt3._q_000_f_000rref = a._fld57rref)$$),
 (15, 'reference <> empty -> target',
	$$SELECT 1 FROM _accumrg51 a JOIN _reference50 t ON a._fld52rref = t._idrref
	  WHERE a._fld52rref <> '\x00000000000000000000000000000000'$$),
 (16, 'reference <> empty = reference',
	$$SELECT 1 FROM _accumrg51 a JOIN _inforg54 b ON a._fld52rref = b._fld55rref
	  WHERE a._fld52rref <> '\x00000000000000000000000000000000'$$),
 (17, 'reference NOT IN (empty, ...) = temporary reference',
	$$SELECT 1 FROM _accumrg51 a JOIN tt1 ON a._fld52rref = tt1._q_000_f_000rref
	  WHERE a._fld52rref NOT IN ('\x00000000000000000000000000000000', '\x00000000000000000000000000000002')$$),
 (18, 'reference = empty, left join reference',
	$$SELECT 1 FROM _accumrg51 a LEFT JOIN _inforg54 b ON a._fld52rref = b._fld55rref
	  WHERE a._fld52rref = '\x00000000000000000000000000000000' AND a._n < 100$$);

SET pg_1cref.enabled = off;
CREATE TEMP TABLE est_off AS SELECT id, est(sql) AS est FROM q;
RESET pg_1cref.enabled;
SELECT q.id, q.descr, o.est AS server, est(q.sql) AS pg_1cref, act(q.sql) AS actual
FROM q JOIN est_off o USING (id) ORDER BY id;

-- Parameterized scan of the register by the target id: rows per probe, on
-- average over the probes (ten ids, five of them referred to)
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SET enable_material = off;
SET enable_seqscan = off;
SET pg_1cref.enabled = off;
SELECT est($$SELECT 1 FROM _reference50 t JOIN _accumrg51 a ON a._fld52rref = t._idrref
			 WHERE t._fld2488 = 0 AND t._idrref < '\x0000000000000000000000000000000b'$$,
		   '_accumrg51') AS server;
RESET pg_1cref.enabled;
SELECT est($$SELECT 1 FROM _reference50 t JOIN _accumrg51 a ON a._fld52rref = t._idrref
			 WHERE t._fld2488 = 0 AND t._idrref < '\x0000000000000000000000000000000b'$$,
		   '_accumrg51') AS pg_1cref,
	   (SELECT count(*) / 10.0 FROM _reference50 t JOIN _accumrg51 a ON a._fld52rref = t._idrref
		WHERE t._fld2488 = 0 AND t._idrref < '\x0000000000000000000000000000000b') AS actual_per_probe;
-- reference = reference: rows per probe, the outer side without empties;
-- a filled value finds a typical share (the server counts the empties in)
SET pg_1cref.enabled = off;
SELECT est($$SELECT 1 FROM _inforg54 b JOIN _accumrg51 a ON a._fld52rref = b._fld55rref
			 WHERE b._fld55rref <> '\x00000000000000000000000000000000' AND b._n < 100$$,
		   '_accumrg51') AS server;
RESET pg_1cref.enabled;
SELECT est($$SELECT 1 FROM _inforg54 b JOIN _accumrg51 a ON a._fld52rref = b._fld55rref
			 WHERE b._fld55rref <> '\x00000000000000000000000000000000' AND b._n < 100$$,
		   '_accumrg51') AS pg_1cref,
	   (SELECT round(count(*)::numeric / (SELECT count(*) FROM _inforg54 b WHERE b._fld55rref <> ref(0) AND b._n < 100), 1)
		FROM _inforg54 b JOIN _accumrg51 a ON a._fld52rref = b._fld55rref
		WHERE b._fld55rref <> ref(0) AND b._n < 100) AS actual_per_probe;
RESET enable_hashjoin;
RESET enable_mergejoin;
RESET enable_material;
RESET enable_seqscan;

DROP TABLE q, est_off;
DROP FUNCTION est(text, text), act(text);
DROP TABLE _accumrg51, _accumrg56, _inforg54, _reference50;
DROP TABLE tt1, tt2, tt3;
