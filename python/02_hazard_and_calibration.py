"""Competing-risks discrete-time hazard model, queue-agnostic baseline, and chronological calibration."""

import glob
import json
import os
import numpy as np
import pandas as pd
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from sklearn.calibration import calibration_curve
from sklearn.ensemble import HistGradientBoostingClassifier
from sklearn.isotonic import IsotonicRegression
from sklearn.metrics import brier_score_loss, log_loss, roc_auc_score

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DATA_DIR = os.path.join(ROOT, "data_out")
RES_DIR = os.path.join(ROOT, "results")

# Discrete hazard intervals in ms up to horizon H = 5000ms (5s).
BIN_EDGES_MS = [0.0, 50.0, 200.0, 500.0, 1000.0, 2000.0, 5000.0]

AGNOSTIC_COLS = [
    "side_sign",
    "spread_ticks",
    "l1_imbalance",
    "l5_imbalance",
    "microprice_skew",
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

QUEUE_COLS = [
    "dist_ticks",
    "order_qty",
    "queue_ahead",
    "queue_behind",
    "level_total_qty",
    "queue_rel_pos",
    "log_queue_ahead",
]


def load_all_sessions() -> pd.DataFrame:
    paths = sorted(glob.glob(os.path.join(DATA_DIR, "*_samples.csv")))
    dfs = [pd.read_csv(p) for p in paths]
    df = pd.concat(dfs, ignore_index=True)

    # Align directional features with order's own side (+1 Bid, -1 Ask).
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

    # Replace raw imbalances with directional ones in AGNOSTIC_COLS list?
    # Keep both raw and directional cleanly:
    return df


def expand_person_period(df: pd.DataFrame, feat_cols: list[str]) -> tuple[np.ndarray, np.ndarray]:
    """Expand each order sample into discrete hazard intervals up to its event/censoring time."""
    n_bins = len(BIN_EDGES_MS) - 1
    t = df["time_to_event_ms"].to_numpy()
    ev = df["event_type"].to_numpy()  # 0=censored, 1=fill, 2=cancel
    x_base = df[feat_cols].to_numpy(dtype=np.float32)

    x_parts = []
    y_parts = []
    for b in range(n_bins):
        lo, hi = BIN_EDGES_MS[b], BIN_EDGES_MS[b + 1]
        # Order is at risk in bin b if it survived past lo (or lo==0).
        at_risk = (t > lo) if b > 0 else np.ones(len(df), dtype=bool)
        if not np.any(at_risk):
            continue

        x_b = x_base[at_risk]
        bin_feat = np.full((x_b.shape[0], 1), float(b), dtype=np.float32)
        x_parts.append(np.hstack([x_b, bin_feat]))

        t_b = t[at_risk]
        ev_b = ev[at_risk]
        in_bin = (t_b <= hi) & (ev_b > 0)
        y_b = np.where(in_bin, ev_b, 0).astype(np.int32)
        y_parts.append(y_b)

    return np.vstack(x_parts), np.concatenate(y_parts)


def predict_cif_fill(model: HistGradientBoostingClassifier, df: pd.DataFrame, feat_cols: list[str]) -> np.ndarray:
    """Integrate interval cause-specific hazards into Cumulative Incidence Function P(Fill by H)."""
    n_bins = len(BIN_EDGES_MS) - 1
    n = len(df)
    x_base = df[feat_cols].to_numpy(dtype=np.float32)

    surv = np.ones(n, dtype=np.float64)
    cif_fill = np.zeros(n, dtype=np.float64)
    for b in range(n_bins):
        bin_feat = np.full((n, 1), float(b), dtype=np.float32)
        probs = model.predict_proba(np.hstack([x_base, bin_feat]))
        # Class order from sklearn: [0=survive, 1=fill, 2=cancel]
        h_fill = probs[:, 1]
        h_cancel = probs[:, 2]
        cif_fill += surv * h_fill
        surv *= np.clip(1.0 - h_fill - h_cancel, 0.0, 1.0)
    return np.clip(cif_fill, 0.0, 1.0)


def brier_decomposition(y: np.ndarray, p: np.ndarray, n_bins: int = 10) -> dict:
    """Murphy (1973) Brier Score = Reliability - Resolution + Uncertainty."""
    p_bar = float(np.mean(y))
    unc = p_bar * (1.0 - p_bar)
    edges = np.linspace(0.0, 1.0, n_bins + 1)
    rel = 0.0
    res = 0.0
    n = len(y)
    for k in range(n_bins):
        mask = (p >= edges[k]) & (p <= edges[k + 1] if k == n_bins - 1 else p < edges[k + 1])
        nk = int(np.sum(mask))
        if nk == 0:
            continue
        pk = float(np.mean(p[mask]))
        yk = float(np.mean(y[mask]))
        rel += (nk / n) * (pk - yk) ** 2
        res += (nk / n) * (yk - p_bar) ** 2
    return {
        "brier": float(brier_score_loss(y, p)),
        "reliability": rel,
        "resolution": res,
        "uncertainty": unc,
    }


def fit_and_eval(
    name: str,
    feat_cols: list[str],
    train_df: pd.DataFrame,
    cal_df: pd.DataFrame,
    test_df: pd.DataFrame,
) -> tuple[dict, np.ndarray]:
    x_tr, y_tr = expand_person_period(train_df, feat_cols)
    model = HistGradientBoostingClassifier(
        max_iter=150,
        max_depth=6,
        learning_rate=0.06,
        min_samples_leaf=100,
        l2_regularization=1.0,
        categorical_features=[len(feat_cols)],
        random_state=42,
    )
    model.fit(x_tr, y_tr)

    y_cal = (cal_df["event_type"] == 1).astype(int).to_numpy()
    p_cal_raw = predict_cif_fill(model, cal_df, feat_cols)

    # Strict chronological isotonic calibration fitted ONLY on calibration window.
    iso = IsotonicRegression(y_min=1e-5, y_max=1.0 - 1e-5, out_of_bounds="clip")
    iso.fit(p_cal_raw, y_cal)

    y_test = (test_df["event_type"] == 1).astype(int).to_numpy()
    p_test_raw = predict_cif_fill(model, test_df, feat_cols)
    p_test_cal = np.clip(iso.predict(p_test_raw), 1e-5, 1.0 - 1e-5)

    decomp_raw = brier_decomposition(y_test, p_test_raw)
    decomp_cal = brier_decomposition(y_test, p_test_cal)
    metrics = {
        "model": name,
        "n_features": len(feat_cols),
        "oos_fill_rate": float(np.mean(y_test)),
        "raw_brier": decomp_raw["brier"],
        "cal_brier": decomp_cal["brier"],
        "cal_reliability": decomp_cal["reliability"],
        "cal_resolution": decomp_cal["resolution"],
        "cal_uncertainty": decomp_cal["uncertainty"],
        "cal_logloss": float(log_loss(y_test, p_test_cal)),
        "oos_auc": float(roc_auc_score(y_test, p_test_cal)),
    }
    return metrics, p_test_cal


def main() -> None:
    os.makedirs(RES_DIR, exist_ok=True)
    df = load_all_sessions()
    sessions = sorted(df["session"].unique())
    print(f"Loaded {len(df):,} samples across {len(sessions)} sessions: {sessions[0]} .. {sessions[-1]}")

    # Strict chronological split: 18 train / 5 calibration / remaining OOS test
    n_tr = min(18, len(sessions) - 12) if len(sessions) >= 24 else int(len(sessions) * 0.6)
    n_cal = min(5, len(sessions) - n_tr - 1)
    tr_sess = set(sessions[:n_tr])
    cal_sess = set(sessions[n_tr : n_tr + n_cal])
    te_sess = set(sessions[n_tr + n_cal :])

    train_df = df[df["session"].isin(tr_sess)].reset_index(drop=True)
    cal_df = df[df["session"].isin(cal_sess)].reset_index(drop=True)
    test_df = df[df["session"].isin(te_sess)].reset_index(drop=True)
    print(
        f"Chronological split -> Train: {len(tr_sess)}d ({len(train_df):,}) | "
        f"Calib: {len(cal_sess)}d ({len(cal_df):,}) | Test: {len(te_sess)}d ({len(test_df):,})"
    )

    agnostic_feats = AGNOSTIC_COLS + ["dir_l1_imb", "dir_l5_imb", "dir_micro_skew"]
    aware_feats = agnostic_feats + QUEUE_COLS

    m_agn, p_agn = fit_and_eval("queue_agnostic", agnostic_feats, train_df, cal_df, test_df)
    m_awr, p_awr = fit_and_eval("queue_aware", aware_feats, train_df, cal_df, test_df)

    brier_red_pct = 100.0 * (m_agn["cal_brier"] - m_awr["cal_brier"]) / m_agn["cal_brier"]
    print("\n=== OOS Competing-Risks Results ===")
    for m in [m_agn, m_awr]:
        print(
            f"{m['model']:15s} | Brier(cal)={m['cal_brier']:.6f} "
            f"(Rel={m['cal_reliability']:.6f}, Res={m['cal_resolution']:.6f}) | "
            f"LogLoss={m['cal_logloss']:.5f} | AUC={m['oos_auc']:.4f}"
        )
    print(f"OOS Brier reduction (queue_aware vs queue_agnostic): {brier_red_pct:.2f}%")

    # Save OOS predictions for markout stratification
    out_test = test_df.copy()
    out_test["p_fill_agnostic"] = p_agn
    out_test["p_fill_aware"] = p_awr
    out_test.to_parquet(os.path.join(RES_DIR, "oos_predictions.parquet"), index=False)

    with open(os.path.join(RES_DIR, "hazard_metrics.json"), "w") as f:
        json.dump(
            {
                "split": {
                    "train_sessions": sorted(tr_sess),
                    "calib_sessions": sorted(cal_sess),
                    "test_sessions": sorted(te_sess),
                },
                "queue_agnostic": m_agn,
                "queue_aware": m_awr,
                "brier_reduction_pct": brier_red_pct,
            },
            f,
            indent=2,
        )

    # Reliability diagram
    y_test = (test_df["event_type"] == 1).astype(int).to_numpy()
    fig, ax = plt.subplots(figsize=(6, 5))
    ax.plot([0, 1], [0, 1], "k--", label="Perfect calibration")
    for label, p in [("Queue-Agnostic", p_agn), ("Queue-Aware (L3)", p_awr)]:
        prob_true, prob_pred = calibration_curve(y_test, p, n_bins=12, strategy="quantile")
        ax.plot(prob_pred, prob_true, marker="o", label=label)
    ax.set_xlabel("Predicted Fill Probability (Calibrated)")
    ax.set_ylabel("Empirical Fill Frequency")
    ax.set_title(f"OOS Calibration Curve (Brier Reduction: {brier_red_pct:.2f}%)")
    ax.legend()
    ax.grid(alpha=0.3)
    fig.tight_layout()
    fig.savefig(os.path.join(RES_DIR, "calibration_curve.png"), dpi=150)
    plt.close(fig)


if __name__ == "__main__":
    main()
