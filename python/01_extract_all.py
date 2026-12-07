"""Batch-extract L3 competing-risks samples and latency simulations for all 30 sessions."""

from concurrent.futures import ProcessPoolExecutor, as_completed
import glob
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RAW_DIR = "/Users/bohanhou/safproject/data/raw/XNAS.ITCH/SPY/XNAS-20261128-3LU87XLE4D"
OUT_DIR = os.path.join(ROOT, "data_out")
BIN = os.path.join(ROOT, "build", "dbn_pipeline")


def run_one(dbn_path: str) -> str:
    base = os.path.basename(dbn_path)
    # e.g. xnas-itch-20261016.mbo.dbn.zst -> 2026-10-16
    ymd = base.split("-")[2].split(".")[0]
    date_str = f"{ymd[:4]}-{ymd[4:6]}-{ymd[6:8]}"
    s_out = os.path.join(OUT_DIR, f"{date_str}_samples.csv")
    l_out = os.path.join(OUT_DIR, f"{date_str}_latency.csv")
    if os.path.exists(s_out) and os.path.exists(l_out):
        return f"[{date_str}] skipped (already exists)"

    res = subprocess.run(
        [BIN, "extract", dbn_path, OUT_DIR, "xnas"],
        capture_output=True,
        text=True,
        check=True,
    )
    return res.stdout.strip()


def main() -> None:
    os.makedirs(OUT_DIR, exist_ok=True)
    files = sorted(glob.glob(os.path.join(RAW_DIR, "*.mbo.dbn.zst")))
    valid = [f for f in files if os.path.getsize(f) > 10_000_000]
    print(f"Found {len(valid)} valid trading sessions (>10MB).")

    with ProcessPoolExecutor(max_workers=6) as pool:
        futs = [pool.submit(run_one, p) for p in valid]
        for fut in as_completed(futs):
            print(fut.result(), flush=True)


if __name__ == "__main__":
    main()
