# tres_billing_alloc - external TRES cost allocation by node features

Compute weighted per-job TRES costs **outside slurmctld** from
slurmdbd data. Stock SLURM needs **zero patches**: nothing in
slurmctld, slurmdbd, or slurm.conf is modified; this is a reporting
side-tool that reads already-recorded accounting data.

It complements the in-tree sibling option
[`TRESBillingWeightsByFeature`](../../doc/man/man5/slurm.conf.5)
(commit 5e9803415d, `src/common/node_conf.c`), which applies the same
feature-matched weights *inside* slurmctld. The rule syntax here is a
deliberate mirror of that option so the same strings work in both
places.

## Operating model on stock SLURM

1. **Enable accounting + node features** in slurm.conf (stock options,
   no new options required):
   - `AccountingStorageType=accounting_storage/slurmdbd` (slurmdbd
     running, jobs landing in `job_table`).
   - `TrackNodeFeatures=yes` if you source node features from the
     slurmdbd `event_table` (the only node-feature trace slurmdbd
     keeps in this version); otherwise export features from the
     controller with `scontrol -o show nodes` (see export.sql).
2. **Cron the export** (hourly/daily):
   - `export.sql` documents the SELECTs against the real slurmdbd
     schema (`job_table`: `id_job`, `account`, `nodelist`,
     `tres_alloc`, `time_start`, `time_end`, `partition`;
     `step_table`: `tres_usage_in_tot`) and produces
     `job_table.tsv` / `node_table.tsv`.
   - Simplification: this SLURM version has **no slurmdbd node table**
     (node features are not persisted per node), so `node_table.tsv`
     comes from `scontrol` or slurm.conf, not from SQL. Per-job TRES
     *usage* totals live per step (`step_table.tres_usage_in_tot`);
     the pure-SQL export bills on `job_table.tres_alloc` (allocated
     resources) instead, or use `sacct --format=TRESUsageInTot`.
3. **Run the tool**:

   ```sh
   python3 tres_alloc.py --tsv /var/lib/tres-alloc \
       --weights weights.conf.example \
       --start 1796000000 --end 1796600000 --account research
   ```

   or against a sqlite copy of the same two tables:

   ```sh
   python3 tres_alloc.py --sqlite /var/lib/tres-alloc/slurm.db \
       --weights weights.conf --json
   ```

## Files

| File | Purpose |
|---|---|
| `tres_alloc.py` | stdlib-only CLI; `--sqlite` or `--tsv` input, `--weights` config, `--start/--end/--account` window filters, `--json` machine output |
| `weights.conf.example` | weights config: `features:CPU=0.5,GRES/gpu=10.0;...` entries, `node:<glob>:<weights>` overrides, `default:<weights>` fallback |
| `export.sql` | the SELECTs/views producing the TSVs, with the real schema names and simplification notes |
| `tests/run_tests.py` | self-contained test: builds an in-memory-schema sqlite DB, seeds 3 nodes + 4 jobs, asserts hand-computed costs |

## Weight rule semantics (mirrored from commit 5e9803415d)

- Entries are `<features>:<TRES weights>`, separated by `;`.
- A node matches an entry when its features contain **all** of the
  entry's features; names compare **case-insensitively as exact
  comma-separated tokens** (no `a|b` expansion, same as the core
  feature).
- Most features wins; ties break by configured order (stable sort).
- An entry with an empty feature list, or invalid weights, is
  reported and skipped.
- Extra line kinds for this standalone tool: `node:<glob>:<weights>`
  (fnmatch on node name, checked first) and `default:<weights>`
  (fallback). Precedence: node overrides -> feature rules -> default.
- A node with no features matches no feature rule (core semantics);
  it lands on the `default` line, or is reported `UNWEIGHTED` with
  zero cost if no default exists.

## Billing model

Per job, the TRES usage string is split **evenly across the job's
allocated nodes** (per-node shares are not recorded in slurmdbd; this
is the main documented simplification), each node's share is priced
with its matched weights, and the job cost is the sum over nodes -
so multi-node heterogeneous jobs are billed per-node by walking the
nodelist, instead of the core feature's "fall back to partition
weights when nodes disagree".

## Caveats

- **Reporting-side only.** Nothing here affects scheduling, fairness
  trees, or QOS enforcement in slurmctld. It cannot be used to bill
  or throttle; use it for chargeback reports and trend analysis.
- Usage is split evenly over a job's nodes; a job that used GPUs on
  one node only but held two nodes will over-attribute GPU share.
  Per-node usage would require per-step, per-node data
  (`step_table.nodelist` + usage strings) not modeled here.
- Node features are whatever the export captured **now**, not when
  the job ran; nodes whose features changed mid-window are billed
  with their current features.
- Unknown nodes (missing from node_table) are warned about and billed
  via the default rule.
- TRES types absent from the matched rule's weights contribute
  nothing to cost (weights default to 0), same convention as
  `TRESBillingWeights`.

## Testing

```sh
python3 tools/tres_billing_alloc/tests/run_tests.py
```

Builds a sqlite database with the real-named columns, seeds 3 nodes
(cpu-only, gpu, gpu+large) and 4 jobs (including a multi-node
heterogeneous job and a job on an unknown-feature node hitting the
default fallback), runs the CLI, and asserts the printed table against
hand-computed weighted costs. Exits 0 on success, nonzero on failure.