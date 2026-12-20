--
-- pg_1cref.index_correlation: a btree index's correlation from its first
-- column not fixed by an equality, instead of its first column.
--
SHOW pg_1cref.index_correlation;

-- sep: a one-valued leading column (the 1C data separator).
-- rnd: heap order unrelated to the key; ord: heap order follows the key.
CREATE TABLE ic_rnd (sep numeric, grp int, k int, pad text);
INSERT INTO ic_rnd SELECT 0, i % 50, (i * 7919) % 20000, repeat('x', 100)
FROM generate_series(0, 19999) i;
CREATE INDEX ON ic_rnd (sep, k);
CREATE INDEX ON ic_rnd (sep, grp, k);
CREATE TABLE ic_ord (sep numeric, k int, pad text);
INSERT INTO ic_ord SELECT 0, i, repeat('x', 100) FROM generate_series(0, 19999) i;
CREATE INDEX ON ic_ord (sep, k);
CREATE TABLE ic_outer (g int);
INSERT INTO ic_outer SELECT i FROM generate_series(0, 9) i;
ANALYZE ic_rnd, ic_ord, ic_outer;

SELECT attname, n_distinct, round(correlation::numeric, 2) AS correlation
FROM pg_stats WHERE tablename = 'ic_rnd' AND attname IN ('sep', 'k') ORDER BY 1;

-- total cost of the plan, or of the first scan of index idx
CREATE FUNCTION ic_cost(q text, idx text DEFAULT NULL) RETURNS numeric LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
	EXECUTE 'EXPLAIN (FORMAT JSON) ' || q INTO p;
	IF idx IS NULL THEN
		RETURN (p->0->'Plan'->>'Total Cost')::numeric;
	END IF;
	RETURN (jsonb_path_query_first(p, '$.** ? (@."Index Name" == $i)."Total Cost"',
								   jsonb_build_object('i', idx)))::numeric;
END $$;
-- cost with the setting on, minus the cost with it off
CREATE FUNCTION ic_delta(q text, idx text DEFAULT NULL) RETURNS numeric LANGUAGE plpgsql AS $$
DECLARE c_off numeric; c_on numeric;
BEGIN
	SET LOCAL pg_1cref.index_correlation = off;
	c_off := ic_cost(q, idx);
	SET LOCAL pg_1cref.index_correlation = on;
	c_on := ic_cost(q, idx);
	RETURN c_on - c_off;
END $$;

SET enable_seqscan = off;
SET enable_bitmapscan = off;

-- leading column fixed, the next one out of heap order: dearer
SELECT ic_delta($$SELECT pad FROM ic_rnd WHERE sep = 0 AND k BETWEEN 1000 AND 5000$$) > 0 AS rnd_dearer;
-- leading column fixed, the next (last) one in heap order: cheaper, since the
-- 0.75 for columns that follow no longer applies
SELECT ic_delta($$SELECT pad FROM ic_ord WHERE sep = 0 AND k BETWEEN 1000 AND 5000$$) < 0 AS ord_cheaper;
-- leading column not fixed by an equality: unchanged
SELECT ic_delta($$SELECT pad FROM ic_rnd WHERE sep >= 0 AND k BETWEEN 1000 AND 5000$$) = 0 AS unfixed_same;
-- every key column fixed: unchanged
SELECT ic_delta($$SELECT pad FROM ic_rnd WHERE sep = 0 AND k = 1000$$, 'ic_rnd_sep_k_idx') = 0 AS all_fixed_same;
-- parameterized scan: sep fixed by a constant, grp by the outer row
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SET enable_material = off;
SET enable_memoize = off;
SELECT ic_delta($$SELECT pad FROM ic_outer o JOIN ic_rnd t ON t.sep = 0 AND t.grp = o.g$$,
				'ic_rnd_sep_grp_k_idx') <> 0 AS param_changed;
RESET ALL;

DROP TABLE ic_rnd, ic_ord, ic_outer;
DROP FUNCTION ic_delta(text, text), ic_cost(text, text);
