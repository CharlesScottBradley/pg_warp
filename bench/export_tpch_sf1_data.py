#!/usr/bin/env python3
from __future__ import annotations
"""
Export TPC-H SF1 CSVs, lineitem.parquet, and a deterministic 50,000 x 128D
REAL[] embedding CSV (vec_bench.csv) into an ephemeral benchmark data directory.

Copyright (c) 2026 Charles Scott Bradley
Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
"""

import argparse
import math
from pathlib import Path

TABLES = ["region", "nation", "supplier", "part", "partsupp", "customer", "orders", "lineitem"]


def write_vec_bench_csv(path: Path, n_rows: int = 50000, dim: int = 128) -> None:
    # Deterministic LCG-like fast generator producing PostgreSQL real[] literals: "{v0,v1,...}"
    base = [round(math.sin((i + 1) * 0.37) * 0.5, 4) for i in range(dim)]
    with path.open("w", encoding="utf-8", buffering=1 << 20) as f:
        f.write("id,cat,vec\n")
        for r in range(1, n_rows + 1):
            cat = r % 10
            h = (r * 2654435761) & 0xFFFFFFFF
            shift = ((h >> 8) % 997) * 0.0005 - 0.25
            sign = 1.0 if (h & 1) == 0 else -1.0
            rot = (h >> 17) & 127
            vals = ",".join(
                f"{(base[(i + rot) & 127] * sign + shift + ((r % 97) * 0.0001 if i == 0 else 0.0)):.4f}"
                for i in range(dim)
            )
            f.write(f'{r},{cat},"{{{vals}}}"\n')


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out-dir", required=True, help="Output directory for CSV/Parquet files")
    ap.add_argument("--duckdb", default="", help="Optional existing read-only tpch_sf1.duckdb path")
    ap.add_argument("--vec-rows", type=int, default=50000)
    ap.add_argument("--vec-dim", type=int, default=128)
    args = ap.parse_args()

    import duckdb

    out_dir = Path(args.out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    if args.duckdb:
        con = duckdb.connect(args.duckdb, read_only=True)
    else:
        con = duckdb.connect(":memory:")
        con.execute("INSTALL tpch; LOAD tpch; CALL dbgen(sf=1);")

    for tbl in TABLES:
        csv_out = out_dir / f"{tbl}.csv"
        if not csv_out.exists():
            con.execute(f"COPY {tbl} TO '{csv_out}' (HEADER, DELIMITER ',');")
            print(f"  exported {tbl}.csv")

    pq_out = out_dir / "lineitem.parquet"
    if not pq_out.exists():
        con.execute(f"COPY lineitem TO '{pq_out}' (FORMAT PARQUET, COMPRESSION ZSTD);")
        print("  exported lineitem.parquet")
    con.close()

    vec_out = out_dir / "vec_bench.csv"
    if not vec_out.exists():
        write_vec_bench_csv(vec_out, args.vec_rows, args.vec_dim)
        print(f"  generated vec_bench.csv ({args.vec_rows} x {args.vec_dim}D)")


if __name__ == "__main__":
    main()
