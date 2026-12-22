--
-- pg_1cref.parallel_io_concurrency: divide the disk cost of parallel index
-- and bitmap heap scans by min(parallel divisor, k).
--
SHOW pg_1cref.parallel_io_concurrency;
SHOW pg_1cref.parallel_io_max_selectivity;

-- about 9 rows per page; a range of 2000 keys selects 5% of the table, 29000 keys 72%.
-- sep is always 0, like the 1C data-area separator that leads every index.
CREATE TABLE pio (sep int, k int, x int, pad text);
INSERT INTO pio SELECT 0, (i * 7919) % 40000, i, repeat('x', 800)
FROM generate_series(0, 39999) i;
CREATE INDEX pio_k ON pio (k);
CREATE TABLE pio_outer (k int);
INSERT INTO pio_outer SELECT i * 400 FROM generate_series(0, 99) i;
VACUUM ANALYZE pio, pio_outer;

-- total cost of the first plan node of a type, parallel-aware or not
CREATE FUNCTION pio_cost(q text, ntype text, paware bool) RETURNS numeric LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
	EXECUTE 'EXPLAIN (FORMAT JSON) ' || q INTO p;
	RETURN (jsonb_path_query_first(p,
		'$.** ? (@."Node Type" == $t && @."Parallel Aware" == $a)."Total Cost"',
		jsonb_build_object('t', ntype, 'a', paware)))::numeric;
END $$;
-- that cost with the setting at k, minus the cost with it off
CREATE FUNCTION pio_delta(q text, ntype text, paware bool, k int DEFAULT 4)
RETURNS numeric LANGUAGE plpgsql AS $$
DECLARE c_off numeric; c_on numeric;
BEGIN
	PERFORM set_config('pg_1cref.parallel_io_concurrency', '0', true);
	c_off := pio_cost(q, ntype, paware);
	PERFORM set_config('pg_1cref.parallel_io_concurrency', k::text, true);
	c_on := pio_cost(q, ntype, paware);
	RETURN c_on - c_off;
END $$;

SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
SET min_parallel_index_scan_size = 0;
SET max_parallel_workers_per_gather = 4;
SET parallel_leader_participation = off;
-- dear CPU, so that parallel plans win with the setting off as well
SET cpu_tuple_cost = 0.5;

-- parallel index scan: cheaper
SET enable_seqscan = off;
SET enable_bitmapscan = off;
SELECT pio_delta($$SELECT pad FROM pio WHERE k BETWEEN 1000 AND 3000$$, 'Index Scan', true) < 0 AS pindex_cheaper;
-- dense range (selectivity >= parallel_io_max_selectivity): unchanged
SELECT pio_delta($$SELECT pad FROM pio WHERE k BETWEEN 1000 AND 30000$$, 'Index Scan', true) = 0 AS pdense_same;
-- ... unless the threshold is raised
SET pg_1cref.parallel_io_max_selectivity = 1.0;
SELECT pio_delta($$SELECT pad FROM pio WHERE k BETWEEN 1000 AND 30000$$, 'Index Scan', true) < 0 AS pdense_cheaper_at_1;
RESET pg_1cref.parallel_io_max_selectivity;
-- full index scan (no index clauses, read for its order): unchanged
SET enable_sort = off;
SET enable_hashagg = off;
SELECT pio_delta($$SELECT k, max(pad) FROM pio GROUP BY k$$, 'Index Scan', true) = 0 AS pfull_same;
-- the only index clause is always true: unchanged
DROP INDEX pio_k;
CREATE INDEX pio_sk ON pio (sep, k);
SELECT pio_delta($$SELECT k, max(pad) FROM pio WHERE sep = 0 GROUP BY k$$, 'Index Scan', true) = 0 AS psep_same;
DROP INDEX pio_sk;
CREATE INDEX pio_k ON pio (k);
RESET enable_sort;
RESET enable_hashagg;
-- k = 1: unchanged
SELECT pio_delta($$SELECT pad FROM pio WHERE k BETWEEN 1000 AND 3000$$, 'Index Scan', true, 1) = 0 AS k1_same;
-- parallel bitmap heap scan: cheaper
SET enable_indexscan = off;
SET enable_bitmapscan = on;
SELECT pio_delta($$SELECT pad FROM pio WHERE k BETWEEN 1000 AND 3000$$, 'Bitmap Heap Scan', true) < 0 AS pbitmap_cheaper;
-- parallel seq scan: unchanged
SET enable_bitmapscan = off;
SET enable_seqscan = on;
SELECT pio_delta($$SELECT pad FROM pio WHERE k BETWEEN 1000 AND 3000$$, 'Seq Scan', true) = 0 AS pseq_same;
RESET enable_indexscan;
RESET enable_bitmapscan;
-- serial index scan: unchanged
SET max_parallel_workers_per_gather = 0;
SET enable_seqscan = off;
SET enable_bitmapscan = off;
SELECT pio_delta($$SELECT pad FROM pio WHERE k BETWEEN 1000 AND 3000$$, 'Index Scan', false) = 0 AS serial_same;
-- inner side of a nested loop over a parallel outer: unchanged
SET max_parallel_workers_per_gather = 4;
SET enable_seqscan = on;
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SET enable_material = off;
SET enable_memoize = off;
SELECT pio_delta($$SELECT p.pad FROM pio_outer o JOIN pio p ON p.k = o.k$$, 'Index Scan', false) = 0 AS nl_inner_same;
RESET ALL;

--
-- pg_1cref.serial_random_page_factor: serial index paths dearer, parallel
-- ones and sequential scans as before.
--
SHOW pg_1cref.serial_random_page_factor;
CREATE FUNCTION pio_fdelta(q text, ntype text, paware bool, f float8 DEFAULT 3)
RETURNS numeric LANGUAGE plpgsql AS $$
DECLARE c_off numeric; c_on numeric;
BEGIN
	PERFORM set_config('pg_1cref.serial_random_page_factor', '1', true);
	c_off := pio_cost(q, ntype, paware);
	PERFORM set_config('pg_1cref.serial_random_page_factor', f::text, true);
	c_on := pio_cost(q, ntype, paware);
	RETURN c_on - c_off;
END $$;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
SET min_parallel_index_scan_size = 0;
SET parallel_leader_participation = off;
SET cpu_tuple_cost = 0.5;
SET enable_bitmapscan = off;
-- serial index scan: dearer
SET max_parallel_workers_per_gather = 0;
SET enable_seqscan = off;
SELECT pio_fdelta($$SELECT pad FROM pio WHERE k BETWEEN 1000 AND 3000$$, 'Index Scan', false) > 0 AS sf_serial_dearer;
-- a sequential scan the index path pruned while cheaper comes back
SET enable_seqscan = on;
SET pg_1cref.serial_random_page_factor = 1;
SELECT pio_cost($$SELECT pad FROM pio WHERE k BETWEEN 1000 AND 3000$$, 'Seq Scan', false) IS NULL AS sf_index_at_1;
SET pg_1cref.serial_random_page_factor = 50;
SELECT pio_cost($$SELECT pad FROM pio WHERE k BETWEEN 1000 AND 3000$$, 'Seq Scan', false) IS NOT NULL AS sf_seqscan_back;
RESET pg_1cref.serial_random_page_factor;
SET enable_seqscan = off;
-- parallel index scan: as before
SET max_parallel_workers_per_gather = 4;
SELECT pio_fdelta($$SELECT pad FROM pio WHERE k BETWEEN 1000 AND 3000$$, 'Index Scan', true) = 0 AS sf_parallel_same;
-- parallel sequential scan: as before
SET enable_seqscan = on;
SET enable_indexscan = off;
SELECT pio_fdelta($$SELECT pad FROM pio WHERE k BETWEEN 1000 AND 3000$$, 'Seq Scan', true) = 0 AS sf_pseq_same;
RESET enable_indexscan;
-- parameterized probe of a nested loop: dearer
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SET enable_material = off;
SET enable_memoize = off;
SELECT pio_fdelta($$SELECT p.pad FROM pio_outer o JOIN pio p ON p.k = o.k$$, 'Index Scan', false) > 0 AS sf_nl_inner_dearer;
-- random_page_cost is back after planning
SET pg_1cref.serial_random_page_factor = 3;
SELECT count(*) FROM pio WHERE k = 1;
SHOW random_page_cost;
RESET ALL;

DROP TABLE pio, pio_outer;
DROP FUNCTION pio_delta(text, text, bool, int), pio_fdelta(text, text, bool, float8), pio_cost(text, text, bool);
