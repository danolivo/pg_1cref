--
-- pg_1cref.index_correlation: where a btree index's correlation comes from.
--   skip_dense:    skip one-valued leading columns and leading columns fixed
--                  by an equality on a dense subset (on nearly every page)
--   skip_constant: skip one-valued leading columns only
--   first_unfixed: first key column not fixed by an equality (comparison only)
--
SHOW pg_1cref.index_correlation;
SET pg_1cref.index_correlation = on;
SHOW pg_1cref.index_correlation;
RESET pg_1cref.index_correlation;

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
-- heap in x order; a spread evenly over the whole table
CREATE TABLE ic_scat (sep numeric, a int, x int, pad text);
INSERT INTO ic_scat SELECT 0, (i * 7919) % 200, i, repeat('x', 100)
FROM generate_series(0, 19999) i;
CREATE INDEX ON ic_scat (sep, a, x);
-- heap in x order; v = 0/1 alternating: v = 1 is on every page
CREATE TABLE ic_dense (sep numeric, v int, x int, pad text);
INSERT INTO ic_dense SELECT 0, i % 2, i, repeat('x', 100)
FROM generate_series(0, 19999) i;
CREATE INDEX ON ic_dense (sep, v, x);
-- wide rows (~10 per page): p and q each 1/5 (dense alone), together 1/25
-- (sparse), the pair spread over the whole heap; x in heap order
CREATE TABLE ic_pair (sep numeric, p int, q int, x int, pad text);
INSERT INTO ic_pair SELECT 0, i % 5, (i / 7) % 5, i, repeat('x', 700)
FROM generate_series(0, 19999) i;
CREATE INDEX ON ic_pair (sep, p, q, x);
CREATE TABLE ic_outer (g int);
INSERT INTO ic_outer SELECT i FROM generate_series(0, 9) i;
ANALYZE ic_rnd, ic_ord, ic_scat, ic_dense, ic_pair, ic_outer;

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
-- cost under a rule, minus the cost with the setting off
CREATE FUNCTION ic_delta(q text, idx text DEFAULT NULL, mode text DEFAULT 'skip_dense')
RETURNS numeric LANGUAGE plpgsql AS $$
DECLARE c_off numeric; c_on numeric;
BEGIN
	PERFORM set_config('pg_1cref.index_correlation', 'off', true);
	c_off := ic_cost(q, idx);
	PERFORM set_config('pg_1cref.index_correlation', mode, true);
	c_on := ic_cost(q, idx);
	RETURN c_on - c_off;
END $$;

SET enable_seqscan = off;
SET enable_bitmapscan = off;

-- skip_dense (the default rule)
-- constant leading column, next one out of heap order: dearer
SELECT ic_delta($$SELECT pad FROM ic_rnd WHERE sep = 0 AND k BETWEEN 1000 AND 5000$$) > 0 AS rnd_dearer;
-- next (last) one in heap order: cheaper, no 0.75 for columns that follow
SELECT ic_delta($$SELECT pad FROM ic_ord WHERE sep = 0 AND k BETWEEN 1000 AND 5000$$) < 0 AS ord_cheaper;
-- independent of the clauses: same change without an equality on sep
SELECT ic_delta($$SELECT pad FROM ic_rnd WHERE sep >= 0 AND k BETWEEN 1000 AND 5000$$) > 0 AS unfixed_dearer;
-- fixed prefix scattered over the table, next column in heap order: not
-- cheaper than the server (every row of a = 17 is on its own page)
SELECT ic_delta($$SELECT pad FROM ic_scat WHERE sep = 0 AND a = 17 AND x BETWEEN 0 AND 20000$$) >= 0 AS scat_not_cheaper;
SELECT count(DISTINCT (ctid::text::point)[0]) AS scat_heap_pages,
	   count(*) AS scat_rows
FROM ic_scat WHERE sep = 0 AND a = 17;
-- dense fixed subset, next column in heap order: visited in x order, so
-- cheaper than the server; skip_constant takes corr(v) and is dearer
SELECT ic_delta($$SELECT pad FROM ic_dense WHERE sep = 0 AND v = 1 AND x BETWEEN 1000 AND 5000$$) < 0 AS dense_cheaper;
SELECT ic_delta($$SELECT pad FROM ic_dense WHERE sep = 0 AND v = 1 AND x BETWEEN 1000 AND 5000$$, NULL, 'skip_constant') > 0 AS sc_dense_dearer;
SELECT count(DISTINCT (ctid::text::point)[0]) AS dense_heap_pages,
	   count(*) AS dense_rows
FROM ic_dense WHERE sep = 0 AND v = 1 AND x BETWEEN 1000 AND 5000;
-- the scattered prefix is sparse: skip_dense and skip_constant agree
SELECT ic_delta($$SELECT pad FROM ic_scat WHERE sep = 0 AND a = 17 AND x BETWEEN 0 AND 20000$$) =
	   ic_delta($$SELECT pad FROM ic_scat WHERE sep = 0 AND a = 17 AND x BETWEEN 0 AND 20000$$, NULL, 'skip_constant') AS scat_rules_agree;
-- two columns dense alone, sparse together: the prefix is judged as a whole,
-- so x (in heap order) is not reached and the scan is not cheaper
SELECT ic_delta($$SELECT pad FROM ic_pair WHERE sep = 0 AND p = 1 AND q = 2 AND x BETWEEN 0 AND 20000$$) >= 0 AS pair_not_cheaper;
SELECT count(DISTINCT (ctid::text::point)[0]) AS pair_heap_pages,
	   count(*) AS pair_rows,
	   (SELECT relpages FROM pg_class WHERE relname = 'ic_pair') AS pair_relpages
FROM ic_pair WHERE sep = 0 AND p = 1 AND q = 2;
-- parameterized scan (grp = outer value, 1/50 of the rows: dense)
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SET enable_material = off;
SET enable_memoize = off;
SELECT ic_delta($$SELECT pad FROM ic_outer o JOIN ic_rnd t ON t.sep = 0 AND t.grp = o.g$$,
				'ic_rnd_sep_grp_k_idx') <> 0 AS param_changed;
RESET enable_hashjoin;
RESET enable_mergejoin;
RESET enable_material;
RESET enable_memoize;

-- first_unfixed, kept for comparison
SELECT ic_delta($$SELECT pad FROM ic_rnd WHERE sep = 0 AND k BETWEEN 1000 AND 5000$$, NULL, 'first_unfixed') > 0 AS fu_rnd_dearer;
SELECT ic_delta($$SELECT pad FROM ic_rnd WHERE sep >= 0 AND k BETWEEN 1000 AND 5000$$, NULL, 'first_unfixed') = 0 AS fu_unfixed_same;
SELECT ic_delta($$SELECT pad FROM ic_rnd WHERE sep = 0 AND k = 1000$$, 'ic_rnd_sep_k_idx', 'first_unfixed') = 0 AS fu_all_fixed_same;
-- its known failure: the scattered prefix looks packed
SELECT ic_delta($$SELECT pad FROM ic_scat WHERE sep = 0 AND a = 17 AND x BETWEEN 0 AND 20000$$, NULL, 'first_unfixed') < 0 AS fu_scat_cheaper;
RESET ALL;

DROP TABLE ic_rnd, ic_ord, ic_scat, ic_dense, ic_pair, ic_outer;
DROP FUNCTION ic_delta(text, text, text), ic_cost(text, text);
