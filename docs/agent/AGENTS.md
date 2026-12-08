# AGENTS.md - maintaining feature/tres-billing-external-alloc

Audience: an AI agent or developer maintaining THIS branch
(`feature/tres-billing-external-alloc`, worktree
`/home/joe/Downloads/slurm-branches/route1-alloc`). Every fact below traces to
the tree at HEAD; commit SHAs are given so you can re-verify.

## What this branch is

Two commits on top of SLURM master:

| SHA | Subject | What it touches |
|---|---|---|
| `5e9803415d` | `Billing - Add TRESBillingWeightsByFeature option` | C sources + man page + unit test (already on master; do not re-port) |
| `91b69d60d8` | `Tools - Add external TRES cost allocation route by node features` | ONLY `tools/tres_billing_alloc/` (5 files, +1106 lines) |

The branch's own contribution is the **external route**: a stdlib-only python3
CLI computing weighted per-job TRES costs outside slurmctld from slurmdbd
exports, so stock SLURM needs zero patches. Purity is a hard invariant:
`git diff --name-only master...HEAD -- src slurm doc` must stay EMPTY for the
branch's own commit (`/tmp/ulw-3routes.BLvct8/qa/route1-purity.txt` records
this was verified).

## Architecture map

All paths relative to the repo root.

### `tools/tres_billing_alloc/tres_alloc.py` (the CLI, stdlib only)

Module-level constants:

- `JOB_COLUMNS = ("id_job", "account", "nodelist", "tres_usage", "time_start",
  "time_end", "partition")` - enforced TSV header for job_table; names mirror
  real slurmdbd columns from `job_table_fields` in
  `src/plugins/accounting_storage/mysql/accounting_storage_mysql.c`.
- `NODE_COLUMNS = ("node_name", "features")` - enforced header for
  node_table.tsv.

Functions, in dependency order:

- `_tres_key(name)` - normalize a TRES name: lowercase, strip `gres/` or
  `gres:` prefix. This is why usage `gpu=2` matches weight `GRES/gpu=10.0`.
- `parse_tres_string(tres_str)` - `"cpu=8,mem=16G,gpu=2"` -> `{"cpu": 8.0, ...}`;
  malformed entries are warned and skipped, never fatal.
- `class Weights` - parses one `<TRES Type>=<Numeric Weight>[,...]` string;
  raises `ValueError` on missing `=`, empty type, non-numeric value, or empty
  weight map.
- `class Rule` - one parsed rule: `kind` (`"features"` | `"node"`), `key`
  (feature token list or glob), `weights`, `order` (configured position).
- `parse_weights_conf(path)` - parses the weights file. Line kinds:
  `node:<glob>:<weights>`, `default:<weights>`, and
  `TRESBillingWeightsByFeature`-style `<features>:<weights>[;...]` entries;
  `#` comments. Invalid entries warn to stderr and are skipped. Final
  `rules.sort()` encodes precedence: node rules first, then feature rules by
  descending feature count, ties by configured `order` (stable sort) - this
  mirrors `_billing_feat_weights_update()` in `src/common/node_conf.c`.
- `node_features_tokens()` / `_features_match()` - node features must contain
  ALL entry features; case-insensitive exact comma tokens; NO `a|b`
  expansion (same as the core feature).
- `resolve_weights(node_name, features_str, rules, default_weights)` - returns
  `(weights, rule_description)`; `None` when nothing matches (caller marks
  `UNWEIGHTED`, cost 0).
- `parse_nodelist(nodelist)` - SLURM hostlist expansion (`n[01-03]` with
  zero-width padding preserved via `zfill`); unparsable range warned and taken
  literally.
- `load_sqlite(path)` / `load_tsv(dirpath)` - the two input modes; both
  produce `(jobs, node_map)`. TSV headers are checked exactly (`fail()` on
  mismatch).
- `parse_cpus()`, `weighted_cost()` - `weighted_cost` sums `amount * weight`
  over TRES types present in BOTH maps; unpriced types contribute 0.
- `bill_job(job, node_map, rules, default_weights)` - the billing core:
  splits the usage string EVENLY over the job's nodes (`v / host_cnt`), prices
  each node's share with that node's matched weights, sums per-node costs.
  Unknown nodes are warned about and injected into `node_map` with empty
  features. NOTE: the module docstring says the share formula is
  `CPUs_total * node_cpus / sum(node_cpus)` but the code splits evenly - known
  docstring overstatement (identical for homogeneous `-N` jobs); see
  follow-ups.
- `fmt_num()` (`%g`), `print_report()` - the three text tables (per-job,
  per-node, per-account) plus `TOTAL:` line.
- `parse_time()`, `main()` - argparse. `--sqlite`/`--tsv` mutually exclusive,
  one required; `--weights` required; `--start`/`--end` epoch filters
  (`time_start >= EPOCH`, `time_end <= EPOCH`); `--account` exact match;
  `--json` appends a JSON document after the tables (parses as "first `{` at
  line start" - keep that property if you touch output ordering).

### `tools/tres_billing_alloc/weights.conf.example`

Example config with the rule syntax documented in comments; content quoted
verbatim in `docs/user/tres-billing-alloc.html`.

### `tools/tres_billing_alloc/export.sql`

Comment-only SQL/shell documentation: the pure-SQL allocation-based SELECT
over `job_table` (`j.tres_alloc AS tres_usage`), the sacct
`TRESUsageInTot` usage-based route, and the `scontrol -o show nodes` node
features export. Documents WHY there is no SQL route for node features: this
SLURM version has no slurmdbd node table (grep for a node `*_fields` finds
nothing; the only `features` column is `cluster_table` for federation).

### `tools/tres_billing_alloc/tests/run_tests.py`

Self-contained test (see "Run the tests" below). Seeds 3 nodes (`cpu1` no
features; `gpu1` = `gpu`; `gpularge1` = `gpu,large`) and 4 jobs; asserts
hand-computed costs.

### `docs/` (added by the docs commit on this branch)

- `docs/user/tres-billing-alloc.html` - operator guide (self-contained,
  themed, inline SVG diagrams).
- `docs/agent/AGENTS.md` - this file.

### Sibling C code (on master, NOT this branch's to change)

Commit `5e9803415d` added, in `src/common/node_conf.c`:
`_billing_feat_weights_free()`, `_billing_feat_weights_update(bool locked)`,
`_billing_feat_weights_match()`, `node_get_billing_weights(node_record_t *,
bool locked)`; plus the `TRESBillingWeightsByFeature` option plumbing in
`read_config.c`, `slurm_protocol_*`, `job_mgr.c`, and the unit test
`testsuite/slurm_unit/common/tres-billing-test.c`. The python tool's rule
engine deliberately mirrors these; keep semantics in sync when porting (see
below).

## Build and run the tests

### The tool itself needs NO build

`tres_alloc.py` is stdlib-only python3. Run the suite directly on the host:

```sh
cd /home/joe/Downloads/slurm-branches/route1-alloc
python3 tools/tres_billing_alloc/tests/run_tests.py
```

Expected tail (verified at HEAD `91b69d60d8`): 22 `[PASS]` checks, job costs
4 / 24 / 33 / 2, `TOTAL: 63`, `--tsv` parity at `TOTAL: 63`, `--end 3500`
window at `TOTAL: 28`, then `ALL TESTS PASSED`, exit 0. The script cleans up
its temp sqlite/tsv artifacts in a `finally`.

### Full-tree Docker build (needed only if you touch C sources)

```sh
/home/joe/Downloads/slurm-branches/build-in-docker.sh /home/joe/Downloads/slurm-branches/route1-alloc
```

Optionally append extra test commands after the unit suite:
`build-in-docker.sh <worktree> "make -C testsuite/slurm_unit/common check"`.
Requires image `slurm-build:latest` (libtool 2.5.4 in `/usr/local` + git);
runs as uid 1000 so bind-mount artifacts stay user-owned.

Known traps on this host (encoded in the script's header comment - do not
"fix" them):

1. **libtoolize deletes auxdir scripts.** The container runs
   `libtoolize --copy --force`, which DELETES tracked `auxdir/` scripts; the
   script runs `git checkout -- auxdir/` right after. If you run libtoolize by
   hand outside the script, restore `auxdir/` immediately or your tree goes
   dirty.
2. **Worktrees need the parent `.git` for git steps.** A linked worktree's
   `.git` is a gitfile pointing at
   `/home/joe/Downloads/slurm/.git/worktrees/...`; inside Docker the mount is
   only the worktree, so any git command in the container (the `git checkout
   -- auxdir/` above) fails unless the parent repo's `.git` is also visible.
   Bind-mount or restore that path before running git steps in the container.
3. This branch touches no C code, so for docs/tool changes the Docker build is
   unnecessary - run the python suite on the host instead.

## Where to port changes on an upstream rebase

- **This branch's commit is self-contained**: `91b69d60d8` adds only
  `tools/tres_billing_alloc/**` and (docs commit) `docs/**`. Rebase conflicts
  with upstream are essentially impossible unless upstream creates the same
  paths. Rebase is `git rebase master` in the worktree; re-run the python
  suite after.
- **If upstream changes `5e9803415d`'s C code** (the
  `_billing_feat_weights_*` functions or `node_get_billing_weights()` in
  `src/common/node_conf.c`), re-check the python mirror in
  `tres_alloc.py` against it: matching rule (ALL features, case-insensitive
  exact tokens, no `a|b` expansion), most-features-wins ordering, configured
  -order tie break, invalid-entry skip. The python side has no unit test
  against the C unit test; parity is by construction and review.
- **If upstream adds a slurmdbd node table** (features persisted per node),
  `export.sql`'s simplification note and `docs/user/tres-billing-alloc.html`
  section "Input data formats" become stale - update both, and the module
  docstring's "no slurmdbd node table" note.
- Never let this branch's commits touch `src/`, `slurm/`, or `doc/` - the
  purity check above is the gate.

## Invariants that must not break

1. **Purity**: branch commit touches only `tools/tres_billing_alloc/**` and
   `docs/**`. Verify: `git diff --name-only master...HEAD -- src slurm doc`
   empty.
2. **Stdlib-only**: `tres_alloc.py` imports only `argparse, fnmatch, os, re,
   sqlite3, sys, json` (json is imported lazily under `--json`). No pip
   dependencies, ever.
3. **Precedence order**: `node:` glob overrides -> feature rules (most
   features first, ties by configured order) -> `default:` -> UNWEIGHTED
   (cost 0). Encoded in `parse_weights_conf`'s sort key and
   `resolve_weights()`.
4. **TSV headers are exact**: `JOB_COLUMNS` / `NODE_COLUMNS` order and
   spelling; `export.sql`'s documented headers must match them (they do).
5. **Even usage split**: usage is divided by `host_cnt` for every TRES type;
   the tests pin the resulting numbers (job 3 = 33.0 from shares of
   `cpu=4,gpu=2` per node). Changing the split changes the asserted totals.
6. **Warn-and-skip for bad rules, fail for bad inputs**: invalid weights
   entries warn to stderr and are skipped (exit stays 0); missing files, bad
   TSV headers, bad `--start`/`--end` integers, unreadable sqlite are fatal
   (exit 1 via `fail()`).
7. **`--json` stays last and parseable**: JSON document appended after text
   tables, starting at a line-initial `{` (the test's `parse_json()` relies
   on it).
8. **Test totals**: hand-computed expectations in `run_tests.py`
   (`hand_computed()`) are the contract: jobs 4/24/33/2, accounts 4/24/35,
   TOTAL 63, window-filtered 28.

## Known follow-ups (not blocking)

- `tres_alloc.py` module docstring describes the per-node share as
  `CPUs_total * node_cpus / sum(node_cpus)` but `bill_job()` splits evenly
  (`v / host_cnt`). Numerically identical for homogeneous multi-node jobs;
  the docstring overstates generality. Fix the docstring or implement
  per-node CPU weighting - decided against in QA v1 as out of scope.
- Per-node usage shares are not modeled (slurmdbd lacks per-step, per-node
  usage); a GPU job holding 2 nodes over-attributes GPU share to the idle
  node. Documented in README + HTML; would need `step_table.nodelist` +
  usage strings to fix.
- Node features are exported as-of-now, not as-of-job-runtime; features
  changed mid-window bill with current features. Inherent to the
  scontrol-export route.
- `export.sql`'s sed recipe for `node_table.tsv` extracts the `Nodes=` field
  of `scontrol -o show nodes` output, which is node STATE, not features -
  the surrounding comment says to reduce output to `node_name<TAB>features`
  by hand or from slurm.conf. Worth tightening the one-liner if you touch
  export.sql (flagged while writing docs; left as-is to keep the branch
  commit's verified state).

## Ground rules when working here

- Commit style: `<Area> - <Imperative>` (see `git log --oneline -10`).
- Docs commits touch ONLY `docs/**`; tool commits ONLY
  `tools/tres_billing_alloc/**`.
- Never push. Never touch the master worktree
  (`/home/joe/Downloads/slurm`).
- After any change to `tres_alloc.py` or `run_tests.py`, run the suite on the
  host and require `ALL TESTS PASSED` + exit 0.