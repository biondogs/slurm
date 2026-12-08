# AGENTS.md - maintaining the priority/weighted billing-weights branch

Audience: an AI agent or developer working on THIS branch
(`feature/priority-billing-weighted-plugin`), worktree
`/home/joe/Downloads/slurm-branches/route2-plugin`. Every path, symbol and
command below was read from this branch's head; re-check before trusting
after any rebase.

## What the branch is

Three commits on top of master `5e9803415d` ("Billing - Add
TRESBillingWeightsByFeature option"):

```
527e1789dc Docs - Document the priority/weighted plugin and its billing keys
c88d0d0a6b Testsuite - Add billing-weights-test unit test
0c102826bc Priority - Add weighted plugin resolving billing TRES weights per node
```

The feature: a loadable priority plugin, `priority/weighted`, that is a port
of `priority/multifactor` with ONE behavioral divergence. Where multifactor's
decay loop asks the controller for a job's billable TRES (weighted only by
the partition's `TRESBillingWeights`), this plugin first resolves a TRES
billing weight array from the nodes the job was actually allocated, using
rules carried in `PriorityParameters`. If nothing matches, the job's nodes
disagree, or the job is heterogeneous, the controller's unchanged
`calc_job_billable_tres()` runs, so partition weights stay the fallback.
Operator-facing documentation lives in `docs/user/priority-weighted.html`;
the man page hunks are in `doc/man/man5/slurm.conf.5` under
`PriorityParameters` and `PriorityType`.

## Architecture map

### Plugin sources - `src/plugins/priority/weighted/`

- `priority_weighted.c` (2588 lines) - the port of
  `src/plugins/priority/multifactor/priority_multifactor.c`. All factors,
  the decay thread, reconfigure handling and the fair tree wiring are
  byte-equivalent to multifactor modulo renames. Things to know:
  - `plugin_type[] = "priority/weighted"`; slurmctld derives the shared
    object name by replacing `/` with `_` (`priority_weighted.so`) and
    loading it from `PluginDir` (`src/common/plugin.c`, `plugin_load_and_link`).
  - `_internal_setup()` (called from `init()` and `priority_p_reconfig()`)
    refreshes `weight_tres` AND calls
    `billing_weights_reconfig(slurm_conf.priority_params)`. This is the only
    place rule parsing is initiated from the plugin side; both callers run
    while slurmctld holds the job write lock.
  - `_job_billable_tres()` - THE divergence. Shadows the single
    `calc_job_billable_tres()` call site of `_apply_new_usage()`. Returns
    the controller's value unchanged when: `!job_ptr->tres_alloc_cnt`,
    `job_ptr->het_job_list`, `!billing_weights_configured(assoc_mgr_locked)`,
    or the node bitmap does not resolve to one identical weight array. Its
    cache guard is verbatim the controller's (in
    `src/slurmctld/job_mgr.c`, `calc_job_billable_tres()`): cached
    `job_ptr->billable_tres` is reused unless the job is new or was resized.
    The weighted sum uses the public `assoc_mgr_tres_weighted()`.
  - `_apply_new_usage()` differs from multifactor's by exactly ONE line
    (`_job_billable_tres` vs `calc_job_billable_tres`) - verified by
    function-level diff during QA. Keep it that way.
  - State file key renamed with the port: `priority_weighted_last_decay_ran`
    (was `priority_last_decay_ran` in multifactor), read/written via
    `state_save_open()` / `save_buf_to_state()` under
    `StateSaveLocation`. Switching plugins restarts decay bookkeeping.
  - `fini()` calls `billing_weights_fini()` under the decay lock.
  - The no-association-data fatal message names "priority/weighted".
- `billing_weights.c` / `billing_weights.h` - the node-aware resolver, the
  only file that is NOT a port. Public surface:
  - `billing_weights_reconfig(const char *params)` - parse the
    `billing_weights` / `node_weights` keys out of a PriorityParameters
    string; cheap no-op when the string and `g_tres_count` are unchanged.
    Called with `slurm_conf.priority_params` (may be NULL to clear).
  - `billing_weights_configured(bool locked)` - did any usable rule parse?
  - `billing_weights_node(node_record_t *node_ptr, bool locked)` - resolve
    one node; `node_weights` name-glob rules first (first match wins), then
    `billing_weights` feature rules (list sorted most-features-first, ties
    keep configured order), else NULL. Returns a BORROWED array sized by
    `g_tres_count`; never free it.
  - `billing_weights_node_bitmap(bitstr_t *node_bitmap, bool locked)` -
    whole allocation; NULL unless every node resolves to a memcmp-identical
    weight array. NULL bitmap -> NULL.
  - `billing_weights_fini()` - release everything.
  Internals: `bw_node_rules`, `bw_feat_rules`, `bw_params`, `bw_tres_cnt`,
  `bw_built` statics; `_build()`/`_update()` re-parse lazily when the string
  or `g_tres_count` moved; `_glob_match()` is a case-insensitive `*`, `?`,
  `[...]`/`[!...]` matcher; `_features_match()` matches a node's
  CONFIGURED feature string.
- `fair_tree.c` / `fair_tree.h` - ported unchanged from multifactor.
- `Makefile.am` / `Makefile.in` - adapted from multifactor's; builds
  `priority_weighted.la`.

### Configuration surface

- Separators (defined in `billing_weights.c`): `;` KEY_SEP between
  PriorityParameters keys, `|` RULE_SEP between rules of one key, `:`
  WEIGHT_SEP between selector and weights, `+` FEAT_SEP between features a
  feature rule requires, `,` stays the TRES-weight entry separator. No
  escaping anywhere: `src/common/parse_config.c`'s `keyvalue_pattern` hands
  the plugin the whole `PriorityParameters` value, breaking it only at a
  double quote or whitespace. Keys are matched case-insensitively; unknown
  keys and malformed rules are `error()`-logged and skipped.
- Precedence for one node: `node_weights` glob > `billing_weights` features
  > nothing (caller falls back to the controller: core
  `TRESBillingWeightsByFeature` / `NodeName` `TRESWeights` via
  `node_get_billing_weights()`, then the partition's `TRESBillingWeights`,
  then the job's CPU count).
- The plugin deliberately does NOT add the core's `NodeName`
  `TRESWeights` source of its own: its knob is `PriorityParameters` only.

### Core dependencies (from master `5e9803415d`, unchanged by this branch)

- `calc_job_billable_tres()` - `src/slurmctld/job_mgr.c` - the fallback and
  the cache-guard template.
- `node_get_billing_weights()` - `src/common/node_conf.c` - core
  TRESBillingWeightsByFeature (matched on ACTIVE features) / NodeName
  TRESWeights. The plugin's resolver intentionally matches CONFIGURED
  features only (lock order, see invariants).
- `assoc_mgr_tres_weighted()` - the public weighted sum.
- `next_node_bitmap()` / `node_record_table_ptr` - `src/common/node_conf.c`
  - in-process node access from the plugin; the same API backfill uses.
- `keyvalue_pattern` - `src/common/parse_config.c` - why the separator set
  needs no escaping.

### Build glue

- `configure.ac` + `configure` - `AC_CONFIG_FILES` gains
  `src/plugins/priority/weighted/Makefile` (both the `ac_config_files` list
  and the `CONFIG_FILES` case entry).
- `src/plugins/priority/Makefile.am` + `Makefile.in` - `SUBDIRS += weighted`.
- `testsuite/slurm_unit/common/Makefile.am` + `Makefile.in` - `billing-weights-test`
  in `TESTS`; `billing_weights_test_SOURCES` compiles
  `billing-weights-test.c` plus `../../../src/plugins/priority/weighted/billing_weights.c`
  directly; `AUTOMAKE_OPTIONS += subdir-objects`.

### Tests

- `testsuite/slurm_unit/common/billing-weights-test.c` - plain fatal()-assert
  binary, no daemon. Fakes the TRES registry (`assoc_mgr_tres_array`,
  `g_tres_count`: cpu/mem/gres/gpu) and node records
  (`plain`/x86, `gpu-01`/gpu,x86, `gpu-large-01`/gpu,large,x86, plus
  glob-test nodes). Covers: no-rules fallback, empty parameters, feature
  matching (subset required, most-features wins, tie -> first configured,
  case-insensitivity), name globs (`*`, `?`, `[0-7]` ranges, case,
  first-match-wins), invalid-rule skipping, unknown-key tolerance, whitespace
  tolerance, rebuild on parameter change and on TRES-count change (including
  deferral while no cluster TRES is loaded), clearing by NULL, whole-set
  resolution (empty, single, uniform, unmatched-in-set, two different sets),
  end state after `billing_weights_fini()`, and the weighted sum via
  `assoc_mgr_tres_weighted()` (4 CPU x 0.5 + 2 GPU x 10.0 must equal 22.0).
  It also prints a sample resolution table for manual inspection.
- Runs inside `make -C testsuite/slurm_unit/common check` - it is a standard
  gate test, not an extra.

## Build and test on this host

The only reliable build path is the Docker recipe (the host has no
autotools; the container is `slurm-build:latest` with libtool 2.5.4 in
/usr/local):

```
/home/joe/Downloads/slurm-branches/build-in-docker-route2.sh \
    /home/joe/Downloads/slurm-branches/route2-plugin \
    'echo BUILD_AND_TEST_DONE'
```

Use the route2 script, NOT the shared `build-in-docker.sh`, for this
worktree. Known traps, both encoded in the scripts:

1. `libtoolize --copy --force` DELETES tracked `auxdir/` scripts; the script
   restores them with `git checkout -- auxdir/` immediately after.
2. That git step needs a real repository. This worktree is a LINKED git
   worktree whose `.git` file points at
   `/home/joe/Downloads/slurm/.git/worktrees/route2-plugin`, so the parent
   `.git` must be bind-mounted at the same absolute path inside the
   container. `build-in-docker.sh` lacks that mount; the build then dies
   with "fatal: not a git repository" under `set -e`.
   `build-in-docker-route2.sh` adds
   `-v /home/joe/Downloads/slurm/.git:/home/joe/Downloads/slurm/.git`.
3. The container's automake is 1.16.5 while the committed generated files
   (`configure`, the `Makefile.in`s) were produced by autoconf 2.72 /
   automake 1.18.1. Do NOT regenerate them in the container: you get
   "You should recreate aclocal.m4" version-mismatch noise and a huge
   downgrade diff. Edit `Makefile.am`/`configure.ac` and hand-mirror the
   entries into the committed `Makefile.in`/`configure` in 1.18.1 style
   (that is how this branch's files were produced; the container build then
   validates them end to end).
4. Build artifacts appear in the worktree as untracked files
   (`.o`, `.lo`, `.la`, `.libs/`, test binaries and logs). Clean with
   `git clean -xdf` before committing; never `git add -A`.

Expected green result: `config.status: creating
src/plugins/priority/weighted/Makefile`, the three weighted TUs compiling
without warnings, and the unit suite summary `TOTAL: 4 / PASS: 4` with
`billing-weights-test` listed. Full reference logs:
`/tmp/ulw-3routes.BLvct8/qa/route2-build.log` and
`route2-verify-build.log`.

## Invariants that must not break

Any change that violates one of these is a regression, not a refactor:

1. Purity. This branch touches NOTHING in `src/common`, `src/slurmctld`,
   `src/slurm`, `src/plugins/priority/multifactor` or
   `src/plugins/priority/basic`. Gate:
   `git diff --name-only master...HEAD -- src/common src/slurmctld src/slurm src/plugins/priority/multifactor src/plugins/priority/basic`
   must print nothing.
2. `_apply_new_usage()` stays one line different from multifactor's. Any
   multifactor drift must be ported to `priority_weighted.c` while keeping
   `_job_billable_tres()` as the only changed call.
3. Lock order. The resolver must never take the node write lock (active
   features) or the assoc_mgr tres lock it does not already hold. Feature
   matching reads `node_ptr->config_ptr->feature` (configured features)
   only - config records are replaced under the job write lock the decay
   path already holds. The `assoc_mgr_locked` flag must keep being threaded
   to every `slurm_get_tres_weight_array()` call: the decay thread holds the
   tres read lock when it resolves, and re-taking it self-deadlocks.
4. Fallback identity. Every path where no rule matches, the nodes disagree,
   or the job is het must call the untouched `calc_job_billable_tres()`
   with the same arguments (`job_ptr, start_time, assoc_mgr_locked`) - the
   partition fallback and decay math stay bit-identical to multifactor there.
5. One weight array per job. `billing_weights_node_bitmap()` returns NULL
   unless every allocated node resolves to memcmp-identical weights; never
   relax this to per-node mixing (billable TRES is one number per job).
6. The cache guard mirrors the controller verbatim
   (`!fuzzy_equal(job_ptr->billable_tres, NO_VAL) && difftime(job_ptr->resize_time, start_time) < 0.0`).
7. Bad rules are logged and skipped, never fatal; a rule list that ends up
   empty leaves the fallback in place.

## Where to port changes on an upstream rebase

- Upstream `priority_multifactor.c` changes (factors, decay, QoS handling):
  re-port them into `priority_weighted.c` and re-diff the two functions
  (`_apply_new_usage`, `_decay_apply_new_usage_and_weighted_factors`,
  `decay_apply_weighted_factors`) after normalizing the symbol rename -
  expect empty diffs everywhere except the one-line call swap.
- Upstream `calc_job_billable_tres()` changes (cache guard, weighted-sum
  call, fallback order): mirror them into `_job_billable_tres()`.
- Upstream `node_conf.c` billing changes (new node-level weight sources,
  feature-matching semantics): the plugin does NOT inherit them by default;
  decide per change whether the plugin's PriorityParameters-only design
  still wants parity, and update the man page hunk either way.
- Upstream `parse_config.c` `keyvalue_pattern` changes: if values ever break
  on more characters, re-derive the separator set before touching rules.
- Autotools regeneration: if you must regenerate `configure` /
  `Makefile.in`s, do it with autoconf 2.72 / automake 1.18.1 (the versions
  in the committed file headers), never the container's older pair.

## Known follow-ups

- The committed `Makefile.in`s are hand-mirrored 1.18.1-style files (see
  trap 3). A real regeneration pass would normalize them; until then treat
  any automake version skew warnings as expected noise, not errors.
- `tres-billing-test`'s wiring (from the parallel route3 work) lacks the two
  distclean/maintainer-clean `-rm -f ./$(DEPDIR)/tres-billing-test.Po` lines
  a real regeneration would emit. Left untouched deliberately (out of this
  branch's scope); this branch's own depfiles are complete.
- Switching between `priority/multifactor` and `priority/weighted` restarts
  decay bookkeeping (separate state files). Documented for operators in
  `docs/user/priority-weighted.html`; no code fix planned.
- The plugin has no runtime knob to reload rules other than reconfig, and
  running jobs keep their cached billable TRES until they start or resize.
  If operators complain, the fix belongs in the cache-guard decision, not in
  the resolver.

## Verification history

The branch passed independent verification
(`/tmp/ulw-3routes.BLvct8/reports/route2-plugin.md` lane report,
`v2-route2.md` verifier report): clean-tree container build, PASS 4/4 unit
suite, empty purity diff, `T init` exported from `priority_weighted.so`,
parser-accepted key set == documented key set == {billing_weights,
node_weights}, and the function-level decay-path diff described above.