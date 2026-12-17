--
-- Strict references from 1C's description of the database (dbschema).
-- The description is read once per backend, at the first question about a
-- permanent table: dbschema must exist before that, so this test creates
-- it first.
--
CREATE TABLE dbschema (serializeddata bytea NOT NULL);
INSERT INTO dbschema SELECT '\xefbbbf'::bytea || convert_to($$
{0,
{3,
{"AccumRg20","N",20,"",
{7,
{"Period",0,
{1,
{"T",0,0,"",0}
},"",0},
{"Recorder",0,
{1,
{"R",0,0,"",4}
},"",0},
{"Fld21",0,
{1,
{"R",0,0,"Reference30",3}
},"",0},
{"Fld22",0,
{2,
{"E",0,0,"",0},
{"R",0,0,"",4}
},"",0},
{"Fld23",0,
{1,
{"R",0,0,"Reference31",3}
},"",0},
{"Fld24",0,
{1,
{"R",0,0,"Reference99",3}
},"",0},
{"Fld25",0,
{1,
{"N",15,2,"",0,1}
},"",0}
},
{0},
{1,
{"ByDims",0,
{2,"Period","Fld21"},0,0,0,
{0},0,0}
},1,"S",
{0},
{0},"",0,0},
{"Reference30","N",30,"",
{4,
{"ID",0,
{1,
{"R",0,0,"Reference30",2}
},"",0},
{"ParentID",0,
{1,
{"R",0,0,"Reference30",3}
},"",0},
{"Description",0,
{1,
{"S",2147483748,0,"",0}
},"",0},
{"Fld33",0,
{1,
{"R",0,0,"Document50",3}
},"",0}
},
{1,
{"VT34","I",0,"Reference30",
{2,
{"LineNo35",0,
{1,
{"N",5,0,"",0}
},"",0},
{"Fld36",0,
{1,
{"R",0,0,"Reference31",3}
},"",0}
},
{0},
{0},1,"S",
{0},
{0},"",0,0}
},
{0},1,"R",
{0},
{0},"",0,0},
{"InfoRg60","N",60,"",
{1,
{"Fld61",0,
{1,
{"R",0,0,"Reference30",3}
},"",0}
},
{0},
{0},1,"S",
{0},
{0},"",0,0}
}
}$$, 'UTF8');

CREATE TABLE _accumrg20 (_period timestamp, _recordertref bytea, _recorderrref bytea,
	_fld21rref bytea, _fld22_type bytea, _fld22_rtref bytea, _fld22_rrref bytea,
	_fld23rref bytea, _fld24rref bytea, _fld25 numeric);
CREATE TABLE _reference30 (_idrref bytea PRIMARY KEY, _parentidrref bytea,
	_description text, _fld33rref bytea);
CREATE TABLE _reference30_vt34 (_reference30_idrref bytea, _lineno35 int, _fld36rref bytea);
CREATE TABLE _reference31 (_idrref bytea PRIMARY KEY);
CREATE TABLE _reference31x1 (_idrref bytea PRIMARY KEY);	-- the data moved here
CREATE TABLE _document50 (_idrref bytea PRIMARY KEY);
CREATE TABLE _inforg60x1 (_fld61rref bytea);

-- Single-kind references only; the target without a table (Reference99) is
-- skipped, Reference31 resolves to its "x1" table
SELECT * FROM pg_1cref_strict_refs('_accumrg20') ORDER BY attnum;
-- A reference to the table itself; the own id is not a reference
SELECT * FROM pg_1cref_strict_refs('_reference30') ORDER BY attnum;
-- A tabular section refers to its owner
SELECT * FROM pg_1cref_strict_refs('_reference30_vt34') ORDER BY attnum;
-- A table moved to "x1" is found under its old name
SELECT * FROM pg_1cref_strict_refs('_inforg60x1') ORDER BY attnum;
-- Not described: nothing
SELECT count(*) FROM pg_1cref_strict_refs('_reference31x1');
CREATE TEMP TABLE tt1 (_q_000_f_000rref bytea);
SELECT count(*) FROM pg_1cref_strict_refs('tt1');

DROP TABLE _accumrg20, _reference30, _reference30_vt34, _reference31, _reference31x1,
	_document50, _inforg60x1, dbschema;
DROP TABLE tt1;
