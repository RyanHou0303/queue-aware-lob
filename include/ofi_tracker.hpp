#pragma once

#include "book_types.hpp"

#include <array>
#include <deque>

namespace lob {

struct FlowFeatures {
  double ofi_l1_50ms{0.0};
  double ofi_l1_100ms{0.0};
  double ofi_l1_500ms{0.0};
  double ofi_l1_1s{0.0};
  double ofi_l5_50ms{0.0};
  double ofi_l5_100ms{0.0};
  double ofi_l5_500ms{0.0};
  double ofi_l5_1s{0.0};
  double signed_trade_100ms{0.0};
  double signed_trade_1s{0.0};
  double cancel_vol_100ms{0.0};
};

// Maintains Cont-Kukanov-Stoikov multi-level OFI and rolling flow windows.
class OfiTracker {
 public:
  void reset() {
    has_prev_ = false;
    prev_bids_ = {};
    prev_asks_ = {};
    win_50ms_.clear();
    win_100ms_.clear();
    win_500ms_.clear();
    win_1s_.clear();
  }

  void on_event(uint64_t ts_ns, const ApplyResult& res, const BookView& view) {
    evict_expired(ts_ns);

    if (res.kind == EventKind::Trade && (res.side == 'B' || res.side == 'A')) {
      const double signed_sz =
          (res.side == 'B') ? static_cast<double>(res.delta_size)
                            : -static_cast<double>(res.delta_size);
      push_entry({ts_ns, 0.0, 0.0, signed_sz, 0.0});
    } else if (res.kind == EventKind::Cancel && res.delta_size > 0) {
      push_entry({ts_ns, 0.0, 0.0, 0.0, static_cast<double>(res.delta_size)});
    }

    if (!res.committed) return;

    std::array<LevelSnap, 5> cur_bids{};
    std::array<LevelSnap, 5> cur_asks{};
    for (size_t i = 0; i < 5 && i < view.bids.size(); ++i) {
      cur_bids[i] = {view.bids[i].price, view.bids[i].total_qty};
    }
    for (size_t i = 0; i < 5 && i < view.asks.size(); ++i) {
      cur_asks[i] = {view.asks[i].price, view.asks[i].total_qty};
    }

    if (has_prev_) {
      double l1 = 0.0;
      double l5 = 0.0;
      for (size_t k = 0; k < 5; ++k) {
        const double dw_b = bid_ofi(prev_bids_[k], cur_bids[k]);
        const double dw_a = ask_ofi(prev_asks_[k], cur_asks[k]);
        const double level_ofi = dw_b - dw_a;
        if (k == 0) l1 = level_ofi;
        l5 += level_ofi;
      }
      if (l1 != 0.0 || l5 != 0.0) {
        push_entry({ts_ns, l1, l5, 0.0, 0.0});
      }
    }

    prev_bids_ = cur_bids;
    prev_asks_ = cur_asks;
    has_prev_ = true;
  }

  FlowFeatures snapshot(uint64_t ts_ns) {
    evict_expired(ts_ns);
    FlowFeatures f;
    f.ofi_l1_50ms = win_50ms_.sum.ofi_l1;
    f.ofi_l5_50ms = win_50ms_.sum.ofi_l5;
    f.ofi_l1_100ms = win_100ms_.sum.ofi_l1;
    f.ofi_l5_100ms = win_100ms_.sum.ofi_l5;
    f.signed_trade_100ms = win_100ms_.sum.signed_trade;
    f.cancel_vol_100ms = win_100ms_.sum.cancel_vol;
    f.ofi_l1_500ms = win_500ms_.sum.ofi_l1;
    f.ofi_l5_500ms = win_500ms_.sum.ofi_l5;
    f.ofi_l1_1s = win_1s_.sum.ofi_l1;
    f.ofi_l5_1s = win_1s_.sum.ofi_l5;
    f.signed_trade_1s = win_1s_.sum.signed_trade;
    return f;
  }

 private:
  struct LevelSnap {
    int64_t price{0};
    uint64_t qty{0};
  };

  struct Entry {
    uint64_t ts_ns{0};
    double ofi_l1{0.0};
    double ofi_l5{0.0};
    double signed_trade{0.0};
    double cancel_vol{0.0};
  };

  struct RollingWindow {
    uint64_t horizon_ns;
    std::deque<Entry> q;
    Entry sum{};

    explicit RollingWindow(uint64_t h) : horizon_ns(h) {}

    void clear() {
      q.clear();
      sum = {};
    }

    void push(const Entry& e) {
      q.push_back(e);
      sum.ofi_l1 += e.ofi_l1;
      sum.ofi_l5 += e.ofi_l5;
      sum.signed_trade += e.signed_trade;
      sum.cancel_vol += e.cancel_vol;
    }

    void evict(uint64_t now_ns) {
      while (!q.empty() && q.front().ts_ns + horizon_ns < now_ns) {
        const auto& f = q.front();
        sum.ofi_l1 -= f.ofi_l1;
        sum.ofi_l5 -= f.ofi_l5;
        sum.signed_trade -= f.signed_trade;
        sum.cancel_vol -= f.cancel_vol;
        q.pop_front();
      }
    }
  };

  static double bid_ofi(const LevelSnap& prev, const LevelSnap& cur) {
    if (cur.qty == 0 && prev.qty == 0) return 0.0;
    if (cur.qty == 0) return -static_cast<double>(prev.qty);
    if (prev.qty == 0) return static_cast<double>(cur.qty);
    if (cur.price > prev.price) return static_cast<double>(cur.qty);
    if (cur.price < prev.price) return -static_cast<double>(prev.qty);
    return static_cast<double>(cur.qty) - static_cast<double>(prev.qty);
  }

  static double ask_ofi(const LevelSnap& prev, const LevelSnap& cur) {
    if (cur.qty == 0 && prev.qty == 0) return 0.0;
    if (cur.qty == 0) return -static_cast<double>(prev.qty);
    if (prev.qty == 0) return static_cast<double>(cur.qty);
    if (cur.price < prev.price) return static_cast<double>(cur.qty);
    if (cur.price > prev.price) return -static_cast<double>(prev.qty);
    return static_cast<double>(cur.qty) - static_cast<double>(prev.qty);
  }

  void push_entry(const Entry& e) {
    win_50ms_.push(e);
    win_100ms_.push(e);
    win_500ms_.push(e);
    win_1s_.push(e);
  }

  void evict_expired(uint64_t now_ns) {
    win_50ms_.evict(now_ns);
    win_100ms_.evict(now_ns);
    win_500ms_.evict(now_ns);
    win_1s_.evict(now_ns);
  }

  bool has_prev_{false};
  std::array<LevelSnap, 5> prev_bids_{};
  std::array<LevelSnap, 5> prev_asks_{};
  RollingWindow win_50ms_{50 * kNsPerMs};
  RollingWindow win_100ms_{100 * kNsPerMs};
  RollingWindow win_500ms_{500 * kNsPerMs};
  RollingWindow win_1s_{1 * kNsPerSec};
};

}  // namespace lob
