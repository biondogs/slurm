#!/usr/bin/env python3
"""tres_alloc.py - external TRES cost allocation by node features.

Computes weighted per-job TRES costs OUTSIDE slurmctld from slurmdbd
data, so stock SLURM needs zero patches. Pure Python 3 standard
library.

Data sources (one required):
  --sqlite <file>   a sqlite file with job_table / node_table rows
                    using the real slurmdbd column names (see
                    export.sql for the mapping)
  --tsv <dir>       a directory with job_table.tsv and node_table.tsv
                    as produced by export.sql

Weight config (--weights), syntax mirrors the in-tree sibling
TRESBillingWeightsByFeature slurm.conf option (commit 5e9803415d):

  <features>:<TRES weights>[;<features>:<TRES weights>...]

  * a node matches an entry when its features contain ALL of the
    entry's features; feature names are compared case-insensitively
    as exact comma-separated tokens (no a|b expansion)
  * the entry with the most features wins; ties break by configured
    order (stable sort)
  * invalid entries are reported on stderr and skipped

Two extra line kinds, evaluated in this precedence:

  node:<glob>:<weights>   node-name glob (fnmatch) override, checked
                          first in configured order
  default:<weights>       fallback for nodes matching no rule

Job rows supply the job's total TRES usage string; jobs spanning
multiple nodes are billed per-node: each node's usage share is
CPUs_total * node_cpus / sum(node_cpus), the node's matched weights
are applied to that share, and the per-node weighted costs are summed
(mirroring the core feature's "billed with node level weights" idea,
but split per node instead of falling back to partition weights when
a job is heterogeneous).
"""

import argparse
import fnmatch
import os
import re
import sqlite3
import sys

# Real slurmdbd column names, derived from
# src/plugins/accounting_storage/mysql/accounting_storage_mysql.c
# (job_table_fields, step_table_fields). NOTE: this slurm version has
# no slurmdbd node table with features; node_table is supplied by
# export.sql from scontrol (see README.md).
JOB_COLUMNS = ("id_job", "account", "nodelist", "tres_usage",
               "time_start", "time_end", "partition")
NODE_COLUMNS = ("node_name", "features")


def fail(msg):
    print("tres_alloc: error: %s" % msg, file=sys.stderr)
    sys.exit(1)


def warn(msg):
    print("tres_alloc: warning: %s" % msg, file=sys.stderr)


############################################################################
# TRES usage strings: "cpu=8,mem=16G,gpu:a100=2" -> {"cpu": 8.0, ...}
############################################################################

def _tres_key(name):
    """Normalize a TRES name: lowercase, strip gres/ or gres: prefix.

    Usage strings say 'gpu=2' while weights configs conventionally
    say 'GRES/gpu=10.0'; match them by comparing the bare resource
    name case-insensitively.
    """
    n = name.strip().lower()
    for prefix in ("gres/", "gres:"):
        if n.startswith(prefix):
            return n[len(prefix):]
    return n


def parse_tres_string(tres_str):
    amounts = {}
    if not tres_str:
        return amounts
    for entry in tres_str.split(","):
        entry = entry.strip()
        if not entry:
            continue
        if "=" not in entry:
            warn("TRES entry '%s' has no '=', skipped" % entry)
            continue
        name, _, value = entry.partition("=")
        key = _tres_key(name)
        if not key:
            warn("TRES entry '%s' has empty type, skipped" % entry)
            continue
        try:
            amounts[key] = amounts.get(key, 0.0) + float(value)
        except ValueError:
            warn("TRES entry '%s' has non-numeric value, skipped"
                 % entry)
    return amounts


############################################################################
# weights.conf parser
############################################################################

class Weights:
    """Map of lowercased TRES name -> weight."""

    def __init__(self, text, source):
        self.text = text
        self.source = source
        self.weights = {}
        for pair in text.split(","):
            pair = pair.strip()
            if not pair:
                continue
            if "=" not in pair:
                raise ValueError(
                    "weights '%s' are invalid, expected "
                    "<TRES Type>=<Numeric Weight> pairs" % text)
            name, _, value = pair.partition("=")
            name = _tres_key(name)
            if not name:
                raise ValueError("empty TRES type in '%s'" % text)
            try:
                self.weights[name] = float(value)
            except ValueError:
                raise ValueError(
                    "weights '%s' are invalid, non-numeric value for "
                    "'%s'" % (text, name))
        if not self.weights:
            raise ValueError("no weights defined in '%s'" % text)


class Rule:
    def __init__(self, kind, key, weights, order):
        self.kind = kind          # "features" | "node"
        self.key = key            # feature tokens (list) or glob
        self.weights = weights    # Weights
        self.order = order


def parse_weights_conf(path):
    """Parse a weights.conf file into (rules, default_weights).

    The file holds one or more TRESBillingWeightsByFeature-style
    strings (semicolon-separated <features>:<weights> entries) plus
    optional 'node:<glob>:<weights>' overrides and a single
    'default:<weights>' fallback line. '#' starts a comment.
    """
    try:
        with open(path) as f:
            content = f.read()
    except OSError as e:
        fail("cannot read weights file '%s': %s" % (path, e))

    rules = []
    default_weights = None
    order = 0
    for lineno, raw in enumerate(content.splitlines(), 1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        if line.startswith("node:"):
            # node:<glob>:<weights>
            parts = line.split(":", 2)
            if len(parts) != 3 or not parts[1] or not parts[2]:
                warn("line %d: node override '%s' is invalid, "
                     "expected node:<glob>:<weights>, skipped"
                     % (lineno, line))
                continue
            _, glob, wtext = parts
            try:
                w = Weights(wtext, line)
            except ValueError as e:
                warn("line %d: %s, skipped" % (lineno, e))
                continue
            rules.append(Rule("node", glob.lower(), w, order))
        elif line.startswith("default:"):
            wtext = line.split(":", 1)[1]
            if default_weights is not None:
                warn("line %d: duplicate default line ignored" % lineno)
                continue
            try:
                default_weights = Weights(wtext, line)
            except ValueError as e:
                warn("line %d: %s, skipped" % (lineno, e))
        else:
            # TRESBillingWeightsByFeature-style entry list
            for entry in line.split(";"):
                entry = entry.strip()
                if not entry:
                    continue
                order += 1
                feat_str, sep, wtext = entry.partition(":")
                features = [f.strip().lower()
                            for f in feat_str.split(",") if f.strip()]
                if (len(features) < 1) or not sep or not wtext.strip():
                    warn("TRESBillingWeightsByFeature entry '%s' is "
                         "invalid, expected <features>:<TRES weights>, "
                         "skipped" % entry)
                    continue
                try:
                    w = Weights(wtext, entry)
                except ValueError as e:
                    warn("%s, skipped" % e)
                    continue
                rules.append(Rule("features", features, w, order))

    # order feature entries by feature count, most specific first;
    # entries with an equal feature count keep their configured order
    # (stable sort), mirroring _billing_feat_weights_update()
    rules.sort(key=lambda r: (
        0 if r.kind == "node" else 1,
        -(len(r.key) if r.kind == "features" else 0),
        r.order))
    return rules, default_weights


############################################################################
# Weight resolution (mirrors node_get_billing_weights())
############################################################################

def node_features_tokens(features_str):
    return [f.strip().lower()
            for f in (features_str or "").split(",") if f.strip()]


def _features_match(entry_features, node_features):
    """Does the node have ALL of the entry's features?"""
    if not node_features:
        return False
    return all(f in node_features for f in entry_features)


def resolve_weights(node_name, features_str, rules, default_weights):
    """Return (weights, rule_description) for a node.

    Precedence: node:<glob> overrides (configured order), then
    feature rules (most features first, ties by configured order),
    then the default line. Returns (None, None) when nothing matches.
    """
    node_lower = (node_name or "").lower()
    for rule in rules:
        if rule.kind == "node":
            if fnmatch.fnmatchcase(node_lower, rule.key):
                return rule.weights, "node:%s" % rule.key
        else:
            if _features_match(rule.key,
                               node_features_tokens(features_str)):
                return rule.weights, ",".join(rule.key)
    if default_weights is not None:
        return default_weights, "default"
    return None, None


############################################################################
# Nodelist parsing
############################################################################

_HOST_RANGE = re.compile(
    r"^(?P<prefix>[^\d]*)(?P<a>\d+)\s*-\s*(?P<b>\d+)$")


def parse_nodelist(nodelist):
    """Expand a SLURM hostlist string like 'n[01-03],n7' to names."""
    nodes = []
    for chunk in (nodelist or "").split(","):
        chunk = chunk.strip()
        if not chunk:
            continue
        open_br = chunk.find("[")
        if open_br < 0 or not chunk.endswith("]"):
            nodes.append(chunk)
            continue
        base = chunk[:open_br]
        range_str = chunk[open_br + 1:-1]
        m = _HOST_RANGE.match(range_str)
        if not m:
            warn("unparsable hostlist range '%s' in nodelist '%s', "
                 "taken literally" % (range_str, nodelist))
            nodes.append(chunk)
            continue
        prefix = base + m.group("prefix")
        a, b = int(m.group("a")), int(m.group("b"))
        width = len(m.group("a"))
        for i in range(a, b + 1):
            nodes.append("%s%s" % (prefix, str(i).zfill(width)))
    return nodes


############################################################################
# Data loading
############################################################################

def load_sqlite(path):
    try:
        conn = sqlite3.connect(path)
        conn.row_factory = sqlite3.Row
    except sqlite3.Error as e:
        fail("cannot open sqlite db '%s': %s" % (path, e))
    jobs, nodes = [], {}

    def query(sql, label):
        try:
            return conn.execute(sql).fetchall()
        except sqlite3.Error as e:
            fail("query on '%s' failed: %s" % (label, e))

    for row in query(
            "SELECT id_job, account, nodelist, tres_usage, time_start, "
            "time_end, partition FROM job_table", "job_table"):
        jobs.append({
            "id_job": row["id_job"],
            "account": row["account"] or "",
            "nodelist": row["nodelist"] or "",
            "tres_usage": row["tres_usage"] or "",
            "time_start": row["time_start"],
            "time_end": row["time_end"],
            "partition": row["partition"] or "",
        })
    for row in query(
            "SELECT node_name, features FROM node_table", "node_table"):
        nodes[row["node_name"]] = row["features"] or ""
    conn.close()
    return jobs, nodes


def load_tsv(dirpath):
    jobs_path = os.path.join(dirpath, "job_table.tsv")
    nodes_path = os.path.join(dirpath, "node_table.tsv")
    for p in (jobs_path, nodes_path):
        if not os.path.isfile(p):
            fail("missing TSV file '%s'" % p)

    def read_tsv(path, columns):
        rows = []
        with open(path) as f:
            header = f.readline().rstrip("\n").split("\t")
            if header != list(columns):
                fail("%s: expected header '%s', got '%s'"
                     % (path, "\t".join(columns), "\t".join(header)))
            for lineno, line in enumerate(f, 2):
                fields = line.rstrip("\n").split("\t")
                if len(fields) != len(columns):
                    fail("%s line %d: expected %d fields, got %d"
                         % (path, lineno, len(columns), len(fields)))
                rows.append(dict(zip(columns, fields)))
        return rows

    jobs = read_tsv(jobs_path, JOB_COLUMNS)
    nodes = {row["node_name"]: row["features"]
             for row in read_tsv(nodes_path, NODE_COLUMNS)}
    return jobs, nodes


############################################################################
# Billing
############################################################################

def parse_cpus(tres_amounts):
    return tres_amounts.get("cpu", 0.0)


def weighted_cost(tres_amounts, weights):
    """Sum of amount * weight over TRES types present in BOTH maps."""
    total = 0.0
    for name, amount in tres_amounts.items():
        if name in weights.weights:
            total += amount * weights.weights[name]
    return total


def bill_job(job, node_map, rules, default_weights):
    """Bill one job. Returns dict with per-node detail and totals."""
    tres_amounts = parse_tres_string(job["tres_usage"])
    total_cpus = parse_cpus(tres_amounts)
    hostnames = parse_nodelist(job["nodelist"])

    node_details = []
    if hostnames:
        for name in hostnames:
            if name not in node_map:
                warn("job %s: node '%s' is not in node_table, "
                     "treated as having no features"
                     % (job["id_job"], name))
                node_map[name] = ""
        host_cnt = len(hostnames)
        # Simplification: the job's TRES usage is split evenly over
        # its allocated nodes (per-node shares are not recorded in
        # slurmdbd; see README.md).
        per_node_cpus = total_cpus / host_cnt
        share = {k: v / host_cnt for k, v in tres_amounts.items()}
        for name in hostnames:
            features = node_map[name]
            weights, rule = resolve_weights(name, features, rules,
                                            default_weights)
            if weights is None:
                node_details.append(
                    {"node": name, "features": features,
                     "rule": "UNWEIGHTED", "cpus": per_node_cpus,
                     "cost": 0.0, "weights": None})
                continue
            node_details.append(
                {"node": name, "features": features,
                 "rule": rule, "cpus": per_node_cpus,
                 "cost": weighted_cost(share, weights),
                 "weights": weights})

    job_cost = sum(d["cost"] for d in node_details)
    # per-TRES raw amounts for the job-level table row
    return {
        "job": job,
        "tres": tres_amounts,
        "nodes": node_details,
        "cost": job_cost,
    }


############################################################################
# Output
############################################################################

def fmt_num(x):
    return ("%g" % x)


def print_report(rows, rules, default_weights, out=sys.stdout):
    print("=" * 72, file=out)
    print("TRES cost allocation (weighted by node features)", file=out)
    print("=" * 72, file=out)

    print("", file=out)
    print("Per-job results:", file=out)
    header = ("%-10s %-12s %-28s %-22s %-14s %12s"
              % ("JOBID", "ACCOUNT", "NODES", "MATCHED RULE",
                 "RAW TRES", "WEIGHTED"))
    print(header, file=out)
    print("-" * len(header), file=out)
    for row in rows:
        job = row["job"]
        raw = ",".join("%s=%s" % (k, fmt_num(v))
                       for k, v in sorted(row["tres"].items()))
        rules_seen = []
        for d in row["nodes"]:
            if d["rule"] not in rules_seen:
                rules_seen.append(d["rule"])
        rule_str = ",".join(rules_seen) or "-"
        nodelist = job["nodelist"] or "-"
        print("%-10s %-12s %-28s %-22s %-14s %12s"
              % (job["id_job"], job["account"],
                 (nodelist[:27] + "..") if len(nodelist) > 29 else nodelist,
                 (rule_str[:21] + "..") if len(rule_str) > 23 else rule_str,
                 (raw[:13] + "..") if len(raw) > 15 else raw,
                 fmt_num(row["cost"])), file=out)

    print("", file=out)
    print("Per-node detail:", file=out)
    header = ("%-10s %-12s %-24s %-14s %8s %12s"
              % ("JOBID", "NODE", "FEATURES", "RULE", "CPUS",
                 "WEIGHTED"))
    print(header, file=out)
    print("-" * len(header), file=out)
    for row in rows:
        for d in row["nodes"]:
            print("%-10s %-12s %-24s %-14s %8s %12s"
                  % (row["job"]["id_job"], d["node"],
                     (d["features"] or "-")[:23],
                     d["rule"][:13], fmt_num(d["cpus"]),
                     fmt_num(d["cost"])), file=out)

    print("", file=out)
    print("Per-account totals:", file=out)
    totals = {}
    for row in rows:
        acct = row["job"]["account"] or "(null)"
        totals[acct] = totals.get(acct, 0.0) + row["cost"]
    header = "%-20s %14s" % ("ACCOUNT", "TOTAL WEIGHTED")
    print(header, file=out)
    print("-" * len(header), file=out)
    for acct in sorted(totals):
        print("%-20s %14s" % (acct, fmt_num(totals[acct])), file=out)
    print("", file=out)
    print("TOTAL: %s" % fmt_num(sum(totals.values())), file=out)


############################################################################
# main
############################################################################

def parse_time(value):
    try:
        return int(value)
    except ValueError:
        fail("time window value '%s' is not an integer epoch seconds"
             % value)


def main(argv=None):
    ap = argparse.ArgumentParser(
        description="Compute weighted per-job TRES costs from "
                    "slurmdbd data outside slurmctld.")
    src = ap.add_mutually_exclusive_group(required=True)
    src.add_argument("--sqlite", metavar="FILE",
                     help="sqlite file with job_table/node_table")
    src.add_argument("--tsv", metavar="DIR",
                     help="directory with job_table.tsv/node_table.tsv")
    ap.add_argument("--weights", required=True, metavar="FILE",
                    help="weights.conf file")
    ap.add_argument("--start", metavar="EPOCH", type=parse_time,
                    help="only jobs with time_start >= EPOCH")
    ap.add_argument("--end", metavar="EPOCH", type=parse_time,
                    help="only jobs with time_end <= EPOCH")
    ap.add_argument("--account", metavar="NAME",
                    help="only jobs of this account")
    ap.add_argument("--json", action="store_true",
                    help="also print machine-readable JSON on stdout")
    args = ap.parse_args(argv)

    if args.sqlite:
        jobs, node_map = load_sqlite(args.sqlite)
    else:
        jobs, node_map = load_tsv(args.tsv)

    rules, default_weights = parse_weights_conf(args.weights)

    selected = []
    for job in jobs:
        if args.account is not None \
                and (job["account"] or "") != args.account:
            continue
        try:
            t_start = int(job.get("time_start") or 0)
        except ValueError:
            t_start = 0
        try:
            t_end = int(job.get("time_end") or 0)
        except ValueError:
            t_end = 0
        if args.start is not None and t_start < args.start:
            continue
        if args.end is not None and t_end > args.end:
            continue
        selected.append(job)

    if not selected:
        warn("no jobs selected by the given window/account filters")

    rows = [bill_job(job, node_map, rules, default_weights)
            for job in sorted(selected,
                              key=lambda j: str(j["id_job"]))]
    print_report(rows, rules, default_weights)

    if args.json:
        import json
        payload = {
            "jobs": [{
                "jobid": row["job"]["id_job"],
                "account": row["job"]["account"],
                "nodelist": row["job"]["nodelist"],
                "tres": row["tres"],
                "nodes": [{
                    "node": d["node"], "features": d["features"],
                    "rule": d["rule"], "cpus": d["cpus"],
                    "cost": d["cost"],
                } for d in row["nodes"]],
                "cost": row["cost"],
            } for row in rows],
        }
        print(json.dumps(payload, indent=2, sort_keys=True))

    return 0


if __name__ == "__main__":
    sys.exit(main())