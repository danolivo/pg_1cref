# pg_1cref

FK-like selectivity for clauses on 1C:Enterprise references in PostgreSQL.

1C stores references as `bytea` columns that are not declared as foreign keys, so the planner treats them like any other column. It does not know that a filled reference matches exactly one row of its target table, or that an empty reference (16 zero bytes) matches nothing there and every other empty value of the same group. pg_1cref recognises reference fields by the 1C naming scheme and estimates the clauses on them the way the core estimates a declared foreign key, with a separate model for empty and undefined values.

> **Status: skeleton, for test stands only.** The plumbing is in place: the detour, clause grouping, recognition, group statistics objects. The estimators are not implemented yet, so every group still gets the server's own estimate. The module rewrites machine code of the running server (see below). Do not load it into a production system.

## How it plugs in

The target server is a closed-source vendor build (Tantor SE 1C 18), so there is no core patch and no new hook. Following [pg_clsel_detour](https://github.com/danolivo/pg_clsel_detour), pg_1cref overwrites the first 14 bytes of `clauselist_selectivity_ext()` with a jump to its own function and keeps the original instructions in a trampoline:

- The prologue is checked byte for byte first. On a mismatch, on a W^X refusal, or on anything other than x86-64 Linux, nothing is patched and the server keeps its own estimates. `pg_1cref_status()` says which.
- The detour sees whole clause lists. It takes out the clauses on reference fields, groups them per field pair (reference, kind and type columns together), estimates each group, and passes everything else on to the original function.
- Loaded through `shared_preload_libraries`, the postmaster is patched once and every backend inherits it. There is no unpatch: `pg_1cref.enabled = off` makes the detour pass every list through unchanged.

Callers that estimate single clauses without a list (`approx_tuple_count()` for hash and merge join costing, OR-clause extraction) are not covered, as with the core's extended statistics.

## Reference fields

| Form | Columns | Group statistics |
| --- | --- | --- |
| single-kind | `<f>rref` | none: column statistics suffice |
| multi-kind | `<f>tref`, `<f>rref` | `tref \|\| empty?` |
| composite, single-kind | `<f>_type`, `<f>_rrref`, primitive columns | `_type \|\| empty?` |
| composite, multi-kind | `<f>_type`, `<f>_rtref`, `<f>_rrref`, primitive columns | `_type \|\| _rtref \|\| empty?` |

A target is a table with a unique `_idrref`. Its kind is `N` of its name `_<word><N>`.

For every field except the single-kind form, the module creates a single-expression statistics object whose expression is the field's group key (type, kind, and one byte for "empty / filled"). Its MCV list is the complete distribution of groups. No query contains the expression, so the core never applies the object; only pg_1cref reads it. Objects are created automatically for new permanent and temporary tables and new columns, as pg_refstats does for pair statistics, and are built by the next `ANALYZE`.

## Build

Build against the headers of the server you load the module into. Tantor's headers differ from vanilla PostgreSQL 18 in planner structures, and a module built against the wrong ones reads wrong offsets without any error.

```bash
make PG_CONFIG=/opt/tantor/db/18/bin/pg_config
make PG_CONFIG=/opt/tantor/db/18/bin/pg_config install
```

```
shared_preload_libraries = 'pg_1cref'
```

```sql
CREATE EXTENSION pg_1cref;
SELECT pg_1cref_status();       -- 'active'
SELECT pg_1cref_build_all();    -- objects for existing tables, then ANALYZE
```

The control file sets `module_pathname = 'pg_1cref'` without `$libdir`, so the module can also be installed outside the server's directories and found through `dynamic_library_path` and `extension_control_path`.

## Settings

| GUC | Default | Meaning |
| --- | --- | --- |
| `pg_1cref.enabled` | `on` | estimate reference clauses; off passes every list through unchanged |
| `pg_1cref.trace` | `off` | NOTICE for each clause group found while planning a query (once per query) |
| `pg_1cref.create_statistics` | `on` | create group statistics on new tables and columns |
| `pg_1cref.permanent_tables` | `on` | … on permanent tables |
| `pg_1cref.temp_tables` | `on` | … on temporary tables; no effect while Tantor's `enable_temp_memory_catalog` is on |
| `pg_1cref.debug_group_sel` | `-1` | if `>= 0`, every recognised group gets this selectivity (testing only) |

## Functions

| Function | Returns |
| --- | --- |
| `pg_1cref_status()` | state of the detour in this backend |
| `pg_1cref_fields(regclass)` | reference fields recognised in a table |
| `pg_1cref_build(regclass)` | number of group statistics objects created on a table |
| `pg_1cref_build_all()` | the same over all tables the caller owns |
| `pg_1cref_remove()` | number of objects dropped |
| view `pg_1cref_objects` | objects created on permanent tables |

## Tests

The tests need the library preloaded: start a throwaway cluster with `shared_preload_libraries = 'pg_1cref'` and run `make installcheck` against it.

## License

MIT
