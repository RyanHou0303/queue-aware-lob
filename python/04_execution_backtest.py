"""Direction A: Queue-Aware Execution Alpha Backtester (Smart Passive vs. Cross Router)."""

import glob
import json
import os
import numpy as np
import pandas as pd
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from sklearn.ensemble import HistGradientBoostingRegressor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DATA_DIR = os.path.join(ROOT, "data_out")
RES_DIR = os.path.join(ROOT, "results")

TICK = 0.01
MAKER_REBATE_TICKS = 0.20   # $0.0020 / share
TAKER_FEE_TICKS = -0.30     # $0.0030 / share

AGNOSTIC_COLS = [
    "side_sign",
    "spread_ticks",
    "order_qty",
    "dir_l1_imb",
    "dir_l5_imb",
    "dir_micro_skew",
    "dir_ofi_l1_50ms",
    "dir_ofi_l1_100ms",
    "dir_ofi_l1_500ms",
    "dir_ofi_l1_1s",
    "dir_ofi_l5_50ms",
    "dir_ofi_l5_100ms",
    "dir_ofi_l5_500ms",
    "dir_ofi_l5_1s",
    "dir_trade_100ms",
    "dir_trade_1s",
    "cancel_vol_100ms",
    "tod_frac",
]

L3_QUEUE_COLS = [
    "queue_ahead",
    "queue_behind",
    "level_total_qty",
    "queue_rel_pos",
    "log_queue_ahead",
]


def load_l1_execution_dataset() -> pd.DataFrame:
    paths = sorted(glob.glob(os.path.join(DATA_DIR, "*_samples.csv")))
    dfs = [pd.read_csv(p) for p in paths]
    df = pd.concat(dfs, ignore_index=True)

    # Focus on L1 BBO execution decisions with valid terminal book state.
    df = df[df["dist_ticks"] == 0].dropna(subset=["mid_t0", "mid_t5s", "spread_t5s"]).copy()
    df = df[df["spread_ticks"] > 0].reset_index(drop=True)

    s = np.where(df["side"] == "B", 1.0, -1.0)
    df["side_sign"] = s
    df["dir_l1_imb"] = s * df["l1_imbalance"]
    df["dir_l5_imb"] = s * df["l5_imbalance"]
    df["dir_micro_skew"] = s * df["microprice_skew"]
    for col in [
        "ofi_l1_50ms", "ofi_l1_100ms", "ofi_l1_500ms", "ofi_l1_1s",
        "ofi_l5_50ms", "ofi_l5_100ms", "ofi_l5_500ms", "ofi_l5_1s",
    ]:
        df[f"dir_{col}"] = s * df[col]
    df["dir_trade_100ms"] = s * df["signed_trade_100ms"]
    df["dir_trade_1s"] = s * df["signed_trade_1s"]
    df["log_queue_ahead"] = np.log1p(df["queue_ahead"].clip(lower=0))

    # Ground-truth Implementation Shortfall Edge vs Arrival Mid m(t0) (in ticks; higher = better).
    filled = df["event_type"] == 1
    df["edge_cross_gross"] = -0.5 * df["spread_ticks"]
    df["edge_cross_net"] = df["edge_cross_gross"] + TAKER_FEE_TICKS

    passive_fill_edge = s * (df["mid_t0"] - df["fill_px"]) / TICK
    passive_miss_edge = s * (df["mid_t0"] - df["mid_t5s"]) / TICK - 0.5 * df["spread_t5s"]

    df["edge_passive_gross"] = np.where(filled, passive_fill_edge, passive_miss_edge)
    df["edge_passive_net"] = np.where(
        filled,
        passive_fill_edge + MAKER_REBATE_TICKS,
        passive_miss_edge + TAKER_FEE_TICKS,
    )
    return df


def tune_and_apply_router(
    name: str,
    feat_cols: list[str],
    train_df: pd.DataFrame,
    cal_df: pd.DataFrame,
    test_df: pd.DataFrame,
    target_col: str,
) -> tuple[np.ndarray, float]:
    """Fit expected passive advantage E[edge_passive - edge_cross | x], tune cutoff on Calib."""
    y_tr = (train_df[target_col] - train_df[target_col.replace("passive", "cross")]).to_numpy()
    reg = HistGradientBoostingRegressor(
        max_iter=120,
        max_depth=5,
        learning_rate=0.06,
        min_samples_leaf=100,
        l2_regularization=1.0,
        random_state=42,
    )
    reg.fit(train_df[feat_cols].to_numpy(dtype=np.float32), y_tr)

    pred_cal = reg.predict(cal_df[feat_cols].to_numpy(dtype=np.float32))
    e_pas_cal = cal_df[target_col].to_numpy()
    e_crs_cal = cal_df[target_col.replace("passive", "cross")].to_numpy()

    best_th = 0.0
    best_val = -1e9
    for th in np.linspace(-0.30, 0.30, 61):
        post_mask = pred_cal > th
        val = float(np.mean(np.where(post_mask, e_pas_cal, e_crs_cal)))
        if val > best_val:
            best_val = val
            best_th = float(th)

    pred_test = reg.predict(test_df[feat_cols].to_numpy(dtype=np.float32))
    print(f"[{name}] Calib threshold={best_th:+.3f} ticks | OOS post rate={(pred_test > best_th).mean():.2%}")
    return pred_test > best_th, best_th


def evaluate_policy(
    policy_name: str,
    post_mask: np.ndarray,
    test_df: pd.DataFrame,
    cross_gross_ref: float,
    cross_net_ref: float,
) -> tuple[dict, pd.Series]:
    e_gross = np.where(
        post_mask,
        test_df["edge_passive_gross"].to_numpy(),
        test_df["edge_cross_gross"].to_numpy(),
    )
    e_net = np.where(
        post_mask,
        test_df["edge_passive_net"].to_numpy(),
        test_df["edge_cross_net"].to_numpy(),
    )

    avg_mid = float(test_df["mid_t0"].mean())
    gross_ticks = float(np.mean(e_gross))
    net_ticks = float(np.mean(e_net))
    gross_gain_ticks = gross_ticks - cross_gross_ref
    net_gain_ticks = net_ticks - cross_net_ref
    gross_gain_bps = 10000.0 * (gross_gain_ticks * TICK) / avg_mid
    net_gain_bps = 10000.0 * (net_gain_ticks * TICK) / avg_mid

    daily = pd.Series(e_net, index=test_df["session"]).groupby(level=0).mean()
    daily_cross = test_df.groupby("session")["edge_cross_net"].mean()
    daily_diff = daily - daily_cross
    sharpe_daily = (
        float(daily_diff.mean() / daily_diff.std(ddof=1) * np.sqrt(252))
        if daily_diff.std(ddof=1) > 0
        else 0.0
    )

    passive_fills = post_mask & (test_df["event_type"].to_numpy() == 1)
    passive_fill_rate = (
        float(np.sum(passive_fills) / np.sum(post_mask)) if np.sum(post_mask) > 0 else 0.0
    )

    row = {
        "policy": policy_name,
        "post_rate": float(np.mean(post_mask)),
        "passive_fill_rate": passive_fill_rate,
        "gross_edge_ticks": gross_ticks,
        "net_edge_ticks": net_ticks,
        "gross_gain_vs_cross_ticks": gross_gain_ticks,
        "net_gain_vs_cross_ticks": net_gain_ticks,
        "gross_gain_bps": gross_gain_bps,
        "net_gain_bps": net_gain_bps,
        "oos_win_days": f"{int((daily_diff > 0).sum())}/{len(daily_diff)}",
        "ann_ir_vs_cross": sharpe_daily,
    }
    return row, daily


def main() -> None:
    os.makedirs(RES_DIR, exist_ok=True)
    df = load_l1_execution_dataset()
    sessions = sorted(df["session"].unique())
    n_tr = min(18, len(sessions) - 12) if len(sessions) >= 24 else int(len(sessions) * 0.6)
    n_cal = min(5, len(sessions) - n_tr - 1)
    tr_df = df[df["session"].isin(set(sessions[:n_tr]))].reset_index(drop=True)
    cal_df = df[df["session"].isin(set(sessions[n_tr : n_tr + n_cal]))].reset_index(drop=True)
    te_df = df[df["session"].isin(set(sessions[n_tr + n_cal :]))].reset_index(drop=True)

    print(
        f"L1 Execution Backtest -> Train: {len(tr_df):,} | "
        f"Calib: {len(cal_df):,} | Blind OOS Test: {len(te_df):,} ({len(sessions) - n_tr - n_cal}d)"
    )

    post_agn_gross, _ = tune_and_apply_router(
        "Agnostic-Gross", AGNOSTIC_COLS, tr_df, cal_df, te_df, "edge_passive_gross"
    )
    post_awr_gross, _ = tune_and_apply_router(
        "QueueAware-Gross", AGNOSTIC_COLS + L3_QUEUE_COLS, tr_df, cal_df, te_df, "edge_passive_gross"
    )
    post_agn_net, _ = tune_and_apply_router(
        "Agnostic-Net", AGNOSTIC_COLS, tr_df, cal_df, te_df, "edge_passive_net"
    )
    post_awr_net, _ = tune_and_apply_router(
        "QueueAware-Net", AGNOSTIC_COLS + L3_QUEUE_COLS, tr_df, cal_df, te_df, "edge_passive_net"
    )

    cross_gross_ref = float(te_df["edge_cross_gross"].mean())
    cross_net_ref = float(te_df["edge_cross_net"].mean())

    n_te = len(te_df)
    policies = [
        ("Always Cross", np.zeros(n_te, dtype=bool)),
        ("Always Passive (5s)", np.ones(n_te, dtype=bool)),
        ("Queue-Agnostic Router (Net)", post_agn_net),
        ("Queue-Aware Router (Net)", post_awr_net),
        ("Queue-Agnostic Router (Gross)", post_agn_gross),
        ("Queue-Aware Router (Gross)", post_awr_gross),
    ]

    rows = []
    daily_curves = {}
    for pname, mask in policies:
        r, d_net = evaluate_policy(pname, mask, te_df, cross_gross_ref, cross_net_ref)
        rows.append(r)
        if "(Gross)" not in pname:
            daily_curves[pname] = d_net

    summary = pd.DataFrame(rows)
    print("\n=== Blind OOS Execution Alpha Backtest (ticks vs Arrival Mid) ===")
    print(summary.round(4).to_string(index=False))
    summary.to_csv(os.path.join(RES_DIR, "execution_backtest.csv"), index=False)

    # Plot daily net edge across the 7 blind OOS sessions + cumulative savings
    fig, axes = plt.subplots(1, 2, figsize=(12, 4.6))
    for pname, ser in daily_curves.items():
        axes[0].plot(ser.index, ser.values, marker="o", label=pname)
    axes[0].set_title("Daily Net Execution Edge vs. Arrival Mid (OOS)")
    axes[0].set_ylabel("Net Edge (ticks / share; higher = cheaper)")
    axes[0].tick_params(axis="x", rotation=30)
    axes[0].legend(fontsize=8)
    axes[0].grid(alpha=0.3)

    names = ["Always\nCross", "Always\nPassive", "Agnostic\nRouter", "Queue-Aware\nRouter"]
    vals = [
        summary.loc[summary["policy"] == p, "net_gain_bps"].values[0]
        for p in [
            "Always Cross",
            "Always Passive (5s)",
            "Queue-Agnostic Router (Net)",
            "Queue-Aware Router (Net)",
        ]
    ]
    colors = ["gray", "#d95f02", "#1b9e77", "#7570b3"]
    axes[1].bar(names, vals, color=colors)
    axes[1].axhline(0.0, color="black", linewidth=0.8)
    axes[1].set_title("Net Execution Cost Savings vs. Always Cross (bps)")
    axes[1].set_ylabel("Execution Alpha (bps)")
    axes[1].grid(axis="y", alpha=0.3)

    fig.tight_layout()
    fig.savefig(os.path.join(RES_DIR, "execution_backtest.png"), dpi=150)
    plt.close(fig)

    with open(os.path.join(RES_DIR, "execution_backtest.json"), "w") as f:
        json.dump(rows, f, indent=2)


if __name__ == "__main__":
    main()
