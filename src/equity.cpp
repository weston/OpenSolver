#include "equity.hpp"

#include <algorithm>
#include <iterator>
#include <memory>

#include "eval.hpp"
#include "parallel.hpp"
#include "pfh2h.hpp"
#include "strength_order.hpp"

namespace pio {

namespace {

struct Live {
  std::vector<int> combos;
  std::vector<float> w;
  std::array<float, NUM_COMBOS> by_combo{};
  std::array<int, NUM_COMBOS> index;
};

Live live_hands(const std::array<float, NUM_COMBOS>& r, uint64_t dead) {
  Live l;
  l.index.fill(-1);
  for (int c = 0; c < NUM_COMBOS; ++c)
    if (r[c] > 0 && !(combo_mask(c) & dead)) {
      l.combos.push_back(c);
      l.w.push_back(r[c]);
      l.by_combo[c] = r[c];
      l.index[c] = static_cast<int>(l.combos.size()) - 1;
    }
  return l;
}

// Rank shared hands once per board. Sorting by combo number preserves
// each side's order within a tie because live_hands visits combos in order.
std::vector<int> combined_hands(const Live& h, const Live& v) {
  std::vector<int> hands;
  hands.reserve(h.combos.size() + v.combos.size());
  std::set_union(h.combos.begin(), h.combos.end(), v.combos.begin(), v.combos.end(), std::back_inserter(hands));
  return hands;
}

// For a complete 5-card board, add per hero hand: weighted villain mass it beats (win), ties with
// (tie), and the total compatible villain mass (compat). Card removal is exact: villain hands
// sharing a card with the hero hand or the board are excluded.
void accumulate_board(const int* board5, const Live& hero, const Live& vil, const std::vector<int>& hands,
                      double* win, double* tie, double* compat) {
  uint64_t bm = 0;
  for (int i = 0; i < 5; ++i) bm |= card_bit(board5[i]);
  BoardOrder order(board5);
  for (int c : hands)
    if (!(combo_mask(c) & bm)) order.add(static_cast<uint16_t>(c));
  thread_local std::vector<double> winv;
  BoardOrder::Groups groups;
  order.grouped(groups);
  // Visit each tie as a group, reading the weights of weaker hands
  // before adding the group's own weights. The completed sweep also
  // gives the totals for this board.
  double csall[NUM_CARDS] = {}, total = 0;
  winv.resize(groups.end[groups.count]);
  for (int g = 1; g <= groups.count; ++g) {
    const size_t first = groups.end[g - 1], end = groups.end[g];
    for (size_t i = first; i < end; ++i) {
      const auto cards = COMBOS[groups.hands[i]];
      winv[i] = total - csall[cards.hi] - csall[cards.lo];
    }
    for (size_t i = first; i < end; ++i) {
      const int c = groups.hands[i];
      const double w = vil.by_combo[c];
      if (!w) continue;
      total += w;
      csall[COMBOS[c].hi] += w;
      csall[COMBOS[c].lo] += w;
    }
  }
  // The reverse sweep counts losses in decreasing strength and
  // decreasing combo order, just as in the original two-list walk.
  double cs[NUM_CARDS] = {}, cum = 0;
  for (int g = groups.count; g; --g) {
    const size_t first = groups.end[g - 1], end = groups.end[g];
    for (size_t i = first; i < end; ++i) {
      const int c = groups.hands[i];
      const int idx = hero.index[c];
      if (idx < 0) continue;
      const auto cards = COMBOS[c];
      const double lose = cum - cs[cards.hi] - cs[cards.lo];
      // The identical combo was subtracted twice.
      const double comp = total - csall[cards.hi] - csall[cards.lo] + vil.by_combo[c];
      win[idx] += winv[i];
      compat[idx] += comp;
      tie[idx] += comp - winv[i] - lose;
    }
    for (size_t i = end; i-- > first;) {
      const int c = groups.hands[i];
      const double w = vil.by_combo[c];
      if (!w) continue;
      cum += w;
      cs[COMBOS[c].hi] += w;
      cs[COMBOS[c].lo] += w;
    }
  }
}

// A separate result per runout lets us add in deal order for every thread count.
// Work in blocks to bound scratch space even with both players at full range.
void accumulate_runouts(const std::vector<std::array<int, 5>>& boards, const Live& h, const Live& v,
                        const std::vector<int>& hands, double* win, double* tie, double* compat) {
  const size_t n = h.combos.size();
  // Round each row up to a multiple of sixteen doubles. Each worker
  // initializes its own runouts, including those in the first block.
  const size_t stride = (n + 15u) & ~size_t(15);
  constexpr size_t budget = 8 * 1024 * 1024;
  const size_t block = std::min(boards.size(), budget / (3 * stride * sizeof(double)));
  auto scratch = std::make_unique_for_overwrite<double[]>(3 * stride * block);
  for (size_t start = 0; start < boards.size(); start += block) {
    const size_t count = std::min(block, boards.size() - start);
    pool().parallel_for(static_cast<int>(count), [&](int k) {
      double* p = scratch.get() + k * (3 * stride);
      std::fill_n(p, 3 * stride, 0.0);
      accumulate_board(boards[start + k].data(), h, v, hands, p, p + stride, p + 2 * stride);
    });
    // For a single card to come the caller can finish the short sum.
    // Otherwise split the hands, keeping the deal order within each sum.
    const size_t width = count <= NUM_CARDS ? n : 32;
    const size_t chunks = (n + width - 1) / width;
    auto reduce = [&](size_t task) {
      const size_t first = task * width;
      const size_t end = std::min(n, first + width);
      for (size_t k = 0; k < count; ++k) {
        const double* p = scratch.get() + k * (3 * stride);
        for (size_t i = first; i < end; ++i) {
          win[i] += p[i];
          tie[i] += p[stride + i];
          compat[i] += p[2 * stride + i];
        }
      }
    };
    if (chunks == 1) reduce(0);
    else pool().parallel_for(static_cast<int>(chunks), reduce);
  }
}

}  // namespace

EquityResult range_equity(const std::vector<int>& board, const std::array<float, NUM_COMBOS>& hero,
                          const std::array<float, NUM_COMBOS>& villain, bool parallel) {
  EquityResult res;
  uint64_t bm = board_mask(board);
  Live h = live_hands(hero, bm), v = live_hands(villain, bm);
  if (h.combos.empty() || v.combos.empty()) return res;
  std::vector<double> win(h.combos.size(), 0), tie(h.combos.size(), 0), compat(h.combos.size(), 0);
  std::array<int, 5> b5{};
  for (size_t i = 0; i < board.size(); ++i) b5[i] = board[i];
  std::vector<int> avail;
  for (int c = 0; c < NUM_CARDS; ++c)
    if (!(bm & card_bit(c))) avail.push_back(c);
  int need = 5 - static_cast<int>(board.size());
  const auto hands = need == 5 ? std::vector<int>{} : combined_hands(h, v);
  if (need == 5) {
    // A preflop node (#371): the exact hand-vs-hand table, counts over the C(48,5) boards of each pair.
    // (The enumeration below deals at most 2 cards; with no board it read b5[0..2] uninitialized.)
    const PfTable& T = pf_table();
    for (size_t i = 0; i < h.combos.size(); ++i) {
      const int hc = h.combos[i];
      const uint64_t hm = combo_mask(hc);
      double w_ = 0, t_ = 0, c_ = 0;
      for (size_t j = 0; j < v.combos.size(); ++j) {
        const int vc = v.combos[j];
        if (combo_mask(vc) & hm) continue;
        const double wv = v.w[j];
        const size_t k = static_cast<size_t>(hc) * NUM_COMBOS + vc;
        w_ += wv * T.win[k];
        t_ += wv * T.tie[k];
        c_ += wv * PF_BOARDS_PER_PAIR;
      }
      win[i] = w_;
      tie[i] = t_;
      compat[i] = c_;
    }
  } else if (need == 0) {
    accumulate_board(b5.data(), h, v, hands, win.data(), tie.data(), compat.data());
  } else {
    const bool batch = parallel && h.combos.size() + v.combos.size() >= 64 && pool().threads() > 1;
    std::vector<std::array<int, 5>> boards;
    auto visit = [&] {
      if (batch) boards.push_back(b5);
      else accumulate_board(b5.data(), h, v, hands, win.data(), tie.data(), compat.data());
    };
    if (need == 1) {
      for (int c : avail) {
        b5[4] = c;
        visit();
      }
    } else {
      for (size_t x = 0; x < avail.size(); ++x)
        for (size_t y = x + 1; y < avail.size(); ++y) {
          b5[3] = avail[x];
          b5[4] = avail[y];
          visit();
        }
    }
    if (batch) accumulate_runouts(boards, h, v, hands, win.data(), tie.data(), compat.data());
  }
  double csall[NUM_CARDS] = {0}, total = 0;
  for (size_t i = 0; i < v.combos.size(); ++i) {
    total += v.w[i];
    csall[COMBOS[v.combos[i]].hi] += v.w[i];
    csall[COMBOS[v.combos[i]].lo] += v.w[i];
  }
  double num = 0, den = 0;
  for (size_t i = 0; i < h.combos.size(); ++i) {
    int hc = h.combos[i];
    double m = total - csall[COMBOS[hc].hi] - csall[COMBOS[hc].lo] + v.by_combo[hc];
    res.matchups[hc] = static_cast<float>(m);
    res.eq[hc] = compat[i] > 0 ? static_cast<float>((win[i] + 0.5 * tie[i]) / compat[i]) : 0.0f;
    num += h.w[i] * (win[i] + 0.5 * tie[i]);
    den += h.w[i] * compat[i];
  }
  res.total = den > 0 ? num / den : 0;
  return res;
}

int preflop_class(int combo) {
  int a = COMBOS[combo].hi, b = COMBOS[combo].lo;
  int ra = card_rank(a), rb = card_rank(b);
  int hi = std::max(ra, rb), lo = std::min(ra, rb);
  bool suited = card_suit(a) == card_suit(b);
  // show_preflop_order: rows r1 = A..2, cols r2 = A..2; r1 > r2 -> suited, r1 < r2 -> offsuit.
  int r1, r2;
  if (hi == lo) r1 = r2 = hi;
  else if (suited) {
    r1 = hi;
    r2 = lo;
  } else {
    r1 = lo;
    r2 = hi;
  }
  return (12 - r1) * 13 + (12 - r2);
}

int preflop_class_of_name(const std::string& name) {
  if (name.size() < 2) return -1;
  int a = parse_rank(name[0]), b = parse_rank(name[1]);
  if (a < 0 || b < 0) return -1;
  int hi = std::max(a, b), lo = std::min(a, b);
  int r1, r2;
  if (hi == lo) r1 = r2 = hi;
  else if (name.size() > 2 && name[2] == 's') {
    r1 = hi;
    r2 = lo;
  } else {
    r1 = lo;
    r2 = hi;
  }
  return (12 - r1) * 13 + (12 - r2);
}

PreflopEquity preflop_equity(const std::array<float, NUM_COMBOS>& hero, const std::array<float, NUM_COMBOS>& villain,
                             int boards) {
  (void)boards;  // exact via the hand-vs-hand table; the Monte Carlo count is ignored
  const PfTable& t = pf_table();
  PreflopEquity res;
  res.eq.assign(169, 0);
  res.matchups.assign(169, 0);
  Live h = live_hands(hero, 0), v = live_hands(villain, 0);
  std::vector<double> cw(169, 0), cn(169, 0), cm(169, 0);
  double csall[NUM_CARDS] = {0}, vtotal = 0;
  for (size_t i = 0; i < v.combos.size(); ++i) {
    vtotal += v.w[i];
    csall[COMBOS[v.combos[i]].hi] += v.w[i];
    csall[COMBOS[v.combos[i]].lo] += v.w[i];
  }
  const double inv_n = 1.0 / PF_BOARDS_PER_PAIR;
  double num = 0, den = 0;
  for (size_t i = 0; i < h.combos.size(); ++i) {
    int hc = h.combos[i];
    int k = preflop_class(hc);
    double mu = vtotal - csall[COMBOS[hc].hi] - csall[COMBOS[hc].lo] + v.by_combo[hc];  // card removal
    // Exactly: equity vs the villain range = sum_o w_o * (win(h,o) + tie(h,o)/2) / C(48,5).
    const uint32_t* wrow = t.win.data() + static_cast<size_t>(hc) * NUM_COMBOS;
    const uint32_t* trow = t.tie.data() + static_cast<size_t>(hc) * NUM_COMBOS;
    uint64_t hm = combo_mask(hc);
    double eq = 0;
    for (size_t j = 0; j < v.combos.size(); ++j) {
      int oc = v.combos[j];
      if (combo_mask(oc) & hm) continue;
      eq += static_cast<double>(v.w[j]) * (wrow[oc] + 0.5 * trow[oc]);
    }
    eq *= inv_n;
    cm[k] += h.w[i] * mu;
    cw[k] += h.w[i] * eq;
    cn[k] += h.w[i] * mu;
    num += h.w[i] * eq;
    den += h.w[i] * mu;
  }
  for (int k = 0; k < 169; ++k) {
    res.eq[k] = cn[k] > 0 ? static_cast<float>(cw[k] / cn[k]) : 0.0f;
    res.matchups[k] = static_cast<float>(cm[k]);
  }
  res.total = den > 0 ? num / den : 0;
  return res;
}

}  // namespace pio
