#pragma once

#include "book_types.hpp"
#include "ofi_tracker.hpp"
#include "order_book.hpp"

#include <array>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <string>
#include <unordered_map>
#include <vector>

namespace lob {

class SampleTracker {
 public:
  static constexpr uint64_t kHorizonNs = 5ULL * kNsPerSec;
  static constexpr std::array<uint64_t, 6> kMarkoutTausNs = {
      10ULL * kNsPerMs, 50ULL * kNsPerMs,  100ULL * kNsPerMs,
      500ULL * kNsPerMs, 1ULL * kNsPerSec, 5ULL * kNsPerSec};

  SampleTracker(const std::string& out_csv, std::string session_date,
                int64_t tick_fixed, uint64_t rth_open, uint64_t rth_close,
                uint64_t sample_interval_ms = 500)
      : out_(out_csv),
        session_date_(std::move(session_date)),
        tick_fixed_(tick_fixed),
        tick_dollars_(tick_fixed / 1e9),
        core_open_(rth_open + 300ULL * kNsPerSec),
        core_close_(rth_close - 300ULL * kNsPerSec),
        sample_interval_ns_(sample_interval_ms * kNsPerMs),
        next_sample_ts_(core_open_) {
    out_ << "session,t0_ns,order_id,side,dist_ticks,order_qty,"
            "queue_ahead,queue_behind,level_total_qty,queue_rel_pos,"
            "spread_ticks,l1_imbalance,l5_imbalance,microprice_skew,"
            "ofi_l1_50ms,ofi_l1_100ms,ofi_l1_500ms,ofi_l1_1s,"
            "ofi_l5_50ms,ofi_l5_100ms,ofi_l5_500ms,ofi_l5_1s,"
            "signed_trade_100ms,signed_trade_1s,cancel_vol_100ms,tod_frac,"
            "mid_t0,mid_t5s,spread_t5s,"
            "event_type,time_to_event_ms,fill_px,mid_before_fill,"
            "mo_10ms,mo_50ms,mo_100ms,mo_500ms,mo_1s,mo_5s\n";
    out_ << std::fixed << std::setprecision(6);
  }

  void on_event(uint64_t ts_ns, const ApplyResult& res, const OrderBook& book,
                const BookView& view, OfiTracker& ofi, double prev_mid) {
    // 1. Check if any tracked resting order experienced Fill or Cancel.
    if (res.kind == EventKind::Fill || res.kind == EventKind::Cancel) {
      auto it = active_.find(res.order_id);
      if (it != active_.end()) {
        Sample s = it->second;
        active_.erase(it);

        s.time_to_event_ms =
            static_cast<double>(ts_ns - s.t0_ns) / static_cast<double>(kNsPerMs);
        if (res.kind == EventKind::Fill) {
          s.event_type = 1;
          s.fill_ts_ns = ts_ns;
          s.fill_px = static_cast<double>(res.price) / 1e9;
          s.mid_before_fill = prev_mid > 0.0 ? prev_mid : view.mid_price();
        } else {
          s.event_type = 2;
        }
        waiting_post_.push_back(s);
      }
    }

    if (!res.committed || !view.has_bbo()) return;

    const double cur_mid = view.mid_price();
    const int64_t cur_spread = view.spread_ticks(tick_fixed_);

    // 2. Capture terminal (t0+5s) state & post-fill markouts, flush when ready.
    for (size_t i = 0; i < waiting_post_.size();) {
      auto& s = waiting_post_[i];
      if (!s.terminal_set && ts_ns >= s.t0_ns + kHorizonNs) {
        s.mid_t5s = cur_mid;
        s.spread_t5s = cur_spread;
        s.terminal_set = true;
      }

      bool markouts_done = (s.event_type != 1);
      if (s.event_type == 1) {
        markouts_done = true;
        const double side_sign = (s.side == 'B') ? 1.0 : -1.0;
        for (size_t k = 0; k < kMarkoutTausNs.size(); ++k) {
          if (!s.mo_set[k]) {
            if (ts_ns >= s.fill_ts_ns + kMarkoutTausNs[k]) {
              s.markouts[k] = side_sign * (cur_mid - s.fill_px) / tick_dollars_;
              s.mo_set[k] = true;
            } else {
              markouts_done = false;
            }
          }
        }
      }

      if (s.terminal_set && markouts_done) {
        write_row(s);
        waiting_post_[i] = waiting_post_.back();
        waiting_post_.pop_back();
      } else {
        ++i;
      }
    }

    // 3. Expire active samples that survived past kHorizonNs (right-censored).
    if (ts_ns >= next_expire_ts_) {
      for (auto it = active_.begin(); it != active_.end();) {
        if (ts_ns >= it->second.t0_ns + kHorizonNs) {
          Sample s = it->second;
          s.event_type = 0;
          s.time_to_event_ms = static_cast<double>(kHorizonNs) / kNsPerMs;
          s.mid_t5s = cur_mid;
          s.spread_t5s = cur_spread;
          s.terminal_set = true;
          write_row(s);
          it = active_.erase(it);
        } else {
          ++it;
        }
      }
      next_expire_ts_ = ts_ns + 50ULL * kNsPerMs;
    }

    // 4. Landmark sampling during core RTH.
    if (ts_ns >= core_open_ && ts_ns < core_close_ && ts_ns >= next_sample_ts_) {
      sample_side('B', ts_ns, book, view, ofi);
      sample_side('A', ts_ns, book, view, ofi);
      ++sample_step_;
      while (next_sample_ts_ <= ts_ns) {
        next_sample_ts_ += sample_interval_ns_;
      }
    }
  }

  void flush_remaining() {
    for (auto& [id, s] : active_) {
      s.event_type = 0;
      s.time_to_event_ms = static_cast<double>(kHorizonNs) / kNsPerMs;
      write_row(s);
    }
    active_.clear();
    for (const auto& s : waiting_post_) {
      write_row(s);
    }
    waiting_post_.clear();
    out_.flush();
  }

 private:
  struct Sample {
    uint64_t t0_ns{0};
    uint64_t order_id{0};
    char side{'B'};
    int64_t dist_ticks{0};
    uint32_t order_qty{0};
    uint64_t queue_ahead{0};
    uint64_t queue_behind{0};
    uint64_t level_total_qty{0};
    double queue_rel_pos{0.0};
    int64_t spread_ticks{0};
    double l1_imb{0.0};
    double l5_imb{0.0};
    double microprice_skew{0.0};
    FlowFeatures flow{};
    double tod_frac{0.0};

    double mid_t0{0.0};
    double mid_t5s{0.0};
    int64_t spread_t5s{0};
    bool terminal_set{false};

    int event_type{0};  // 0 = Censored, 1 = Fill, 2 = Cancel
    double time_to_event_ms{0.0};
    uint64_t fill_ts_ns{0};
    double fill_px{0.0};
    double mid_before_fill{0.0};
    std::array<double, 6> markouts{};
    std::array<bool, 6> mo_set{};
  };

  std::ofstream out_;
  std::string session_date_;
  int64_t tick_fixed_;
  double tick_dollars_;
  uint64_t core_open_;
  uint64_t core_close_;
  uint64_t sample_interval_ns_;
  uint64_t next_sample_ts_;
  uint64_t next_expire_ts_{0};
  uint64_t sample_step_{0};

  std::unordered_map<uint64_t, Sample> active_;
  std::vector<Sample> waiting_post_;

  void sample_side(char side, uint64_t ts_ns, const OrderBook& book,
                   const BookView& view, OfiTracker& ofi) {
    const auto& levels = (side == 'B') ? view.bids : view.asks;
    if (levels.empty()) return;

    const size_t lvl_idx =
        (sample_step_ % 5 == 0 && levels.size() > 1) ? 1 : 0;
    const int64_t target_px = levels[lvl_idx].price;
    const auto* q = book.queue_at(side, target_px);
    if (!q || q->empty()) return;

    const size_t n = q->size();
    size_t target_rank = 0;
    const size_t bucket = (sample_step_ + (side == 'A' ? 1 : 0)) % 3;
    if (bucket == 1) target_rank = n / 2;
    if (bucket == 2) target_rank = (n > 1) ? (n - 1) : 0;

    uint64_t ahead = 0;
    size_t idx = 0;
    const OrderNode* chosen = nullptr;
    for (const auto& node : *q) {
      if (idx == target_rank) {
        chosen = &node;
        break;
      }
      ahead += node.size;
      ++idx;
    }
    if (!chosen || active_.count(chosen->order_id)) return;

    const uint64_t lvl_qty = levels[lvl_idx].total_qty;
    const uint64_t behind =
        (lvl_qty >= ahead + chosen->size) ? (lvl_qty - ahead - chosen->size) : 0;
    const double denom = static_cast<double>(lvl_qty - chosen->size);

    const double b1 = static_cast<double>(view.bids[0].total_qty);
    const double a1 = static_cast<double>(view.asks[0].total_qty);
    double b5 = 0.0, a5 = 0.0;
    for (size_t i = 0; i < 5 && i < view.bids.size(); ++i)
      b5 += static_cast<double>(view.bids[i].total_qty);
    for (size_t i = 0; i < 5 && i < view.asks.size(); ++i)
      a5 += static_cast<double>(view.asks[i].total_qty);

    const double mid = view.mid_price();
    const double micro =
        (b1 + a1 > 0.0)
            ? (view.bids[0].price * a1 + view.asks[0].price * b1) /
                  ((b1 + a1) * 1e9)
            : mid;

    Sample s;
    s.t0_ns = ts_ns;
    s.order_id = chosen->order_id;
    s.side = side;
    s.dist_ticks = std::abs(target_px - levels[0].price) / tick_fixed_;
    s.order_qty = chosen->size;
    s.queue_ahead = ahead;
    s.queue_behind = behind;
    s.level_total_qty = lvl_qty;
    s.queue_rel_pos = (denom > 0.0) ? (static_cast<double>(ahead) / denom) : 0.0;
    s.spread_ticks = view.spread_ticks(tick_fixed_);
    s.l1_imb = (b1 + a1 > 0.0) ? (b1 - a1) / (b1 + a1) : 0.0;
    s.l5_imb = (b5 + a5 > 0.0) ? (b5 - a5) / (b5 + a5) : 0.0;
    s.microprice_skew = (micro - mid) / tick_dollars_;
    s.flow = ofi.snapshot(ts_ns);
    s.tod_frac = static_cast<double>(ts_ns - core_open_) /
                 static_cast<double>(core_close_ - core_open_);
    s.mid_t0 = mid;

    active_[s.order_id] = s;
  }

  void write_row(const Sample& s) {
    out_ << session_date_ << ',' << s.t0_ns << ',' << s.order_id << ','
         << s.side << ',' << s.dist_ticks << ',' << s.order_qty << ','
         << s.queue_ahead << ',' << s.queue_behind << ','
         << s.level_total_qty << ',' << s.queue_rel_pos << ','
         << s.spread_ticks << ',' << s.l1_imb << ',' << s.l5_imb << ','
         << s.microprice_skew << ',' << s.flow.ofi_l1_50ms << ','
         << s.flow.ofi_l1_100ms << ',' << s.flow.ofi_l1_500ms << ','
         << s.flow.ofi_l1_1s << ',' << s.flow.ofi_l5_50ms << ','
         << s.flow.ofi_l5_100ms << ',' << s.flow.ofi_l5_500ms << ','
         << s.flow.ofi_l5_1s << ',' << s.flow.signed_trade_100ms << ','
         << s.flow.signed_trade_1s << ',' << s.flow.cancel_vol_100ms << ','
         << s.tod_frac << ',' << s.mid_t0 << ',';
    if (s.terminal_set) {
      out_ << s.mid_t5s << ',' << s.spread_t5s << ',';
    } else {
      out_ << "nan,nan,";
    }
    out_ << s.event_type << ',' << s.time_to_event_ms << ',';
    if (s.event_type == 1) {
      out_ << s.fill_px << ',' << s.mid_before_fill;
      for (size_t k = 0; k < kMarkoutTausNs.size(); ++k) {
        out_ << ',';
        if (s.mo_set[k]) {
          out_ << s.markouts[k];
        } else {
          out_ << "nan";
        }
      }
    } else {
      out_ << "nan,nan,nan,nan,nan,nan,nan,nan";
    }
    out_ << '\n';
  }
};

}  // namespace lob
