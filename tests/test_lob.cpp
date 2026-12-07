#include "book_types.hpp"
#include "ofi_tracker.hpp"
#include "order_book.hpp"

#include <cstdlib>
#include <iostream>
#include <vector>

namespace {

void require(bool cond, const char* msg) {
  if (!cond) {
    std::cerr << "Assertion failed: " << msg << "\n";
    std::exit(1);
  }
}

constexpr int64_t px(double val) {
  return static_cast<int64_t>(val * 1'000'000'000.0 + 0.5);
}

}  // namespace

int main() {
  // 1. XNAS.ITCH test: F+C pairing, Replace sharing sequence, voluntary Cancel.
  lob::OrderBook book(lob::Venue::XnasItch);
  lob::OfiTracker ofi;

  std::vector<lob::MboEvent> xnas_stream = {
      {100, 0, lob::kUndefPrice, 0, 1, 'R', 'N', lob::kFlagLast},
      {101, 493676, px(773.29), 100, 2, 'A', 'B', lob::kFlagLast},
      {102, 500001, px(773.29), 50, 3, 'A', 'B', lob::kFlagLast},
      {103, 600001, px(773.31), 200, 4, 'A', 'A', lob::kFlagLast},
      // Passive fill of 8 shares on #493676: T -> F(8) -> C(8)
      {104, 0, px(773.29), 8, 5, 'T', 'A', 0},
      {104, 493676, px(773.29), 8, 5, 'F', 'B', 0},
      {104, 493676, px(773.29), 8, 5, 'C', 'B', lob::kFlagLast},
      // Replace #500001 -> #500099 at 773.28 (same sequence=6)
      {105, 500001, px(773.29), 50, 6, 'C', 'B', 0},
      {105, 500099, px(773.28), 75, 6, 'A', 'B', lob::kFlagLast},
      // Voluntary cancel on remaining 92 shares of #493676
      {106, 493676, px(773.29), 92, 7, 'C', 'B', lob::kFlagLast},
  };

  std::vector<lob::EventKind> kinds;
  lob::BookView view;
  for (const auto& ev : xnas_stream) {
    auto res = book.apply(ev);
    if (res.committed) {
      view = book.top_view(10);
      require(!book.is_crossed(), "book must never cross");
      kinds.push_back(res.kind);
    }
    ofi.on_event(ev.ts_event, res, view);
  }

  require(book.queue_at('B', px(773.29)) == nullptr, "773.29 should be empty");
  const auto* q_rep = book.queue_at('B', px(773.28));
  require(q_rep != nullptr && q_rep->size() == 1 &&
              q_rep->front().order_id == 500099 && q_rep->front().size == 75,
          "replace order should sit at 773.28");
  require((kinds == std::vector<lob::EventKind>{
                        lob::EventKind::Clear, lob::EventKind::Add,
                        lob::EventKind::Add, lob::EventKind::Add,
                        lob::EventKind::Fill, lob::EventKind::Replace,
                        lob::EventKind::Cancel}),
          "event classification mismatch");

  auto flow = ofi.snapshot(106);
  require(flow.ofi_l1_1s != 0.0, "OFI should accumulate non-zero flow");

  // 2. GLBX.MDP3 test: F reduces directly, M preserves priority on down-modify.
  lob::OrderBook es_book(lob::Venue::GlbxMdp3);
  es_book.apply({1, 101, px(5750.00), 10, 1, 'A', 'B', lob::kFlagLast});
  es_book.apply({2, 102, px(5750.00), 5, 2, 'A', 'B', lob::kFlagLast});
  es_book.apply({3, 101, px(5750.00), 6, 3, 'M', 'B', lob::kFlagLast});
  require(es_book.queue_at('B', px(5750.00))->front().order_id == 101 &&
              es_book.queue_at('B', px(5750.00))->front().size == 6,
          "down-modify must keep front priority");
  auto r_fill =
      es_book.apply({4, 101, px(5750.00), 4, 4, 'F', 'B', lob::kFlagLast});
  require(r_fill.kind == lob::EventKind::Fill &&
              es_book.queue_at('B', px(5750.00))->front().size == 2,
          "GLBX fill size reduction");

  std::cout << "All unit tests passed.\n";
  return 0;
}
