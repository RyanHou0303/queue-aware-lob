#pragma once

#include "book_types.hpp"
#include "ofi_tracker.hpp"
#include "order_book.hpp"

#include <array>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <string>
#include <vector>

namespace lob {

class LatencySim {
 public:
  static constexpr std::array<uint64_t, 7> kLatenciesUs = {
      0, 100, 500, 1'000, 5'000, 10'000, 50'000};
  static constexpr uint64_t kRestHorizonNs = 2ULL * kNsPerSec;
  static constexpr double kToxicOfiThreshold = -1500.0;
  static constexpr std::array<uint64_t, 3> kMarkoutTausNs = {
      100ULL * kNsPerMs, 500ULL * kNsPerMs, 1ULL * kNsPerSec};

  LatencySim(const std::string& out_csv, std::string session_date,
             int64_t tick_fixed, uint64_t rth_open, uint64_t rth_close,
             uint64_t probe_interval_ms = 1000)
      : out_(out_csv),
        session_date_(std::move(session_date)),
        tick_fixed_(tick_fixed),
        tick_dollars_(tick_fixed / 1e9),
        core_open_(rth_open + 300ULL * kNsPerSec),
        core_close_(rth_close - 300ULL * kNsPerSec),
        probe_interval_ns_(probe_interval_ms * kNsPerMs),
        next_probe_ts_(core_open_) {
    out_ << "session,obs_ts_ns,latency_us,side,target_px,"
            "queue_ahead_obs,queue_ahead_arr,queue_degrad,"
            "arr_status,outcome,picked_off,time_to_outcome_ms,"
            "fill_px,mo_100ms,mo_500ms,mo_1s\n";
    out_ << std::fixed << std::setprecision(6);
  }

  void on_event(uint64_t ts_ns, const ApplyResult& res, const OrderBook& book,
                const BookView& view, OfiTracker& ofi) {
    // 1. Update resting virtual orders against real book flow.
    for (size_t i = 0; i < orders_.size();) {
      auto& o = orders_[i];
      if (o.state == State::Resting) {
        if ((res.kind == EventKind::Cancel || res.kind == EventKind::Fill) &&
            res.side == o.side && res.price == o.target_px &&
            res.order_seq <= o.arr_seq) {
          o.queue_ahead_rem = (o.queue_ahead_rem > res.delta_size)
                                  ? (o.queue_ahead_rem - res.delta_size)
                                  : 0;
        }
        if (o.queue_ahead_rem == 0 && res.kind == EventKind::Fill &&
            res.side == o.side && res.price == o.target_px) {
          mark_filled(o, ts_ns, static_cast<double>(o.target_px) / 1e9);
        }
      }

      if (o.state == State::PendingMarkout && res.committed && view.has_bbo()) {
        if (advance_markouts(o, ts_ns, view.mid_price())) {
          write_row(o);
          orders_[i] = orders_.back();
          orders_.pop_back();
          continue;
        }
      }
      ++i;
    }

    if (!res.committed || !view.has_bbo()) return;

    const double cur_mid = view.mid_price();
    const FlowFeatures flow = ofi.snapshot(ts_ns);

    // 2. Process arrivals, market-through fills, toxic cancels, and expirations.
    for (size_t i = 0; i < orders_.size();) {
      auto& o = orders_[i];

      if (o.state == State::InFlight && ts_ns >= o.arr_ts_ns) {
        const int64_t bbid = view.best_bid();
        const int64_t bask = view.best_ask();
        const bool crossed =
            (o.side == 'B') ? (o.target_px >= bask) : (o.target_px <= bbid);
        if (crossed) {
          o.arr_status = 2;  // ImmediateCross
          o.queue_ahead_arr = book.level_qty(o.side, o.target_px);
          const double exec_px = static_cast<double>(o.side == 'B' ? bask : bbid) / 1e9;
          mark_filled(o, ts_ns, exec_px);
        } else {
          o.arr_status = 1;  // JoinedQueue
          o.queue_ahead_arr = book.level_qty(o.side, o.target_px);
          o.queue_ahead_rem = o.queue_ahead_arr;
          o.arr_seq = book.next_seq();
          o.state = State::Resting;
        }
      }

      if (o.state == State::Resting) {
        const bool market_through =
            (o.side == 'B') ? (view.best_ask() < o.target_px)
                            : (view.best_bid() > o.target_px);
        if (market_through) {
          mark_filled(o, ts_ns, static_cast<double>(o.target_px) / 1e9);
        } else if (o.cancel_sent && ts_ns >= o.cancel_arr_ts_ns) {
          o.outcome = 3;  // Canceled
          o.time_to_outcome_ms =
              static_cast<double>(ts_ns - o.arr_ts_ns) / kNsPerMs;
          write_row(o);
          orders_[i] = orders_.back();
          orders_.pop_back();
          continue;
        } else if (ts_ns >= o.arr_ts_ns + kRestHorizonNs) {
          o.outcome = 0;  // Expired
          o.time_to_outcome_ms = static_cast<double>(kRestHorizonNs) / kNsPerMs;
          write_row(o);
          orders_[i] = orders_.back();
          orders_.pop_back();
          continue;
        } else if (!o.cancel_sent) {
          const double side_sign = (o.side == 'B') ? 1.0 : -1.0;
          if (side_sign * flow.ofi_l5_100ms < kToxicOfiThreshold) {
            o.cancel_sent = true;
            o.cancel_arr_ts_ns = ts_ns + o.latency_us * kNsPerUs;
          }
        }
      }

      if (o.state == State::PendingMarkout) {
        if (advance_markouts(o, ts_ns, cur_mid)) {
          write_row(o);
          orders_[i] = orders_.back();
          orders_.pop_back();
          continue;
        }
      }
      ++i;
    }

    // 3. Emit a probe batch across all latencies on clean 1-tick BBOs.
    if (ts_ns >= core_open_ && ts_ns < core_close_ &&
        ts_ns >= next_probe_ts_ && view.spread_ticks(tick_fixed_) == 1) {
      const char side = (probe_step_ % 2 == 0) ? 'B' : 'A';
      const int64_t target_px = (side == 'B') ? view.best_bid() : view.best_ask();
      const uint64_t q_obs = (side == 'B') ? view.bids[0].total_qty
                                           : view.asks[0].total_qty;

      for (uint64_t lat_us : kLatenciesUs) {
        SimOrder o;
        o.obs_ts_ns = ts_ns;
        o.latency_us = lat_us;
        o.arr_ts_ns = ts_ns + lat_us * kNsPerUs;
        o.side = side;
        o.target_px = target_px;
        o.queue_ahead_obs = q_obs;
        if (lat_us == 0) {
          o.arr_status = 1;
          o.queue_ahead_arr = q_obs;
          o.queue_ahead_rem = q_obs;
          o.arr_seq = book.next_seq();
          o.state = State::Resting;
        } else {
          o.state = State::InFlight;
        }
        orders_.push_back(o);
      }

      ++probe_step_;
      while (next_probe_ts_ <= ts_ns) {
        next_probe_ts_ += probe_interval_ns_;
      }
    }
  }

  void flush_remaining() {
    for (auto& o : orders_) {
      if (o.state == State::InFlight) continue;
      if (o.state == State::Resting) {
        o.outcome = 0;
        o.time_to_outcome_ms = static_cast<double>(kRestHorizonNs) / kNsPerMs;
      }
      write_row(o);
    }
    orders_.clear();
    out_.flush();
  }

 private:
  enum class State { InFlight, Resting, PendingMarkout };

  struct SimOrder {
    uint64_t obs_ts_ns{0};
    uint64_t latency_us{0};
    uint64_t arr_ts_ns{0};
    char side{'B'};
    int64_t target_px{0};
    uint64_t queue_ahead_obs{0};
    uint64_t queue_ahead_arr{0};
    uint64_t queue_ahead_rem{0};
    uint64_t arr_seq{0};
    State state{State::InFlight};
    int arr_status{0};  // 1 = JoinedQueue, 2 = ImmediateCross
    int outcome{0};     // 0 = Expired, 1 = Fill, 3 = Canceled
    bool cancel_sent{false};
    uint64_t cancel_arr_ts_ns{0};
    int picked_off{0};
    double time_to_outcome_ms{0.0};
    uint64_t fill_ts_ns{0};
    double fill_px{0.0};
    std::array<double, 3> markouts{};
    std::array<bool, 3> mo_set{};
  };

  std::ofstream out_;
  std::string session_date_;
  int64_t tick_fixed_;
  double tick_dollars_;
  uint64_t core_open_;
  uint64_t core_close_;
  uint64_t probe_interval_ns_;
  uint64_t next_probe_ts_;
  uint64_t probe_step_{0};
  std::vector<SimOrder> orders_;

  void mark_filled(SimOrder& o, uint64_t fill_ts, double fill_px) {
    o.outcome = 1;
    o.picked_off = o.cancel_sent ? 1 : 0;
    o.fill_ts_ns = fill_ts;
    o.fill_px = fill_px;
    o.time_to_outcome_ms =
        static_cast<double>(fill_ts - o.arr_ts_ns) / kNsPerMs;
    o.state = State::PendingMarkout;
  }

  bool advance_markouts(SimOrder& o, uint64_t ts_ns, double cur_mid) const {
    bool all_done = true;
    const double side_sign = (o.side == 'B') ? 1.0 : -1.0;
    for (size_t k = 0; k < kMarkoutTausNs.size(); ++k) {
      if (!o.mo_set[k]) {
        if (ts_ns >= o.fill_ts_ns + kMarkoutTausNs[k]) {
          o.markouts[k] = side_sign * (cur_mid - o.fill_px) / tick_dollars_;
          o.mo_set[k] = true;
        } else {
          all_done = false;
        }
      }
    }
    return all_done;
  }

  void write_row(const SimOrder& o) {
    const int64_t degrad = static_cast<int64_t>(o.queue_ahead_arr) -
                           static_cast<int64_t>(o.queue_ahead_obs);
    out_ << session_date_ << ',' << o.obs_ts_ns << ',' << o.latency_us << ','
         << o.side << ',' << (static_cast<double>(o.target_px) / 1e9) << ','
         << o.queue_ahead_obs << ',' << o.queue_ahead_arr << ',' << degrad
         << ',' << o.arr_status << ',' << o.outcome << ',' << o.picked_off
         << ',' << o.time_to_outcome_ms << ',';
    if (o.outcome == 1) {
      out_ << o.fill_px;
      for (size_t k = 0; k < kMarkoutTausNs.size(); ++k) {
        out_ << ',';
        if (o.mo_set[k]) {
          out_ << o.markouts[k];
        } else {
          out_ << "nan";
        }
      }
    } else {
      out_ << "nan,nan,nan,nan";
    }
    out_ << '\n';
  }
};

}  // namespace lob
