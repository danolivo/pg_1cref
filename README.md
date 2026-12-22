# pg_1cref

FK-like selectivity for clauses on 1C:Enterprise references in PostgreSQL.

1C stores references as `bytea` columns that are not declared as foreign keys, so the planner treats them like any other column. It does not know that a filled reference matches exactly one row of its target table, or that an empty reference (16 zero bytes) matches nothing there and every other empty value of the same group. pg_1cref recognises reference fields by the 1C naming scheme and estimates the clauses on them the way the core estimates a declared foreign key, with a separate model for empty and undefined values.

> **Status: prototype, for test stands only.** The module rewrites machine code of the running server (see below). Do not load it into a production system.

## What it estimates

A single-kind reference (`<f>rref` without a kind column) holds the id of one object of one table, or the empty value, which is the id of no object. The module does not look up which table: 1C compares such a reference without a type check only with the id of the table it refers to, or with another reference of the same type, and the module trusts that. Join clauses:

| Clause | Estimate |
| --- | --- |
| `A.f = T._idrref` | a foreign key, as the core estimates one, except that empty references match nothing: filled share of `A.f` / rows of `T` |
| `A.f = B.g` | empty matches empty; filled values matched as the core matches two columns, without the empty value |
| semi and anti joins | the same models, per row of the outer side |
| a parameterized scan | rows per value of the outer side: an id of the target finds the rows that refer to it (filled share / ids of the target); for two references an empty value finds the empties and a filled one a typical share (filled / n_distinct), as the server takes an unknown parameter |

A restriction of the column on the empty value (`ref <> empty`, `ref NOT IN (...)`, `ref = empty`) is taken into account: the server already counts it in the rows of the table, so the distribution is the one of the rows that pass.

Permanent and temporary tables are treated alike. `_idrref` is the key of a permanent table, except in the change-tracking tables of exchange plans (`_...ChngR<N>`), where it is a reference; a temporary table has no key. The empty share comes from the column's statistics (MCV list, or the first histogram bound); without statistics a clause is left to the server.

Left to the server: `reference = constant` and `IN` lists (the column's own statistics answer them), multi-kind and composite references, everything else. The estimate of a join clause is written into its `RestrictInfo` cache and the whole list goes to the server's function, which combines the clauses its own way.

The reference columns of a table are found by the column names and cached per backend; the entry of a table is dropped by its relcache invalidation, so DDL and dropped temporary tables are seen at once.

## How it plugs in

The target server is a closed-source vendor build (Tantor SE 1C 18), so there is no core patch and no new hook. Following [pg_clsel_detour](https://github.com/danolivo/pg_clsel_detour), pg_1cref overwrites the first 14 bytes of `clauselist_selectivity_ext()` with a jump to its own function and keeps the original instructions in a trampoline:

- The prologue is checked byte for byte first. On a mismatch, on a W^X refusal, or on anything other than x86-64 Linux, nothing is patched and the server keeps its own estimates. `pg_1cref_status()` says which.
- The detour sees whole clause lists: it estimates the reference clauses and passes the list on to the original function.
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
| `pg_1cref.enabled` | `on` | estimate reference clauses; off passes every list through unchanged |
| `pg_1cref.index_correlation` | `off` | where a btree index's correlation comes from: `off`, `skip_dense` (= `on`), `skip_constant`, `first_unfixed` (see below) |
| `pg_1cref.parallel_io_concurrency` | `0` | how many concurrent reads the storage serves; above 1, parallel index and bitmap heap scans divide their disk cost among up to this many workers (see below) |
| `pg_1cref.serial_random_page_factor` | `1` | cost serial index scans, parameterized probes among them, with `random_page_cost` this many times higher; parallel and bitmap scans keep the user's value (see Parallel I/O below) |
| `pg_1cref.parallel_io_max_selectivity` | `0.5` | parallel I/O recosts only scans whose index clauses select less than this fraction of the table |

## Index correlation (`indexcorr.c`)

Separate from the reference estimator and off by default; a test variant for working out the cost model.  `btcostestimate()` takes an index's ordering correlation from its first key column (times 0.75 for a multi-column index).  Every 1C index starts with the data separator, a one-valued column whose correlation is 1 — an ANALYZE artifact, since ties are broken by tuple position — so every index gets the heap discount of a well-ordered one whatever the real order of the data.

The module wraps `IndexOptInfo->amcostestimate` of btree indexes from `get_relation_info_hook` and changes only the correlation output.  Rules:

| Rule | Correlation taken from |
| --- | --- |
| `skip_dense` (`on`) | the first key column that is neither one-valued nor fixed by an equality on a dense subset (selectivity × tuples per page ≥ 1), × 0.75 if more key columns follow.  A dense fixed subset is visited in the order of the next column; a sparse one is packed (or not) as its own column says. |
| `skip_constant` | the first key column that is not one-valued, × 0.75 if more follow: the server's rule without the artifact.  An upper bound on ref-led indexes. |
| `first_unfixed` | the first key column not fixed by an equality.  Comparison only: underestimates heap pages for a fixed prefix scattered over the table. |

When nothing is skipped, or everything, the server's value stays.  Known limits: correlation stands in for clustering, as in the server; none of the rules models how many heap blocks hold the small group fetched by a parameterized probe (a per-prefix clustering factor would), and `min_IO_cost` still assumes the fixed subset fills its own pages.  With `client_min_messages = debug2` each override is traced.

## Parallel I/O (`parallelio.c`)

Separate from the rest and off by default; a test variant for the cost model.  `cost_index()` and `cost_bitmap_heap_scan()` divide only the CPU part of a partial path among the workers; each worker still pays the whole disk part.  A parameterized index scan on the inner side of a Nested Loop over a parallel outer is charged per outer row of one participant, so its disk cost is divided among the workers implicitly.  The planner therefore prefers many index probes under a parallel Nested Loop to a Parallel Index Scan under a Hash Join, although both read in parallel.

With `pg_1cref.parallel_io_concurrency = k`, `set_rel_pathlist_hook` costs the partial index and bitmap heap paths of a permanent base relation again, if their index clauses select less than `pg_1cref.parallel_io_max_selectivity` of the table, with `random_page_cost` and `seq_page_cost` divided by `min(parallel divisor, k)`, then sorts and prunes the partial path list again.  Parallel sequential scans keep their cost: they read ahead already in a single process.  So do temporary tables, whose pages are in local buffers with no disk reads to overlap, and dense scans: the model counts each heap page once, though in an index scan every tuple pins its buffer again, and with the disk part divided full index scans replaced parallel sequential scans that ran many times faster.  Selectivity rather than the presence of index clauses decides, because in 1C every index starts with a data-area separator whose equality clause is always true.

`pg_1cref.serial_random_page_factor = m` attacks the same imbalance from the other side.  Measured on a 1C workload, the model is balanced for cached data, but on cold data a serial index scan takes about 1.5 times more time per cost unit than a sequential scan, and a parameterized nested-loop probe about 3 times more: each probe waits for one random read alone.  With m > 1, `set_rel_pathlist_hook` costs the serial index paths of a base relation again with `random_page_cost` raised m times (a parameterized path with its loop count, computed without the server's semijoin adjustment), re-sorts the path list and offers the sequential scan again in case an index path pruned it while cheaper.  Partial paths and bitmap heap paths keep their cost.  Raising the page cost for the whole of planning would not do: a partial index path priced up when it is built can be pruned by a parallel sequential scan before anything gives it its price back.

Known limits: a tablespace with its own page costs is costed as before; a partial index path pruned when it was added, by the old costs and without useful pathkeys, does not come back; in a parallel bitmap heap scan only the heap part is divided, since the leader alone builds the bitmap.  With `client_min_messages = debug2` each re-costed path is traced.

## Functions

| Function | Returns |
| --- | --- |
| `pg_1cref_status()` | state of the detour in this backend |
| `pg_1cref_fields(regclass)` | reference fields recognised in a table, all forms |
| `pg_1cref_refs(regclass)` | columns the estimator uses: single-kind references and the key |

## Tests

The tests need the library preloaded: start a throwaway cluster with `shared_preload_libraries = 'pg_1cref'` and run `make installcheck` against it.

## License

MIT
