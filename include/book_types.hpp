#pragma once

#include <cstdint>
#include <limits>
#include <list>
#include <vector>

namespace lob {

inline constexpr int64_t kUndefPrice = std::numeric_limits<int64_t>::max();
inline constexpr uint8_t kFlagLast = 0x80;

inline constexpr uint64_t kNsPerUs = 1'000ULL;
inline constexpr uint64_t kNsPerMs = 1'000'000ULL;
inline constexpr uint64_t kNsPerSec = 1'000'000'000ULL;
inline constexpr uint64_t kNsPerHour = 3'600ULL * kNsPerSec;
inline constexpr uint64_t kNsPerDay = 86'400ULL * kNsPerSec;

enum class Venue {
  XnasItch,  // 'F' pairs with 'C' (same sequence); only 'C' reduces book.
  GlbxMdp3,  // 'F' reduces book directly; 'M' updates in-place or re-queues.
};

enum class EventKind : uint8_t {
  None = 0,
  Clear,
  Add,
  Cancel,
  Fill,
  Replace,
  Modify,
  Trade,
};

struct MboEvent {
  uint64_t ts_event{0};
  uint64_t order_id{0};
  int64_t price{kUndefPrice};  // Fixed-point (1e-9)
  uint32_t size{0};
  uint32_t sequence{0};
  char action{'N'};  // R, A, C, M, F, T, N
  char side{'N'};    // B, A, N
  uint8_t flags{0};  // Bitmask (kFlagLast = 0x80)
};

struct OrderNode {
  uint64_t order_id;
  uint32_t size;
  uint64_t seq_num;  // Strictly monotonic FIFO arrival token
};

struct PriceLevel {
  uint64_t total_qty{0};
  std::list<OrderNode> orders;  // front = oldest, back = newest
};

struct LevelSummary {
  int64_t price{0};
  uint64_t total_qty{0};
  size_t order_count{0};
};

struct BookView {
  std::vector<LevelSummary> bids;
  std::vector<LevelSummary> asks;

  bool has_bbo() const { return !bids.empty() && !asks.empty(); }
  int64_t best_bid() const { return bids.empty() ? 0 : bids[0].price; }
  int64_t best_ask() const { return asks.empty() ? 0 : asks[0].price; }

  double mid_price() const {
    return has_bbo() ? 0.5 * (bids[0].price + asks[0].price) / 1e9 : 0.0;
  }

  int64_t spread_ticks(int64_t tick_fixed) const {
    return has_bbo() ? (asks[0].price - bids[0].price) / tick_fixed : 0;
  }
};

// Describes the exact atomic effect of one MboEvent on the book.
struct ApplyResult {
  bool committed{false};  // True when F_LAST marks steady state
  EventKind kind{EventKind::None};
  char side{'N'};
  int64_t price{kUndefPrice};
  uint64_t order_id{0};
  uint64_t order_seq{0};  // FIFO sequence of the affected order (prior to erase)
  uint32_t delta_size{0}; // Quantity removed or added
};

}  // namespace lob
