# Queue-Aware Fill Probability, Adverse Selection & Execution Alpha

High-performance C++20 / Python microstructure research pipeline for deterministic Level-3 (L3) limit order book reconstruction, discrete-time competing-risks fill probability modeling, post-fill markout (adverse selection) decomposition, wire-to-matching-engine latency sensitivity simulation, and Implementation Shortfall execution routing.

Evaluated across **30 trading sessions** of Databento Market-by-Order (`MBO`) data (`XNAS.ITCH` `SPY`, `2026-10-16` to `2026-11-27`, `2,545,454` landmark resting-order samples, `511,511` latency probes per tier, `0` crossed RTH commits). Also natively supports CME `GLBX.MDP3` (`ES` futures) via venue mode selection.

---

## End-to-End Pipeline

```mermaid
flowchart LR
    A["Databento .mbo.dbn.zst<br/>(30 Sessions)"] --> B["C++20 Deterministic L3 Book<br/>(BookSide + FIFO + F_LAST)"]
    B --> C1["OfiTracker<br/>L1 & L1-L5 OFI (50ms-1s)"]
    B --> C2["SampleTracker<br/>2.54M Resting Lifecycles<br/>+ Markouts + Terminal Mid"]
    B --> C3["LatencySim<br/>0us-50ms Wire Latency<br/>& Pick-Off Probes"]
    C1 & C2 --> D["Discrete-Time Competing Risks<br/>(18d Train / 5d Calib / 7d OOS)"]
    D --> E["Post-Fill Markout &<br/>Latency Sensitivity Analysis"]
    C2 & D --> F["Direction A: Smart Execution<br/>Router Backtest (IS Savings)"]
```

---

## Key Results (30 Sessions, Strict Chronological Evaluation)

- **Deterministic L3 Reconstruction**: Streams compressed `.mbo.dbn.zst` files directly in C++ via `databento-cpp`, tracking exact FIFO queues and `F_LAST` steady-state commits with `0` crossed RTH states across all 30 sessions.
- **Competing-Risks Fill Probability**: Under strict chronological isotonic calibration (`18d Train / 5d Calib / 7d Blind OOS`, `592,030` test samples), FIFO queue priority reduced calibrated OOS Brier score by **4.53%** (`0.081123` → `0.077451`) over a strong order-size/distance-aware baseline, and **12.66%** (`0.088677` → `0.077451`, AUC `0.7516` → `0.8518`) over an L1/L2+OFI baseline.
- **Adverse Selection Paradox**: Orders in the highest predicted fill-probability quintile (`P5`) suffer the worst 100ms post-fill markout (`-0.8663 ticks`), whereas lowest-probability fills (`P1`) earn `+0.1123 ticks` at 100ms—demonstrating the hidden cost of passive fill-chasing into toxic sweeps.
- **Wire-to-Matching-Engine Latency Sensitivity**: Raising simulated latency from `0 us` to `50 ms` degrades entry queue position by `27.04` shares on average, drives toxic cancel pick-off rate from `0.65%` to `7.80%`, and worsens 100ms post-fill markout from `-0.5325` to `-1.1897 ticks`.
- **Execution Alpha Backtest (Direction A)**: Across `473,044` blind OOS L1 execution decisions (`7` sessions), the Queue-Aware Smart Execution Router (passive post vs. immediate cross) outperforms `Always Cross` by **`+0.3094` ticks/share net** (`+0.3166` ticks under Gross-tuned routing) and `Always Passive (5s)` by **`+0.1340` ticks/share net**, winning **`7/7` OOS sessions**.

![OOS Calibration Curve](results/calibration_curve.png)
![Post-Fill Markouts and Latency Sensitivity](results/markout_and_latency.png)
![Execution Alpha Backtest](results/execution_backtest.png)

---

## Repository Structure

```text
.
├── CMakeLists.txt                   # C++20 build config (fetches databento-cpp v0.70.0)
├── include/
│   ├── book_types.hpp               # MboEvent, OrderNode (with FIFO seq_num), BookView, ApplyResult
│   ├── rth_clock.hpp                # US Eastern DST-aware RTH bounds & session date helpers
│   ├── order_book.hpp               # Deterministic L3 book (BookSide + O(1) order_id map)
│   ├── ofi_tracker.hpp              # Multi-level Cont-Kukanov-Stoikov OFI (50ms..1s windows)
│   ├── sample_tracker.hpp           # Landmark resting-order sampler + terminal mid + markouts
│   └── latency_sim.hpp              # Wire-to-matching-engine latency & pick-off simulator
├── src/
│   └── dbn_pipeline.cpp             # CLI: `inspect` (Top-10 snapshots) & `extract` (CSV export)
├── tests/
│   └── test_lob.cpp                 # Unit tests for XNAS.ITCH & GLBX.MDP3 queue/fill/replace rules
├── python/
│   ├── 01_extract_all.py            # Parallel C++ batch extractor across all valid sessions
│   ├── 02_hazard_and_calibration.py # Discrete-time competing-risks hazard + isotonic calibration
│   ├── 03_markouts_and_latency.py   # Post-fill markouts & 7-tier latency sensitivity analysis
│   └── 04_execution_backtest.py     # Direction A: Implementation Shortfall smart router backtest
└── results/                         # Summary metrics, CSV tables, and diagnostic plots
```

---

## How It Works

### 1. Deterministic L3 Order Book (`include/order_book.hpp`)
- **Fixed-Point Prices**: Uses Databento's native `int64_t` fixed-point prices (`1e-9`) so price levels never split due to floating-point rounding.
- **Unified `BookSide` + $O(1)$ Lookup**: Both `bids_` and `asks_` reuse a single `BookSide` (`std::map<int64_t, PriceLevel>` with `std::list<OrderNode>` FIFO queues); `orders_` maps `order_id` directly to its list iterator for $O(1)$ cancels, fills, and modifies.
- **Venue Semantics**:
  - `Venue::XnasItch`: `F` (Fill) pairs with a subsequent `C` (Cancel) sharing `(order_id, sequence, size)`—only `C` mutates book depth while `F` labels the event `EventKind::Fill`. Split `OrderReplace` records (`C` without `F_LAST` + `A` with `F_LAST` sharing `sequence`) are classified as `EventKind::Replace`.
  - `Venue::GlbxMdp3`: `F` mutates the book directly; `M` (Modify) preserves queue priority on same-price size reductions and re-queues at the tail on price changes or size increases.
- **`F_LAST` Atomic Boundary**: Every record updates internal queues immediately, while derived snapshots (`BookView`), OFI, sampling, and crossed-book assertions run strictly on `F_LAST` (`flags & 0x80`).

### 2. Multi-Level OFI & Landmark Sampling (`include/ofi_tracker.hpp`, `include/sample_tracker.hpp`)
- Computes Cont-Kukanov-Stoikov (2014) order flow imbalance at L1 and aggregated L1–L5 across rolling windows (`50ms`, `100ms`, `500ms`, `1s`), plus signed trade volume and cancel volume.
- Samples active resting orders every `500ms` during core RTH (`09:35–15:55 ET`), rotating across L1/L2 and front/mid/back FIFO ranks to span `queue_rel_pos` $\in [0, 1]$. Tracks outcomes over $H = 5\text{s}$ (`1 = Fill`, `2 = Cancel`, `0 = Censored`), post-fill markouts at $\tau \in \{10\text{ms}, 50\text{ms}, 100\text{ms}, 500\text{ms}, 1\text{s}, 5\text{s}\}$, and terminal `mid_t5s` / `spread_t5s` for unfilled orders.

### 3. Competing-Risks Hazard & Chronological Calibration (`python/02_hazard_and_calibration.py`)
- Discretizes $[0, 5\text{s}]$ into 6 intervals (`[0, 50, 200, 500, 1000, 2000, 5000] ms`) and trains a 3-class `HistGradientBoostingClassifier` (`Survive`, `Fill`, `Cancel`) to estimate cause-specific interval hazards $(h_{\text{fill}, j}, h_{\text{cancel}, j})$, integrating them into the Cumulative Incidence Function (CIF):
  $$P(\text{Fill by } H \mid x) = \sum_{j=1}^{J} S(t_{j-1} \mid x)\, h_{\text{fill}, j}(x), \qquad S(t_j \mid x) = \prod_{m=1}^{j}\bigl(1 - h_{\text{fill}, m}(x) - h_{\text{cancel}, m}(x)\bigr)$$
- Enforces strict chronological separation (`18` train sessions $\rightarrow$ `5` isotonic calibration sessions $\rightarrow$ `7` blind OOS test sessions) with zero random shuffling.

### 4. Latency Simulation (`include/latency_sim.hpp`)
- Replays virtual passive BBO probes simultaneously across $\delta \in \{0, 100\mu\text{s}, 500\mu\text{s}, 1\text{ms}, 5\text{ms}, 10\text{ms}, 50\text{ms}\}$, measuring arrival queue degradation, immediate cross fills, FIFO passive fills, and toxic-OFI cancel pick-off risk during $[t_{\text{cancel}}, t_{\text{cancel}} + \delta]$.

### 5. Direction A: Smart Execution Router Backtest (`python/04_execution_backtest.py`)
- Benchmarks L1 BBO child orders (`dist_ticks == 0`, 5s deadline) against **Arrival Mid $m(t_0)$** (Implementation Shortfall Edge in ticks; higher = cheaper execution):
  - **Immediate Cross at $t_0$**: $\text{Edge}_{\text{cross}} = -0.5 \cdot \text{spread}(t_0) + \text{TakerFee}$
  - **Passive Post at $t_0$ (Filled)**: $\text{Edge}_{\text{fill}} = d \cdot \frac{m(t_0) - p_{\text{fill}}}{0.01} + \text{MakerRebate}$
  - **Passive Post at $t_0$ (Missed → 5s Fallback Cross)**: $\text{Edge}_{\text{miss}} = d \cdot \frac{m(t_0) - m(t_0 + 5\text{s})}{0.01} - 0.5 \cdot \text{spread}(t_0 + 5\text{s}) + \text{TakerFee}$
- Models expected passive advantage $\hat{\Delta}(x) = \mathbb{E}[\text{Edge}_{\text{passive}} - \text{Edge}_{\text{cross}} \mid x]$ on the 18-day train split, tunes the routing cutoff on the 5-day calibration split, and tests blind on the 7-day OOS split (`MakerRebate = +0.20 ticks`, `TakerFee = -0.30 ticks`).

---

## Step-by-Step Quickstart

### Prerequisites
- C++20 compiler (`clang++` or `g++`), `CMake >= 3.24`, `OpenSSL`, and `zstd` (on macOS via Homebrew: `brew install cmake openssl@3 zstd`)
- Python `>= 3.11` with `numpy`, `pandas`, `pyarrow`, `scikit-learn`, `matplotlib`

### Step 1: Build C++ Engine & Run Unit Tests
```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/test_lob
```

### Step 2: Inspect Reconstructed Top-10 Snapshots on a Raw `.dbn.zst` File
Print Top-10 order book snapshots and L1 FIFO queue previews every 1800 seconds (up to 3 snapshots) during RTH:
```bash
./build/dbn_pipeline inspect /path/to/xnas-itch-20261016.mbo.dbn.zst xnas 1800 3
```
*(For CME `GLBX.MDP3` `ES` futures, pass `glbx` instead of `xnas`.)*

### Step 3: Extract All 30 Sessions in Parallel
Update `RAW_DIR` in `python/01_extract_all.py` to point to your `.mbo.dbn.zst` directory, then run:
```bash
python python/01_extract_all.py
```
Exports per-session `data_out/<YYYY-MM-DD>_samples.csv` and `data_out/<YYYY-MM-DD>_latency.csv`.
*(For single-day extraction, run `./build/dbn_pipeline extract <file.dbn.zst> data_out xnas`; for ES futures, pass `glbx 250000000` for `$0.25` tick size.)*

### Step 4: Train Competing-Risks Hazard Models & Chronological Calibration
```bash
python python/02_hazard_and_calibration.py
```
Outputs `results/hazard_metrics.json`, `results/oos_predictions.parquet`, and `results/calibration_curve.png`.

### Step 5: Compute Post-Fill Markouts & Latency Sensitivity
```bash
python python/03_markouts_and_latency.py
```
Outputs `results/markout_by_queue.csv`, `results/markout_by_pfill.csv`, `results/latency_sensitivity.csv`, and `results/markout_and_latency.png`.

### Step 6: Run Direction A Smart Execution Backtest
```bash
python python/04_execution_backtest.py
```
Outputs `results/execution_backtest.csv`, `results/execution_backtest.json`, and `results/execution_backtest.png`.

---

## Empirical Summary Tables

### OOS Competing-Risks Ablation (`592,030` Test Samples)
| Model | Features | Calibrated OOS Brier | Reliability | Resolution | LogLoss | OOS AUC |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **Queue-Agnostic (L2+OFI)** | 20 | `0.088677` | `0.001679` | `0.011872` | `0.31248` | `0.7516` |
| **Strong Agnostic (+Size/Dist)** | 22 | `0.081123` | `0.001978` | `0.019116` | `0.27981` | `0.8313` |
| **Queue-Aware (L3 FIFO)** | 27 | **`0.077451`** | `0.001704` | **`0.022854`** | **`0.26501`** | **`0.8518`** |

### OOS Conditional Markout by Predicted Fill Probability
| Quintile | Orders | Mean Pred $P(\text{Fill})$ | Realized Fill Rate | 100ms Markout (ticks) | 1s Markout (ticks) |
| :--- | :---: | :---: | :---: | :---: | :---: |
| `P1 (Lowest)` | 118,406 | `0.0059` | `0.0102` | **`+0.1123`** | `-0.3852` |
| `P2` | 118,406 | `0.0146` | `0.0228` | `-0.1477` | `-0.0657` |
| `P3` | 118,406 | `0.0285` | `0.0453` | `-0.5160` | `-0.5331` |
| `P4` | 118,406 | `0.0675` | `0.1063` | `-0.7428` | `-0.7020` |
| `P5 (Highest)` | 118,406 | `0.2932` | `0.3776` | **`-0.8663`** | **`-0.9704`** |

### Wire-to-Matching-Engine Latency Sensitivity (`511,511` Probes per Tier)
| Latency | Fill Rate | Immediate Cross | Pick-Off Rate | Avg Queue Degrad (shares) | 100ms Markout (ticks) | 1s Markout (ticks) |
| :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| `0 us` | `9.78%` | `0.00%` | `0.65%` | `0.00` | `-0.5325` | `-0.5564` |
| `100 us` | `10.10%` | `0.96%` | `1.81%` | `16.45` | `-0.6418` | `-0.6565` |
| `500 us` | `11.72%` | `2.11%` | `2.75%` | `22.42` | `-0.7451` | `-0.7612` |
| `1 ms` | `13.10%` | `3.51%` | `2.99%` | `24.84` | `-0.8354` | `-0.8684` |
| `5 ms` | `16.35%` | `5.69%` | `4.61%` | `23.96` | `-0.9616` | `-0.9903` |
| `10 ms` | `18.01%` | `7.39%` | `4.94%` | `26.10` | `-1.0237` | `-1.0656` |
| `50 ms` | `24.25%` | `11.76%` | `7.80%` | `27.04` | `-1.1897` | `-1.2301` |

### Direction A: Blind OOS Execution Alpha Backtest (`473,044` L1 Orders, 7 Sessions)
| Policy | Passive Post Rate | Passive Fill Rate | Gross Edge (ticks) | Net Edge (ticks) | Net Savings vs. Cross (ticks / bps) | Win Days |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **`Always Cross`** | `0.00%` | `—` | `-1.9652` | `-2.2652` | `0.0000` / `0.0000` | `—` |
| **`Always Passive (5s)`** | `100.00%` | `12.52%` | `-1.8525` | `-2.0899` | `+0.1753` / `+0.0244` | `7/7` |
| **`Queue-Agnostic Router (Net)`** | `77.89%` | `12.90%` | `-1.7099` | `-1.9596` | `+0.3056` / `+0.0426` | `7/7` |
| **`Queue-Aware Router (Net)`** | `74.57%` | **`13.26%`** | `-1.7053` | **`-1.9559`** | **`+0.3094`** / **`+0.0431`** | **`7/7`** |
| **`Queue-Aware Router (Gross)`** | `68.23%` | `12.18%` | **`-1.6902`** | **`-1.9486`** | **`+0.3166`** / **`+0.0441`** | **`7/7`** |
