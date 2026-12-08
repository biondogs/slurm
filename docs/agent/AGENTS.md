# AGENTS.md — maintaining `feature/tres-billing-patch-series`

Guide for an AI agent or developer maintaining this branch: the TRES
billing-weights feature delivered as a three-commit patch series. Every fact here
traces to code at branch head `d9a5b376d3` (base `5a5bd78d10`, master). Line numbers
drift on rebase — function names and file paths are the stable anchors.

Companion user-facing guide: `docs/user/tres-billing-patch-series.html`.

## 1. Branch facts

| | |
|---|---|
| Branch | `feature/tres-billing-patch-series` |
| Worktree | `/home/joe/Downloads/slurm-branches/route3-series` |
| Parent repo | `/home/joe/Downloads/slurm` (master; never modify it from this lane) |
| Base | `5a5bd78d10` (master tip when the series was cut) |
| Remote | `origin` = `https://github.com/biondogs/slurm.git` — **never push from this lane** |
| Sibling routes | `route1-alloc` (`feature/tres-billing-external-alloc`), `route2-plugin` (`feature/priority-billing-weighted-plugin`) — same feature, different designs; do not mix |

Commits (oldest first):

| | sha | subject | files |
|---|---|---|---|
| C1 | `cdd7c6c684` | Config - Add TRESBillingWeightsByFeature option | 6, +47 |
| C2 | `e2fea64bc6` | Node - Resolve billing TRES weights by node features | 5, +577/−7 |
| C3 | `d9a5b376d3` | Billing - Apply node-weighted TRES to job billing calculations | 7, +91/−12 |

The series tree is byte-identical to master's monolithic commit `5e9803415d`
(tree `d44ebf3d9c9b9c09dd44096f6bf4a54bdc52739c` for both). The docs commit
(`docs/**` only) is the first intentional divergence. QA history:
`/tmp/ulw-3routes.BLvct8/reports/route3-series.md` and `v3-route3.md`
(verdict PASS), build log `/tmp/ulw-3routes.BLvct8/qa/route3-build.log`.

## 2. Architecture map

Data flow, one line: `slurm.conf` string → lazily rebuilt parsed map
(`src/common/node_conf.c`) → `node_get_billing_weights()` → job path
(`calc_job_billable_tres()` in `src/slurmctld/job_mgr.c`) and node path
(`_set_node_billing_tres()` in `src/slurmctld/controller.c`) → `billable_tres` /
Billing TRES → accounting, fairshare (multifactor), cluster Billing TRES.

### C1 — option plumbing (no behavior)

| File | Role at HEAD |
|---|---|
| `doc/man/man5/slurm.conf.5` (~line 8195) | Option docs: syntax, precedence, `a|b` caveat, canonical example. Inserted alphabetically before `UnkillableStepProgram`. |
| `slurm/slurm.h` (~line 3484) | `char *tres_billing_weights_by_feature` in `slurm_conf_t`, placed after `tree_width`, before `unkillable_program`. Field order must match pack/unpack order. |
| `src/common/read_config.c` | Three sites: `slurm_conf_options[]` entry `{"TRESBillingWeightsByFeature", S_P_STRING}` (between `TreeWidth` and `UnkillableStepProgram`, ~line 467); `free_slurm_conf()` xfree (~3076); `init_slurm_conf()` xfree (~3284); `_validate_and_set_defaults()` `s_p_get_string` (~5821). |
| `src/common/slurm_protocol_pack.c` | `packstr(conf->tres_billing_weights_by_feature, ...)` in all 3 protocol conf packers and matching `safe_unpackstr` in all 3 unpackers — each immediately after the `tree_width` line. All six sites must stay in struct-field order. |
| `src/api/config_info.c` (~1302) | `add_key_pair(ret_list, "TRESBillingWeightsByFeature", "%s", ...)` → appears in `scontrol show config`. |
| `src/slurmctld/proc_req.c` | `_fill_ctld_conf()` xstrdup-copies the field into the conf response for clients. |

### C2 — resolver + unit test

| File | Role at HEAD |
|---|---|
| `src/common/node_conf.c` | The whole resolver, appended after `next_node_bitmap()`: lock-discipline comment block + `billing_feat_weights_t` struct + statics (`billing_feat_weights_list/_built/_key/_cnt`, ~1728); `_same_str()` (~1760); `_split_list()` (~1778, strtok_r splitter, tokens point into the source string); `_billing_feat_weights_free()`; `_billing_feat_weights_update(bool locked)` (~1818, lazy rebuild keyed on conf string + `g_tres_count`; per-entry parse with `error()` on invalid; stable insertion sort by feature count descending); `_billing_feat_weights_match()` (~1924, `features_act` with fallback to `features`, case-insensitive exact-token comparison via `xstrcasecmp`); `node_get_billing_weights(node_ptr, locked)` (~1975, public resolver, returns **borrowed** pointer). Also: `config_record_from_conf_node()` (~349) now records `tres_weights_cnt` when building a NodeName weight array. |
| `src/common/node_conf.h` | `uint32_t tres_weights_cnt` in `config_record_t` (compare against `g_tres_count` before use); `node_get_billing_weights()` declaration with borrowed-pointer contract. |
| `testsuite/slurm_unit/common/tres-billing-test.c` | Unit test (new file): fake 3-TRES registry (cpu/mem/gres/gpu); pins NULL-with-no-config, NodeName-alone, feature-over-node precedence, superset miss, active-feature match, configured-feature fallback, most-features-wins, tie-goes-to-first, invalid-entry skip (empty feature list, unknown TRES), rebuild-after-config-change, clear-falls-back, stale `tres_weights_cnt` rejection, weighted sum (4 CPU @0.5 + 2 gpu @10.0 = 22.0), and prints a demo resolution table. |
| `testsuite/slurm_unit/common/Makefile.am`, `Makefile.in` | `tres-billing-test` added to `TESTS`. **Both files are committed**; regenerate `Makefile.in` (automake) whenever `Makefile.am` changes. |

### C3 — consumers

| File | Role at HEAD |
|---|---|
| `src/slurmctld/job_mgr.c` | `_job_uniform_node_weights()` (~20134): NULL for `het_job_list` or no `node_bitmap`; iterates `next_node_bitmap()`, NULL if any node has no weights, `memcmp` over `g_tres_count * sizeof(double)` if arrays differ. `calc_job_billable_tres()` (~20172): node-weights path before the partition path, logs `BillingWeight: %pJ using weights from its allocated nodes` under `DebugFlags=PRIO`. `job_set_alloc_tres()` (~10207) stores the result into `tres_alloc_cnt[TRES_ARRAY_BILLING]` (pre-existing caller, now node-aware through `calc_job_billable_tres`). |
| `src/slurmctld/controller.c` | `_set_node_billing_tres()` (~3233): node-level weights take precedence (early return), else the pre-existing max-partition-billing / cpu_count fallback. `_update_cluster_tres()` (~2550): lock struct widened to `{ NO_LOCK, WRITE_LOCK, READ_LOCK, NO_LOCK, NO_LOCK }` — the node READ lock is now required because `calc_job_billable_tres` does node lookups. `set_cluster_tres()` sums per-node Billing TRES into `assoc_mgr_tres_array[TRES_ARRAY_BILLING]->count`. |
| `src/slurmctld/node_mgr.c` | `_dup_config()` copies `tres_weights_cnt` alongside the weight array. |
| `src/common/slurm_protocol_api.c` / `.h` | `slurm_get_tres_weight_array(weights_str, tres_cnt, fail, locked)` — new 4th parameter threaded through `_get_tres_id()` / `_tres_weight_item()` into `assoc_mgr_find_tres_pos()`, so callers already holding the tres assoc lock can parse without re-locking. |
| `src/plugins/priority/multifactor/priority_multifactor.c` | `_internal_setup()` call site passes `locked=false`. Consumer context: `_apply_new_usage()` (~1231) calls `calc_job_billable_tres()` (~1338) for fairshare/QOS usage decay. |
| `src/slurmctld/partition_mgr.c` | `set_partition_billing_weights()` call site passes `locked=false`. |

## 3. Build and test

Recipe on this host (container `slurm-build:latest`: libtool 2.5.4 in `/usr/local` + git; runs as uid 1000):

```
/home/joe/Downloads/slurm-branches/build-in-docker.sh \
    /home/joe/Downloads/slurm-branches/route3-series \
    "echo BUILD_AND_TEST_DONE"
```

Inside the container it runs: `libtoolize --copy --force` → `git checkout -- auxdir/`
→ `./configure --disable-dependency-tracking` → `make -j$(nproc)` →
`make -C testsuite/slurm_unit/common check` → extra commands.

### Known traps

1. **`libtoolize --force` deletes tracked `auxdir/` scripts.** The script restores them
   immediately with `git checkout -- auxdir/`. If you run libtoolize by hand instead,
   restore `auxdir/` before any `git status`/commit or you will stage deletions.
2. **Linked worktrees need the parent `.git` bind-mounted.** The worktree's git
   metadata lives at `/home/joe/Downloads/slurm/.git/worktrees/route3-series`. The
   shared script mounts only the worktree, so its restore step dies with
   `fatal: not a git repository: .../worktrees/route3-series` and `set -e` aborts
   before configure. Fix: bind-mount the parent git dir and the branches dir at their
   absolute host paths — the working pattern is `/tmp/build-in-docker-route3.sh`
   (a copy of the shared script with two extra `-v` mounts; all build steps
   identical). The shared script was deliberately left untouched for sibling lanes.

### Expected result

- `configure` + `make -j$(nproc)` clean under `set -e -o pipefail`.
- Suite summary: `# TOTAL: 3`, `# PASS: 3`, `# FAIL: 0`, `# ERROR: 0`
  (`log-test`, `dependency-test`, `tres-billing-test`).
- `tres-billing-test` prints the `Sample TRESBillingWeightsByFeature resolution:`
  table (cpu-node / gpu-node / gpu-large / typed-node rows).
- `error:` lines about `TRESBillingWeightsByFeature` entries in the test output are
  the test deliberately exercising invalid-entry logging — not failures.

## 4. Rebase / porting guide (upstream → C1 → C2 → C3)

Rebase the three commits in order onto the new upstream, then run the verification
build (section 3) before declaring the rebase good. Per-commit insertion points:

- **C1**: keep the option-table entry alphabetically placed (between `TreeWidth` and
  `UnkillableStepProgram` in `slurm_conf_options[]`); keep the `slurm.h` field between
  `tree_width` and `unkillable_program`; update **all six** protocol pack/unpack sites
  (3 pack + 3 unpack, immediately after each `tree_width` line) — a missed site breaks
  conf unpacking for one protocol version; remember the three `read_config.c` sites
  (options table, free, init/default) plus `config_info.c` and `proc_req.c`.
- **C2**: the resolver block stays appended after `next_node_bitmap()` in
  `node_conf.c`; the `tres_weights_cnt` assignment stays in
  `config_record_from_conf_node()`; header declaration stays next to the
  `next_node_bitmap()` declaration; if the test file moves, update `Makefile.am`
  `TESTS` and regenerate `Makefile.in`.
- **C3**: `_job_uniform_node_weights()` stays immediately above
  `calc_job_billable_tres()` in `job_mgr.c` with the node-weights block as the first
  check inside it; the controller.c precedence block stays at the top of
  `_set_node_billing_tres()`; the `_update_cluster_tres()` lock struct must keep the
  node READ lock; the `locked` parameter must reach every `slurm_get_tres_weight_array`
  call site (multifactor `_internal_setup`, partition_mgr
  `set_partition_billing_weights`, node_conf resolver, node_conf config-record build).

If upstream refactors `calc_job_billable_tres`, `_set_node_billing_tres`, or
`slurm_get_tres_weight_array`, port the node-weights logic into the new shape rather
than force-applying the diff; the unit test is the contract to re-pass.

## 5. Invariants that must not break

1. **Lazy-cache lock discipline** (comment block at `node_conf.c` ~1728): the static
   map is rebuilt while callers hold borrowed weight pointers. Rebuild triggers mutate
   only under locks every caller also takes (conf string: job WRITE lock during
   reconfig; `g_tres_count`: tres WRITE lock), and every resolver caller holds at least
   the job READ or tres READ lock. **A new caller outside these locks must serialize
   the rebuild itself.**
2. **Borrowed pointers**: `node_get_billing_weights()` returns a pointer into the
   cache (or the node config record). Never free it; never hold it across a call that
   can trigger a rebuild.
3. **`tres_weights_cnt == g_tres_count` guard**: NodeName weight arrays are only used
   while built for the current cluster TRES count; stale arrays (post runtime-TRES
   addition, pre-reconfig) must fall back to the partition path.
4. **Job uniformity**: node weights apply to a job only when every allocated node
   resolves to byte-identical weight arrays (`memcmp` over `g_tres_count` doubles);
   `het_job_list` jobs are excluded unconditionally.
5. **Entry ordering**: sort by feature count descending, stable — equal counts keep
   configured order (test pins "tie goes to first entry").
6. **Protocol field order**: `slurm_conf_t` field order must mirror pack/unpack order
   in all three protocol conf versions.
7. **Invalid entries are never fatal**: `error()` + skip; slurmctld must keep running
   with a malformed option string.
8. **Test wiring**: `Makefile.am` and committed `Makefile.in` stay in sync;
   `tres-billing-test` stays in `TESTS`.
9. **Commit style**: `<Area> - <Imperative>` (see `git log --oneline -10`); docs
   commits touch only `docs/**`.

## 6. Known follow-ups

1. **Series is not bisectable per commit.** C2 calls
   `slurm_get_tres_weight_array()` with the 4-arg signature, but the signature change
   ships in C3 (`src/common/slurm_protocol_api.c/.h`). C1 and the tip build; C2 does
   not compile. C1's commit message already promises the locked-flag threading, so the
   clean fix is to move `slurm_protocol_api.c/.h` from C3 into C1 — do it only if
   per-commit builds become a requirement.
2. **`tres-billing-test.c` has no trailing newline at EOF** (`\ No newline at end of
   file` in the diff). Cosmetic; fix opportunistically.
3. **No integration-testsuite coverage** (no `testsuite/testsuite` additions); the unit
   test plus the container build are the only verification surface.
4. **No runtime setter**: no `scontrol update` path for this option exists in this
   tree; deployment is `slurm.conf` + `scontrol reconfig` (the resolver rebuilds
   lazily on the next billing calculation).
5. **Documented limitations to preserve**: `a|b` feature expressions are not expanded;
   no per-node billing inside one job (uniformity rule); entries replace weight arrays
   wholesale (unlisted TRES types bill at weight 0).
6. **Behavior change to announce on merge**: `NodeName TRESWeights` now affects
   billing (previously parsed but unused). Clusters already using it will see
   fairshare/accounting numbers move.
7. **Master still carries the monolithic `5e9803415d`.** If the series lands, the
   monolithic commit must be dropped or the series treated as its replacement; until
   then, `git diff master` shows only this branch's docs.
8. **Tree-identity checks need adjusting after docs land**: the branch tree now differs
   from master's by `docs/**` only; compare with `git diff master feature/tres-billing-patch-series -- . ':(exclude)docs'` to re-verify code identity.

## 7. Verification checklist (run after any change)

```
git status --porcelain                          # clean or only intended files
git diff master feature/tres-billing-patch-series --stat   # docs-only after docs commit
/home/joe/Downloads/slurm-branches/route3-series → build-in-docker.sh (with the
  .git bind-mount workaround) → expect 3/3 PASS + demo table
```

Docs changes: `bun .../check-draft-guard.ts docs/user/tres-billing-patch-series.html`
must exit 0; renders at 390/728/1440 in both themes must show no overflow, no
clipping, clean console.