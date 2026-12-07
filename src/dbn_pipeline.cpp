#include "book_types.hpp"
#include "latency_sim.hpp"
#include "ofi_tracker.hpp"
#include "order_book.hpp"
#include "rth_clock.hpp"
#include "sample_tracker.hpp"

#include <chrono>
#include <cstdint>
#include <databento/dbn_file_store.hpp>
#include <databento/record.hpp>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <string>
#include <tuple>

namespace {

void print_queue_preview(const lob::OrderBook& book, char side, int64_t price,
                         const char* label) {
  const auto* q = book.queue_at(side, price);
  if (!q) return;
  std::cout << "  " << label << " (" << q->size() << " orders): ";
  size_t shown = 0;
  for (const auto& o : *q) {
    if (shown++ >= 5) {
      std::cout << "...";
      break;
    }
    std::cout << "[#" << o.order_id << ":" << o.size << "] ";
  }
  std::cout << "\n";
}

void print_top10(const lob::OrderBook& book, const lob::BookView& top,
                 uint64_t ts_ns) {
  std::cout << "\nTop-10 @ " << lob::format_et_time(ts_ns)
            << " (active_orders=" << book.active_order_count() << ")\n";
  size_t rows = std::max(top.bids.size(), top.asks.size());
  std::cout << std::fixed << std::setprecision(2);
  for (size_t i = 0; i < rows; ++i) {
    std::cout << "  L" << std::setw(2) << (i + 1) << " | ";
    if (i < top.bids.size()) {
      std::cout << "BID " << (top.bids[i].price / 1e9) << " x "
                << std::setw(6) << top.bids[i].total_qty << " ("
                << top.bids[i].order_count << ")";
    } else {
      std::cout << "         --          ";
    }
    std::cout << "  ||  ";
    if (i < top.asks.size()) {
      std::cout << "ASK " << (top.asks[i].price / 1e9) << " x "
                << std::setw(6) << top.asks[i].total_qty << " ("
                << top.asks[i].order_count << ")";
    } else {
      std::cout << "         --          ";
    }
    std::cout << "\n";
  }
  if (!top.bids.empty()) {
    print_queue_preview(book, 'B', top.bids[0].price, "L1 Bid FIFO");
  }
  if (!top.asks.empty()) {
    print_queue_preview(book, 'A', top.asks[0].price, "L1 Ask FIFO");
  }
}

void usage(const char* prog) {
  std::cerr << "Usage:\n"
            << "  " << prog
            << " inspect <mbo.dbn.zst> [xnas|glbx] [snap_sec=0] [max_snaps=5]\n"
            << "  " << prog
            << " extract <mbo.dbn.zst> <out_dir> [xnas|glbx] [tick_fixed=10000000]\n";
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    usage(argv[0]);
    return 1;
  }

  const std::string mode = argv[1];
  const std::string dbn_path = argv[2];
  const bool is_extract = (mode == "extract");
  if (!is_extract && mode != "inspect") {
    usage(argv[0]);
    return 1;
  }
  if (is_extract && argc < 4) {
    usage(argv[0]);
    return 1;
  }

  const std::string out_dir = is_extract ? argv[3] : "";
  const std::string venue_str =
      is_extract ? (argc >= 5 ? argv[4] : "xnas") : (argc >= 4 ? argv[3] : "xnas");
  const lob::Venue venue =
      (venue_str == "glbx") ? lob::Venue::GlbxMdp3 : lob::Venue::XnasItch;

  const uint64_t snap_sec = (!is_extract && argc >= 5) ? std::stoull(argv[4]) : 0ULL;
  const uint64_t max_snaps = (!is_extract && argc >= 6) ? std::stoull(argv[5]) : 5ULL;
  const int64_t tick_fixed =
      (is_extract && argc >= 6) ? std::stoll(argv[5]) : 10'000'000LL;  // $0.01

  if (is_extract) {
    std::filesystem::create_directories(out_dir);
  }

  databento::DbnFileStore store(dbn_path);
  lob::OrderBook book(venue);
  lob::OfiTracker ofi;

  std::unique_ptr<lob::SampleTracker> sampler;
  std::unique_ptr<lob::LatencySim> sim;
  std::string session;

  uint64_t rth_open = 0, rth_close = 0, next_snap_ts = 0;
  uint64_t snaps_printed = 0, total_records = 0, commits = 0;
  uint64_t crossed_rth = 0;
  double prev_mid = 0.0;
  lob::BookView view;

  const auto t0 = std::chrono::steady_clock::now();
  while (const databento::Record* rec = store.NextRecord()) {
    const auto* mbo = rec->GetIf<databento::MboMsg>();
    if (!mbo) continue;

    ++total_records;
    const uint64_t ts_ns =
        static_cast<uint64_t>(mbo->hd.ts_event.time_since_epoch().count());
    const uint64_t recv_ns =
        static_cast<uint64_t>(mbo->ts_recv.time_since_epoch().count());

    if (rth_open == 0 && recv_ns > 0) {
      std::tie(rth_open, rth_close) = lob::rth_bounds_ns(recv_ns);
      next_snap_ts = rth_open;
      session = lob::session_date_str(rth_open);
      if (is_extract) {
        sampler = std::make_unique<lob::SampleTracker>(
            out_dir + "/" + session + "_samples.csv", session, tick_fixed,
            rth_open, rth_close);
        sim = std::make_unique<lob::LatencySim>(
            out_dir + "/" + session + "_latency.csv", session, tick_fixed,
            rth_open, rth_close);
      }
    }

    const lob::MboEvent ev{
        ts_ns,
        mbo->order_id,
        mbo->price,
        mbo->size,
        mbo->sequence,
        static_cast<char>(mbo->action),
        static_cast<char>(mbo->side),
        mbo->flags.Raw(),
    };

    const auto res = book.apply(ev);
    if (res.committed) {
      ++commits;
      view = book.top_view(10);
      if (book.is_crossed() && ts_ns >= rth_open && ts_ns < rth_close) {
        ++crossed_rth;
      }
    }

    ofi.on_event(ts_ns, res, view);
    if (is_extract && sampler && sim) {
      sampler->on_event(ts_ns, res, book, view, ofi, prev_mid);
      sim->on_event(ts_ns, res, book, view, ofi);
    } else if (!is_extract && res.committed) {
      const bool in_rth = ts_ns >= rth_open && ts_ns < rth_close;
      const bool under_cap = (max_snaps == 0 || snaps_printed < max_snaps);
      if (in_rth && under_cap && ts_ns >= next_snap_ts) {
        print_top10(book, view, ts_ns);
        ++snaps_printed;
        if (snap_sec == 0) {
          next_snap_ts = UINT64_MAX;
        } else {
          const uint64_t step = snap_sec * lob::kNsPerSec;
          while (next_snap_ts <= ts_ns) next_snap_ts += step;
        }
      }
    }

    if (res.committed && view.has_bbo()) {
      prev_mid = view.mid_price();
    }
  }

  if (sampler) sampler->flush_remaining();
  if (sim) sim->flush_remaining();

  const double sec =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
          .count();
  std::cout << "[" << session << "] records=" << total_records
            << " commits=" << commits << " crossed_rth=" << crossed_rth
            << " elapsed=" << std::fixed << std::setprecision(2) << sec
            << "s (" << static_cast<uint64_t>(total_records / sec)
            << " msg/s)\n";
  return 0;
}
