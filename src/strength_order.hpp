#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <utility>
#include <vector>

#include "cards.hpp"
#include "eval.hpp"

namespace pio {

using RankedHand = std::pair<uint32_t, uint16_t>;  // evaluate() result, hand index

// On a fixed five-card board, evaluate one representative of each
// class of hands that must tie. Different classes can still tie.
// For a non-flush the two hole card ranks suffice. For a flush the
// only extra ranks that matter are those in the flush suit.
class BoardOrder {
  static constexpr int pairs = 13 * 14 / 2;   // includes pocket pairs
  static constexpr int suited = 13 * 12 / 2;
  static constexpr int classes = pairs + suited + 13;  // 13 possible single flush cards
  static_assert(classes < UINT8_MAX);
  using Map = std::array<uint8_t, NUM_COMBOS>;

  // Only one suit can have at least three cards on the board. The nine
  // maps cover no flush, three on board and four or more on board.
  static const Map& lookup(const int* board) {
    static const auto maps = [] {
      std::array<Map, 9> m{};
      for (int c = 0; c < NUM_COMBOS; ++c) {
        const Combo h = COMBOS[c];
        const int hi = card_rank(h.hi), lo = card_rank(h.lo);
        m[0][c] = static_cast<uint8_t>(hi * (hi + 1) / 2 + lo);
        for (int s = 0; s < 4; ++s) {
          const bool a = card_suit(h.hi) == s, b = card_suit(h.lo) == s;
          const int both = pairs + hi * (hi - 1) / 2 + lo;
          m[1 + s][c] = a && b ? static_cast<uint8_t>(both) : m[0][c];
          // With five cards of a suit there are at least five distinct
          // ranks, ruling out quads and full houses. Only cards of that
          // suit can affect the best flush or straight flush.
          const int one = pairs + suited + (a ? hi : lo);
          m[5 + s][c] = a != b ? static_cast<uint8_t>(one) : m[1 + s][c];
        }
      }
      return m;
    }();
    int count[4] = {};
    for (int i = 0; i < 5; ++i) ++count[card_suit(board[i])];
    for (int s = 0; s < 4; ++s)
      if (count[s] >= 3) return maps[(count[s] == 3 ? 1 : 5) + s];
    return maps[0];
  }

  int cards_[7];
  const Map* map_;
  uint16_t hands_[NUM_COMBOS];
  uint16_t count_[classes] = {};
  uint32_t score_[classes], keys_[classes];
  int size_ = 0, used_ = 0;

  // A score fits in 24 bits. The class in the low byte makes each key
  // unique, so the number of smaller keys is its exact position. This
  // short inner loop can compare many classes in parallel.
  int ranks(uint8_t* rank, uint16_t* start) const {
    uint8_t order[classes];
    for (int i = 0; i < used_; ++i) {
      int pos = 0;
      for (int j = 0; j < used_; ++j) pos += keys_[j] < keys_[i];
      order[pos] = static_cast<uint8_t>(keys_[i]);
    }
    uint8_t group = 0;
    uint16_t offset = 0;
    for (int i = 0; i < used_; ++i) {
      const uint8_t id = order[i];
      if (!i || score_[id] != score_[order[i - 1]]) {
        ++group;
        if (start) start[group] = offset;
      }
      rank[id] = group;
      offset += count_[id];
    }
    return group;
  }

 public:
  template <class Card>
  explicit BoardOrder(const Card* board) {
    std::copy_n(board, 5, cards_);
    map_ = &lookup(cards_);
  }

  // Add each unblocked hand at most once, in ascending combo order.
  void add(uint16_t c) {
    const uint8_t id = (*map_)[c];
    if (!count_[id]++) {
      cards_[5] = COMBOS[c].hi;
      cards_[6] = COMBOS[c].lo;
      score_[id] = evaluate(cards_, 7);
      keys_[used_++] = (score_[id] << 8) | id;
    }
    hands_[size_++] = c;
  }

  int group_count() const {
    uint8_t rank[classes];
    return ranks(rank, nullptr);
  }

  // Write dense ranks starting at one. The table builders need no
  // ordering within a tie.
  template <class Write>
  void for_each_rank(Write write) const {
    uint8_t rank[classes];
    ranks(rank, nullptr);
    for (int i = 0; i < size_; ++i) {
      const auto c = hands_[i];
      write(c, rank[(*map_)[c]]);
    }
  }

  // The cursor after the last hand is the exclusive end of each tie.
  struct Groups {
    uint16_t hands[NUM_COMBOS];
    uint16_t end[classes + 1];
    int count;
  };

  void grouped(Groups& out) const {
    uint8_t rank[classes];
    out.end[0] = 0;
    out.count = ranks(rank, out.end);
    for (int i = 0; i < size_; ++i) {
      const auto c = hands_[i];
      out.hands[out.end[rank[(*map_)[c]]]++] = c;
    }
  }

  // A shared cursor for each strength keeps ties in input order,
  // including ties spanning several classes.
  void sorted(std::vector<RankedHand>& out) const {
    uint8_t rank[classes];
    uint16_t next[classes + 1];
    ranks(rank, next);
    out.resize(size_);
    for (int i = 0; i < size_; ++i) {
      const auto c = hands_[i];
      const uint8_t id = (*map_)[c];
      out[next[rank[id]]++] = {score_[id], c};
    }
  }
};

}  // namespace pio
