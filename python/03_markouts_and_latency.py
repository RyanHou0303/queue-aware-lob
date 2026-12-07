"""Short-horizon post-fill markout (adverse selection) & wire-to-matching-engine latency analysis."""

import glob
import os
import numpy as np
import pandas as pd
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DATA_DIR = os.path.join(ROOT, "data_out")
RES_DIR = os.path.join(ROOT, "results")


def analyze_post_fill_markouts() -> None:
    oos = pd.read_parquet(os.path.join(RES_DIR, "oos_predictions.parquet"))
    fills = oos[oos["event_type"] == 1].copy()

    # Decompose markout(tau) = spread_capture + adverse_selection(tau)
    s = fills["side_sign"]
    fills["spread_capture_ticks"] = s * (fills["mid_before_fill"] - fills["fill_px"]) / 0.01
    for tau in ["10ms", "50ms", "100ms", "500ms", "1s", "5s"]:
        fills[f"adv_sel_{tau}"] = fills[f"mo_{tau}"] - fills["spread_capture_ticks"]

    # 1. Markout stratified by Queue Position quartile
    fills["queue_quartile"] = pd.qcut(
        fills["queue_rel_pos"].rank(method="first"),
        q=4,
        labels=["Q1 (Front)", "Q2", "Q3", "Q4 (Back)"],
    )
    q_summary = fills.groupby("queue_quartile", observed=True).agg(
        n_fills=("order_id", "count"),
        avg_queue_ahead=("queue_ahead", "mean"),
        spread_capture=("spread_capture_ticks", "mean"),
        mo_10ms=("mo_10ms", "mean"),
        mo_100ms=("mo_100ms", "mean"),
        mo_1s=("mo_1s", "mean"),
        mo_5s=("mo_5s", "mean"),
        adv_sel_100ms=("adv_sel_100ms", "mean"),
    )
    print("\n=== OOS Post-Fill Markouts (ticks) by Queue Position ===")
    print(q_summary.round(4).to_string())
    q_summary.to_csv(os.path.join(RES_DIR, "markout_by_queue.csv"))

    # 2. Markout & Expected PnL stratified by predicted P(Fill) quintile
    oos["p_quintile"] = pd.qcut(
        oos["p_fill_aware"].rank(method="first"),
        q=5,
        labels=["P1 (Lowest)", "P2", "P3", "P4", "P5 (Highest)"],
    )
    p_summary = oos.groupby("p_quintile", observed=True).agg(
        n_orders=("order_id", "count"),
        pred_p_fill=("p_fill_aware", "mean"),
        realized_fill_rate=("event_type", lambda x: (x == 1).mean()),
        mo_100ms_cond_fill=("mo_100ms", "mean"),
        mo_1s_cond_fill=("mo_1s", "mean"),
    )
    p_summary["expected_mo_100ms_per_order"] = (
        p_summary["realized_fill_rate"] * p_summary["mo_100ms_cond_fill"]
    )
    print("\n=== OOS Fill Rate & Conditional Markout by Predicted Fill Prob ===")
    print(p_summary.round(4).to_string())
    p_summary.to_csv(os.path.join(RES_DIR, "markout_by_pfill.csv"))
    return q_summary


def analyze_latency_sensitivity() -> pd.DataFrame:
    paths = sorted(glob.glob(os.path.join(DATA_DIR, "*_latency.csv")))
    lat_df = pd.concat([pd.read_csv(p) for p in paths], ignore_index=True)

    summary = lat_df.groupby("latency_us").agg(
        n_probes=("outcome", "count"),
        fill_rate=("outcome", lambda x: (x == 1).mean()),
        immediate_cross_rate=("arr_status", lambda x: (x == 2).mean()),
        cancel_rate=("outcome", lambda x: (x == 3).mean()),
        pickoff_rate=("picked_off", "mean"),
        avg_queue_degrad=("queue_degrad", "mean"),
        mo_100ms=("mo_100ms", "mean"),
        mo_500ms=("mo_500ms", "mean"),
        mo_1s=("mo_1s", "mean"),
    )
    print("\n=== 30-Session Wire-to-Matching-Engine Latency Sensitivity ===")
    print(summary.round(4).to_string())
    summary.to_csv(os.path.join(RES_DIR, "latency_sensitivity.csv"))
    return summary


def make_plots(q_summary: pd.DataFrame, lat_summary: pd.DataFrame) -> None:
    fig, axes = plt.subplots(1, 2, figsize=(12, 4.8))

    # Left: Post-fill markouts across horizons by Queue Position
    taus = [10, 100, 1000, 5000]
    cols = ["mo_10ms", "mo_100ms", "mo_1s", "mo_5s"]
    for q_label, row in q_summary.iterrows():
        axes[0].plot(taus, [row[c] for c in cols], marker="o", label=str(q_label))
    axes[0].set_xscale("log")
    axes[0].axhline(0.0, color="gray", linestyle="--", linewidth=0.8)
    axes[0].set_xlabel("Post-Fill Horizon (ms, log scale)")
    axes[0].set_ylabel("Markout (ticks)")
    axes[0].set_title("Post-Fill Markouts by Queue Priority")
    axes[0].legend()
    axes[0].grid(alpha=0.3)

    # Right: Latency sensitivity (Pick-off rate & 100ms Markout)
    lats = lat_summary.index.to_numpy()
    ax1 = axes[1]
    ax2 = ax1.twinx()
    l1 = ax1.plot(lats, lat_summary["mo_100ms"], "b-o", label="100ms Markout (ticks)")
    l2 = ax2.plot(lats, 100.0 * lat_summary["pickoff_rate"], "r--s", label="Pick-off Rate (%)")
    ax1.set_xscale("symlog", linthresh=100)
    ax1.set_xlabel("Wire-to-Matching-Engine Latency (us)")
    ax1.set_ylabel("100ms Markout (ticks)", color="b")
    ax2.set_ylabel("Pick-off Rate (%)", color="r")
    ax1.set_title("Execution Sensitivity vs. Latency (30 Sessions)")
    lines = l1 + l2
    labels = [ln.get_label() for ln in lines]
    ax1.legend(lines, labels, loc="best")
    ax1.grid(alpha=0.3)

    fig.tight_layout()
    fig.savefig(os.path.join(RES_DIR, "markout_and_latency.png"), dpi=150)
    plt.close(fig)


def main() -> None:
    os.makedirs(RES_DIR, exist_ok=True)
    q_summary = analyze_post_fill_markouts()
    lat_summary = analyze_latency_sensitivity()
    make_plots(q_summary, lat_summary)


if __name__ == "__main__":
    main()
