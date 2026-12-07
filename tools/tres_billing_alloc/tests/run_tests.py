#!/usr/bin/env python3
"""Self-contained tests for tools/tres_billing_alloc/tres_alloc.py.

Builds a sqlite database with the REAL slurmdbd column names
(job_table: id_job, account, nodelist, tres_usage; node_table:
node_name, features - see export.sql for the mapping notes), seeds
3 nodes (cpu-only; gpu; gpu,large) and 4 jobs:

  job 1  cpu1        1 node, cpu-only node          -> default rule
  job 2  gpu-acct    1 node, gpu node               -> gpu rule
  job 3  mixed-acct  2 nodes, gpu + gpu,large       -> per-node walk
  job 4  mixed-acct  1 node, unknown-feature node   -> default fallback

Runs tres_alloc.py against it and asserts the printed table matches
hand-computed weighted costs (both are printed). Exits 0/nonzero.
"""

import os
import sqlite3
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(HERE, "..", "tres_alloc.py")
WEIGHTS = os.path.join(HERE, "weights-test.conf")

FAILURES = []


def check(name, ok, detail=""):
    status = "PASS" if ok else "FAIL"
    print("[%s] %s%s" % (status, name, (" - " + detail) if detail
                         else ""))
    if not ok:
        FAILURES.append(name)


def build_db(path):
    conn = sqlite3.connect(path)
    conn.executescript("""
        CREATE TABLE job_table (
            job_db_inx INTEGER PRIMARY KEY AUTOINCREMENT,
            id_job INTEGER NOT NULL,
            account TEXT,
            nodelist TEXT,
            tres_usage TEXT,
            time_start INTEGER,
            time_end INTEGER,
            partition TEXT,
            deleted INTEGER DEFAULT 0
        );
        CREATE TABLE node_table (
            node_name TEXT PRIMARY KEY,
            features TEXT
        );
    """)
    conn.executemany(
        "INSERT INTO node_table (node_name, features) VALUES (?, ?)",
        [("cpu1", ""),
         ("gpu1", "gpu"),
         ("gpularge1", "gpu,large")])
    conn.executemany(
        "INSERT INTO job_table (id_job, account, nodelist, tres_usage,"
        " time_start, time_end, partition)"
        " VALUES (?, ?, ?, ?, ?, ?, ?)",
        [
            # job 1: cpu-only node -> default rule (CPU=1.0)
            (1, "cpu-acct", "cpu1", "cpu=4", 1000, 2000, "normal"),
            # job 2: gpu node -> gpu rule (CPU=0.5, GRES/gpu=10.0)
            (2, "gpu-acct", "gpu1", "cpu=8,gpu=2", 1000, 3000, "gpu"),
            # job 3: heterogeneous 2-node job gpu1(gpu) + gpularge1
            # (gpu,large) -> per-node weights
            (3, "mixed-acct", "gpu1,gpularge1",
             "cpu=8,gpu=4", 1000, 4000, "gpu"),
            # job 4: node with unknown feature -> default fallback
            (4, "mixed-acct", "mystery1", "cpu=2,foo=1", 1000, 5000,
             "normal"),
        ])
    conn.commit()
    conn.close()


def build_weights(path):
    # node override is deliberately present but should not fire for
    # any seeded node; gpu rule and default fallback must fire.
    with open(path, "w") as f:
        f.write(
            "# test weights\n"
            "gpu:CPU=0.5,GRES/gpu=10.0;gpu,large:CPU=0.25,GRES/gpu=5.0\n"
            "node:never-matches-*:CPU=99.0\n"
            "default:CPU=1.0\n")


def run_tool(db_path):
    proc = subprocess.run(
        [sys.executable, TOOL, "--sqlite", db_path,
         "--weights", WEIGHTS, "--json"],
        capture_output=True, text=True)
    return proc


def hand_computed():
    """Hand-compute the expected per-job weighted costs.

    Weights: gpu: CPU=0.5, GRES/gpu=10.0
             gpu,large: CPU=0.25, GRES/gpu=5.0
             default: CPU=1.0
    Usage is split evenly over the job's nodes; each node's share is
    priced with that node's matched weights.

    job 1: cpu=4 on cpu1 (default)      -> 4*1.0            = 4.0
    job 2: cpu=8,gpu=2 on gpu1 (gpu)    -> 8*0.5 + 2*10.0   = 24.0
    job 3: cpu=8,gpu=4 over 2 nodes, share cpu=4,gpu=2 each
           gpu1 (gpu):      4*0.5 + 2*10.0   = 22.0
           gpularge1 (gpu,large): 4*0.25 + 2*5.0 = 11.0
                                        total            = 33.0
    job 4: cpu=2,foo=1 on mystery1 (no rule) -> default: 2*1.0 = 2.0
           (foo has no weight, contributes 0)

    Account totals:
      cpu-acct   = 4.0
      gpu-acct   = 24.0
      mixed-acct = 33.0 + 2.0 = 35.0
      TOTAL      = 63.0
    """
    return {
        "jobs": {1: 4.0, 2: 24.0, 3: 33.0, 4: 2.0},
        "accounts": {"cpu-acct": 4.0, "gpu-acct": 24.0,
                     "mixed-acct": 35.0},
        "total": 63.0,
    }


def parse_json(stdout):
    # --json appends a JSON document after the text table; find the
    # first '{' at line start.
    lines = stdout.splitlines()
    for i, line in enumerate(lines):
        if line.startswith("{"):
            import json
            return json.loads("\n".join(lines[i:]))
    return None


def main():
    tmpdir = os.path.dirname(WEIGHTS)
    db_path = os.path.join(tmpdir, "test-slurm.db")
    for p in (db_path, WEIGHTS):
        if os.path.exists(p):
            os.unlink(p)
    build_db(db_path)
    build_weights(WEIGHTS)

    proc = run_tool(db_path)
    print("=" * 72)
    print("Tool output:")
    print("=" * 72)
    sys.stdout.write(proc.stdout)
    if proc.stderr:
        print("--- stderr ---")
        sys.stdout.write(proc.stderr)
    check("tool exits 0", proc.returncode == 0,
          "rc=%d" % proc.returncode)
    if proc.returncode != 0:
        return 1

    expected = hand_computed()
    print("=" * 72)
    print("Hand-computed expectations:")
    for jid, cost in sorted(expected["jobs"].items()):
        print("  job %-3s -> %g" % (jid, cost))
    for acct, cost in sorted(expected["accounts"].items()):
        print("  account %-12s -> %g" % (acct, cost))
    print("  TOTAL          -> %g" % expected["total"])
    print("=" * 72)

    payload = parse_json(proc.stdout)
    check("JSON payload present", payload is not None)
    if payload is None:
        return 1

    for jrow in payload["jobs"]:
        jid = int(jrow["jobid"])
        want = expected["jobs"].get(jid)
        got = jrow["cost"]
        check("job %d weighted cost == %g" % (jid, want),
              want is not None and abs(got - want) < 1e-9,
              "got %g" % got)

    # per-node detail for the heterogeneous job
    job3 = [j for j in payload["jobs"] if int(j["jobid"]) == 3][0]
    nodes = {n["node"]: n for n in job3["nodes"]}
    check("job 3 walks both nodes",
          set(nodes) == {"gpu1", "gpularge1"}, str(sorted(nodes)))
    check("job 3 gpu1 rule == gpu",
          nodes.get("gpu1", {}).get("rule") == "gpu",
          nodes.get("gpu1", {}).get("rule", ""))
    check("job 3 gpularge1 rule == gpu,large",
          nodes.get("gpularge1", {}).get("rule") == "gpu,large",
          nodes.get("gpularge1", {}).get("rule", ""))

    # unknown-feature node falls back to default
    job4 = [j for j in payload["jobs"] if int(j["jobid"]) == 4][0]
    check("job 4 unknown-feature node uses default",
          job4["nodes"][0]["rule"] == "default",
          job4["nodes"][0]["rule"])

    # account totals as printed in the table
    for line in proc.stdout.splitlines():
        parts = line.split()
        if len(parts) == 2 and parts[0] in expected["accounts"]:
            got = float(parts[1])
            want = expected["accounts"][parts[0]]
            check("printed account total %-10s == %g" % (parts[0], want),
                  abs(got - want) < 1e-9, "printed %g" % got)
    for line in proc.stdout.splitlines():
        if line.startswith("TOTAL:"):
            got = float(line.split(":", 1)[1])
            check("printed TOTAL == %g" % expected["total"],
                  abs(got - expected["total"]) < 1e-9,
                  "printed %g" % got)

    # node override line: never-matches-* must not have fired anywhere
    for jrow in payload["jobs"]:
        for n in jrow["nodes"]:
            check("job %s node %s not node-override" % (
                jrow["jobid"], n["node"]),
                not n["rule"].startswith("node:"))

    # tsv mode round-trip
    tsvdir = os.path.join(tmpdir, "tsv")
    os.makedirs(tsvdir, exist_ok=True)
    with open(os.path.join(tsvdir, "job_table.tsv"), "w") as f:
        f.write("id_job\taccount\tnodelist\ttres_usage\ttime_start\t"
                "time_end\tpartition\n")
        conn = sqlite3.connect(db_path)
        for row in conn.execute(
                "SELECT id_job, account, nodelist, tres_usage, "
                "time_start, time_end, partition FROM job_table"):
            f.write("\t".join(str(v) for v in row) + "\n")
        with open(os.path.join(tsvdir, "node_table.tsv"), "w") as f:
            f.write("node_name\tfeatures\n")
            for row in conn.execute(
                    "SELECT node_name, features FROM node_table"):
                f.write("\t".join(str(v) for v in row) + "\n")
        conn.close()
    proc2 = subprocess.run(
        [sys.executable, TOOL, "--tsv", tsvdir, "--weights", WEIGHTS],
        capture_output=True, text=True)
    check("--tsv mode exits 0", proc2.returncode == 0,
          "rc=%d" % proc2.returncode)
    check("--tsv mode matches --sqlite cost",
          "TOTAL: 63" in proc2.stdout,
          str([l for l in proc2.stdout.splitlines()
               if l.startswith("TOTAL:")]))

    # window filter smoke test: only jobs 1+2 ended by 3500
    proc3 = subprocess.run(
        [sys.executable, TOOL, "--sqlite", db_path,
         "--weights", WEIGHTS, "--end", "3500"],
        capture_output=True, text=True)
    check("--start/--end filter excludes job 3 and 4",
          proc3.returncode == 0
          and "TOTAL: 28" in proc3.stdout,
          str([l for l in proc3.stdout.splitlines()
               if l.startswith("TOTAL:")]))

    print()
    if FAILURES:
        print("FAILED: %d check(s): %s" % (len(FAILURES), FAILURES))
        return 1
    print("ALL TESTS PASSED")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    finally:
        for p in (os.path.join(HERE, "test-slurm.db"), WEIGHTS):
            if os.path.exists(p):
                os.unlink(p)
        tsvdir = os.path.join(HERE, "tsv")
        if os.path.isdir(tsvdir):
            import shutil
            shutil.rmtree(tsvdir)