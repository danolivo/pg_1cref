--
-- The detour is installed and passes every clause list through: estimates
-- with the module on are those of the server alone.
--
SELECT pg_1cref_status();

CREATE TABLE _document31 (_idrref bytea PRIMARY KEY, _number int);
INSERT INTO _document31 SELECT ref(i), i FROM generate_series(1, 100) i;
CREATE TABLE _accumrg30 (_recordertref bytea, _recorderrref bytea,
	_fld31rref bytea, _fld32_type bytea, _fld32_rtref bytea, _fld32_rrref bytea);
INSERT INTO _accumrg30
SELECT code(31), CASE WHEN i % 4 = 0 THEN ref(0) ELSE ref(1 + i % 100) END,
	   ref(i % 7),
	   CASE WHEN i % 3 = 0 THEN '\x01'::bytea ELSE '\x08'::bytea END,
	   CASE WHEN i % 3 = 0 THEN code(0) ELSE code(31) END,
	   CASE WHEN i % 3 = 0 THEN ref(0) ELSE ref(1 + i % 100) END
FROM generate_series(1, 5000) i;
VACUUM ANALYZE _document31, _accumrg30;

CREATE FUNCTION rows_of(q text) RETURNS float8 LANGUAGE plpgsql AS $$
DECLARE p json;
BEGIN
	EXECUTE 'EXPLAIN (FORMAT JSON) ' || q INTO p;
	RETURN (p->0->'Plan'->>'Plan Rows')::float8;
END $$;

CREATE TABLE q (id int, sql text);
INSERT INTO q VALUES
 (1, $$SELECT 1 FROM _accumrg30 r JOIN _document31 d ON d._idrref = r._recorderrref
	   WHERE r._recordertref = '\x0000001f'$$),
 (2, $$SELECT 1 FROM _accumrg30 r WHERE r._recorderrref = '\x00000000000000000000000000000000'$$),
 (3, $$SELECT 1 FROM _accumrg30 a JOIN _accumrg30 b ON a._fld32_type = b._fld32_type
	   AND a._fld32_rtref = b._fld32_rtref AND a._fld32_rrref = b._fld32_rrref$$),
 (4, $$SELECT 1 FROM _document31 d
	   WHERE NOT EXISTS (SELECT 1 FROM _accumrg30 r WHERE r._recorderrref = d._idrref)$$),
 (5, $$SELECT 1 FROM _accumrg30 r WHERE r._fld32_type = '\x08' AND r._fld32_rtref = '\x0000001f'$$);

SET pg_1cref.enabled = off;
CREATE TEMP TABLE est_off AS SELECT id, rows_of(sql) AS est FROM q;
RESET pg_1cref.enabled;
SELECT q.id, rows_of(q.sql) = o.est AS same_estimate
FROM q JOIN est_off o USING (id) ORDER BY id;

DROP TABLE q, est_off;
DROP FUNCTION rows_of(text);
DROP TABLE _accumrg30, _document31;
