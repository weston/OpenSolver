#include "equity.hpp"

#include <algorithm>
#include <cstring>
#include <iterator>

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
  std::array<int, NUM_COMBOS> index{};
};

Live live_hands(const std::array<float, NUM_COMBOS>& r, uint64_t dead) {
  Live l;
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
  int cs7[7];
  for (int i = 0; i < 5; ++i) cs7[i] = board5[i];
  thread_local std::vector<RankedHand> ranked;
  thread_local std::vector<double> winv;
  ranked.clear();
  for (int c : hands) {
    if (combo_mask(c) & bm) continue;
    cs7[5] = COMBOS[c].hi;
    cs7[6] = COMBOS[c].lo;
    ranked.emplace_back(evaluate(cs7, 7), static_cast<uint16_t>(c));
  }
  sort_strengths(ranked);
  thread_local std::vector<std::pair<uint32_t, int>> hs, vs;
  hs.clear();
  vs.clear();
  for (auto [rank, c] : ranked) {
    if (hero.by_combo[c]) hs.push_back({rank, hero.index[c]});
    if (vil.by_combo[c]) vs.push_back({rank, vil.index[c]});
  }
  double csall[NUM_CARDS] = {0}, total = 0;
  for (auto& v : vs) {
    int c = vil.combos[v.second];
    double w = vil.w[v.second];
    total += w;
    csall[COMBOS[c].hi] += w;
    csall[COMBOS[c].lo] += w;
  }
  double cs[NUM_CARDS];
  std::memset(cs, 0, sizeof(cs));
  double cum = 0;
  size_t j = 0;
  winv.assign(hs.size(), 0.0);
  for (size_t i = 0; i < hs.size(); ++i) {
    while (j < vs.size() && vs[j].first < hs[i].first) {
      int c = vil.combos[vs[j].second];
      double w = vil.w[vs[j].second];
      cum += w;
      cs[COMBOS[c].hi] += w;
      cs[COMBOS[c].lo] += w;
      ++j;
    }
    int hc = hero.combos[hs[i].second];
    winv[i] = cum - cs[COMBOS[hc].hi] - cs[COMBOS[hc].lo];
  }
  std::memset(cs, 0, sizeof(cs));
  cum = 0;
  size_t k = vs.size();
  for (size_t i = hs.size(); i-- > 0;) {
    while (k > 0 && vs[k - 1].first > hs[i].first) {
      int c = vil.combos[vs[k - 1].second];
      double w = vil.w[vs[k - 1].second];
      cum += w;
      cs[COMBOS[c].hi] += w;
      cs[COMBOS[c].lo] += w;
      --k;
    }
    int idx = hs[i].second;
    int hc = hero.combos[idx];
    double lose = cum - cs[COMBOS[hc].hi] - cs[COMBOS[hc].lo];
    // Inclusion-exclusion: the identical villain combo contains both hero cards and was
    // subtracted twice, so add it back once.
    double comp = total - csall[COMBOS[hc].hi] - csall[COMBOS[hc].lo] + vil.by_combo[hc];
    win[idx] += winv[i];
    compat[idx] += comp;
    tie[idx] += comp - winv[i] - lose;
  }
}

// A separate result per runout lets us add in deal order for every thread count.
// Work in blocks to bound scratch space even with both players at full range.
void accumulate_runouts(const std::vector<std::array<int, 5>>& boards, const Live& h, const Live& v,
                        const std::vector<int>& hands, double* win, double* tie, double* compat) {
  const size_t n = h.combos.size();
  constexpr size_t budget = 8 * 1024 * 1024;
  const size_t block = std::min(boards.size(), budget / (3 * n * sizeof(double)));
  std::vector<double> scratch(3 * n * block);
  for (size_t start = 0; start < boards.size(); start += block) {
    const size_t count = std::min(block, boards.size() - start);
    pool().parallel_for(static_cast<int>(count), [&](int k) {
      double* p = scratch.data() + k * (3 * n);
      if (start) std::fill_n(p, 3 * n, 0.0);
      accumulate_board(boards[start + k].data(), h, v, hands, p, p + n, p + 2 * n);
    });
    for (size_t k = 0; k < count; ++k) {
      const double* p = scratch.data() + k * (3 * n);
      for (size_t i = 0; i < n; ++i) {
        win[i] += p[i];
        tie[i] += p[n + i];
        compat[i] += p[2 * n + i];
      }
    }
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
