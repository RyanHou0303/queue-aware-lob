#pragma once

#include "book_types.hpp"

#include <algorithm>
#include <cassert>
#include <map>
#include <optional>
#include <unordered_map>

namespace lob {

// One side of the limit order book (Bids walk high->low; Asks walk low->high).
class BookSide {
 public:
  explicit BookSide(bool descending) : descending_(descending) {}

  void clear() { levels_.clear(); }
  bool empty() const { return levels_.empty(); }

  int64_t best_price() const {
    if (levels_.empty()) return kUndefPrice;
    return descending_ ? levels_.rbegin()->first : levels_.begin()->first;
  }

  uint64_t level_qty(int64_t price) const {
    auto it = levels_.find(price);
    return it == levels_.end() ? 0 : it->second.total_qty;
  }

  const std::list<OrderNode>* queue_at(int64_t price) const {
    auto it = levels_.find(price);
    return it == levels_.end() ? nullptr : &it->second.orders;
  }

  std::list<OrderNode>::iterator push_back(int64_t price, OrderNode node) {
    auto& lvl = levels_[price];
    lvl.orders.push_back(node);
    lvl.total_qty += node.size;
    return std::prev(lvl.orders.end());
  }

  void shrink_in_place(int64_t price, std::list<OrderNode>::iterator it,
                       uint32_t delta) {
    auto lvl_it = levels_.find(price);
    assert(lvl_it != levels_.end());
    it->size -= delta;
    lvl_it->second.total_qty -= delta;
  }

  void remove(int64_t price, std::list<OrderNode>::iterator it) {
    auto lvl_it = levels_.find(price);
    assert(lvl_it != levels_.end());
    lvl_it->second.total_qty -= it->size;
    lvl_it->second.orders.erase(it);
    if (lvl_it->second.orders.empty()) {
      levels_.erase(lvl_it);
    }
  }

  void collect_top(size_t depth, std::vector<LevelSummary>& out) const {
    out.clear();
    out.reserve(std::min(depth, levels_.size()));
    if (descending_) {
      for (auto it = levels_.rbegin();
           it != levels_.rend() && out.size() < depth; ++it) {
        out.push_back({it->first, it->second.total_qty, it->second.orders.size()});
      }
    } else {
      for (auto it = levels_.begin();
           it != levels_.end() && out.size() < depth; ++it) {
        out.push_back({it->first, it->second.total_qty, it->second.orders.size()});
      }
    }
  }

 private:
  bool descending_;
  std::map<int64_t, PriceLevel> levels_;
};

class OrderBook {
 public:
  explicit OrderBook(Venue venue = Venue::XnasItch) : venue_(venue) {}

  ApplyResult apply(const MboEvent& ev) {
    ApplyResult res;
    res.committed = (ev.flags & kFlagLast) != 0;
    res.order_id = ev.order_id;

    switch (ev.action) {
      case 'R':
        clear();
        res.kind = EventKind::Clear;
        break;
      case 'A':
        apply_add(ev, res);
        break;
      case 'C':
        apply_cancel(ev, res);
        break;
      case 'F':
        apply_fill(ev, res);
        break;
      case 'M':
        apply_modify(ev, res);
        break;
      case 'T':
        res.kind = EventKind::Trade;
        res.side = ev.side;
        res.price = ev.price;
        res.delta_size = ev.size;
        break;
      default:
        break;
    }

    if (res.committed) {
      pending_replace_seq_.reset();
    }
    return res;
  }

  void clear() {
    bids_.clear();
    asks_.clear();
    orders_.clear();
    last_fill_.reset();
    pending_replace_seq_.reset();
  }

  BookView top_view(size_t depth = 10) const {
    BookView view;
    bids_.collect_top(depth, view.bids);
    asks_.collect_top(depth, view.asks);
    return view;
  }

  uint64_t level_qty(char side, int64_t price) const {
    if (side == 'B') return bids_.level_qty(price);
    if (side == 'A') return asks_.level_qty(price);
    return 0;
  }

  const std::list<OrderNode>* queue_at(char side, int64_t price) const {
    if (side == 'B') return bids_.queue_at(price);
    if (side == 'A') return asks_.queue_at(price);
    return nullptr;
  }

  bool is_crossed() const {
    return !bids_.empty() && !asks_.empty() &&
           bids_.best_price() >= asks_.best_price();
  }

  size_t active_order_count() const { return orders_.size(); }
  uint64_t next_seq() const { return next_seq_; }

 private:
  struct OrderLoc {
    char side;
    int64_t price;
    std::list<OrderNode>::iterator it;
  };

  struct PendingFill {
    uint64_t order_id;
    uint32_t sequence;
    uint32_t size;
  };

  Venue venue_;
  BookSide bids_{true};
  BookSide asks_{false};
  std::unordered_map<uint64_t, OrderLoc> orders_;
  std::optional<PendingFill> last_fill_;
  std::optional<uint32_t> pending_replace_seq_;
  uint64_t next_seq_{0};

  BookSide& side_of(char side) { return (side == 'B') ? bids_ : asks_; }

  void insert_order(uint64_t order_id, char side, int64_t price, uint32_t size,
                    ApplyResult& res) {
    const uint64_t seq = ++next_seq_;
    auto it = side_of(side).push_back(price, {order_id, size, seq});
    orders_[order_id] = {side, price, it};
    res.side = side;
    res.price = price;
    res.order_seq = seq;
    res.delta_size = size;
  }

  void erase_order(uint64_t order_id, OrderLoc loc) {
    side_of(loc.side).remove(loc.price, loc.it);
    orders_.erase(order_id);
  }

  void reduce_order(uint64_t order_id, uint32_t delta, ApplyResult& res) {
    auto map_it = orders_.find(order_id);
    if (map_it == orders_.end() || delta == 0) return;

    OrderLoc loc = map_it->second;
    const uint32_t actual = std::min(delta, loc.it->size);
    res.side = loc.side;
    res.price = loc.price;
    res.order_seq = loc.it->seq_num;
    res.delta_size = actual;

    if (actual >= loc.it->size) {
      erase_order(order_id, loc);
    } else {
      side_of(loc.side).shrink_in_place(loc.price, loc.it, actual);
    }
  }

  void apply_add(const MboEvent& ev, ApplyResult& res) {
    if (ev.price == kUndefPrice || ev.size == 0 ||
        (ev.side != 'B' && ev.side != 'A')) {
      return;
    }
    if (auto existing = orders_.find(ev.order_id); existing != orders_.end()) {
      erase_order(ev.order_id, existing->second);
    }
    insert_order(ev.order_id, ev.side, ev.price, ev.size, res);

    if (venue_ == Venue::XnasItch && pending_replace_seq_.has_value() &&
        *pending_replace_seq_ == ev.sequence) {
      res.kind = EventKind::Replace;
    } else {
      res.kind = EventKind::Add;
    }
    pending_replace_seq_.reset();
  }

  void apply_cancel(const MboEvent& ev, ApplyResult& res) {
    reduce_order(ev.order_id, ev.size, res);
    if (venue_ == Venue::XnasItch && last_fill_.has_value() &&
        last_fill_->order_id == ev.order_id &&
        last_fill_->sequence == ev.sequence &&
        last_fill_->size == ev.size) {
      res.kind = EventKind::Fill;
      last_fill_.reset();
    } else {
      res.kind = EventKind::Cancel;
      if (venue_ == Venue::XnasItch && !res.committed) {
        pending_replace_seq_ = ev.sequence;
      }
    }
  }

  void apply_fill(const MboEvent& ev, ApplyResult& res) {
    if (venue_ == Venue::GlbxMdp3) {
      reduce_order(ev.order_id, ev.size, res);
      res.kind = EventKind::Fill;
    } else {
      // XNAS.ITCH pairs F with a subsequent C of the same (order_id, sequence, size).
      last_fill_ = PendingFill{ev.order_id, ev.sequence, ev.size};
      res.kind = EventKind::None;
    }
  }

  void apply_modify(const MboEvent& ev, ApplyResult& res) {
    res.kind = EventKind::Modify;
    if (ev.price == kUndefPrice || ev.size == 0) {
      if (auto it = orders_.find(ev.order_id); it != orders_.end()) {
        res.side = it->second.side;
        res.price = it->second.price;
        res.order_seq = it->second.it->seq_num;
        res.delta_size = it->second.it->size;
        erase_order(ev.order_id, it->second);
      }
      return;
    }

    auto map_it = orders_.find(ev.order_id);
    if (map_it == orders_.end()) {
      apply_add(ev, res);
      res.kind = EventKind::Modify;
      return;
    }

    OrderLoc loc = map_it->second;
    if (loc.price == ev.price && ev.size <= loc.it->size) {
      const uint32_t diff = loc.it->size - ev.size;
      res.side = loc.side;
      res.price = loc.price;
      res.order_seq = loc.it->seq_num;
      res.delta_size = diff;
      if (diff > 0) {
        side_of(loc.side).shrink_in_place(loc.price, loc.it, diff);
      }
      return;
    }

    const char target_side =
        (ev.side == 'B' || ev.side == 'A') ? ev.side : loc.side;
    erase_order(ev.order_id, loc);
    insert_order(ev.order_id, target_side, ev.price, ev.size, res);
  }
};

}  // namespace lob
