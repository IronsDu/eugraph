#!/usr/bin/env python3
"""Dump LDBC Interactive query results as JSON for row-value comparison.

The timing benchmark (`bench_ldbc_interactive.py`) only reports row counts; a
plan change can keep the count and change every value.  This script records the
full rows so two binaries / two plan modes can be diffed value by value.

Usage:
    scripts/dump_ldbc_rows.py --queries-dir <dir> --out rows.json [--only ...]

The output is ``{query_stem: {"rows": [...], "ms": [...], "error": null}}``.
Values are JSON-normalised (int, float, str, list, dict, null).  For c12 the
``collect(DISTINCT tag.name)`` list is order-undefined by Cypher; the comparison
script sorts it, the dump keeps the raw order so evidence shows what the engine
actually returned.
"""

from __future__ import annotations

import argparse
import importlib.util
import json
import statistics
import sys
import time
from pathlib import Path

from neo4j import GraphDatabase

HERE = Path(__file__).resolve().parent


def load_bench_module():
    spec = importlib.util.spec_from_file_location("bench_ldbc_interactive", HERE / "bench_ldbc_interactive.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def jsonable(value):
    if isinstance(value, (bool, int, float, str)) or value is None:
        return value
    if isinstance(value, (list, tuple)):
        return [jsonable(v) for v in value]
    if isinstance(value, dict):
        return {str(k): jsonable(v) for k, v in value.items()}
    return str(value)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--queries-dir", required=True)
    ap.add_argument("--uri", default="bolt://127.0.0.1:7688")
    ap.add_argument("--database", default="default")
    ap.add_argument("--person-id", type=int, default=933)
    ap.add_argument("--person1-id", type=int, default=933)
    ap.add_argument("--person2-id", type=int, default=1129)
    ap.add_argument("--warmup", type=int, default=1)
    ap.add_argument("--iters", type=int, default=3)
    ap.add_argument("--timeout", type=float, default=120.0)
    ap.add_argument("--only", default=None)
    ap.add_argument("--skip", default=None)
    ap.add_argument("--override", default=None)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()

    bench = load_bench_module()
    root = Path(args.queries_dir)
    files = bench.queries_in(root)
    if args.only:
        wanted = [s.strip() for s in args.only.split(",")]
        files = [f for f in files if any(w in f.name for w in wanted)]
    if args.skip:
        unwanted = [s.strip() for s in args.skip.split(",")]
        files = [f for f in files if not any(w in f.name for w in unwanted)]

    overrides: dict = {}
    if args.override:
        for item in args.override.split(","):
            if "=" in item:
                k, v = item.split("=", 1)
                overrides[k.strip()] = int(v) if v.strip().lstrip("-").isdigit() else v.strip()

    driver = GraphDatabase.driver(args.uri, connection_timeout=args.timeout + 30)
    out: dict = {}
    rc = 0
    for f in files:
        text = f.read_text()
        params = bench.parse_params(text)
        if "personId" in params:
            params["personId"] = args.person_id
        if "person1Id" in params:
            params["person1Id"] = args.person1_id
        if "person2Id" in params:
            params["person2Id"] = args.person2_id
        for key, value in overrides.items():
            if key in params:
                params[key] = value
        entry = {"params": params, "rows": [], "ms": [], "error": None}
        attempts = [params]
        if "personId" in params:
            attempts.append(dict(params, personId=str(params["personId"])))
        for attempt in attempts:
            entry["rows"], entry["ms"], entry["error"] = [], [], None
            try:
                with driver.session(database=args.database) as s:
                    for _ in range(args.warmup):
                        list(s.run(text, **attempt))
                    for _ in range(args.iters):
                        t0 = time.perf_counter()
                        rows = list(s.run(text, **attempt))
                        entry["ms"].append((time.perf_counter() - t0) * 1000)
                    entry["rows"] = [[jsonable(v) for v in r.values()] for r in rows]
                break
            except Exception as exc:  # noqa: BLE001 - report, never hide
                entry["error"] = f"{type(exc).__name__}: {str(exc).splitlines()[0][:160]}"
                entry["ms"] = []
        if entry["error"]:
            rc = 1
        ms = entry["ms"]
        print(
            f"{f.stem:34s} rows={len(entry['rows']):4d} "
            f"min={min(ms):8.2f}median={statistics.median(ms):8.2f}" if ms else f"{f.stem:34s} ERROR {entry['error']}",
            flush=True,
        )
        out[f.stem] = entry
    driver.close()
    Path(args.out).write_text(json.dumps(out, indent=1, ensure_ascii=False, sort_keys=True))
    print(f"wrote {args.out}")
    return rc


if __name__ == "__main__":
    raise SystemExit(main())
