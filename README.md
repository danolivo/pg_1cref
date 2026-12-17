# pg_1cref

FK-like selectivity for clauses on 1C:Enterprise references in PostgreSQL.

1C stores references as `bytea` columns that are not declared as foreign keys, so the planner treats them like any other column. It does not know that a filled reference matches exactly one row of its target table, or that an empty reference (16 zero bytes) matches nothing there and every other empty value of the same group. pg_1cref recognises reference fields by the 1C naming scheme and estimates the clauses on them the way the core estimates a declared foreign key, with a separate model for empty and undefined values.

> **Status: skeleton, for test stands only.** The plumbing is in place: recognition of reference fields and the detour of `clauselist_selectivity_ext()`. The function the detour jumps to (`estimate.c`) passes every clause list to the server's own function unchanged, so plans are those of the server alone; what a loaded module costs is the detour call. The module rewrites machine code of the running server (see below). Do not load it into a production system.

## How it plugs in

The target server is a closed-source vendor build (Tantor SE 1C 18), so there is no core patch and no new hook. Following [pg_clsel_detour](https://github.com/danolivo/pg_clsel_detour), pg_1cref overwrites the first 14 bytes of `clauselist_selectivity_ext()` with a jump to its own function and keeps the original instructions in a trampoline:

- The prologue is checked byte for byte first. On a mismatch, on a W^X refusal, or on anything other than x86-64 Linux, nothing is patched and the server keeps its own estimates. `pg_1cref_status()` says which.
- The detour sees whole clause lists. For now it passes each list on to the original function unchanged; the estimator of reference clauses will go there.
- Loaded through `shared_preload_libraries`, the postmaster is patched once and every backend inherits it. There is no unpatch: `pg_1cref.enabled = off` makes the detour pass every list through unchanged.

Callers that estimate single clauses without a list (`approx_tuple_count()` for hash and merge join costing, OR-clause extraction) are not covered, as with the core's extended statistics.

## Reference fields

| Form | Columns |
| --- | --- |
| single-kind | `<f>rref` |
| multi-kind | `<f>tref`, `<f>rref` (or `<f>_rtref`, `<f>_rrref`) |
| composite, single-kind | `<f>_type`, `<f>_rrref`, primitive columns |
| composite, multi-kind | `<f>_type`, `<f>_rtref`, `<f>_rrref`, primitive columns |

All of them are `bytea`. A target is a table with a unique `_idrref`; its kind is `N` of its name `_<word><N>`. The module creates no statistics objects.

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
```

The control file sets `module_pathname = 'pg_1cref'` without `$libdir`, so the module can also be installed outside the server's directories and found through `dynamic_library_path` and `extension_control_path`.

## Settings

| GUC | Default | Meaning |
| --- | --- | --- |
| `pg_1cref.enabled` | `on` | estimate reference clauses; off passes every list through unchanged (so far it is passed through either way) |

## Functions

| Function | Returns |
| --- | --- |
| `pg_1cref_status()` | state of the detour in this backend |
| `pg_1cref_fields(regclass)` | reference fields recognised in a table |

## Tests

The tests need the library preloaded: start a throwaway cluster with `shared_preload_libraries = 'pg_1cref'` and run `make installcheck` against it.

## License

MIT
