--
-- Join clauses on strict references: estimates with the module and without,
-- against the actual row counts.
-- dbschema is read once per backend, at the first question about a
-- permanent table: it is created first.
--
CREATE TABLE dbschema (serializeddata bytea NOT NULL);
INSERT INTO dbschema SELECT convert_to($$
{0,
{4,
{"Reference50","N",50,"",
{1,
{"ID",0,
{1,
{"R",0,0,"Reference50",2}
},"",0}
},
{0},
{0},1,"R",
{0},
{0},"",0,0},
{"Reference60","N",60,"",
{1,
{"ID",0,
{1,
{"R",0,0,"Reference60",2}
},"",0}
},
{0},
{0},1,"R",
{0},
{0},"",0,0},
{"AccumRg51","N",51,"",
{2,
{"Fld52",0,
{1,
{"R",0,0,"Reference50",3}
},"",0},
{"Fld53",0,
{1,
{"R",0,0,"Reference60",3}
},"",0}
},
{0},
{0},1,"S",
{0},
{0},"",0,0},
{"InfoRg54","N",54,"",
{1,
{"Fld55",0,
{1,
{"R",0,0,"Reference50",3}
},"",0}
},
{0},
{0},1,"S",
{0},
{0},"",0,0}
}
}$$, 'UTF8');

-- targets: 1000 objects of kind 50, 300 of kind 60
CREATE TABLE _reference50 (_idrref bytea, _fld2488 numeric);
INSERT INTO _reference50 SELECT ref(i), 0 FROM generate_series(1, 1000) i;
CREATE UNIQUE INDEX ON _reference50 (_fld2488, _idrref);	-- as 1C builds it
CREATE TABLE _reference60 (_idrref bytea PRIMARY KEY);
INSERT INTO _reference60 SELECT ref(5000 + i) FROM generate_series(0, 299) i;
-- a register: half of _fld52 empty, a quarter of _fld53 empty
CREATE TABLE _accumrg51 (_fld52rref bytea, _fld53rref bytea, _n int);
INSERT INTO _accumrg51
SELECT CASE WHEN i % 2 = 0 THEN ref(0) ELSE ref(1 + i % 1000) END,
	   CASE WHEN i % 4 = 0 THEN ref(0) ELSE ref(5000 + i % 300) END, i
FROM generate_series(1, 20000) i;
CREATE INDEX ON _accumrg51 (_fld52rref);
-- another table referring to kind 50: a fifth empty
CREATE TABLE _inforg54 (_fld55rref bytea, _n int);
INSERT INTO _inforg54
SELECT CASE WHEN i % 5 = 0 THEN ref(0) ELSE ref(1 + i % 400) END, i
FROM generate_series(1, 3000) i;
VACUUM ANALYZE _reference50, _reference60, _accumrg51, _inforg54;

SELECT relname, attname, target FROM pg_class c, pg_1cref_strict_refs(c.oid)
WHERE relname IN ('_accumrg51', '_inforg54') ORDER BY 1, 2;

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
 (4, 'reference = reference, different targets',
	$$SELECT 1 FROM _accumrg51 a JOIN _inforg54 b ON a._fld53rref = b._fld55rref$$),
 (5, 'semi: targets referred to',
	$$SELECT 1 FROM _reference50 t WHERE EXISTS (SELECT 1 FROM _accumrg51 a WHERE a._fld52rref = t._idrref)$$),
 (6, 'anti: targets not referred to',
	$$SELECT 1 FROM _reference50 t WHERE NOT EXISTS (SELECT 1 FROM _accumrg51 a WHERE a._fld52rref = t._idrref)$$),
 (7, 'semi: references with a target',
	$$SELECT 1 FROM _accumrg51 a WHERE EXISTS (SELECT 1 FROM _reference50 t WHERE t._idrref = a._fld52rref)$$),
 (8, 'anti: references without a target',
	$$SELECT 1 FROM _accumrg51 a WHERE NOT EXISTS (SELECT 1 FROM _reference50 t WHERE t._idrref = a._fld52rref)$$),
 (9, 'semi: reference = reference, same target',
	$$SELECT 1 FROM _inforg54 b WHERE EXISTS (SELECT 1 FROM _accumrg51 a WHERE a._fld52rref = b._fld55rref)$$);

SET pg_1cref.enabled = off;
CREATE TEMP TABLE est_off AS SELECT id, est(sql) AS est FROM q;
RESET pg_1cref.enabled;
SELECT q.id, q.descr, o.est AS server, est(q.sql) AS pg_1cref, act(q.sql) AS actual
FROM q JOIN est_off o USING (id) ORDER BY id;

-- Parameterized scan of the register by the target id: rows per probe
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
	   (SELECT count(*) FROM _accumrg51 WHERE _fld52rref = ref(2)) AS actual_per_value;
RESET enable_hashjoin;
RESET enable_mergejoin;
RESET enable_material;
RESET enable_seqscan;

DROP TABLE q, est_off;
DROP FUNCTION est(text, text), act(text);
DROP TABLE _accumrg51, _inforg54, _reference50, _reference60, dbschema;
