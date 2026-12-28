// Engine smoke test: exploitability must fall toward 0 on river / turn / flop trees.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <limits>
#include <map>
#include <string>

#include "../src/cards.hpp"
#include "../src/eval.hpp"
#include "../src/equity.hpp"
#include "../src/fp16_sums.hpp"
#include "../src/game.hpp"
#include "../src/parallel.hpp"
#include "../src/pfh2h.hpp"
#include "../src/range.hpp"
#include "../src/reach_digits.hpp"
#include "../src/solver.hpp"
#include "../src/triangle_sums.hpp"
#include "../src/state_transfer.hpp"
#include "../src/gpu.hpp"
#include "../src/upi.hpp"

using namespace pio;

template <class V>
static bool same_bytes(const V& a, const V& b) {
  return a.size() == b.size() &&
         (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(a[0])) == 0);
}

// With one chip per possible board in each stack and no dead money,
// a disjoint pair pays exactly its wins minus its losses. Use binary
// fractions so both ways of averaging give the same float bits.
static bool preflop_showdowns() {
  for (int mode : {0, 1, 2, 3, 4, 5, 6}) {
    GameConfig cfg;
    cfg.preflop = true;
    cfg.pot[0] = 100, cfg.pot[1] = 50;
    cfg.eff_stack = PF_BOARDS_PER_PAIR;
    cfg.lines.add = {{cfg.eff_stack, cfg.eff_stack}};
    cfg.range[0].fill(1.f);
    cfg.range[1].fill(1.f);
    if (mode >= 4) {
      // A fixed hand against the full range, a small product, and an incomplete group of four.
      const int first = mode == 4 ? 1 : mode == 5 ? 6 : 7;
      const int second = mode == 4 ? NUM_COMBOS : mode == 5 ? 6 : 11;
      std::fill(cfg.range[0].begin() + first, cfg.range[0].end(), 0.f);
      std::fill(cfg.range[1].begin() + second, cfg.range[1].end(), 0.f);
    } else if (mode != 0) {
      for (int h = 0; h < NUM_COMBOS; ++h)
        if (mode == 3 ? h % 3 == 0 : h % 5 != 0) cfg.range[1][h] = 0.f;
    }
    cfg.union_hands = mode == 2;
    GameTree g;
    std::string err;
    if (!g.build(cfg, err, false)) return false;
    Solver s(g);
    const PfTable& table = pf_table();
    int checked = 0;
    for (const GNode& node : g.nodes) {
      if (node.kind != ANodeKind::Showdown || node.board_len != 0 || !g.allins[node.aux].exact) continue;
      if (g.term_pay(node).w[0] != cfg.eff_stack) continue;
      ++checked;
      for (int p : {0, 1}) {
        const int o = 1 - p;
        for (int stride : {1, 23, 0}) {
          std::vector<float> reach(g.num_hands(o)), expected(g.num_hands(p)), actual(expected.size(), -1.f);
          for (int j = 0; j < g.num_hands(o); ++j)
            if (stride && j % stride == 0 && g.init_reach[o][j] != 0.f)
              reach[j] = float(1 + (j * 71) % 251) / 256.f;
          for (int h = 0; h < g.num_hands(p); ++h) {
            const int a = g.hands[p][h];
            double value = 0;
            for (int j = 0; j < g.num_hands(o); ++j) {
              const int b = g.hands[o][j];
              if (combo_mask(a) & combo_mask(b)) continue;
              const int i = a * NUM_COMBOS + b;
              const int losses = PF_BOARDS_PER_PAIR - table.win[i] - table.tie[i];
              value += reach[j] * (double(table.win[i]) - losses);
            }
            expected[h] = static_cast<float>(value);
          }
          s.showdown_value(node, p, reach.data(), actual.data());
          if (!same_bytes(expected, actual)) return false;
        }
      }
    }
    if (!checked) return false;
  }
  std::puts("[preflop showdowns] both players match wins minus losses for full, unequal, union and small ranges");
  return true;
}

// Accumulate every opponent hand and its two blockers in hand order.
// Compare the float bits even when a board or a line has zeroed a reach.
static bool compatible_hands() {
  for (int mode : {0, 1, 2}) {
    GameConfig cfg;
    cfg.preflop = true;
    cfg.pot[0] = 100, cfg.pot[1] = 50;
    cfg.eff_stack = 800;
    cfg.lines.add = {{250, 250}, {800, 800}};
    cfg.range[0].fill(1.f);
    cfg.range[1].fill(1.f);
    if (mode != 0)
      for (int h = 0; h < NUM_COMBOS; h += 3) cfg.range[1][h] = 0.f;
    cfg.union_hands = mode == 2;
    GameTree g;
    std::string err;
    if (!g.build(cfg, err, false) || (g.num_hands(1) == NUM_COMBOS) != (mode != 1)) return false;
    Solver s(g);
    for (int p : {0, 1}) {
      const int o = 1 - p;
      for (int stride : {1, 11, 137, 0}) {
        std::vector<float> reach(g.num_hands(o)), expected(g.num_hands(p)), actual(expected.size(), -1.f);
        float total = 0, cards[NUM_CARDS] = {};
        for (int h = 0; h < g.num_hands(o); ++h) {
          const int ci = g.hands[o][h];
          if (stride && h % stride == 0 && cfg.range[o][ci] > 0)
            reach[h] = std::ldexp(float((73 * h + 17) % 251), -(9 + h % 140));
          total += reach[h];
          cards[COMBOS[ci].hi] += reach[h];
          cards[COMBOS[ci].lo] += reach[h];
        }
        for (int h = 0; h < g.num_hands(p); ++h) {
          const int ci = g.hands[p][h], same = g.local[o][ci];
          expected[h] = total - cards[COMBOS[ci].hi] - cards[COMBOS[ci].lo];
          if (same >= 0) expected[h] += reach[same];
        }
        s.compat_mass(p, reach.data(), actual.data());
        if (!same_bytes(actual, expected)) return false;
      }
    }
  }
  std::puts("[compatible hands] full, unequal and union ranges match the hand-order sums");
  return true;
}

// Price all four table choices from the boards actually kept. Two flops share
// two cards, so the same five-card board can be used by both and by both streets.
static bool allin_levels() {
  GameConfig cfg;
  cfg.preflop = true;
  cfg.collapse_checkdowns = true;
  cfg.pot[0] = 100, cfg.pot[1] = 50;
  cfg.eff_stack = 10000;
  cfg.lines.add = {{250, 250}, {10000, 10000}};
  Schematic sc;
  sc.exit_line = {250, 250};
  sc.pot[0] = sc.pot[1] = 250;
  sc.eff_stack = 10000;
  sc.lines.add = {{250, 500, 500, 1000}, {250, 250, 500, 10000}, {250, 10000}};
  cfg.schematics.push_back(sc);
  for (int c : {parse_card("2s"), parse_card("7h")})
    cfg.subset.push_back({1.f, {parse_card("Qs"), parse_card("4h"), c}});
  std::string err;
  if (!parse_range("22+,A2s+,KTs+,AKo", cfg.range[0], err)) return false;
  for (bool same : {true, false}) {
    cfg.range[1] = cfg.range[0];
    if (!same && !parse_range("QQ+,AQs+,AKo", cfg.range[1], err)) return false;
    int best = -1;
    uint64_t least = 0;
    for (int ask : {0, 1, 2, 3, -1}) {
      GameTree g;
      g.allin_plan = ask;
      if (!g.build(cfg, err, false)) return false;
      uint64_t bytes = 0;
      int chosen = 0, levels = 0;
      for (const AllinRunouts& ar : g.allins) {
        if (ar.exact) continue;
        const int level = ar.cards.size() == 4 ? 2 : 1;
        levels |= level;
        uint64_t mask = 0;
        for (uint8_t c : ar.cards) mask |= card_bit(c);
        int live = 0;
        for (uint16_t h : g.hands[0]) live += (combo_mask(h) & mask) == 0;
        if (live != g.allin_live_hands(ar)) return false;
        if (ar.table) {
          chosen |= level;
          bytes += g.allin_table_bytes(ar);
        }
      }
      for (const auto& sb : g.showdowns)
        bytes += sizeof(sb) + sizeof(SdEntry) * (sb.ent[0].size() + sb.ent[1].size());
      if (levels != 3 || chosen != (ask < 0 ? best : ask)) return false;
      if (ask >= 0 && (best < 0 || bytes <= least)) best = ask, least = bytes;
    }
  }
  std::puts("[all-in levels] prices from the retained boards and hand counts agree");
  return true;
}

// Compare bytes before estimate_tree rounds them to MB. The dry build
// still fills every node and every hand list on every showdown board.
static bool tree_estimates() {
  auto match = [](const GameConfig& cfg, int plan, bool predictive) {
    std::string err, why;
    GameTree g;
    g.allin_plan = plan;
    if (!g.build(cfg, err, false)) return false;
    const auto size = GameTree::estimate(cfg, why, predictive, {}, plan);
    return size && size->large == g.memory_bytes_for(false, predictive) &&
           size->small == g.memory_bytes_for(true, predictive);
  };
  GameConfig cfg;
  std::string err;
  if (!parse_range("QQ+,AQs+,KQs,76s", cfg.range[0], err) ||
      !parse_range("AA,KK,AQs+,AKo,T9s", cfg.range[1], err)) return false;
  cfg.eff_stack = 10000;
  cfg.pot[2] = 100;
  parse_cards("Qs4s2s", cfg.board);
  cfg.lines.add = {{0, 0, 0, 120, 120, 300}, {20, 20, 100, 100, 300}, {20, 10000}};
  for (bool iso : {false, true}) {
    cfg.iso_flop = iso;
    cfg.river_sizing = iso ? RiverSizing::Smart : RiverSizing::Full;
    if (!match(cfg, -1, iso)) return false;
  }

  cfg.preflop = true;
  cfg.board.clear();
  cfg.pot[0] = 100, cfg.pot[1] = 50, cfg.pot[2] = 0;
  cfg.lines.add = {{250, 250}, {10000, 10000}};
  if (!match(cfg, -1, false)) return false;
  Schematic sc;
  sc.exit_line = {250, 250};
  sc.pot[0] = sc.pot[1] = 250;
  sc.eff_stack = cfg.eff_stack;
  sc.lines.add = {{250, 500, 500, 1000}, {250, 250, 500, 10000}, {250, 10000}};
  cfg.schematics.push_back(sc);
  for (int c : {parse_card("2s"), parse_card("7h")})
    cfg.subset.push_back({1.f, {parse_card("Qs"), parse_card("4h"), c}});
  for (bool collapse : {false, true}) {
    cfg.collapse_checkdowns = collapse;
    for (int plan : {-1, 0, 3})
      if (!match(cfg, plan, collapse)) return false;
  }
  std::puts("[tree estimates] both byte counts match fully expanded trees");
  return true;
}

// Sum the total, each single-card weight and the two-card weight
// independently for every pair. The four float conversions matter.
static bool flop_weights() {
  GameConfig cfg;
  cfg.preflop = true;
  cfg.pot[0] = 100, cfg.pot[1] = 50;
  cfg.eff_stack = 800;
  cfg.lines.add = {{250, 250}, {800, 800}};
  cfg.subset = {{.07f, {parse_card("Qs"), parse_card("4h"), parse_card("2s")}},
                {.21f, {parse_card("Jh"), parse_card("8s"), parse_card("4d")}},
                {.72f, {parse_card("7s"), parse_card("7h"), parse_card("3d")}}};
  std::string err;
  if (!parse_range("QQ+,AQs+,76s", cfg.range[0], err)) return false;
  for (auto range : {"QQ+,AQs+:0.25,76s", "44-22,KQs,KJs,T9s", "AA,AsKs,7h7c"}) {
    if (!parse_range(range, cfg.range[1], err)) return false;
    GameTree g;
    if (!g.build(cfg, err, false)) return false;
    g.compute_flop_compat();
    double sum = 0;
    for (const auto& f : cfg.subset) sum += f.weight;
    for (int p : {0, 1}) {
      const int o = 1 - p;
      std::vector<float> expected(g.flop_compat[p].size(), GameTree::kBlockedPair);
      for (int h = 0; h < g.num_hands(p); ++h) {
        const auto hero = combo_mask(g.hands[p][h]);
        for (int j = 0; j < g.num_hands(o); ++j) {
          const auto opp = combo_mask(g.hands[o][j]);
          if (hero & opp) continue;
          double total = 0, high = 0, low = 0, both = 0;
          for (const auto& f : cfg.subset) {
            const double w = f.weight / sum * (1.0 / g.perm_all.size());
            for (uint8_t pm : g.perm_all) {
              uint64_t mask = 0;
              for (int c : f.cards) mask |= card_bit(PERM_CARD[pm][c]);
              if (hero & mask) continue;
              total += w;
              if (mask & card_bit(g.hcard[o][0][j])) high += w;
              if (mask & card_bit(g.hcard[o][1][j])) low += w;
              if ((mask & opp) == opp) both += w;
            }
          }
          expected[g.flop_index(p, h, j)] = float(total) - float(high) - float(low) + float(both);
        }
      }
      if (!same_bytes(g.flop_compat[p], expected)) return false;
    }
  }
  std::puts("[flop weights] both directions and the partial block match pair-by-pair counts");
  return true;
}

// Evaluate the children separately, then follow a single hand through
// each flop and suit permutation in order. Include a short final block.
static bool flop_exit_values() {
  GameConfig cfg;
  cfg.preflop = cfg.collapse_checkdowns = true;
  cfg.pot[0] = 100, cfg.pot[1] = 50, cfg.pot[2] = 60;
  cfg.eff_stack = 800;
  cfg.lines.add = {{250, 250}};
  cfg.lines.remove = {{100}};
  Schematic sc;
  sc.exit_line = {250, 250};
  sc.pot[0] = sc.pot[1] = 250;
  sc.pot[2] = cfg.pot[2];
  sc.eff_stack = 800;
  sc.lines.add = {{250, 250}, {800, 800}};
  cfg.schematics.push_back(sc);
  cfg.subset = {{.07f, {parse_card("Qs"), parse_card("4h"), parse_card("2s")}},
                {.21f, {parse_card("Jh"), parse_card("8s"), parse_card("4d")}},
                {.72f, {parse_card("7s"), parse_card("7h"), parse_card("3d")}}};
  std::string err;
  if (!parse_range("TT+,AQs+,76s,AKo", cfg.range[0], err)) return false;
  enum Deal { Mixed, LastOnly, Empty, Asymmetric, Scaled, WithoutAnte };
  for (Deal deal : {Mixed, LastOnly, Empty, Asymmetric, Scaled, WithoutAnte}) {
    const bool asymmetric = deal == Asymmetric || deal == Scaled;
    const char* range = asymmetric ? "QQ+,AKo,AhKh,2s2h,6d5c" : "99+,AJs+,QJs:0.3,76s";
    if (!parse_range(range, cfg.range[1], err)) return false;
    cfg.zero_sum_subset = deal == Scaled || deal == WithoutAnte;
    cfg.pot[2] = cfg.schematics[0].pot[2] = deal == WithoutAnte ? 0 : 60;
    GameTree g;
    if (!g.build(cfg, err)) return false;
    Solver s(g);
    int exits = 0;
    for (uint32_t ni = 0; ni < g.nodes.size(); ++ni) {
      const GNode& n = g.nodes[ni];
      if (n.kind != ANodeKind::Chance || !g.chances[n.aux].flop_deal) continue;
      ++exits;
      const auto& ci = g.chances[n.aux];
      for (int p : {0, 1}) {
        const int o = 1 - p, hp = g.num_hands(p);
        auto ro = g.init_reach[o];
        if (deal == Empty || deal == LastOnly) {
          std::fill(ro.begin(), ro.end(), 0.f);
          if (deal == LastOnly) ro.back() = .375f;
        } else {
          for (size_t j = 0; j < ro.size(); j += 5) ro[j] = 0.f;
        }
        std::vector<std::vector<float>> child(n.num_children, std::vector<float>(hp));
        for (int k = 0; k < n.num_children; ++k) {
          auto a = g.init_reach[p], b = ro;
          if (cfg.zero_sum_subset)
            for (size_t j = 0; j < b.size(); ++j) b[j] *= g.flop_scale[o][j];
          for (int c : ci.flops[k]) {
            for (int h : g.hands_with_card[p][c]) a[h] = 0.f;
            for (int j : g.hands_with_card[o][c]) b[j] = 0.f;
          }
          s.walk(Walk::Evaluate, n.first_child + k, p, a.data(), b.data(), child[k].data());
          for (int c : ci.flops[k])
            for (int h : g.hands_with_card[p][c]) child[k][h] = 0.f;
        }
        std::vector<float> expected(hp), actual(hp);
        for (int h = 0; h < hp; ++h) {
          double sum = 0;
          for (int k = 0; k < n.num_children; ++k) {
            const double w = double(ci.fweight[k]) * (1.f / g.perm_all.size());
            for (int pm : g.perm_all) sum += w * child[k][g.perm_hand[p][PERM_INV[pm]][h]];
          }
          double total = 0, dealt = 0;
          for (int j = 0; j < g.num_hands(o); ++j) {
            const float weight = g.flop_compat[p][g.flop_index(p, h, j)];
            if (weight == GameTree::kBlockedPair) continue;
            total += ro[j];
            if (cfg.zero_sum_subset) dealt += double(ro[j]) * g.flop_scale[o][j] * weight;
            else dealt += ro[j] * weight;
          }
          if (cfg.zero_sum_subset) {
            const auto scale = g.flop_scale[p][h];
            expected[h] = static_cast<float>(sum * scale);
            expected[h] += static_cast<float>(0.5 * cfg.schematics[0].pot[2] * (total - dealt * scale));
            continue;
          }
          expected[h] = static_cast<float>(sum);
          if (expected[h] != 0.f)
            expected[h] = dealt > 0 ? static_cast<float>(expected[h] * total / dealt) : 0.f;
        }
        for (bool parallel : {false, true}) {
          s.parallel = parallel;
          s.walk(Walk::Evaluate, ni, p, g.init_reach[p].data(), ro.data(), actual.data());
          if (!same_bytes(actual, expected)) return false;
        }
      }
    }
    if (exits != 1) return false;
    // A report traverses each exit just once. Compare it to two
    // independent walks before and after the strategies have changed.
    auto reports_match = [&] {
      const auto stats = s.root_stats();
      for (int p : {0, 1}) {
        const auto& reach = g.init_reach[p];
        auto value = [&](Walk mode) {
          std::vector<float> out(reach.size());
          s.walk(mode, 0, p, reach.data(), g.init_reach[1 - p].data(), out.data());
          double sum = 0;
          for (size_t i = 0; i < reach.size(); ++i) sum += double(reach[i]) * out[i];
          return sum / s.root_matchups();
        };
        if (stats.ev[p] != value(Walk::Evaluate) || stats.mes[p] != value(Walk::BestResponse)) return false;
      }
      return true;
    };
    for (int t = 0; t <= 20; ++t) {
      if (t) s.iterate(t);
      if (t == 0 || t == 3 || t == 20) {
        for (bool parallel : {false, true}) {
          s.parallel = parallel;
          if (!reports_match()) return false;
        }
      }
    }
  }
  // Check the updates as well as the reports. With a turn bet, a
  // flop task contains another deal that can use the worker pool.
  cfg.lines.add.push_back({500, 500});
  auto second = cfg.schematics[0];
  second.exit_line = {500, 500};
  second.pot[0] = second.pot[1] = 500;
  second.lines.add = {{500, 500}, {800, 800}};
  cfg.schematics.push_back(second);
  auto compare = [&](bool turns) {
    if (turns) cfg.schematics[0].lines.add.push_back({250, 250, 500, 500});
    GameTree a, b;
    a.compressed = b.compressed = turns;
    if (!a.build(cfg, err) || !b.build(cfg, err)) return false;
    if (cfg.schematics.empty()) {
      if (!a.chances.empty()) return false;
    } else if (turns ? a.chances.size() <= 2 : a.chances.size() != 2) {
      return false;
    }
    Solver serial(a), workers(b);
    serial.parallel = false;
    workers.parallel = true;
    for (int t = 1; t <= 12; ++t) {
      serial.iterate(t);
      workers.iterate(t);
      if (!same_bytes(a.regrets, b.regrets) || !same_bytes(a.strat, b.strat) ||
          !same_bytes(a.regrets_q, b.regrets_q) || !same_bytes(a.strat_q, b.strat_q) ||
          !same_bytes(a.rscale, b.rscale) || !same_bytes(a.sscale, b.sscale)) return false;
    }
    const auto x = serial.root_stats(), y = workers.root_stats();
    for (int p : {0, 1})
      if (x.ev[p] != y.ev[p] || x.mes[p] != y.mes[p]) return false;
    return true;
  };
  const int threads = pool().threads();
  pool().set_threads(6);  // Two exits times three flops.
  bool same = compare(false) && compare(true);
  // With no deals the leaves are exact preflop products. Check a
  // short betting tree both with narrow ranges and with one full range.
  cfg.schematics.clear();
  cfg.subset.clear();
  same = same && compare(false);
  cfg.range[0].fill(1.f);
  same = same && compare(false);
  pool().set_threads(threads);
  if (!same) return false;
  std::puts("[preflop actions] serial and parallel rows and reports match before the flop and at flop and turn depth");
  std::puts("[flop reports] EV and best response match independent walks");
  std::puts("[flop exits] both players match serial hand sums in deal order");
  return true;
}

// Check either direction of a non-square table one hand at a time.
// Include empty blocks, a short last block, and isolated live rows.
static bool rectangular_tables() {
  for (const char* board : {"AsKh4d", "AsKh4d5c"}) {
    GameConfig cfg;
    parse_cards(board, cfg.board);
    // Set the final pot to twice the number of runouts. The payoff
    // multiplier is then one, regardless of floating-point contraction.
    const int runouts = cfg.board.size() == 3 ? 990 : 44;
    cfg.pot[2] = 2 * runouts - 2;
    cfg.eff_stack = 1;
    cfg.lines.add = {{1, 1}};
    std::string err;
    if (!parse_range("TT+,AKs,AQo", cfg.range[0], err) ||
        !parse_range("88+,A5s,98s,KJo,54s", cfg.range[1], err)) return false;
    GameTree g;
    if (!g.build(cfg, err)) return false;
    const int n = g.num_hands(0), m = g.num_hands(1);
    if (n == m || n <= 32 || m <= 32 || n % 4 == 0 || m % 16 == 0) return false;
    Solver s(g);
    bool checked = false;
    for (const auto& node : g.nodes) {
      if (node.kind != ANodeKind::Showdown || size_t(node.board_len) != cfg.board.size()) continue;
      const auto& ar = g.allins[node.aux];
      if (ar.e2.size() + ar.e2b.size() != size_t(n * m)) return false;
      const auto& pay = g.term_pay(node);
      for (int p : {0, 1}) {
        const int hands = g.num_hands(p), opp = g.num_hands(1 - p);
        if (pay.w[p] - pay.l[p] != 2 * runouts || pay.l[p] != -1.f || ar.valid != runouts) return false;
        std::vector<float> r(opp), mass(hands), expected(hands), actual(hands);
        // Powers of two give exact products. In the transposed
        // case keep twice the runout count times mass exact too.
        for (int pattern = 0; pattern < 5; ++pattern) {
          for (int j = 0; j < opp; ++j) {
            const bool live = pattern == 0 || (pattern == 1 && j / 16 != 1) ||
                              (pattern == 2 && j % 3 == 1) || (pattern == 3 && j == opp - 1);
            r[j] = live ? std::ldexp(1.f, -(j * 11 % (p ? 7 : 27))) : 0.f;
          }
          s.compat_mass(p, r.data(), mass.data());
          s.showdown_value(node, p, r.data(), actual.data());
          for (int h = 0; h < hands; ++h) {
            float sum = 0.f, part[16]{};
            for (int j = 0; j < opp; ++j) {
              const int k = p ? j * m + h : h * m + j;
              const float count = ar.e2.empty() ? ar.e2b[k] : ar.e2[k];
              if (!p && j < opp - opp % 16) part[j % 16] += r[j] * count;
              else sum += r[j] * count;
            }
            if (p) sum = 2.f * ar.valid * mass[h] - sum;
            else {
              for (float term : part) sum += term;
            }
            expected[h] = sum - mass[h];
          }
          if (!same_bytes(expected, actual)) return false;
        }
      }
      checked = true;
    }
    if (!checked) return false;
  }
  std::puts("[rectangular tables] both orientations match hand sums on flop and turn");
  return true;
}

// Reconstruct each board from chance children. A showdown uses a set
// of cards, but compact rows need the turn and river in deal order.
static bool board_records() {
  for (const char* text : {"Qs4s2s", "Qs4h2s7d"}) {
    GameConfig cfg;
    std::string err;
    parse_cards(text, cfg.board);
    cfg.pot[2] = 100;
    cfg.eff_stack = 400;
    cfg.iso_flop = cfg.iso_turn = true;
    if (!parse_range("QQ+,AQs+,KQs,76s", cfg.range[0], err) ||
        !parse_range("AA,KK,AQs+,AKo,T9s", cfg.range[1], err)) return false;
    cfg.lines.add = {{20, 400}, {0, 50, 400}, {20, 20, 100, 400}, {0, 0, 0, 120}};
    if (cfg.board.size() == 3) cfg.lines.add.push_back({20, 20, 100, 100, 300});
    GameTree g;
    if (!g.build(cfg, err, false)) return false;
    g.select_rows(true);
    std::vector<int> board = cfg.board;
    size_t visited = 0, rivers = 0, early = 0;
    auto check = [&](auto&& self, const GNode& n) -> bool {
      ++visited;
      const uint64_t mask = board_mask(board);
      if (n.board_len != board.size()) return false;
      if (n.kind == ANodeKind::Decision) {
        if (g.dec_board.at(n.aux) != mask) return false;
        if (n.pad) {
          const auto& row = g.keep_sets.at(n.pad - 1);
          if (board.size() != 5 || GameTree::shares_row(n)) return false;
          for (size_t k = cfg.board.size(); k < board.size(); ++k)
            if (row.card[k - cfg.board.size()] != board[k]) return false;
        }
      } else if (n.kind == ANodeKind::Chance) {
        const auto& deal = g.chances.at(n.aux);
        if (deal.board_mask != mask || deal.cards.size() != n.num_children) return false;
      } else if (n.kind == ANodeKind::Showdown) {
        if (board.size() == 5) {
          ++rivers;
          return g.showdowns.at(n.aux).mask == mask;
        }
        ++early;
        uint64_t seen = 0;
        for (uint8_t c : g.allins.at(n.aux).cards) seen |= card_bit(c);
        return seen == mask;
      }
      for (uint32_t j = 0; j < n.num_children; ++j) {
        if (n.kind == ANodeKind::Chance) board.push_back(g.chances[n.aux].cards[j]);
        if (!self(self, g.nodes.at(n.first_child + j))) return false;
        if (n.kind == ANodeKind::Chance) board.pop_back();
      }
      return true;
    };
    if (!check(check, g.nodes.front()) || visited != g.nodes.size() || !rivers || !early) return false;
  }
  std::puts("[board records] decisions, deals and terminals match the root-to-node cards");
  return true;
}

// Check the hand counts either side of a vector and every possible short last block, including
// hands with no positive regrets. Use the game's decoded values so 16-bit rounding is part of the input.
static bool regret_matching_rows() {
  for (bool small : {false, true}) {
    for (int A = 2; A <= 7; ++A) {
      for (int H = 7; H <= 17; ++H) {
        GameConfig cfg;
        parse_cards("AsAhAdAcKs", cfg.board);
        cfg.pot[2] = 100;
        cfg.eff_stack = 200;
        for (int a = 1; a < A; ++a) cfg.lines.add.push_back({10 * a});
        cfg.range[0].fill(0.f);
        std::fill_n(cfg.range[0].begin(), H, 1.f);
        cfg.range[1] = cfg.range[0];
        GameTree g;
        g.compressed = small;
        std::string err;
        if (!g.build(cfg, err) || g.num_hands(0) != H || g.nodes[0].num_children != A) return false;
        const auto& n = g.nodes[0];
        std::vector<float> scratch(A * H), expected(A * H), actual(A * H);
        float* row = g.regrets_rw(n, scratch.data());
        for (int a = 0; a < A; ++a)
          for (int h = 0; h < H; ++h)
            row[a * H + h] = h % 5 == 0 ? -0.f : float((h * 3 + a * 7) % 13 - 5) * .37f;
        g.regrets_commit(n, row);
        const float* r = g.regrets_ro(n, scratch.data());
        Solver s(g);
        s.flop_ip_first = true;
        s.set_flop_opening(FlopOpening::SquareRoot);
        for (int iter : {7, 8}) {
          g.iterations = iter;
          s.update_flop_opening();
          for (int h = 0; h < H; ++h) {
            float sum = 0.f;
            for (int a = 0; a < A; ++a) {
              const float v = std::max(0.f, r[a * H + h]);
              expected[a * H + h] = iter < 8 ? std::sqrt(v) : v;
              sum += expected[a * H + h];
            }
            const float inv = sum > 0.f ? 1.f / sum : 0.f;
            for (int a = 0; a < A; ++a)
              expected[a * H + h] = sum > 0.f ? expected[a * H + h] * inv : 1.f / A;
          }
          s.current_strategy(0, actual.data());
          if (!same_bytes(expected, actual)) {
            std::printf("[regret matching] mismatch at %d actions, %d hands, small=%d, iter=%d\n", A, H, small, iter);
            return false;
          }
        }
      }
    }
  }
  std::puts("[regret matching] 2-7 actions, 7-17 hands, float32 and 16-bit match scalar across the opening");
  return true;
}

static bool bfloat_regret_reports() {
  if (fp16_sum_word(-0.f) != 0x8000u ||
      std::bit_cast<uint32_t>(fp16_sum_value(0x8000u)) != std::bit_cast<uint32_t>(-0.f)) return false;
  GameConfig cfg;
  std::string error;
  parse_cards("Ah3cQd", cfg.board);
  if (!parse_range("KK,JJ,87s,AKs", cfg.range[0], error) || !parse_range("QQ,TT,AQs,KQs", cfg.range[1], error))
    return false;
  cfg.collapse_checkdowns = true;
  cfg.pot[2] = 100;
  cfg.eff_stack = 300;
  cfg.lines.add = {{0, 25, 100}, {0, 45, 120}, {0, 65, 160}, {0, 90, 200}, {0, 0, 0, 0, 30}};
  GameTree game;
  if (!game.build(cfg, error)) return false;
  Solver solver(game);
  solver.parallel = false;
  solver.flop_ip_first = true;
  solver.avg_delay = 32;
  solver.set_flop_opening(FlopOpening::SquareRoot);
  const auto actual_storage = game.storage_floats;
  game.storage_floats = (uint64_t{1} << 30) / sizeof(float);
  solver.prepare_sampled_averaging();
  game.storage_floats = actual_storage;
  solver.select_sampled_averaging(std::nextafter(.3, 1.), true);
  if (solver.uses_bfloat_regrets(8) || !solver.uses_bfloat_regrets(9) ||
      !solver.uses_fp16_sums(1) || !solver.uses_fp16_sums(8) || !solver.uses_fp16_sums(9) ||
      !solver.uses_fp16_sums(1024) || solver.uses_fp16_sums(1025)) return false;
  auto retained = solver.strategy_average_step(99);
  if (solver.strategy_average_step(97).weight <= 3.f || solver.strategy_average_step(98).weight != 0.f ||
      retained.weight != float(1. + std::pow(99. / 100., 4.)) ||
      retained.discount != float(std::pow(98. / 100., 4.)) ||
      solver.strategy_average_step(192).weight != 0.f || solver.strategy_average_step(193).weight <= 1.f ||
      // a solve to the default 0.3% keeps pairing (#598): 194 is skipped, 195 takes both
      solver.strategy_average_step(194).weight != 0.f || solver.strategy_average_step(195).weight <= 1.f) return false;
  game.iterations = 9;
  solver.update_flop_opening();
  std::vector<uint16_t> words(game.storage_floats);
  std::vector<uint16_t> sums(game.storage_floats);
  for (size_t i = 0; i < words.size(); ++i) {
    game.regrets[i] = (static_cast<int>(i % 43) - 21) * .5f;
    words[i] = static_cast<uint16_t>(std::bit_cast<uint32_t>(game.regrets[i]) >> 16);
    sums[i] = fp16_sum_word((i % 4 == 0) ? static_cast<float>(i % 53) / 7.f : 0.f);
    game.strat[i] = fp16_sum_value(sums[i]);
  }
  const auto expected = solver.root_stats();
  std::fill(game.regrets.begin(), game.regrets.end(), 17.f);
  const auto stale = solver.root_stats();
  const auto reported = solver.root_stats_from_packed(words.data());
  if (std::memcmp(&expected, &reported, sizeof(expected)) || !std::memcmp(&stale, &reported, sizeof(stale))) return false;

  std::fill(game.strat.begin(), game.strat.end(), 1.f);
  const auto stale_sums = solver.root_stats_from_packed(words.data());
  const auto paired = solver.root_stats_from_packed(words.data(), sums.data());
  if (std::memcmp(&expected, &paired, sizeof(expected)) || !std::memcmp(&stale_sums, &paired, sizeof(paired))) return false;

  parse_cards("Ah3hQh", cfg.board);
  GameTree symmetric;
  if (!symmetric.build(cfg, error) || symmetric.perm_all.size() <= 1) return false;
  Solver restored(symmetric);
  restored.flop_ip_first = true;
  restored.avg_delay = 32;
  restored.set_flop_opening(FlopOpening::SquareRoot);
  restored.set_average_sampling(AverageSampling::Bounded);
  restored.set_bfloat_regrets(true);
  return !restored.uses_bfloat_regrets(9);
}

static bool equity_prior_startup() {
  GameConfig cfg;
  std::string error;
  parse_cards("Ah3cQd", cfg.board);
  if (!parse_range("KK,JJ,87s,AKs", cfg.range[0], error) || !parse_range("QQ,TT,AQs,KQs", cfg.range[1], error))
    return false;
  cfg.collapse_checkdowns = true;
  cfg.river_sizing = RiverSizing::Smart;
  cfg.pot[2] = 100;
  cfg.eff_stack = 1950;
  cfg.lines.add = {{0, 30, 90}, {0, 0, 30}, {0, 0, 0, 35, 110},
                   {0, 0, 0, 0, 10}, {0, 0, 0, 0, 30}, {0, 0, 0, 0, 65}, {0, 0, 0, 0, 0, 50, 120}};
  GameTree cpu_game, gpu_game;
  if (!cpu_game.build(cfg, error) || !gpu_game.build(cfg, error)) return false;
  Solver cpu(cpu_game), gpu(gpu_game);
  auto elect = [](Solver& s) {
    s.avg_delay = 32;
    s.flop_ip_first = true;
    s.pruning = false;
    s.set_flop_opening(FlopOpening::SquareRoot);
    s.set_average_sampling(AverageSampling::Bounded);
    s.set_bfloat_regrets(true);
    s.set_fp16_sums(true);
    s.late_pairs_ = true;
    s.prepare_equity_prior();
  };
  {
    GameConfig shallow = cfg;
    shallow.eff_stack = 400;
    GameTree game;
    if (!game.build(shallow, error)) return false;
    Solver short_stack(game);
    elect(short_stack);
    short_stack.apply_equity_prior(true);
    if (std::any_of(game.regrets.begin(), game.regrets.end(), [](float r) { return r != 0; })) return false;
  }
  // #634: float32 regrets (the CPU, Apple's hybrid) take the prior at 0.3% of pot, chosen as the solve's
  // target is, and not at 1%
  for (const double target : {0.003, 0.01}) {
    GameTree game;
    if (!game.build(cfg, error)) return false;
    Solver s(game);
    elect(s);
    s.set_bfloat_regrets(false);
    s.set_average_sampling(AverageSampling::AwaitingFirstGo);
    s.select_sampled_averaging(target * cfg.start_pot());
    if (s.bfloat_regrets() || !s.uses_sampled_averaging()) return false;
    s.apply_equity_prior(true);
    const bool seeded = std::any_of(game.regrets.begin(), game.regrets.end(), [](float r) { return r != 0; });
    if (seeded != (target == 0.003)) return false;
  }
  elect(cpu);
  cpu_game.regrets.back() = 7.f;
  cpu.apply_equity_prior(false);
  cpu.apply_equity_prior(true);
  if (cpu_game.regrets.back() != 7 ||
      std::any_of(cpu_game.regrets.begin(), cpu_game.regrets.end() - 1, [](float x) { return x != 0; })) return false;
  elect(cpu);
  cpu.cancel_flop_opening();
  cpu.apply_equity_prior(true);
  if (cpu_game.regrets.back() != 7) return false;
  cpu_game.regrets.back() = 0.f;
  const auto cold = cpu.root_stats();
  elect(cpu);
  cpu.apply_equity_prior(true);
  const auto seeded = cpu.root_stats();
  if (!(seeded.exploitability < cold.exploitability)) return false;
  const uint64_t river = board_mask(cfg.board) | card_bit(parse_card("9s")) | card_bit(parse_card("8c"));
  const int blocked = cpu_game.local[0][parse_combo("8c7c")];
  const int bottom = cpu_game.local[0][parse_combo("8h7h")];
  const int kings = cpu_game.local[0][parse_combo("KsKh")];
  bool distinct_ranks = false, saw_reversed_runout = false;
  std::map<uint32_t, const float*> first_on_river;
  for (const auto& node : cpu_game.nodes) {
    if (node.kind != ANodeKind::Decision || node.board_len != 5 || node.player != 0 ||
        node.num_children == 1 || cpu_game.dec_board[node.aux] != river) continue;
    const float* regrets = cpu_game.regrets.data() + node.storage;
    auto [first, inserted] = first_on_river.try_emplace(node.anode, regrets);
    if (!inserted) {
      if (std::memcmp(first->second, regrets, cpu_game.node_size(node) * sizeof(float))) return false;
      saw_reversed_runout = true;
    }
    for (int a = 0; a < node.num_children; ++a) {
      const float* row = cpu_game.regrets.data() + node.storage + a * cpu_game.num_hands(0);
      if (row[blocked] != row[bottom]) return false;
      distinct_ranks |= row[kings] != row[bottom];
    }
  }
  if (!distinct_ranks || !saw_reversed_runout) return false;
  elect(gpu);
  auto device = metal_available() ? make_metal_solve(gpu_game, UINT64_MAX) : nullptr;
  gpu.apply_equity_prior(true);
  if (!same_bytes(cpu_game.regrets, gpu_game.regrets) || !same_bytes(cpu_game.strat, gpu_game.strat)) return false;
  for (int t = 1; t <= 33; ++t) {
    cpu.iterate(t, cpu.whole_tree_first_player());
    ++cpu_game.iterations;
    cpu.update_flop_opening();
    if (device) {
      device->iterate(gpu_game, gpu, t, t == 1);
      ++gpu_game.iterations;
      gpu.update_flop_opening();
      if (t == 1 || t == 8 || t == 9 || t == 33) {
        if (t == 33) device->finish_for_cpu(gpu_game);
        else device->publish_for_cpu(gpu_game);
        const auto c = cpu.root_stats(), m = gpu.root_stats();
        if (std::abs(m.exploitability - c.exploitability) > .003 * cfg.start_pot()) return false;
      }
    }
  }
  return cpu.root_stats().exploitability < seeded.exploitability;
}

static bool sampled_averaging_election() {
  GameTree game;
  game.cfg.river_sizing = RiverSizing::Smart;
  game.cfg.pot[2] = 500;
  Solver solver(game);
  solver.flop_ip_first = true;
  solver.avg_delay = 32;
  solver.set_flop_opening(FlopOpening::SquareRoot);
  game.storage_floats = (uint64_t{1} << 30) / sizeof(float) - 1;
  solver.prepare_sampled_averaging();
  solver.select_sampled_averaging(1.5);
  if (solver.uses_sampled_averaging()) return false;
  ++game.storage_floats;
  solver.prepare_sampled_averaging();
  solver.select_sampled_averaging(5.01);  // looser than 1% of pot (#612): dense, and the choice stands
  solver.select_sampled_averaging(1.5);
  if (solver.uses_sampled_averaging()) return false;
  solver.restart_flop_opening();
  solver.select_sampled_averaging(1.5);
  if (!solver.uses_sampled_averaging()) return false;
  game.nodes.emplace_back().flags = GF_LOCKED;
  solver.restart_flop_opening();
  solver.select_sampled_averaging(1.5);
  if (solver.uses_sampled_averaging()) return false;
  game.nodes.clear();
  solver.params.gamma = 2;
  solver.prepare_sampled_averaging();
  solver.select_sampled_averaging(1.5);
  return !solver.uses_sampled_averaging();
}

// A sampled solve to a target tighter than 0.2% of pot pairs its late iterations until a report is at 0.2%, then
// sums every iteration; a report in the middle of a pair ends them once the pair is in.
static bool late_pairs_end() {
  auto solver_at = [](GameTree& game) {
    game.cfg.river_sizing = RiverSizing::Smart;
    game.cfg.pot[2] = 500;
    game.storage_floats = (uint64_t{1} << 30) / sizeof(float);
    auto solver = std::make_unique<Solver>(game);
    solver->flop_ip_first = true;
    solver->avg_delay = 32;
    solver->set_flop_opening(FlopOpening::SquareRoot);
    solver->prepare_sampled_averaging();
    solver->select_sampled_averaging(0.5);  // 0.1% of pot
    return solver;
  };
  GameTree game, other;
  auto solver = solver_at(game), now = solver_at(other);
  if (!solver->uses_sampled_averaging() || !solver->late_pairs_) return false;
  int skipped = 0, paired = 0;
  for (int t = 200; t < 210; ++t) (solver->strategy_average_step(t).weight == 0.f ? skipped : paired) = t;
  if (!skipped || !paired) return false;
  solver->late_pairs_reported(1.01, paired);  // above 0.2% of pot
  solver->late_pairs_iterated();
  if (!solver->late_pairs_) return false;
  solver->late_pairs_reported(1.0, skipped);  // there, mid pair: after the next iteration
  if (!solver->late_pairs_) return false;
  solver->late_pairs_iterated();
  if (solver->late_pairs_ || solver->strategy_average_step(skipped + 2).weight != 1.f) return false;
  now->late_pairs_reported(0.8, paired);  // at a pair's end: at once
  return !now->late_pairs_ && now->strategy_average_step(paired + 1).weight == 1.f;
}

static bool low_reach_average_strategy() {
  GameConfig cfg;
  parse_cards("Kh9d4h2c3s", cfg.board);
  cfg.pot[2] = 60;
  cfg.eff_stack = 100;
  cfg.lines.add = {{10, 30, 70}, {30}, {60}};
  cfg.range[0].fill(1.f);
  cfg.range[1].fill(1.f);
  std::string err;
  GameTree game;
  if (!game.build(cfg, err)) return false;
  Solver solver(game);
  std::array<bool, 5> tested{};
  for (unsigned i = 0; i < game.nodes.size(); ++i) {
    const auto& node = game.nodes[i];
    if (node.kind != ANodeKind::Decision) continue;
    const int actions = node.num_children, hands = game.num_hands(node.player);
    if (actions < 1 || actions > 4) return false;
    tested[actions] = true;
    float* sums = game.strat.data() + node.storage;
    for (int a = 0; a < actions; ++a) {
      for (int h = 0; h < hands; ++h) {
        int j = a * hands + h;
        sums[j] = h % 4 == 0 ? float(a + 1) : 0.f;
        game.regrets[node.storage + j] = h % 3 == 0 ? -1.f : float(a + 1) * .37f;
      }
    }
    sums[3] = 10000.f;
    sums[1] = 1.f;
    sums[2] = std::nextafter(1.f, 2.f);
    std::vector<float> expected(actions * hands), actual(actions * hands);
    solver.current_strategy(i, expected.data());
    for (int h = 0; h < hands; ++h) {
      float total = 0;
      for (int a = 0; a < actions; ++a) total += sums[a * hands + h];
      if (total > 1.f)
        for (int a = 0; a < actions; ++a) expected[a * hands + h] = sums[a * hands + h] / total;
    }
    solver.average_strategy(i, actual.data());
    if (!same_bytes(expected, actual)) {
      std::printf("Low-reach average strategy differs at node %u with %d actions\n", i, actions);
      return false;
    }
  }
  return std::all_of(tested.begin() + 1, tested.end(), [](bool ran) { return ran; });
}

static bool parallel_equivalence() {
  const int saved_threads = pool().threads();
  for (bool compressed : {false, true}) {
    for (bool iso : {false, true}) {
      GameConfig cfg;
      parse_cards("Kh9h4h", cfg.board);
      std::string err;
      RangeWeights weights;
      if (!parse_range("AA,KK,QQ,AKs,AQo", weights, err)) return false;
      cfg.range[0] = weights;
      if (!parse_range("AA,KK,JJ,AQs,KQo", weights, err)) return false;
      cfg.range[1] = weights;
      cfg.pot[2] = 60;
      // Keep bets below all-in: early all-in kernels intentionally partition
      // runout sums by thread count, which can change float rounding even with
      // the original scheduler. Ordinary chance reductions have a fixed order.
      cfg.eff_stack = 1000;
      cfg.iso_flop = iso;
      cfg.lines.add = {{20, 20, 60, 60, 200}, {0, 20, 20, 60, 60}, {20, 200}};
      GameTree g;
      g.compressed = compressed;
      if (!g.build(cfg, err)) return false;
      Solver s(g);
      pool().set_threads(1);
      for (int t = 1; t <= 10; ++t) s.iterate(t);
      const auto regrets = g.regrets, strat = g.strat;
      const auto regrets_q = g.regrets_q;
      const auto strat_q = g.strat_q;
      const auto rscale = g.rscale, sscale = g.sscale;
      const RootStats expected = s.root_stats();
      for (int threads : {2, 8}) {
        g.clear_storage();
        pool().set_threads(threads);
        for (int t = 1; t <= 10; ++t) s.iterate(t);
        const RootStats actual = s.root_stats();
        if (!same_bytes(regrets, g.regrets) || !same_bytes(strat, g.strat) ||
            !same_bytes(regrets_q, g.regrets_q) || !same_bytes(strat_q, g.strat_q) ||
            !same_bytes(rscale, g.rscale) || !same_bytes(sscale, g.sscale) ||
            actual.ev[0] != expected.ev[0] || actual.ev[1] != expected.ev[1] ||
            actual.mes[0] != expected.mes[0] || actual.mes[1] != expected.mes[1] ||
            actual.exploitability != expected.exploitability) {
          std::printf("Parallel result differs: threads=%d compressed=%d iso=%d\n", threads, compressed, iso);
          pool().set_threads(saved_threads);
          return false;
        }
      }
    }
  }
  pool().set_threads(saved_threads);
  std::printf("[parallel equivalence] strategies, regrets, scales and stats byte-identical\n");
  return true;
}

static bool run(const char* name, const char* board, const char* r0, const char* r1, int pot, int stack,
                std::vector<std::vector<int32_t>> lines, int iters, double target_frac, bool iso = true) {
  GameConfig cfg;
  parse_cards(board, cfg.board);
  std::string err;
  RangeWeights w;
  if (!parse_range(r0, w, err)) { std::printf("range0: %s\n", err.c_str()); return false; }
  for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[0][i] = w[i];
  if (!parse_range(r1, w, err)) { std::printf("range1: %s\n", err.c_str()); return false; }
  for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[1][i] = w[i];
  cfg.pot[2] = pot;
  cfg.eff_stack = stack;
  cfg.lines.add = lines;
  cfg.iso_flop = iso;
  GameTree g;
  auto t0 = std::chrono::steady_clock::now();
  if (!g.build(cfg, err)) { std::printf("build: %s\n", err.c_str()); return false; }
  double tb = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  std::printf("[%s] nodes=%zu chances=%zu showdown boards=%zu storage=%.1f MB hands=%d/%d build=%.2fs\n", name,
              g.nodes.size(), g.chances.size(), g.showdowns.size(), g.storage_floats * 8.0 / 1e6, g.num_hands(0),
              g.num_hands(1), tb);
  Solver s(g);
  auto t1 = std::chrono::steady_clock::now();
  RootStats st{};
  for (int t = 1; t <= iters; ++t) {
    s.iterate(t);
    if (t % (iters / 5 > 0 ? iters / 5 : 1) == 0 || t == iters) {
      st = s.root_stats();
      double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t1).count();
      std::printf("  iter %4d  EV OOP %.4f  EV IP %.4f  MES %.4f/%.4f  explo %.5f (%.4f%% pot)  %.2fs\n", t, st.ev[0],
                  st.ev[1], st.mes[0], st.mes[1], st.exploitability, 100 * st.exploitability / pot, el);
    }
  }
  bool ok = st.exploitability < target_frac * pot && std::abs(st.ev[0] + st.ev[1] - pot) < 1e-3 * pot;
  std::printf("  %s\n", ok ? "OK" : "NOT CONVERGED / EV SUM WRONG");
  return ok;
}

// Regret-based pruning (#51): two identical pruned runs must agree bit-for-bit (no parallelism
// nondeterminism via the prune decision), the EVs must still sum to the pot, and the pruned run
// must reach about the unpruned exploitability in the same number of iterations. The revisit
// schedule is exercised by using a small prune_period.
// Pruning below the flop: hands that share a card with a node's board (the dealt turn / river) never
// occur there, so they must not keep an action alive (they play every action uniformly on zero regrets).
// Checked on a river node directly, then a flop tree solved with pruning must stay deterministic and
// converge like the unpruned solve.
static bool pruning_ignores_blocked_hands() {
  GameConfig cfg;
  parse_cards("Kh9d4h", cfg.board);
  std::string err;
  RangeWeights w;
  if (!parse_range("AA,KK,QQ,JJ,TT,99,AK,AQ,AJ,KQ,KJ,QJ,JT,T9,A5s,65s", w, err)) return false;
  for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[0][i] = w[i];
  if (!parse_range("AA,KK,QQ,JJ,TT,99,88,AK,AQ:0.5,KQ,QJ,JT,98s,76s", w, err)) return false;
  for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[1][i] = w[i];
  cfg.pot[2] = 60;
  cfg.eff_stack = 200;
  cfg.lines.add = {{20, 20, 60, 60, 200}, {0, 20, 20, 60, 60}, {0, 0, 40}, {20, 200}, {0, 0, 0, 0, 30, 30}, {0, 0, 0, 0, 30, 90}};
  GameTree g;
  if (!g.build(cfg, err)) { std::printf("build: %s\n", err.c_str()); return false; }
  // a river decision node of OOP where some of OOP's hands are blocked by the turn / river
  Solver s0(g);
  const int H = g.num_hands(0);
  uint32_t ni = UINT32_MAX;
  int blocked = -1, live = -1;
  for (uint32_t i = 0; i < g.nodes.size() && ni == UINT32_MAX; ++i) {
    const GNode& n = g.nodes[i];
    if (n.kind != ANodeKind::Decision || n.board_len != 5 || n.player != 0) continue;
    blocked = live = -1;
    for (int h = 0; h < H; ++h) {
      if (combo_mask(g.hands[0][h]) & g.dec_board[n.aux]) blocked = h;
      else live = h;
    }
    if (blocked >= 0 && live >= 0) ni = i;
  }
  if (ni == UINT32_MAX) { std::printf("[pruning, blocked hands] no river node with blocked hands\n"); return false; }
  std::vector<float> row(H, 0.0f);
  row[blocked] = 0.5f;
  const bool skip_blocked = s0.prunable_row(ni, 0, row.data());
  row[live] = 0.25f;
  const bool keep_live = !s0.prunable_row(ni, 0, row.data());
  // the solve: pruning (twice, for determinism) against no pruning
  GameTree g1, g2, g3;
  if (!g1.build(cfg, err) || !g2.build(cfg, err) || !g3.build(cfg, err)) { std::printf("[pruning, blocked hands] build\n"); return false; }
  Solver a(g1), b(g2), off(g3);
  off.pruning = false;
  for (int t = 1; t <= 200; ++t) {
    a.iterate(t);
    b.iterate(t);
    off.iterate(t);
  }
  const RootStats ra = a.root_stats(), rb = b.root_stats(), ro = off.root_stats();
  const bool det = ra.ev[0] == rb.ev[0] && ra.exploitability == rb.exploitability && g1.regrets == g2.regrets;
  const bool conv = ra.exploitability <= ro.exploitability * 1.5 + 0.0005 * 60;
  std::printf("[pruning, blocked hands] river row: blocked-only %s, live %s; flop tree explo on=%.5f off=%.5f %s%s\n",
              skip_blocked ? "prunable" : "KEPT", keep_live ? "kept" : "PRUNED", ra.exploitability, ro.exploitability,
              det ? "deterministic " : "NONDETERMINISTIC ", conv ? "converged" : "DIVERGED");
  return skip_blocked && keep_live && det && conv;
}

// A pruned river call leaves its fold to be evaluated alone (#795).
// Neither that path nor the GPU's fused rounds may assign a blocked hand a
// regret: compact rows drop it, but full rows use it to set the scale.
static bool blocked_river_folds() {
  GameConfig cfg;
  std::string err;
  parse_cards("Qs8d7sAh", cfg.board);
  if (!parse_range("AA", cfg.range[0], err) || !parse_range("JJ,TT,KQs", cfg.range[1], err)) return false;
  cfg.pot[0] = cfg.pot[1] = 20;
  cfg.pot[2] = 80;
  cfg.eff_stack = 200;
  cfg.lines.add = {{20, 20, 55}};
  enum Mode { Ordinary, Batched, Incentive, GPU };
  for (Mode mode : {Ordinary, Batched, Incentive, GPU}) {
    if (mode == GPU && !gpu_available()) continue;
    GameTree g;
    if (!g.build(cfg, err, false)) return false;
    g.compressed = mode != GPU;
    g.select_rows(false);
    g.allocate_storage();
    if (mode == Incentive) {
      for (uint32_t i = 0; i < g.nodes.size(); ++i) {
        auto& n = g.nodes[i];
        if (n.kind != ANodeKind::Decision || n.board_len != 5 || n.num_children != 2) continue;
        n.flags |= GF_INCENTIVES;
        g.incentives[i] = {5.f, 0.f};
      }
    }
    Solver s(g);
    s.first_player = 1;
    s.prune_period = 4;
    s.river_batch = mode == Batched;
    auto device = mode == GPU ? make_gpu_solve(g, UINT64_MAX) : nullptr;
    if (mode == GPU && !device) return false;
    for (int t = 1; t <= 9; ++t) {  // first pruned iteration
      if (device) device->iterate(g, s, t, t == 1);
      else s.iterate(t);
      ++g.iterations;
    }
    if (device) device->finish_for_cpu(g);
    size_t blocked = 0, bad = 0;
    std::vector<float> tmp;
    for (const auto& n : g.nodes) {
      if (n.kind != ANodeKind::Decision || n.board_len != 5 || GameTree::shares_row(n)) continue;
      tmp.resize(g.node_size(n));
      const float* r = g.regrets_ro(n, tmp.data());
      const int H = g.num_hands(n.player);
      for (int h = 0; h < H; ++h) {
        if (!(combo_mask(g.hands[n.player][h]) & g.dec_board[n.aux])) continue;
        ++blocked;
        for (int a = 0; a < n.num_children; ++a) bad += r[a * H + h] != 0.f;
      }
    }
    if (!blocked || bad) {
      std::printf("[river folds] mode %d: %zu blocked hands, %zu nonzero regrets\n", mode, blocked, bad);
      return false;
    }
  }
  std::puts("[river folds] blocked hands keep zero regrets");
  return true;
}

// Neither player checks the turn. Rows under check-check still need one
// discount, with no new regret or strategy added to them (#802).
static bool zero_reach_discounts() {
  GameConfig cfg;
  std::string err;
  parse_cards("Qs8d7s2c", cfg.board);
  if (!parse_range("AA,99,KQs", cfg.range[0], err) || !parse_range("JJ,TT,ATs", cfg.range[1], err)) return false;
  cfg.pot[2] = 60;
  cfg.eff_stack = 200;
  cfg.lines.add = {{20}, {0, 40}, {0, 0, 50}};
  enum Mode { Full, Small, Compact, Predictive, GPU };
  for (Mode mode : {Full, Small, Compact, Predictive, GPU}) {
    if (mode == GPU && !gpu_available()) continue;
    GameTree g;
    if (!g.build(cfg, err, false)) return false;
    g.compressed = mode == Small || mode == Compact;
    g.select_rows(mode == Compact);
    g.allocate_storage();
    if (mode == Predictive) g.preds.resize(g.storage_floats);
    std::vector<float> row;
    for (const auto& n : g.nodes) {
      if (n.kind != ANodeKind::Decision || GameTree::shares_row(n)) continue;
      if (n.num_children != 2) return false;
      // Keep the turn bets pure even after the first player's update.
      const float initial = n.board_len == 4 ? 1e6f : 6.f;
      const int H = g.num_hands(n.player);
      row.resize(2 * H);
      if (mode == Predictive) std::fill_n(g.preds.data() + n.storage, 2 * H, 1.f);
      float* r = g.regrets_rw(n, row.data());
      std::fill_n(r, H, initial);
      std::fill_n(r + H, H, -initial);
      g.regrets_commit(n, r);
      float* s = g.strat_rw(n, row.data());
      std::fill_n(s, 2 * H, 9.f);
      g.strat_commit(n, s);
    }
    Solver solver(g);
    solver.predictive = mode == Predictive;
    solver.params.alpha = solver.params.gamma = 1;
    g.iterations = 1;
    if (mode == GPU) {
      auto device = make_gpu_solve(g, UINT64_MAX);
      if (!device) return false;
      device->iterate(g, solver, 2, true);
      device->finish_for_cpu(g);
    } else {
      solver.iterate(2);
    }
    // At t=2 positive regrets and sums take 2/3, negative regrets 1/2.
    int checked[2] = {};
    std::vector<float> tmp;
    for (const auto& n : g.nodes) {
      if (n.kind != ANodeKind::Decision || n.board_len != 5 || GameTree::shares_row(n)) continue;
      const int H = g.num_hands(n.player);
      tmp.resize(2 * H);
      row.resize(2 * H);
      const float* r = g.regrets_ro(n, row.data());
      const float* s = g.strat_ro(n, tmp.data());
      for (int h = 0; h < H; ++h) {
        if (combo_mask(g.hands[n.player][h]) & g.dec_board[n.aux]) continue;
        const bool stale = mode == Predictive && (g.preds[n.storage + h] != 0 || g.preds[n.storage + H + h] != 0);
        if (stale || !(std::abs(r[h] - 4) < .001f && std::abs(r[H + h] + 3) < .001f &&
                       std::abs(s[h] - 6) < .001f && std::abs(s[H + h] - 6) < .001f)) {
          std::printf("[zero reach] mode %d, player %d: regrets %g %g, sums %g %g%s\n",
                      mode, n.player, r[h], r[H + h], s[h], s[H + h], stale ? ", stale prediction" : "");
          return false;
        }
        ++checked[n.player];
      }
    }
    if (!checked[0] || !checked[1]) return false;
  }
  std::puts("[zero reach] both players discount unreachable rows");
  return true;
}

static bool run_pruning() {
  const char* board = "KhQs7d4c2s";
  const char* r0 = "AA,KK,QQ,77,44,22,AK,AQ,KQ,QJs,JTs,T9s,98s,65s,A5s";
  const char* r1 = "AA,KK,QQ,JJ,TT,AK,AQ,KQ,KJ,QJ,JT,T9s";
  const int pot = 100;
  auto build = [&](GameTree& g) {
    GameConfig cfg;
    parse_cards(board, cfg.board);
    std::string err;
    RangeWeights w;
    if (!parse_range(r0, w, err)) return false;
    for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[0][i] = w[i];
    if (!parse_range(r1, w, err)) return false;
    for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[1][i] = w[i];
    cfg.pot[2] = pot;
    cfg.eff_stack = 200;
    cfg.lines.add = {{75, 200}, {0, 75, 200}, {0, 50}, {75}};
    return g.build(cfg, err);
  };
  GameTree g_off, g_on1, g_on2;
  if (!build(g_off) || !build(g_on1) || !build(g_on2)) {
    std::printf("[pruning] build failed\n");
    return false;
  }
  Solver s_off(g_off), s_on1(g_on1), s_on2(g_on2);
  s_on1.pruning = s_on2.pruning = true;
  s_on1.prune_period = s_on2.prune_period = 7;
  const int iters = 400;
  for (int t = 1; t <= iters; ++t) {
    s_off.iterate(t);
    s_on1.iterate(t);
    s_on2.iterate(t);
  }
  RootStats off = s_off.root_stats(), on1 = s_on1.root_stats(), on2 = s_on2.root_stats();
  bool det = on1.ev[0] == on2.ev[0] && on1.ev[1] == on2.ev[1] && on1.exploitability == on2.exploitability;
  bool sum = std::abs(on1.ev[0] + on1.ev[1] - pot) < 1e-3 * pot;
  bool conv = on1.exploitability <= off.exploitability * 1.5 + 0.0005 * pot;
  std::printf("[pruning] explo off=%.5f on=%.5f  %s%s%s\n", off.exploitability, on1.exploitability,
              det ? "deterministic " : "NONDETERMINISTIC ", sum ? "ev-sum-ok " : "EV-SUM-WRONG ",
              conv ? "converged" : "DIVERGED");
  return det && sum && conv;
}

// #98: memory_bytes_for must price the set_predictive preds array (storage_floats * 4, never
// compressed) under with_preds, and follow the actual preds allocation state without it.
static bool mem_accounting() {
  GameConfig cfg;
  parse_cards("KhQs7d4c2s", cfg.board);
  std::string err;
  RangeWeights w;
  if (!parse_range("AA,KK,QQ,77,44,22,AK,AQ,KQ,QJs,JTs,T9s,98s,65s,A5s", w, err)) return false;
  for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[0][i] = w[i];
  if (!parse_range("AA,KK,QQ,JJ,TT,AK,AQ,KQ,KJ,QJ,JT,T9s", w, err)) return false;
  for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[1][i] = w[i];
  cfg.pot[2] = 100;
  cfg.eff_stack = 200;
  cfg.lines.add = {{75, 200}, {0, 75, 200}, {0, 50}, {75}};
  GameTree g;
  if (!g.build(cfg, err)) return false;
  const uint64_t preds_bytes = g.storage_floats * sizeof(float);
  bool ok = g.memory_bytes_for(false, true) - g.memory_bytes_for(false, false) == preds_bytes &&
            g.memory_bytes_for(true, true) - g.memory_bytes_for(true, false) == preds_bytes &&
            g.memory_bytes() == g.memory_bytes_for(g.compressed, false);  // preds still empty
  g.preds.resize(g.storage_floats);  // what set_predictive allocates
  ok = ok && g.memory_bytes() == g.memory_bytes_for(g.compressed, true);
  std::printf("[mem] preds accounting %s\n", ok ? "OK" : "WRONG");
  return ok;
}

// Leave the first and last strengths empty, and within some strengths put
// all the live weight after a run of zeros (#788). Fold weights still
// count on hands with zero showdown weight. Small integers keep the
// direct sum over disjoint hands exact, including ties.
static bool sparse_showdown_matches(const ShowdownBoard& sb, int p, int hp, int ho) {
  const auto& groups = sb.groups[p];
  const auto& opp = sb.ent[1 - p];
  std::vector<float> reach(ho), fold(ho, 1.f), value(hp, 3.f), mass(hp);
  for (size_t g = 1; g + 1 < groups.size(); ++g) {
    if (g % 4 < 2) continue;
    const int start = groups[g - 1].second, end = groups[g].second;
    for (int j = start + (end - start) / 2; j < end; ++j) {
      reach[opp[j].idx] = 1.f;
      fold[opp[j].idx] = 0.f;
    }
  }
  const SdFold f{fold.data(), 7.f};
  showdown_board_scalar(sb, 5.f, -3.f, 1.f, p, reach.data(), value.data(), mass.data(), &f);
  std::vector<float> empty(ho), fold_only(hp, 3.f);
  showdown_board_scalar(sb, 5.f, -3.f, 1.f, p, empty.data(), fold_only.data(), nullptr, &f);
  int i = 0, j0 = 0;
  for (auto [i1, j1] : groups) {
    for (; i < i1; ++i) {
      const auto& h = sb.ent[p][i];
      float calls = 0.f, folds = 3.f, compatible = 0.f;
      for (int j = 0; j < static_cast<int>(opp.size()); ++j) {
        const auto& q = opp[j];
        if (q.c1 == h.c1 || q.c1 == h.c2 || q.c2 == h.c1 || q.c2 == h.c2) continue;
        compatible += reach[q.idx];
        calls += reach[q.idx] * (j < j0 ? 5.f : j < j1 ? 1.f : -3.f);
        folds += fold[q.idx] * f.pay;
      }
      if (value[h.idx] != calls + folds || mass[h.idx] != compatible || fold_only[h.idx] != folds) return false;
    }
    j0 = j1;
  }
  return true;
}

// #89: the AVX-512 showdown kernel must reproduce the scalar one bit for bit. Every showdown board
// of a river, a turn and a flop tree, both perspectives, with random reaches (some exact zeros, so
// blocked and empty groups occur), random payoffs and a non-zero `out` to accumulate into.
static bool showdown_kernels_match() {
  struct Spot {
    const char *board, *r0, *r1;
  } spots[] = {
      {"KhQs7d4c2s", "AA,KK,QQ,77,44,22,AK,AQ,KQ,QJs,JTs,T9s,98s,65s,A5s", "AA,KK,QQ,JJ,TT,AK,AQ,KQ,KJ,QJ,JT,T9s"},
      {"KhQs7d4c", "22+,A2+,K2+,Q2+,J2+,T2+,92+,82+,72+,62+,52+,42+,32", "22+,A2s+,K5s+,Q8s+,J8s+,T7s+,A8o+,KTo+"},
      {"Kh9h4h", "AA,KK,QQ,JJ,TT,99,AK,AQ,AJ,KQ,KJ,QJ,JT,T9", "AA,KK,QQ,JJ,TT,99,88,AK,AQ,KQ,QJ,JT"},
  };
  uint64_t rng = 0x9e3779b97f4a7c15ull;
  auto next = [&] {
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    return rng;
  };
  auto unit = [&] { return static_cast<float>(next() >> 40) / static_cast<float>(1 << 24); };
  long boards = 0, bad = 0, bad_compat = 0, bad_sparse = 0;
  for (const Spot& sp : spots) {
    GameConfig cfg;
    parse_cards(sp.board, cfg.board);
    std::string err;
    RangeWeights w;
    if (!parse_range(sp.r0, w, err)) return false;
    for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[0][i] = w[i];
    if (!parse_range(sp.r1, w, err)) return false;
    for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[1][i] = w[i];
    cfg.pot[2] = 100;
    cfg.eff_stack = 200;
    cfg.lines.add = {{0, 50}};
    GameTree g;
    if (!g.build(cfg, err)) { std::printf("build: %s\n", err.c_str()); return false; }
    for (const ShowdownBoard& sb : g.showdowns) {
      for (int p = 0; p < 2; ++p) {
        const int Hp = g.num_hands(p), Ho = g.num_hands(1 - p);
        bad_sparse += !sparse_showdown_matches(sb, p, Hp, Ho);
        std::vector<float> ro(Ho), a(Hp), b;
        for (float& x : ro) x = next() % 5 == 0 ? 0.0f : unit();
        for (float& x : a) x = 100 * unit() - 50;
        b = a;
        const float W = 150 * unit(), L = -100 * unit(), T = 0.5f * (W + L);
        std::vector<float> ca(Hp, 0.0f), cb(Hp, 0.0f);
        showdown_board_scalar(sb, W, L, T, p, ro.data(), a.data(), ca.data());
#if PIO_SHOWDOWN_AVX512
        showdown_board_avx512(sb, W, L, T, p, ro.data(), b.data(), cb.data());
        bad += std::memcmp(a.data(), b.data(), sizeof(float) * Hp) != 0;
        bad += std::memcmp(ca.data(), cb.data(), sizeof(float) * Hp) != 0;
#else
        (void)b;
        (void)cb;
#endif
        // fused opponent fold (call_with_opp_fold): out_fold = plain showdown + pay * compat(fro * fsig)
        {
          std::vector<float> xf(Ho), fa(Hp, 0.0f), fb(Hp, 0.0f), plain(Hp, 0.0f);
          for (float& x : xf) x = next() % 4 == 0 ? 0.0f : unit();
          const SdFold fd{xf.data(), 80 * unit() - 20};
          showdown_board_scalar(sb, W, L, T, p, ro.data(), fa.data(), nullptr, &fd);
#if PIO_SHOWDOWN_AVX512
          showdown_board_avx512(sb, W, L, T, p, ro.data(), fb.data(), nullptr, &fd);
          bad += std::memcmp(fa.data(), fb.data(), sizeof(float) * Hp) != 0;
          // Asking for the showdown's mass as well must preserve both results.
          std::fill(fb.begin(), fb.end(), 0.0f);
          std::fill(cb.begin(), cb.end(), 0.0f);
          showdown_board_avx512(sb, W, L, T, p, ro.data(), fb.data(), cb.data(), &fd);
          bad += std::memcmp(fa.data(), fb.data(), sizeof(float) * Hp) != 0;
          bad += std::memcmp(ca.data(), cb.data(), sizeof(float) * Hp) != 0;
#endif
          showdown_board_scalar(sb, W, L, T, p, ro.data(), plain.data());
          for (const SdEntry& e : sb.ent[p]) {
            double m = 0;
            for (const SdEntry& q : sb.ent[1 - p])
              if (q.c1 != e.c1 && q.c1 != e.c2 && q.c2 != e.c1 && q.c2 != e.c2) m += xf[q.idx];
            const double want = plain[e.idx] + fd.pay * m;
            // float rounding of the two terms (they can cancel): relative to their magnitudes
            if (std::fabs(fa[e.idx] - want) > 1e-5 * (1 + std::fabs(plain[e.idx]) + std::fabs(fd.pay * m))) {
              ++bad_compat;
            }
          }
        }
        // compat must be the card-removal compatible mass (call_and_fold's fold row)
        for (const SdEntry& e : sb.ent[p]) {
          double want = 0;
          for (const SdEntry& q : sb.ent[1 - p])
            if (q.c1 != e.c1 && q.c1 != e.c2 && q.c2 != e.c1 && q.c2 != e.c2) want += ro[q.idx];
          if (std::fabs(ca[e.idx] - want) > 1e-4 * (1 + std::fabs(want))) ++bad_compat;
        }
        ++boards;
      }
    }
  }
  std::printf("[showdown] AVX-512 vs scalar kernel: %ld of %ld board/player pairs differ%s; %ld wrong compat values\n",
              bad, boards, PIO_SHOWDOWN_AVX512 ? "" : " (AVX-512 kernel not built: scalar only)", bad_compat);
  std::printf("[showdown] sparse reaches vs direct payoffs and masses: %ld of %ld differ\n", bad_sparse, boards);
  return bad == 0 && bad_compat == 0 && bad_sparse == 0 && boards > 0;
}

// Solver::sums_above_river (the rough solve of prune_rare): the regrets everywhere and the strategy sums at the
// flop and turn are the bytes a solve keeping every sum has; the river's sums are left alone. 32- and 16-bit rows.
static bool sums_above_river() {
  GameConfig cfg;
  parse_cards("KhQs7d", cfg.board);
  std::string err;
  RangeWeights w;
  if (!parse_range("AA,KK,QQ,JJ,TT,AK,AQ,KQ,QJs,JTs", w, err)) return false;
  for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[0][i] = cfg.range[1][i] = w[i];
  cfg.pot[2] = 100;
  cfg.eff_stack = 150;
  cfg.lines.add = {{0, 50}, {50, 150}, {0, 0, 0, 40}, {0, 0, 0, 0, 30}, {0, 0, 0, 0, 0, 30}};
  for (bool compressed : {false, true}) {
    GameTree all, above;
    if (!all.build(cfg, err) || !above.build(cfg, err)) return false;
    if (compressed) {
      all.compressed = above.compressed = true;
      all.allocate_storage();
      above.allocate_storage();
    }
    Solver s_all(all), s_above(above);
    s_above.sums_above_river = true;
    for (int t = 1; t <= 12; ++t) {
      s_all.iterate(t);
      s_above.iterate(t);
    }
    bool turn = false, river_summed = false;
    for (uint32_t ni = 0; ni < all.nodes.size(); ++ni) {
      const GNode& n = all.nodes[ni];
      if (n.kind != ANodeKind::Decision || GameTree::shares_row(n)) continue;
      const size_t size = all.node_size(n);
      std::vector<float> a(size), b(size);
      const float* ra = all.regrets_ro(n, a.data());
      const float* rb = above.regrets_ro(above.nodes[ni], b.data());
      if (std::memcmp(ra, rb, size * sizeof(float))) return false;
      const float* sa = all.strat_ro(n, a.data());
      const float* sb = above.strat_ro(above.nodes[ni], b.data());
      turn |= n.board_len == 4;
      if (n.board_len < 5) {
        if (std::memcmp(sa, sb, size * sizeof(float))) return false;
      } else {
        if (std::any_of(sb, sb + size, [](float x) { return x != 0.f; })) return false;
        river_summed |= std::any_of(sa, sa + size, [](float x) { return x != 0.f; });
      }
    }
    if (!turn || !river_summed) return false;
  }
  return true;
}

// #182: decompressing a 16-bit tree mid-solve keeps every value (same decode as regrets_ro /
// strat_ro), and the solve continues on float32 storage.
static bool decompress_midsolve() {
  GameConfig cfg;
  parse_cards("KhQs7d", cfg.board);
  std::string err;
  RangeWeights w;
  if (!parse_range("AA,KK,QQ,JJ,TT,AK,AQ,KQ,QJs,JTs", w, err)) return false;
  for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[0][i] = cfg.range[1][i] = w[i];
  cfg.pot[2] = 100;
  cfg.eff_stack = 150;
  cfg.lines.add = {{0, 50}, {50, 150}};
  GameTree g;
  if (!g.build(cfg, err)) { std::printf("build: %s\n", err.c_str()); return false; }
  g.compressed = true;
  g.allocate_storage();
  Solver s(g);
  for (int t = 1; t <= 40; ++t) s.iterate(t);
  std::vector<float> before;
  for (uint32_t ni = 0; ni < g.nodes.size(); ++ni) {
    const GNode& n = g.nodes[ni];
    if (n.kind != ANodeKind::Decision) continue;
    std::vector<float> a(g.node_size(n)), b(g.node_size(n));
    const float* r = g.regrets_ro(n, a.data());
    const float* st = g.strat_ro(n, b.data());
    before.insert(before.end(), r, r + a.size());
    before.insert(before.end(), st, st + b.size());
  }
  const double e0 = s.root_stats().exploitability;
  g.decompress();
  std::vector<float> after;
  for (uint32_t ni = 0; ni < g.nodes.size(); ++ni) {
    const GNode& n = g.nodes[ni];
    if (n.kind != ANodeKind::Decision) continue;
    const float* r = g.regrets_ro(n, nullptr);
    const float* st = g.strat_ro(n, nullptr);
    after.insert(after.end(), r, r + g.node_size(n));
    after.insert(after.end(), st, st + g.node_size(n));
  }
  const bool same = !g.compressed && g.regrets_q.empty() && before == after;
  const double e1 = s.root_stats().exploitability;
  for (int t = 41; t <= 120; ++t) s.iterate(t);
  const double e2 = s.root_stats().exploitability;
  std::printf("[decompress] values %s, exploitability %.5f == %.5f, then %.5f after 80 more float32 iterations\n",
              same ? "identical" : "DIFFER", e0, e1, e2);
  return same && e0 == e1 && e2 < e1;
}

// #517: a million iterations of a small river. What one adds to a float32 strategy sum is down at the sum's
// rounding step by then, and the solve got more exploitable with time; with the remainders kept it does not.
static bool late_sums() {
  GameConfig cfg;
  parse_cards("Ks8s7h2d3c", cfg.board);
  std::string err;
  const char* ranges[2] = {"AA,KQs,JTs,76s,A5s", "KK,AQs,T9s,A4s,88"};
  for (int p = 0; p < 2; ++p) {
    RangeWeights w;
    if (!parse_range(ranges[p], w, err)) return false;
    for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[p][i] = w[i];
  }
  cfg.pot[2] = 100;
  cfg.eff_stack = 300;
  cfg.lines.add = {{0, 50, 200, 300}, {50, 200, 300}, {100, 300}, {0, 100, 300}};
  auto solve = [&](bool carry, double out[2]) {
    GameTree g;
    if (!g.build(cfg, err)) { std::printf("build: %s\n", err.c_str()); return false; }
    Solver s(g);
    for (int t = 1; t <= 1000000; ++t) {
      if (carry && t == 65537) s.set_sum_carry(true);
      s.iterate(t);
      if (t == 65536) out[0] = s.root_stats().exploitability;
    }
    out[1] = s.root_stats().exploitability;
    // turning it off moves no sum, and 16-bit rows do not take it
    const auto sums = g.strat;
    const bool on = s.sum_carry();
    s.set_sum_carry(false);
    return on == carry && !s.sum_carry() && sums == g.strat;
  };
  double plain[2], kept[2];
  if (!solve(false, plain) || !solve(true, kept)) return false;
  GameTree half;
  half.compressed = true;
  if (!half.build(cfg, err)) return false;
  Solver hs(half);
  hs.set_sum_carry(true);
  std::printf("[late sums] exploitability after 65,536 and 1,000,000 iterations: %.6f, %.6f with the sums' remainders "
              "(%.6f, %.6f without)\n", kept[0], kept[1], plain[0], plain[1]);
  return !hs.sum_carry() && kept[0] == plain[0] && kept[1] < kept[0] && kept[1] < 0.2 * plain[1];
}

// #272: 16-bit strategy sums are committed with stochastic rounding. A slot that gains 0.1 of its node's
// 16-bit step per iteration (while another slot holds the node's maximum, so the scale stays put) must
// grow by about 0.1 step per iteration on average; rounded to nearest it would stay at 0 forever. The
// rounding depends only on the slot and the seed, so a replay gives the same bytes.
static bool stochastic_sums() {
  GameConfig cfg;
  parse_cards("KhQs7d", cfg.board);
  std::string err;
  RangeWeights w;
  // A wide range, so the mean is over ~1,200 slots: with 2000 draws each slot's count has a standard
  // deviation of ~13 steps, which a 12-slot node (AA,KK,QQ) only averages down to ~4.
  if (!parse_range("22+,A2s+,K2s+,Q2s+,J2s+,T2s+,92s+,82s+,72s+,62s+,52s+,42s+,32s,A2o+,K2o+,Q2o+,J2o+,T2o+,"
                   "92o+,82o+,72o+,62o+,52o+,42o+,32o", w, err))
    return false;
  for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[0][i] = cfg.range[1][i] = w[i];
  cfg.pot[2] = 100;
  cfg.eff_stack = 150;
  cfg.lines.add = {{0, 50}};
  GameTree g;
  g.compressed = true;
  if (!g.build(cfg, err)) { std::printf("build: %s\n", err.c_str()); return false; }
  // IP's decision after the check: the root (OOP can only check) has one action and stores nothing (#567)
  const GNode& n = g.nodes[g.nodes[0].first_child];
  const size_t len = g.node_size(n);
  std::vector<float> buf(len);
  auto run = [&](int iters) {
    std::vector<float> s(len, 0.0f);
    s[0] = 65535.0f;  // the node's maximum: one step = 1.0
    g.round_seed = 0;
    g.strat_commit(n, s.data());
    for (int t = 1; t <= iters; ++t) {
      g.round_seed = static_cast<uint32_t>(t) * 0x27D4EB2Fu + 0x165667B1u;
      const float* cur = g.strat_ro(n, buf.data());
      std::vector<float> nx(cur, cur + len);
      for (size_t i = 1; i < len; ++i) nx[i] += 0.1f;
      nx[0] = 65535.0f;
      g.strat_commit(n, nx.data());
    }
    const float* cur = g.strat_ro(n, buf.data());
    return std::vector<float>(cur, cur + len);
  };
  const auto a = run(2000), b = run(2000);
  double mean = 0;
  for (size_t i = 1; i < len; ++i) mean += a[i];
  mean /= static_cast<double>(len - 1);
  // Expected 200 steps; the spread per slot is ~sqrt(2000 * 0.09) = 13, far less on the mean.
  const bool ok = a == b && len > 2 && std::fabs(mean - 200.0) < 2.0;
  std::printf("[stochastic sums] 2000 increments of 0.1 step: mean %.2f steps (expect 200, nearest rounding: 0), "
              "replay %s\n", mean, a == b ? "identical" : "DIFFERS");
  return ok;
}

// Reconstruct both lists directly from the final board and the local
// hands. Map order gives increasing strength and insertion order breaks ties.
static bool showdown_orders() {
  size_t count = 0;
  for (int shape = 0; shape < 4; ++shape) {
    GameConfig cfg;
    parse_cards(shape == 0 ? "AsKsQsJs" : shape == 1 ? "8h8c8d8s" : "Qs8d7s2c", cfg.board);
    cfg.pot[2] = 60;
    cfg.eff_stack = 240;
    cfg.lines.add = {{0, 0, 20}};
    cfg.union_hands = shape == 3;
    for (int c = 0; c < NUM_COMBOS; ++c)
      for (int p = 0; p < 2; ++p) {
        const bool in = shape == 0 ? true : shape == 1 ? c % 2 == p
                      : shape == 2 ? (c + 4 * p) % 97 == 0 : (c + 2 * p) % 7 < 3;
        cfg.range[p][c] = in ? 1.f : 0.f;
      }
    GameTree g;
    std::string err;
    if (!g.build(cfg, err, false) || g.showdowns.empty()) return false;
    for (const auto& sb : g.showdowns) {
      std::map<uint32_t, std::array<std::vector<uint16_t>, 2>> by_rank;
      for (int p = 0; p < 2; ++p) {
        std::vector<uint16_t> blocked;
        for (uint16_t h = 0; h < g.num_hands(p); ++h) {
          const auto cards = combo_mask(g.hands[p][h]);
          if (cards & sb.mask) blocked.push_back(h);
          else by_rank[evaluate_mask(cards | sb.mask)][p].push_back(h);
        }
        if (sb.blocked[p] != blocked || sb.ent[p].size() + blocked.size() != g.hands[p].size()) return false;
      }
      if (sb.groups[0].size() != by_rank.size() || sb.groups[1].size() != by_rank.size()) return false;
      size_t pos[2] = {}, group = 0;
      for (const auto& [value, hands] : by_rank) {
        for (int p = 0; p < 2; ++p)
          for (auto h : hands[p]) {
            const auto& e = sb.ent[p][pos[p]++];
            const auto cards = COMBOS[g.hands[p][h]];
            if (e.idx != h || e.c1 != cards.hi || e.c2 != cards.lo || e.same != g.same_hand[p][h]) return false;
          }
        for (int p = 0; p < 2; ++p) {
          const auto& ends = sb.groups[p][group];
          if (ends.first != pos[p] || ends.second != pos[1 - p]) return false;
        }
        ++group;
      }
      ++count;
    }
  }
  std::printf("[showdown orders] entries, ties, and blocked hands match on %zu boards\n", count);
  return true;
}

// All-in terminals before the river: the outcome-table path must match evaluating every runout with
// the showdown kernel (flop all-in: 1176 runouts; turn all-in: 48), both players, random reaches.
static bool allin_tables_match() {
  struct Spot {
    const char* board;
    int stack;
    std::vector<std::vector<int>> lines;
  } spots[] = {{"KhQs7d", 150, {{0, 50}, {50, 150}}}, {"KhQs7d4c", 150, {{0, 150}}}};
  uint64_t rng = 0x243f6a8885a308d3ull;
  auto unit = [&] {
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    return static_cast<float>(rng >> 40) / static_cast<float>(1 << 24);
  };
  long terminals = 0, bad = 0, blocked = 0, checked[2] = {};
  double worst = 0;
  for (const Spot& sp : spots) {
    GameConfig cfg;
    parse_cards(sp.board, cfg.board);
    std::string err;
    RangeWeights w;
    if (!parse_range("AA,KK,QQ,JJ,TT,99,77,44,AK,AQ,AJ,KQ,KJ,QJ,JT,T9s,98s,87s,A5s", w, err)) return false;
    for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[0][i] = w[i];
    if (!parse_range("AA,KK,QQ,JJ,TT,88,77,AK,AQ,KQ,KT,QJ,QT,JT,J9s,T9s,65s", w, err)) return false;
    for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[1][i] = w[i];
    cfg.pot[2] = 100;
    cfg.eff_stack = sp.stack;
    cfg.lines.add = sp.lines;
    GameTree g;
    g.gpu_tables = false;
    if (!g.build(cfg, err)) { std::printf("build: %s\n", err.c_str()); return false; }
    // Check all blocked pairs and a sample of the legal pairs
    // directly. Count each legal board once, even when its rank ties.
    for (const auto& ar : g.allins) {
      if (!ar.built() || ar.boards.size() != ar.runouts) return false;
      uint64_t known = 0;
      for (int card : ar.cards) known |= card_bit(card);
      const size_t pairs = g.hands[0].size() * g.hands[1].size();
      const bool turn = ar.cards.size() == 4;
      if ((turn ? ar.e2b.size() : ar.e2.size()) != pairs) return false;
      for (size_t k = 0; k < pairs; ++k) {
        const uint64_t a = combo_mask(g.hands[0][k / g.hands[1].size()]);
        const uint64_t b = combo_mask(g.hands[1][k % g.hands[1].size()]);
        const int stored = turn ? ar.e2b[k] : ar.e2[k];
        if ((a & b) || (known & (a | b))) {
          if (stored) ++bad;
          ++blocked;
        } else if (k % 137 == 0) {
          int valid = 0, expected = 0;
          for (uint32_t id : ar.boards) {
            const uint64_t board = g.showdowns[id].mask;
            if (board & (a | b)) continue;
            const auto x = evaluate_mask(board | a), y = evaluate_mask(board | b);
            expected += 2 * (x > y) + (x == y);
            ++valid;
          }
          if (valid != ar.valid || expected != stored) ++bad;
          ++checked[turn];
        }
      }
    }
    Solver s(g);
    for (const GNode& n : g.nodes) {
      if (n.kind != ANodeKind::Showdown || n.board_len == 5) continue;
      if (!g.allins[n.aux].built()) { ++bad; continue; }
      for (int p = 0; p < 2; ++p) {
        const int Hp = g.num_hands(p), Ho = g.num_hands(1 - p);
        std::vector<float> ro(Ho), a(Hp), b(Hp);
        for (float& x : ro) x = unit() < 0.3f ? 0.0f : unit();
        s.allin_tables = true;
        s.showdown_value(n, p, ro.data(), a.data());
        s.allin_tables = false;
        s.showdown_value(n, p, ro.data(), b.data());
        double mag = 0;
        for (int h = 0; h < Hp; ++h) mag = std::max(mag, std::fabs(static_cast<double>(b[h])));
        for (int h = 0; h < Hp; ++h) {
          const double d = std::fabs(static_cast<double>(a[h]) - b[h]) / (1.0 + mag);
          worst = std::max(worst, d);
          if (d > 2e-5) ++bad;
        }
        ++terminals;
      }
    }
  }
  std::printf("[allin tables] %ld terminal/player pairs, worst relative difference %.2e, %ld bad\n", terminals, worst, bad);
  std::printf("[allin counts] %ld blocked, %ld flop and %ld turn pairs checked directly\n",
              blocked, checked[0], checked[1]);
  return bad == 0 && terminals > 0 && blocked && checked[0] && checked[1];
}

static bool gpu_postflop_allin_table_matches() {
  if (!gpu_available()) return true;
  GameConfig cfg;
  parse_cards("KhQs7d", cfg.board);
  std::string err;
  if (!parse_range("22+,A2s+,K5s+,Q8s+,J8s+,T7s+,97s+,86s+,76s,65s,A8o+,KTo+,QTo+,JTo", cfg.range[0], err))
    return false;
  cfg.range[1].fill(1);
  cfg.range[1][0] = 0;
  cfg.pot[2] = 100;
  cfg.eff_stack = 150;
  cfg.lines.add = {{150}};
  cfg.lines.force = {{150, 150}};
  GameTree tree;
  tree.gpu_tables = false;
  if (!tree.build(cfg, err) || tree.allins.size() != 1) return false;
  auto& counts = tree.allins.front().e2;
  auto expected = std::move(counts);
  counts.clear();
  tree.gpu_tables = true;
  tree.build_allin_tables();
  std::printf("[GPU postflop flop all-in] %zu hand pairs, counts %s\n", expected.size(),
              counts == expected ? "identical" : "differ");
  return !expected.empty() && counts == expected;
}

// #505: the deal of the flops. On all 1,755 flops at their class sizes two hands that share no card are
// dealt C(48,3) = 17,296 of the 22,100 flops, whoever holds them, and what the two players get adds up
// to the dead money: nobody else is at the table. The weights of the flops' 42,120 suit variants were
// summed as floats and came out 3.5e-4 over (as for 17,302 flops), which took that share of the dead
// money out of every flop; the values of the variants were summed as floats too, which moved one flop
// exit by another 9e-5 of it.
static bool flop_deal_adds_up() {
  // the flops by suit class: the smallest of a flop's 24 suit variants stands for all of them
  std::map<std::array<int, 3>, int> classes;
  for (int a = 0; a < NUM_CARDS; ++a)
    for (int b = a + 1; b < NUM_CARDS; ++b)
      for (int c = b + 1; c < NUM_CARDS; ++c) {
        std::array<int, 3> least{NUM_CARDS, 0, 0};
        for (int pm = 0; pm < NUM_SUIT_PERMS; ++pm) {
          std::array<int, 3> v{PERM_CARD[pm][a], PERM_CARD[pm][b], PERM_CARD[pm][c]};
          std::sort(v.begin(), v.end());
          least = std::min(least, v);
        }
        ++classes[least];
      }
  const int dead = 1000, stack = 800;
  const char* spots[2][2] = {{"QQ,T9s,32o", "AA,KQs,72o"}, {"KK", "AA"}};
  bool all = classes.size() == 1755;
  for (auto& ranges : spots) {
    GameConfig cfg;
    cfg.preflop = true;
    cfg.collapse_checkdowns = true;
    std::string err;
    for (int p = 0; p < 2; ++p) {
      RangeWeights w;
      if (!parse_range(ranges[p], w, err)) return false;
      for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[p][i] = w[i];
    }
    cfg.pot[0] = 100, cfg.pot[1] = 50, cfg.pot[2] = dead;
    cfg.eff_stack = stack;
    cfg.lines.add = {{250, 250}, {250, 800, 800}, {100, 350, 350}, {100, 350, 800, 800}, {100, 100}};
    int exits = 0;
    {  // every exit short of all-in goes to the flops, to be checked down there
      GameTree pf;
      if (!pf.build(cfg, err, false)) { std::printf("preflop build: %s\n", err.c_str()); return false; }
      for (const ActionNode* an : pf.anodes) {
        if (!an->preflop_exit || an->line.back() >= stack) continue;
        Schematic sc;
        sc.exit_line = an->line;
        sc.pot[0] = sc.pot[1] = an->line.back();
        sc.pot[2] = dead;
        sc.eff_stack = stack - an->line.back();
        cfg.schematics.push_back(sc);
        ++exits;
      }
    }
    for (auto& [cards, count] : classes) cfg.subset.push_back({static_cast<float>(count), {cards[0], cards[1], cards[2]}});
    // with set_zero_sum_subset off and on (#513): on all flops the two are one game
    double values[2][2];
    for (int one_weight = 0; one_weight < 2; ++one_weight) {
    cfg.zero_sum_subset = one_weight != 0;
    GameTree g;
    if (!g.build(cfg, err)) { std::printf("build: %s\n", err.c_str()); return false; }
    // the tables of the deal: every pair of hands is dealt 17,296 flops of 22,100
    const double want = 17296.0 / 22100.0;
    double worst = 0, one = 0;
    const bool scaled = g.flop_scale[0].size() == static_cast<size_t>(g.num_hands(0)) &&
                        g.flop_scale[1].size() == static_cast<size_t>(g.num_hands(1));
    const bool unscaled = g.flop_scale[0].empty() && g.flop_scale[1].empty();
    for (int p = 0; p < 2; ++p)
      for (int h = 0; h < g.num_hands(p); ++h)
        for (int j = 0; j < g.num_hands(1 - p); ++j) {
          if (combo_mask(g.hands[p][h]) & combo_mask(g.hands[1 - p][j])) continue;
          const double n = g.flop_compat[p][g.flop_index(p, h, j)];
          worst = std::max(worst, std::abs(n / want - 1));
          if (scaled) one = std::max(one, std::abs(n * g.flop_scale[p][h] * g.flop_scale[1 - p][j] - 1));  // no pair is scaled
        }
    // The values before any solving, every action as likely as the next. A float holds the four terms
    // of a pair's count to 6e-8 each and a value of 1,000 to 6e-5; main was out by 3.5e-4 and by 0.1.
    Solver s(g);
    const RootStats st = s.root_stats();
    const double off = st.ev[0] + st.ev[1] - dead;
    values[one_weight][0] = st.ev[0], values[one_weight][1] = st.ev[1];
    const double moved = std::max(std::abs(values[one_weight][0] - values[0][0]), std::abs(values[one_weight][1] - values[0][1]));
    const bool ok = exits == 3 && worst < 1e-6 && one < 1e-6 && (one_weight ? scaled : unscaled) && std::abs(off) < 2e-3 && moved < 2e-3;
    std::printf("[flop deal] %s v %s, %zu flops, %d exits to them, set_zero_sum_subset %s: a pair of hands is dealt 17,296 of "
                "22,100 flops to %.1e of that%s, and the two values (%.4f, %.4f) add up to the dead %d to %+.5f%s  %s\n",
                ranges[0], ranges[1], classes.size(), exits, one_weight ? "on" : "off", worst,
                one_weight ? (", at a weight of 1 to " + std::to_string(one)).c_str() : "", st.ev[0], st.ev[1], dead, off,
                one_weight ? (", the values of the switch off to " + std::to_string(moved)).c_str() : "", ok ? "OK" : "FAILED");
    all = all && ok;
    }
  }
  return all;
}

// #748: compare the packed weights with the actual legal flops, and both
// sums with a scalar walk in opponent order. Include zero reaches, blocked
// pairs and the last partial block of each player's range.
static bool check_flop_weights(const GameTree& g) {
  double weight = 0;
  for (const auto& f : g.cfg.subset) weight += f.weight;
  const int width = GameTree::kFlopBlock;
  for (int p = 0; p < 2; ++p) {
    const int o = 1 - p;
    std::vector<float> reach(g.num_hands(o));
    for (int j = 0; j < g.num_hands(o); ++j) reach[j] = (j * 13 % 17) / 17.f;
    for (int first = 0; first < g.num_hands(p); first += width) {
      const auto scaled = [&](int j) { return double(reach[j]) * g.flop_scale[o][j]; };
      const auto a = g.flop_totals(p, first / width, reach.data(), [&](int j) { return reach[j]; });
      const auto b = g.flop_totals(p, first / width, reach.data(), scaled);
      for (int i = 0; i < width && first + i < g.num_hands(p); ++i) {
        const int h = first + i;
        const auto hero = combo_mask(g.hands[p][h]);
        double mass = 0, plain = 0, adjusted = 0;
        for (int j = 0; j < g.num_hands(o); ++j) {
          const auto opp = combo_mask(g.hands[o][j]);
          const float n = g.flop_compat[p][g.flop_index(p, h, j)];
          if (hero & opp) {
            if (n != GameTree::kBlockedPair) return false;
            continue;
          }
          double allowed = 0;
          for (const auto& f : g.cfg.subset)
            for (auto pm : g.perm_all) {
              uint64_t board = 0;
              for (int c : f.cards) board |= card_bit(PERM_CARD[pm][c]);
              if (!(board & (hero | opp))) allowed += f.weight;
            }
          if (std::abs(n - allowed / (weight * g.perm_all.size())) > 2e-7) return false;
          mass += reach[j];
          plain += reach[j] * n;
          adjusted += scaled(j) * n;
        }
        if (a.total[i] != mass || b.total[i] != mass || a.dealt[i] != plain ||
            std::abs(b.dealt[i] - adjusted) > 1e-12 * (1 + std::abs(adjusted))) return false;
      }
    }
  }
  return true;
}

// #513: a subset of the flops. A pair of hands is dealt the flops that hold none of its four cards, and off
// all flops that is not the same weight for every pair. Without set_zero_sum_subset each player's hand is
// divided by its own mean of the weights, so one pair has two, the two values do not add up to the dead
// money and move apart as the strategies change (2.8 chips of a 150 chip pot with three flops). With it
// the factors of GameTree::flop_scale give a pair one weight, with which every hand meets its whole share
// of the opponent's starting range; the values add up to the dead money before any solving and after
// it, with dead money and without.
static bool flop_subset_one_weight() {
  const char* spots[3][2] = {{"AKs", "AA,72o"}, {"QQ:0.6,T9s,32o:0.4", "AA,KQs,72o"}, {"22+,A2s+,K9s+,QTs+,JTs,ATo+,KJo+", "55+,A8s+,KTs+,QJs,AJo+,KQo"}};
  const char* flops[3] = {"Ks8s7h", "QsJh4d", "9s9h3d"};
  const float weights[3] = {30, 25, 15};
  const int stack = 800;
  bool all = true;
  for (auto& ranges : spots)
    for (int dead : {0, 1000}) {
      GameConfig cfg;
      cfg.preflop = true;
      cfg.collapse_checkdowns = true;
      std::string err;
      for (int p = 0; p < 2; ++p) {
        RangeWeights w;
        if (!parse_range(ranges[p], w, err)) return false;
        for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[p][i] = w[i];
      }
      cfg.pot[0] = 100, cfg.pot[1] = 50, cfg.pot[2] = dead;
      cfg.eff_stack = stack;
      cfg.lines.add = {{250, 250}, {250, 800, 800}, {100, 350, 350}, {100, 350, 800, 800}, {100, 100}};
      {  // every exit short of all-in goes to the flops, with a bet to make there
        GameTree pf;
        if (!pf.build(cfg, err, false)) { std::printf("preflop build: %s\n", err.c_str()); return false; }
        for (const ActionNode* an : pf.anodes) {
          if (!an->preflop_exit || an->line.back() >= stack) continue;
          Schematic sc;
          sc.exit_line = an->line;
          sc.pot[0] = sc.pot[1] = an->line.back();
          sc.pot[2] = dead;
          sc.eff_stack = stack;  // as the tool gives it: the whole stack, with what is in counted in the lines
          const int in = an->line.back();  // a flop line goes on from what is in
          sc.lines.add = {{in, in}, {in, stack, stack}, {stack, stack}};
          cfg.schematics.push_back(sc);
        }
      }
      for (int k = 0; k < 3; ++k) {
        std::vector<int> cards;
        if (!parse_cards(flops[k], cards) || cards.size() != 3) return false;
        cfg.subset.push_back({weights[k], {cards[0], cards[1], cards[2]}});
      }
      // the switch off (the default): no factors, and what the two values add up to at the same four points
      double apart = 0;
      bool unscaled = false;
      {
        GameTree g0;
        if (!g0.build(cfg, err)) { std::printf("build: %s\n", err.c_str()); return false; }
        unscaled = g0.flop_scale[0].empty() && g0.flop_scale[1].empty();
        Solver s0(g0);
        int t0 = 0;
        for (int upto : {0, 1, 4, 30}) {
          for (; t0 < upto;) s0.iterate(++t0);
          const RootStats st = s0.root_stats();
          apart = std::max(apart, std::abs(st.ev[0] + st.ev[1] - dead));
        }
      }
      cfg.zero_sum_subset = true;
      GameTree g;
      if (!g.build(cfg, err)) { std::printf("build: %s\n", err.c_str()); return false; }
      if (dead == 0 && !check_flop_weights(g)) return false;
      // the factors: one weight a pair, uneven as the subset is, and every hand's weights against the
      // opponent's range add up to its share of the range; hands a suit symmetry exchanges have one factor
      double share = 0, least = 1e30, most = 0;
      bool same = true;
      for (int p = 0; p < 2; ++p)
        for (int h = 0; h < g.num_hands(p); ++h) {
          double dealt = 0, met = 0;
          for (int j = 0; j < g.num_hands(1 - p); ++j) {
            if (combo_mask(g.hands[p][h]) & combo_mask(g.hands[1 - p][j])) continue;
            const double n = g.flop_compat[p][g.flop_index(p, h, j)];
            const double w = n * g.flop_scale[p][h] * g.flop_scale[1 - p][j];
            if (g.init_reach[1 - p][j] > 0 && g.init_reach[p][h] > 0) least = std::min(least, w), most = std::max(most, w);
            dealt += g.init_reach[1 - p][j] * w;
            met += g.init_reach[1 - p][j];
          }
          if (met > 0 && dealt > 0) share = std::max(share, std::abs(dealt / met - 1));
          for (uint8_t pm : g.perm_all) same = same && g.flop_scale[p][g.perm_hand[p][pm][h]] == g.flop_scale[p][h];
        }
      // the values: before any solving, and as the strategies move
      Solver s(g);
      double off = 0, exploitable = 0;
      int t = 0;
      for (int upto : {0, 1, 4, 30}) {
        for (; t < upto;) s.iterate(++t);
        const RootStats st = s.root_stats();
        off = std::max(off, std::abs(st.ev[0] + st.ev[1] - dead));
        exploitable = st.exploitability;
      }
      // On wide ranges, using the default deal for best response alone
      // leaves a gap of over 14 chips here, against about 0.45 with the same deal.
      if (&ranges == &spots[2] && dead == 1000 && !(exploitable < 4)) return false;
      if (&ranges == &spots[0] && dead == 0) {
        // A consistent deal for EV alone can pass the sum check even if CFR or
        // best response uses different weights. Both must see the same game.
        for (; t < 1000;) s.iterate(++t);
        const double gap = s.root_stats().exploitability;
        std::printf("[flop subset] gap at %d steps %.6f\n", t, gap);
        if (!(gap >= -0.002 && gap < 0.25)) return false;
      }
      // Under ICM each half of the undealt dead money is worth what winning that many chips is worth to the
      // player. Where a chip is worth a chip that is the game above, and where it is worth two the two
      // values add up to twice the dead money: not so with the halves left out, or counted in chips. And
      // where it is worth one to the one player and three to the other, each value in the player's own
      // chips: not so with a half valued as the other player's.
      const double worths[3][2] = {{1, 1}, {2, 2}, {1, 3}};
      double icm_off[3] = {0, 0, 0};
      for (int k = 0; k < 3; ++k) {
        PayoffModel pm;
        pm.icm.enabled = true;
        pm.icm.stacks[0] = pm.icm.stacks[1] = 10000;
        for (int p = 0; p < 2; ++p) pm.icm.points[p] = {{0.0, 0.0}, {20000.0, 20000.0 * worths[k][p]}};
        GameTree gi;
        gi.set_payoff(pm);
        if (!gi.build(cfg, err)) { std::printf("build: %s\n", err.c_str()); return false; }
        Solver si(gi);
        int ti = 0;
        for (int upto : {0, 1, 4, 30}) {
          for (; ti < upto;) si.iterate(++ti);
          const RootStats st = si.root_stats();
          icm_off[k] = std::max(icm_off[k], std::abs(st.ev[0] / worths[k][0] + st.ev[1] / worths[k][1] - dead));
        }
      }
      // Which chips: the ones on top of the stack the player starts with. A chip won is worth two here and
      // a chip lost one, and the second table differs from the first only where no stack of this game ends
      // (under 1,000, and between a lost all-in and the largest fold), so the two
      // have to give the same values: not so with a half valued from an empty stack, or as chips lost.
      double icm_moved = 0;
      {
        double ev[2][4][2];
        for (int k = 0; k < 2; ++k) {
          PayoffModel pm;
          pm.icm.enabled = true;
          for (int p = 0; p < 2; ++p) {
            const double stack = pm.icm.stacks[p] = p ? 12000 : 10000;
            if (k == 0) pm.icm.points[p] = {{0, 0}, {stack, stack}, {20000, 40000 - stack}};
            else pm.icm.points[p] = {{0, 500}, {1000, 1000}, {stack - 800, stack - 800}, {stack - 500, stack - 700},
                                     {stack - 350, stack - 350}, {stack, stack}, {20000, 40000 - stack}};
          }
          GameTree gi;
          gi.set_payoff(pm);
          if (!gi.build(cfg, err)) { std::printf("build: %s\n", err.c_str()); return false; }
          Solver si(gi);
          int ti = 0, at = 0;
          for (int upto : {0, 1, 4, 30}) {
            for (; ti < upto;) si.iterate(++ti);
            const RootStats st = si.root_stats();
            ev[k][at][0] = st.ev[0], ev[k][at++][1] = st.ev[1];
          }
        }
        for (int at = 0; at < 4; ++at)
          for (int p = 0; p < 2; ++p) icm_moved = std::max(icm_moved, std::abs(ev[0][at][p] - ev[1][at][p]));
      }
      const bool ok = g.perm_all.size() > 1 && same && unscaled && most - least > 0.01 && share < 1e-5 && off < 2e-3 &&
                      exploitable >= -2e-3 && icm_off[0] < 2e-3 && icm_off[1] < 2e-3 && icm_off[2] < 2e-3 && icm_moved < 2e-3;
      std::printf("[flop subset] %s v %s, 3 flops, dead %d, set_zero_sum_subset on: a pair's weight %.3f to %.3f, one for both "
                  "players; a hand's weights add up to its share of the range to %.1e, %s factor for hands that are one hand; the "
                  "two values add up to the dead money to %.5f at four points of a solve (exploitable for %.3f at the last; "
                  "with the switch off, %s factors, to %.3f); under ICM, each value in the player's own chips, they add "
                  "up to it to %.5f with a chip worth a chip, %.5f with a chip worth two, %.5f with one worth one to "
                  "the big blind and three to the small blind; with a chip won worth two and one lost worth one, the values "
                  "move by %.5f with the table where no stack ends  %s\n",
                  ranges[0], ranges[1], dead, least, most, share, same ? "one" : "NOT ONE", off, exploitable,
                  unscaled ? "no" : "SOME", apart, icm_off[0], icm_off[1], icm_off[2], icm_moved, ok ? "OK" : "FAILED");
      all = all && ok;
      if (&ranges == &spots[0] && dead == 0) {
        // Some pairs cannot see this flop. Equal factors for equivalent hands
        // still matter even if the requested margins are infeasible.
        for (int p = 0; p < 2; ++p)
          if (!parse_range(p ? "AA,KK,72o" : "AKs,KK,QQ", cfg.range[p], err)) return false;
        std::vector<int> cards;
        if (!parse_cards("AsAhKd", cards)) return false;
        cfg.subset = {{1, {cards[0], cards[1], cards[2]}}};
        GameTree sparse;
        if (!sparse.build(cfg, err)) return false;
        for (int p = 0; p < 2; ++p)
          for (int h = 0; h < sparse.num_hands(p); ++h)
            for (uint8_t pm : sparse.perm_all) {
              float v = sparse.flop_scale[p][h];
              if (!std::isfinite(v) || v != sparse.flop_scale[p][sparse.perm_hand[p][pm][h]]) return false;
            }
        // Each flop deals just one of the two disjoint pairs. Reversing the
        // range weights makes the two requested margins incompatible.
        if (!parse_range("AsAc,2s2c:0.1", cfg.range[0], err) ||
            !parse_range("KsKc:0.1,3s3c", cfg.range[1], err)) return false;
        cfg.subset.clear();
        for (auto flop : {"AsKsQd", "2s3s4d"}) {
          if (!parse_cards(flop, cards)) return false;
          cfg.subset.push_back({1, {cards[0], cards[1], cards[2]}});
        }
        GameTree disconnected;
        if (!disconnected.build(cfg, err)) return false;
        if (!check_flop_weights(disconnected)) return false;
        Solver disjoint(disconnected);
        disjoint.iterate(1);
        const auto stats = disjoint.root_stats();
        if (!(std::abs(stats.ev[0] + stats.ev[1]) < 0.002 && std::isfinite(stats.exploitability))) return false;
      }
    }
  return all;
}

// #494: a preflop tree's exits to its flops. A level of runout sets (flop all-ins and check-downs, turn
// ones) gets the outcome tables when they are smaller than the boards the tree can then do without, and
// those boards are never built. Three trees, one for each outcome: betting through the flop with every
// hand (flop tables, no boards), through the turn with every hand (boards: 49 turn tables per flop would
// be five times their size), through the turn with narrow ranges (tables at both levels). In each, every
// pre-river showdown is valued as built and then on its boards, restored for the comparison; a table
// filled without boards has to hold the very counts the boards give; the memory count has to be the
// boards and tables there are; and under ICM, which the tables cannot serve, the tree has to answer as
// one built under ICM does.
static bool preflop_runout_tables() {
  struct Spot {
    const char* name;
    const char* range;   // empty: every hand
    const char* range2;  // the second player's, null: the same (then a table's two sides list the same hands)
    std::vector<std::vector<int>> flop_lines;  // bets from an exit with 250 in from each player
    int want_tables;                           // bit 0: flop sets, bit 1: turn sets
    int ask = -1;                              // GameTree::allin_plan: the tables asked for, not chosen
    int room = -1;                             // GameTree::table_limit: what the tree with these tables takes,
    int64_t slack = 0;                         // and this many bytes more
  } spots[] = {
      {"flop bets, all hands", "", nullptr, {{250, 500, 1100}, {500, 1100}}, 1},
      {"turn bets, all hands", "", nullptr, {{250, 500, 500, 1000}, {250, 250, 500, 10000}, {250, 10000}}, 0},
      {"turn bets, narrow", "TT+,AJs+,KQs,AQo+,76s,65s", nullptr,
       {{250, 500, 500, 1000}, {250, 250, 500, 10000}, {250, 10000}}, 3},
      // #496: the same hands on both sides make the tables compact ones (a triangle over the hands the
      // board leaves), which the three spots above have where they have tables; here they are asked for
      // at both levels with every hand, and at the turn level only
      {"turn bets, all, asked", "", nullptr, {{250, 500, 500, 1000}, {250, 250, 500, 10000}, {250, 10000}}, 3, 3},
      {"turn bets, all, turn only", "", nullptr, {{250, 500, 500, 1000}, {250, 250, 500, 10000}, {250, 10000}}, 2, 2},
      // with a memory limit: tables at both levels when the tree with them is within it, to the byte;
      // one byte short or with no room, the smallest tree
      {"turn bets, all, room", "", nullptr, {{250, 500, 500, 1000}, {250, 250, 500, 10000}, {250, 10000}}, 3, -1, 3, 0},
      {"turn bets, all, 1 short", "", nullptr, {{250, 500, 500, 1000}, {250, 250, 500, 10000}, {250, 10000}}, 0, -1, 3, -1},
      {"turn bets, all, no room", "", nullptr, {{250, 500, 500, 1000}, {250, 250, 500, 10000}, {250, 10000}}, 0, -1, 3,
       INT64_MIN / 2},
      // a limit takes no table from a tree that is smallest with them
      {"turn bets, narrow, no room", "TT+,AJs+,KQs,AQo+,76s,65s", nullptr,
       {{250, 500, 500, 1000}, {250, 250, 500, 10000}, {250, 10000}}, 3, -1, 3, INT64_MIN / 2},
      // unequal ranges: the second player holds hands the first does not (and the other way round in
      // the last), so its side of a table is ranked for itself and not copied from the first's
      {"flop bets, narrow v all", "TT+,AJs+,KQs,AQo+,76s,65s", "", {{250, 500, 1100}, {500, 1100}}, 1},
      {"turn bets, two ranges", "22+,A2s+,KTs+,AKo", "TT+,AJs+,KQs,AQo+,76s,65s",
       {{250, 500, 500, 1000}, {250, 250, 500, 10000}, {250, 10000}}, 3},
  };
  const int flops[3][3] = {{parse_card("Qs"), parse_card("4h"), parse_card("2s")},
                           {parse_card("Js"), parse_card("8h"), parse_card("4d")},
                           {parse_card("7s"), parse_card("7h"), parse_card("3d")}};
  uint64_t rng = 0x9e3779b97f4a7c15ull;
  auto unit = [&] {
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    return static_cast<float>(rng >> 40) / static_cast<float>(1 << 24);
  };
  bool ok = true;
  for (const Spot& sp : spots) {
    GameConfig cfg;
    cfg.preflop = true;
    cfg.collapse_checkdowns = true;
    std::string err;
    for (int p = 0; p < 2; ++p) {
      const char* text = p && sp.range2 ? sp.range2 : sp.range;
      RangeWeights w;
      if (*text) {
        if (!parse_range(text, w, err)) return false;
      } else {
        w.fill(1.0f);
      }
      for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[p][i] = w[i];
    }
    cfg.pot[0] = 100, cfg.pot[1] = 50;
    cfg.eff_stack = 10000;
    cfg.lines.add = {{250, 250}, {10000, 10000}};
    {  // the exit after the call of 250 gets the flop tree
      GameTree pf;
      if (!pf.build(cfg, err, false)) { std::printf("preflop build: %s\n", err.c_str()); return false; }
      for (const ActionNode* an : pf.anodes) {
        if (!an->preflop_exit || an->line != std::vector<int32_t>{250, 250}) continue;
        Schematic sc;
        sc.exit_line = an->line;
        sc.pot[0] = sc.pot[1] = 250;
        sc.eff_stack = 10000;
        sc.lines.add = sp.flop_lines;
        cfg.schematics.push_back(sc);
      }
    }
    if (cfg.schematics.size() != 1) { std::printf("no exit found\n"); return false; }
    for (auto& f : flops) cfg.subset.push_back({1.0f, {f[0], f[1], f[2]}});
    uint64_t limit = 0;
    if (sp.room >= 0) {
      GameTree m;
      m.allin_plan = sp.room;
      if (!m.build(cfg, err, false)) return false;
      limit = static_cast<uint64_t>(std::max<int64_t>(1, static_cast<int64_t>(m.memory_bytes_for(true)) + sp.slack));
    }
    GameTree g;
    g.gpu_tables = false;
    g.allin_plan = sp.ask;
    g.table_limit = limit;
    if (!g.build(cfg, err)) { std::printf("build: %s\n", err.c_str()); return false; }
    // what was planned, and that nothing is kept that nobody reads
    int sets[2] = {0, 0}, tabled[2] = {0, 0}, boards[2] = {0, 0}, unbuilt = 0, compact = 0;
    uint64_t table_bytes = 0;
    for (const AllinRunouts& ar : g.allins) {
      if (ar.exact) continue;
      const int lvl = ar.cards.size() == 4;
      ++sets[lvl];
      tabled[lvl] += ar.table;
      boards[lvl] += !ar.boards.empty();
      unbuilt += ar.table && !ar.built();
      compact += !ar.live.empty();
      // a compact table: the pairs of the hands its cards leave, each pair once
      const size_t n = ar.live.size(), pairs = n * (n - (n > 0)) / 2;
      unbuilt += !ar.live.empty() && (ar.tri8.size() + ar.tri16.size() != pairs || !ar.e2.empty() || !ar.e2b.empty());
      table_bytes += ar.e2.size() * 2 + ar.e2b.size() + ar.tri16.size() * 2 + ar.tri8.size() + ar.live.size() * 2;
    }
    bool plan = unbuilt == 0;
    for (int lvl = 0; lvl < 2; ++lvl) {
      const bool t = (sp.want_tables >> lvl) & 1;
      plan = plan && tabled[lvl] == (t ? sets[lvl] : 0) && boards[lvl] == (t ? 0 : sets[lvl]);
    }
    plan = plan && sets[0] == 3 && (sp.flop_lines.size() == 2 ? sets[1] == 0 : sets[1] > 3 * 20);  // flop bets: two lines
    // compact where the two players hold the same hands, and only there
    plan = plan && compact == (sp.range2 ? 0 : tabled[0] + tabled[1]) && g.compact_tables() == !sp.range2;
    const size_t kept = g.showdowns.size();
    if (sp.want_tables & 1 && (sets[1] == 0 || sp.want_tables & 2)) plan = plan && kept == 0;
    // the memory count: the tables built are the tables counted, before the storage as after it
    GameTree dry;
    dry.allin_plan = sp.ask;
    dry.table_limit = limit;
    if (!dry.build(cfg, err, false)) return false;
    const bool counted = dry.memory_bytes_for(true) == g.memory_bytes_for(true) && dry.showdowns.size() == kept;
    uint64_t dry_tables = 0;
    for (const AllinRunouts& ar : dry.allins)
      if (ar.table) dry_tables += dry.allin_table_bytes(ar);
    // values as built
    Solver s(g);
    struct Val {
      uint32_t node;
      int p;
      std::vector<float> ro, v;
    };
    std::vector<Val> vals;
    // #507: a byte table's sums on whole-number reaches or on the floats, as allin_digits says. Each value
    // of such a table is taken both ways: they differ as two orders of the same float sums do; and where
    // the reaches have no whole-number form the floats are used, to the bit.
    long digit_vals = 0, digit_bad = 0, digit_same = 0, digit_fallback_bad = 0;
    double digit_worst = 0;
    for (uint32_t ni = 0; ni < g.nodes.size(); ++ni) {
      const GNode& n = g.nodes[ni];
      if (n.kind != ANodeKind::Showdown || n.board_len == 5 || g.allins[n.aux].exact) continue;
      if (vals.size() >= 40 && unit() < 0.7f) continue;  // every hand: 4 ms a board-by-board value
      for (int p = 0; p < 2; ++p) {
        // as the deal hands them down: no reach on a hand holding a card of the board, whose own
        // value nobody reads
        Val v{ni, p, std::vector<float>(g.num_hands(1 - p)), std::vector<float>(g.num_hands(p))};
        for (float& x : v.ro) x = unit() < 0.3f ? 0.0f : unit();
        for (uint8_t c : g.allins[n.aux].cards)
          for (uint16_t h : g.hands_with_card[1 - p][c]) v.ro[h] = 0.0f;
        s.showdown_value(n, p, v.ro.data(), v.v.data());
        if (!g.allins[n.aux].tri8.empty()) {
          uint64_t bm = 0;
          for (uint8_t c : g.allins[n.aux].cards) bm |= card_bit(c);
          auto valued = [&](bool digits, const std::vector<float>& ro) {
            std::vector<float> out(v.v.size());
            s.allin_digits = digits;
            s.showdown_value(n, p, ro.data(), out.data());
            return out;
          };
          const std::vector<float> on = valued(true, v.ro), off = valued(false, v.ro);
          double mag = 0;
          for (float x : off) mag = std::max(mag, std::fabs(static_cast<double>(x)));
          bool same = true;
          for (size_t h = 0; h < off.size(); ++h) {
            if (combo_mask(g.hands[p][h]) & bm) continue;
            const double d = std::fabs(static_cast<double>(on[h]) - off[h]) / (1.0 + mag);
            digit_worst = std::max(digit_worst, d);
            // the float sums are within 2e-6 of sums in doubles on these shapes, and the whole-number sums
            // as near (the review's measure; the largest difference between the two here is 3e-7)
            digit_bad += d > 2e-6;
            same = same && on[h] == off[h];
          }
          ++digit_vals;
          digit_same += same;
          // a reach below zero (a solve has none) and no reach at all: the floats, whatever allin_digits says
          std::vector<float> odd = v.ro, none(v.ro.size(), 0.0f);
          for (float& x : odd)
            if (x > 0.0f) { x = -x; break; }
          digit_fallback_bad += !same_bytes(valued(true, odd), valued(false, odd)) || !same_bytes(valued(true, none), valued(false, none));
          s.allin_digits = Solver(g).allin_digits;  // as built
        }
        vals.push_back(std::move(v));
      }
    }
    // the same on the boards
    // #507: the whole numbers of a set of reaches are the calling thread's own. Every value again, many
    // at once on the pool's threads: each as it was alone, to the bit.
    long at_once_bad = 0;
    for (int round = 0; round < 5; ++round) {
      std::vector<std::vector<float>> at_once(vals.size());
      std::function<void(int)> again = [&](int i) {
        at_once[i].resize(vals[i].v.size());
        s.showdown_value(g.nodes[vals[i].node], vals[i].p, vals[i].ro.data(), at_once[i].data());
      };
      pool().parallel_for(static_cast<int>(vals.size()), again);
      for (size_t i = 0; i < vals.size(); ++i) at_once_bad += !same_bytes(at_once[i], vals[i].v);
    }
    struct Tables {
      std::vector<uint16_t> e2, live;
      std::vector<uint8_t> e2b;
      std::vector<AllinRunouts::FlopCount> tri16;
      std::vector<int8_t> tri8;
      bool operator==(const Tables&) const = default;
    };
    auto take = [](AllinRunouts& ar) {
      Tables t{std::move(ar.e2), std::move(ar.live), std::move(ar.e2b), std::move(ar.tri16), std::move(ar.tri8)};
      ar.e2.clear(), ar.live.clear(), ar.e2b.clear(), ar.tri16.clear(), ar.tri8.clear();
      return t;
    };
    std::vector<Tables> first;
    for (AllinRunouts& ar : g.allins) first.push_back(take(ar));
    if (&sp == &spots[0] && gpu_available()) {
      g.gpu_tables = true;
      g.build_allin_tables();
      for (size_t i = 0; i < g.allins.size(); ++i)
        if (take(g.allins[i]) != first[i]) {
          std::printf("GPU flop table differs at set %zu\n", i);
          return false;
        }
      g.gpu_tables = false;
    }
    // what the boards will add is known before they are built (the memory check of set_icm): never
    // more than they do add, and most of it (the strength groups are what the count leaves out)
    const uint64_t missing = g.allin_boards_missing_bytes(), before_boards = g.memory_bytes_for(true);
    g.restore_allin_boards();
    const uint64_t added = g.memory_bytes_for(true) - before_boards;
    // (turn tables alone leave no board out: the flop sets of these flops read every one of them)
    const bool foreseen = g.allin_boards_missing_bytes() == 0 && missing <= added && added <= missing + missing / 2 &&
                          (missing > 0) == (tabled[0] > 0);
    g.build_allin_tables();  // from the boards now
    long same_counts = 0, sets_tabled = 0;
    for (size_t i = 0; i < g.allins.size(); ++i) {
      if (!g.allins[i].table) continue;
      ++sets_tabled;
      const bool built = g.allins[i].built();
      Tables again = take(g.allins[i]);
      same_counts += built && again == first[i];
      g.allins[i].e2 = std::move(again.e2), g.allins[i].live = std::move(again.live), g.allins[i].e2b = std::move(again.e2b);
      g.allins[i].tri16 = std::move(again.tri16), g.allins[i].tri8 = std::move(again.tri8);
    }
    s.allin_tables = false;
    long bad = 0;
    double worst = 0;
    for (const Val& v : vals) {
      std::vector<float> b(v.v.size());
      const GNode& n = g.nodes[v.node];
      s.showdown_value(n, v.p, v.ro.data(), b.data());
      uint64_t bm = 0;
      for (uint8_t c : g.allins[n.aux].cards) bm |= card_bit(c);
      double mag = 0;
      for (float x : b) mag = std::max(mag, std::fabs(static_cast<double>(x)));
      for (size_t h = 0; h < b.size(); ++h) {
        if (combo_mask(g.hands[v.p][h]) & bm) continue;
        const double d = std::fabs(static_cast<double>(v.v[h]) - b[h]) / (1.0 + mag);
        worst = std::max(worst, d);
        if (d > 2e-5) ++bad;  // float32 sums in two orders, as in allin_tables_match
      }
    }
    // ICM: turned on after the build, the tree answers as one built under it (boards, the same sums)
    PayoffModel pm;
    pm.icm.enabled = true;
    pm.icm.stacks[0] = pm.icm.stacks[1] = 10000;
    for (int p = 0; p < 2; ++p) pm.icm.points[p] = {{0.0, 0.0}, {10000.0, 50.0}, {20000.0, 80.0}};
    // The one built under it is asked for tables everywhere, with all the room: it gets none (a table
    // cannot say what a runout pays under ICM, and a set with a table and no boards would be worth 0).
    GameTree gi, gj;
    gi.set_payoff(pm);
    gi.allin_plan = 3;
    gi.table_limit = ~uint64_t(0);
    if (!gi.build(cfg, err) || !gj.build(cfg, err)) return false;
    gj.set_payoff(pm);
    Solver si(gi), sj(gj);
    long icm_bad = 0, icm_n = 0;
    bool icm_boards = gi.showdowns.size() == gj.showdowns.size() && gi.nodes.size() == gj.nodes.size();
    for (const AllinRunouts& ar : gj.allins) icm_boards = icm_boards && (ar.exact || !ar.boards.empty());
    for (const AllinRunouts& ar : gi.allins) icm_boards = icm_boards && (ar.exact || (!ar.table && !ar.built() && !ar.boards.empty()));
    for (size_t k = 0; k < vals.size() && k < 12 && icm_boards; ++k) {
      const Val& v = vals[k];
      std::vector<float> a(v.v.size()), b(v.v.size());
      si.showdown_value(gi.nodes[v.node], v.p, v.ro.data(), a.data());
      sj.showdown_value(gj.nodes[v.node], v.p, v.ro.data(), b.data());
      icm_bad += a != b;
      ++icm_n;
    }
    // (values on whole numbers are not the floats' to the bit: were they all, the switch would do nothing)
    const bool compact8 = (sp.want_tables & 2) && !sp.range2;
    const bool digits_ok = digit_bad == 0 && digit_fallback_bad == 0 && at_once_bad == 0 && (compact8 ? digit_vals > 0 && digit_same < digit_vals : digit_vals == 0);
    const bool good = plan && counted && foreseen && dry_tables == table_bytes && same_counts == sets_tabled && bad == 0 &&
                      !vals.empty() && icm_boards && icm_bad == 0 && icm_n > 0 && digits_ok;
    std::printf("[preflop runouts] %-24s %d+%d sets, %d+%d with tables (%.1f MB), %zu boards kept: plan %s, memory count %s, boards to come %.1f MB counted / %.1f MB added %s, "
                "%ld/%ld tables equal the boards' counts, %zu values worst relative difference %.2e (%ld bad), ICM %ld/%ld equal, "
                "%ld values of byte tables on whole-number reaches against floats: worst %.2e (%ld bad, %ld without a form not the floats'), "
                "%ld of the values not the same when many threads take theirs at once %s\n",
                sp.name, sets[0], sets[1], tabled[0], tabled[1], static_cast<double>(table_bytes) / 1e6, kept,
                plan ? "ok" : "WRONG", counted && dry_tables == table_bytes ? "ok" : "WRONG", static_cast<double>(missing) / 1e6,
                static_cast<double>(added) / 1e6, foreseen ? "ok" : "WRONG", same_counts, sets_tabled,
                vals.size(), worst, bad, icm_n - icm_bad, icm_n, digit_vals, digit_worst, digit_bad, digit_fallback_bad,
                at_once_bad, digits_ok ? "ok" : "WRONG");
    ok = ok && good;
  }
  return ok;
}

// Check each hand separately, including every short last group. Powers of two
// keep the products exact while still making the order of accumulation matter.
template <class E>
static bool compact_sums_match(bool digits) {
  auto check = [&](int n) {
    std::vector<E> table(n * (n - 1) / 2);
    const int limit = sizeof(E) == 1 ? 44 : 990;
    for (size_t k = 0; k < table.size(); ++k)
      table[k] = static_cast<E>(static_cast<int>((k * 57 + 23) % (2 * limit + 1)) - limit);
    auto at = [&](int i, int j) { return table[i * (i - 1) / 2 + j]; };
    // Dense, all zero, one empty group at each position, and repeated empty groups.
    // Select both columns, only the earlier, only the later and neither
    // in a group of eight. Also vary the fraction of live blocks around
    // one half, with a single live column at a block boundary.
    for (int gap : {-1, -2, 0, 1, 2, 3, 4, -3, -4, -5, -6}) {
      std::vector<float> r(n), s(n), ref(n);
      for (int i = 0; i < n; ++i)
        if (gap != -2 && i / 16 != gap && (gap != -3 || i / 16 % 3 == 0) &&
            (gap != -4 || i % 8 < 3 || i % 8 == 5) &&
            (gap != -5 || (i / 16 % 4 == 0 && i % 16 != 0) || i / 16 % 4 == 3) &&
            (gap != -6 || (i / 16 % 4 == 0 && i % 16 != 1) || i / 16 % 4 == 3))
          r[i] = std::ldexp(1.f, -(i * 13 % 31));
      triangle::sum(table.data(), r.data(), s.data(), n, digits);
      ReachDigits q;
      const bool whole = digits && q.set(r.data(), n);
      for (int i = 0; i < n; ++i) {
        float d = 0.f;
        if (whole) {
          int64_t total = 0;
          for (int j = 0; j < i; ++j) total += int64_t(q.whole(j)) * at(i, j);
          d = static_cast<float>(static_cast<double>(total) * q.unit);
        } else {
          const int full = i - i % 16;
          for (int j = full; j < i; ++j) d += r[j] * at(i, j);
          for (int lane = 0; lane < 16; ++lane) {
            float partial = 0.f;
            for (int j = lane; j < full; j += 16) partial += r[j] * at(i, j);
            d += partial;
          }
        }
        for (int j = i + 1; j < n; ++j)
          if (r[j] != 0.f) d -= r[j] * at(j, i);
        ref[i] = d;
      }
      if (!same_bytes(s, ref)) return false;
    }
    return true;
  };
  for (int n = 0; n <= 96; ++n)
    if (!check(n)) return false;
  return check(1128) && check(1176) && check(NUM_COMBOS);
}

static bool compact_float_sums() {
  for (int n = -990; n <= 990; ++n) {
    const auto count = static_cast<AllinRunouts::FlopCount>(n);
    if (static_cast<float>(count) != n) return false;
  }
  if (!compact_sums_match<AllinRunouts::FlopCount>(false)) return false;
  std::puts("[flop columns] both directions match at sparse block boundaries");
  std::puts("[flop counts] all 1,981 counts and their hand sums match exactly");
  if (!compact_sums_match<int16_t>(false) || !compact_sums_match<int8_t>(false)) return false;
  std::puts("[compact tables] sparse and dense sums match in hand order");
  return true;
}

static bool compact_digit_sums() {
  if (!compact_sums_match<int8_t>(true)) return false;
  std::puts("[compact tables] byte tables match direct whole-number sums");
  std::puts("[turn counts] paired, single and missing columns agree");
  return true;
}

// A maximum of kReachUnits makes one unit exactly one reach. Check
// single and double carries and the halfway values on both sides.
static bool reach_unit_boundaries() {
  ReachDigits q;
  const float cases[] = {0.f, -0.f, 0.5f, 126.5f, 127.f, 127.5f, 128.f, 129.f, 255.f, 256.f,
                         0x7f7f, 0x7f80, 0x7fff, 0x8000, 0xff80, 0xffff, 0x10000, kReachUnits};
  if (!q.set(cases, int(std::size(cases))) || q.unit != 1.0) return false;
  for (int i = 0; i < int(std::size(cases)); ++i)
    if (q.whole(i) != static_cast<int32_t>(double(cases[i]) + 0.5)) return false;

  // The middle case needs the sum check and still fits. The last
  // one has a finite maximum but the sum overflows.
  std::array<float, NUM_COMBOS> r;
  for (float x : {0x1p116f, 0x1p117f, 0x1p118f}) {
    r.fill(x);
    if (q.set(r.data(), NUM_COMBOS) != (x < 0x1p118f)) return false;
  }
  // Four final rows with different signs and a partial group. Their
  // columns have zero reach, so only the row products contribute.
  // The outer two products require more than 32 signed bits.
  constexpr int first = 36, n = first + 4;
  const int8_t counts[] = {-44, -2, 3, 44};
  std::array<int8_t, n * (n - 1) / 2> table{};
  float reach[n]{}, sums[n]{};
  int64_t total = 0;
  for (int i = 0; i < first; ++i) {
    const int value = i % 2 == 0 ? kReachUnits : 0x8080;
    reach[i] = static_cast<float>(value);
    total += value;
  }
  for (int i = first; i < n; ++i) std::fill_n(table.data() + i * (i - 1) / 2, i, counts[i - first]);
  triangle::sum(table.data(), reach, sums, n, true);
  for (int i = first; i < n; ++i)
    if (sums[i] != static_cast<float>(total * counts[i - first])) return false;
  std::puts("[reach units] byte carries, rounding, finite sums and four wide row products agree");
  return true;
}

// #507: the sums of a byte table on reaches as whole numbers (reach_digits.hpp). What the header says of
// itself is checked to the letter: a reach is its whole number to half a unit, the largest is all the
// units, the sum of a row is the sum of the whole numbers exactly (the dot-product instruction and the
// plain loop alike, at every length from 1 to 300 and the 32 longest there are, which is every way a row
// can end on the blocks of 16 and 32 at both ends of the lengths, and at lengths through the middle), so
// it is off the real sum by no more than half a unit a term; and reaches that have no such form are refused.
static bool reach_digits_sums() {
  uint64_t rng = 0x243f6a8885a308d3ull;
  auto next = [&] {
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    return rng;
  };
  auto unit = [&] { return static_cast<float>(next() >> 40) / static_cast<float>(1 << 24); };
  struct Kind {
    const char* name;
    float scale;
    int shape;  // 0: one size, 1: six decades, 2: one large and the rest tiny, 3: most without reach, 4: all the same
  } kinds[] = {{"one size", 1.0f, 0},        {"six decades", 1.0f, 1},   {"one large", 1.0f, 2},      {"mostly none", 1.0f, 3},
               {"all the same", 0.37f, 4},   {"very small", 1e-30f, 0},  {"very large", 1e30f, 1},    {"denormal", 1e-41f, 0}};
  std::vector<int> lengths;
  for (int len = 1; len <= 300; ++len) lengths.push_back(len);
  for (int len : {411, 500, 513, 640, 777, 900, 1000, 1023, 1024, 1025, 1100, 1127, 1128}) lengths.push_back(len);
  for (int len = NUM_COMBOS - 31; len <= NUM_COMBOS; ++len) lengths.push_back(len);
  static ReachDigits q;
  std::vector<float> r(NUM_COMBOS);
  std::vector<int8_t> row(NUM_COMBOS);
  bool ok = true;
  for (const Kind& k : kinds) {
    long sums = 0, wrong_digits = 0, wrong_whole = 0, wrong_sum = 0;
    double worst = 0.0;  // of a sum's error, in the half units a term that are allowed
    for (int round = 0; round < 40; ++round) {
      const int n = round < 4 ? NUM_COMBOS : 1 + static_cast<int>(next() % NUM_COMBOS);
      for (int i = 0; i < n; ++i) {
        const float u = unit();
        r[i] = k.shape == 1   ? std::pow(10.0f, -6.0f * u)
               : k.shape == 2 ? (i == n / 2 ? 1.0f : 1e-7f * u)
               : k.shape == 3 ? (unit() < 0.9f ? 0.0f : 0.05f + u)
               : k.shape == 4 ? 1.0f
                              : u;
        r[i] *= k.scale;
      }
      if (k.shape == 3 || k.shape == 0) r[next() % n] = k.scale;  // some reach, whatever was drawn
      if (!q.set(r.data(), n)) { ++wrong_digits; continue; }
      float mx = 0.0f;
      for (int i = 0; i < n; ++i) mx = std::max(mx, r[i]);
      // each reach is its whole number to half a unit, the largest all of them, none is negative,
      // no reach is no units, and what a block reads beyond the last hand is zero
      wrong_digits += std::fabs(q.unit * kReachUnits / mx - 1.0) > 1e-12;
      for (int i = 0; i < n; ++i) {
        const double at = static_cast<double>(r[i]) / mx * kReachUnits;
        const int32_t w = q.whole(i);
        wrong_whole += std::fabs(w - at) > 0.5 + 1e-6 || w < 0 || w > kReachUnits || (r[i] == 0.0f && w != 0) || (r[i] == mx && w != kReachUnits);
      }
      for (int d = 0; d < 3; ++d)
        for (int i = n; i < n + 16; ++i) wrong_digits += q.d[d][i] != 0;
      // rows as a table has them (counts up to 44 either way) and as bytes can be (to -128 and 127)
      for (int wide = 0; wide < 2; ++wide) {
        for (int i = 0; i < n; ++i) row[i] = static_cast<int8_t>(wide ? static_cast<int>(next() % 256) - 128 : static_cast<int>(next() % 89) - 44);
        if (round == 5) std::fill(row.begin(), row.end(), static_cast<int8_t>(wide ? -128 : 127));
        for (int len : lengths) {
          if (len > n) continue;
          int64_t exact = 0;
          double real = 0.0, terms = 0.0;
          for (int j = 0; j < len; ++j) {
            exact += static_cast<int64_t>(q.whole(j)) * row[j];
            real += static_cast<double>(r[j]) * row[j];
            terms += std::abs(static_cast<int>(row[j]));
          }
          const int64_t fast = tri_dot_digits(q, row.data(), len), plain = tri_dot_digits_plain(q, row.data(), len);
          wrong_sum += fast != exact || plain != exact;
          const double off = std::fabs(static_cast<double>(fast) * q.unit - real), allowed = 0.5 * q.unit * terms;
          if (terms > 0) worst = std::max(worst, off / allowed);
          wrong_sum += off > allowed * (1.0 + 1e-9) + 1e-12 * std::fabs(real);
          ++sums;
        }
      }
    }
    const bool good = wrong_digits == 0 && wrong_whole == 0 && wrong_sum == 0 && sums > 0;
    std::printf("[reach digits] %-12s %ld sums: %ld wrong (the largest error %.2f of the half unit a term allowed), %ld reaches off their whole number, %ld other faults %s\n",
                k.name, sums, wrong_sum, worst, wrong_whole, wrong_digits, good ? "ok" : "WRONG");
    ok = ok && good;
  }
  // no such form: nobody has reach, a reach below zero, not a number, without end, a sum without end
  const float inf = std::numeric_limits<float>::infinity(), nan = std::numeric_limits<float>::quiet_NaN();
  const float cases[][3] = {{0.0f, 0.0f, 0.0f}, {0.5f, -1e-20f, 0.25f}, {0.5f, nan, 0.25f}, {0.5f, inf, 0.25f}, {3e38f, 3e38f, 0.0f}, {-0.0f, 0.0f, 0.0f}};
  int refused = 0;
  for (const auto& c : cases) refused += !q.set(c, 3);
  const float fine[3] = {0.0f, -0.0f, 1e-45f};  // a zero with a sign is a zero; the smallest float there is
  const bool taken = q.set(fine, 3) && q.whole(0) == 0 && q.whole(1) == 0 && q.whole(2) == kReachUnits;
  std::printf("[reach digits] %d of 6 sets of reaches without such a form refused, the smallest reach there is taken: %s\n", refused,
              refused == 6 && taken ? "ok" : "WRONG");
  return ok && refused == 6 && taken;
}

// #484: with collapse_checkdowns a subtree in which nobody has a choice left is one showdown node on the
// runouts. It has to be worth what the one-action nodes were: every collapsed node is compared with the
// subtree it replaces under random opponent reaches, the roots under the uniform start, and then both
// trees are solved. The two solves do not follow the same path (a hand that wins the same pot by betting
// into folds as by checking has a regret of exactly zero, and rounding then decides its next strategy),
// so after solving they are compared through what the theory guarantees: each solve brackets the value
// of the game between what its two best responses get, and the brackets of two solves of the same game
// have to overlap. A tree without such a subtree must not change at all.
static bool checkdowns_collapse() {
  struct Spot {
    const char* name;
    const char* board;
    bool iso;
    std::vector<std::vector<int>> lines;
  } spots[] = {
      {"flop tree, flop bets only", "KhQs7d", true, {{0, 50, 150, 150}, {50, 150, 400}, {0, 0}}},
      {"flop tree, no isomorphism", "Kh9h4h", false, {{0, 50, 150, 150}, {50, 50}, {0, 0}}},
      {"flop tree, flop and turn bets", "KhQs7d", true, {{0, 50, 50, 50, 150, 400, 400}, {50, 150, 150, 250, 250}, {0, 0, 0, 100, 100}}},
      {"turn tree, turn bets only", "KhQs7d4c", false, {{0, 50, 150, 150}, {50, 150, 400}, {0, 0}}},
      {"river tree, IP can only check back", "KhQs7d4c2s", false, {{50, 150, 150}, {0, 0}}},
      {"no bets at all", "KhQs7d", true, {{0, 0}}},
  };
  auto config = [](const Spot& sp, bool collapse, GameConfig& cfg) {
    parse_cards(sp.board, cfg.board);
    std::string err;
    RangeWeights w;
    if (!parse_range("AA,KK,QQ,JJ,TT,99,77,44,AK,AQ,AJ,KQ,KJ,QJ,JT,T9s,98s,87s,A5s,K5s", w, err)) return false;
    for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[0][i] = w[i];
    if (!parse_range("AA,KK,QQ,JJ,TT,88,77,55,AK,AQ,KQ,KT,QJ,QT,JT,J9s,T9s,65s,A4s", w, err)) return false;
    for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[1][i] = w[i];
    cfg.pot[2] = 100;
    cfg.eff_stack = 400;
    cfg.iso_flop = sp.iso;
    cfg.lines.add = sp.lines;
    cfg.collapse_checkdowns = collapse;
    return true;
  };
  bool ok = true;
  uint64_t rng = 0x13198a2e03707344ull;
  auto unit = [&] {
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    return static_cast<float>(rng >> 40) / static_cast<float>(1 << 24);
  };
  for (const Spot& sp : spots) {
    GameConfig c1, c2;
    if (!config(sp, false, c1) || !config(sp, true, c2)) return false;
    GameTree g1, g2;
    std::string err;
    if (!g1.build(c1, err) || !g2.build(c2, err)) { std::printf("build: %s\n", err.c_str()); return false; }
    const bool shape = g1.checkdowns == 0 && g2.checkdowns > 0 && g2.nodes.size() < g1.nodes.size() &&
                       g2.storage_floats < g1.storage_floats;
    Solver s1(g1), s2(g2);
    // Node by node: the two trees are the same down to each collapsed node.
    long compared = 0, bad = 0;
    double worst = 0;
    {
      Solver w1(g1);
      w1.parallel = false;
      // (node in g1, node in g2, cards dealt on the way: no hand holding one of them reaches the node)
      std::vector<std::tuple<uint32_t, uint32_t, std::vector<uint8_t>>> todo;
      todo.push_back({0, 0, {}});
      while (!todo.empty()) {
        const auto [i1, i2, dealt] = todo.back();
        todo.pop_back();
        const GNode& n1 = g1.nodes[i1];
        const GNode& n2 = g2.nodes[i2];
        if (n1.kind == n2.kind) {
          if (n1.kind != ANodeKind::Decision && n1.kind != ANodeKind::Chance) continue;
          if (n1.num_children != n2.num_children) { ++bad; continue; }
          for (uint32_t k = 0; k < n1.num_children; ++k) {
            std::vector<uint8_t> d = dealt;
            if (n1.kind == ANodeKind::Chance) d.push_back(g1.chances[n1.aux].cards[k]);
            todo.push_back({n1.first_child + k, n2.first_child + k, d});
          }
          continue;
        }
        if (n2.kind != ANodeKind::Showdown) { ++bad; continue; }
        for (int p = 0; p < 2; ++p) {
          const int Hp = g1.num_hands(p), Ho = g1.num_hands(1 - p);
          std::vector<float> rp(Hp, 1.0f), ro(Ho), x(Hp), y(Hp);
          for (float& v : ro) v = unit() < 0.3f ? 0.0f : unit();
          for (uint8_t c : dealt)
            for (uint16_t h : g1.hands_with_card[1 - p][c]) ro[h] = 0.0f;
          w1.walk(Walk::Evaluate, i1, p, rp.data(), ro.data(), x.data());
          s2.showdown_value(n2, p, ro.data(), y.data());
          std::vector<char> live(Hp, 1);  // the same for the player's own hands: their values are not read
          for (uint8_t c : dealt)
            for (uint16_t h : g1.hands_with_card[p][c]) live[h] = 0;
          double mag = 0;
          for (int h = 0; h < Hp; ++h)
            if (live[h]) mag = std::max(mag, std::fabs(static_cast<double>(x[h])));
          for (int h = 0; h < Hp; ++h) {
            if (!live[h]) continue;
            const double d = std::fabs(static_cast<double>(x[h]) - y[h]) / (1.0 + mag);
            worst = std::max(worst, d);
            if (d > 2e-5) ++bad;  // float32 sums in two orders, as in allin_tables_match
          }
          ++compared;
        }
      }
    }
    // pot 100: 1e-3 chips is 1e-5 of the pot
    const RootStats a0 = s1.root_stats(), b0 = s2.root_stats();
    double d0 = std::fabs(a0.exploitability - b0.exploitability);
    for (int p = 0; p < 2; ++p) d0 = std::max({d0, std::fabs(a0.ev[p] - b0.ev[p]), std::fabs(a0.mes[p] - b0.mes[p])});
    for (int t = 1; t <= 60; ++t) {
      s1.iterate(t);
      s2.iterate(t);
    }
    // OOP's value of the game is at most what OOP's best response gets and at least the pot minus what
    // IP's best response gets, for either solve.
    const RootStats a = s1.root_stats(), b = s2.root_stats();
    const double pot = a.ev[0] + a.ev[1];
    const double lo = std::max(pot - a.mes[1], pot - b.mes[1]), hi = std::min(a.mes[0], b.mes[0]);
    const bool good = shape && compared > 0 && bad == 0 && d0 <= 1e-3 && lo <= hi + 1e-3;
    ok &= good;
    std::printf("[checkdowns] %s: nodes %zu -> %zu, rows %llu -> %llu floats, %ld collapsed node/player pairs worst "
                "relative difference %.2e, roots differ by %.1e at the start, value of the game in [%.4f, %.4f] and "
                "[%.4f, %.4f] after 60 iterations: %s\n",
                sp.name, g1.nodes.size(), g2.nodes.size(), static_cast<unsigned long long>(g1.storage_floats),
                static_cast<unsigned long long>(g2.storage_floats), compared, worst, d0, pot - a.mes[1], a.mes[0],
                pot - b.mes[1], b.mes[0], good ? "ok" : "FAILED");
    if (!good) std::printf("  shape %d, bad %ld\n", shape, bad);
  }
  // Every decision down to the river showdowns has two actions or more here: nothing to collapse, and
  // nothing may change.
  {
    Spot sp{"", "KhQs7d4c", false,
            {{0, 0, 0, 0}, {0, 0, 50, 50}, {0, 0, 0, 50, 50},
             {50, 50, 50, 50}, {50, 50, 150, 150}, {50, 50, 50, 150, 150},
             {0, 50, 50, 50, 50}, {0, 50, 50, 150, 150}, {0, 50, 50, 50, 150, 150}}};
    GameConfig c1, c2;
    if (!config(sp, false, c1) || !config(sp, true, c2)) return false;
    GameTree g1, g2;
    std::string err;
    if (!g1.build(c1, err) || !g2.build(c2, err)) { std::printf("build: %s\n", err.c_str()); return false; }
    Solver s1(g1), s2(g2);
    for (int t = 1; t <= 30; ++t) {
      s1.iterate(t);
      s2.iterate(t);
    }
    const bool same = g2.checkdowns == 0 && g1.nodes.size() == g2.nodes.size() && g1.regrets == g2.regrets &&
                      g1.strat == g2.strat && !g1.regrets.empty();
    ok &= same;
    std::printf("[checkdowns] a tree without one is untouched (%zu nodes, %llu collapsed, regrets and sums after 30 "
                "iterations): %s\n",
                g1.nodes.size(), static_cast<unsigned long long>(g2.checkdowns), same ? "identical" : "DIFFER");
  }
  return ok;
}

// #567: every decision with one action reads its player's one shared row, which nothing writes. The layout
// (one row per player, the per-node count saves record, the rounding keys of the old layout) and the row's
// zeros through solving, best-response writes (set_mes), resets, symmetrisation and direct writes, in
// float32 and 16-bit storage.
static bool one_action_rows() {
  bool ok = true;
  for (int mode = 0; mode < 3; ++mode) {  // float32, 16-bit, 16-bit with compact river rows (#568)
    const bool compressed = mode > 0;
    GameConfig cfg;
    parse_cards("KhQs7d", cfg.board);
    std::string err;
    RangeWeights w;
    if (!parse_range("AA,KK,QQ,JJ,TT,99,77,44,AK,AQ,AJ,KQ,KJ,QJ,JT,T9s,98s,87s,A5s,K5s", w, err)) return false;
    for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[0][i] = w[i];
    if (!parse_range("AA,KK,QQ,JJ,TT,88,77,55,AK,AQ,KQ,KT,QJ,QT,JT,J9s,T9s,65s,A4s", w, err)) return false;
    for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[1][i] = w[i];
    cfg.pot[2] = 100;
    cfg.eff_stack = 400;
    // A checked-down turn and river after the flop raise, no donk bets after the flop bet, and a check-down
    // from the root: one-action decisions of both players on every later street (and a river bet after two
    // checked streets, so there are compact river rows to share the tree with).
    cfg.lines.add = {{0, 50, 150, 150}, {50, 150, 400}, {0, 0}, {50, 50, 50, 100, 100}, {0, 0, 0, 0, 30, 30}};
    GameTree g;
    if (!g.build(cfg, err, false)) { std::printf("build: %s\n", err.c_str()); return false; }
    g.compressed = compressed;
    g.select_rows(mode == 2);
    g.allocate_storage();
    // Layout
    uint64_t shared[2] = {UINT64_MAX, UINT64_MAX}, shared_q[2] = {UINT64_MAX, UINT64_MAX}, own = 0, all = 0,
             forced[2] = {0, 0};
    bool layout = g.round_key.size() == g.num_decisions;  // (empty in a tree where every decision has a choice)
    std::vector<uint32_t> forced_nodes, by_aux(g.num_decisions);
    for (uint32_t ni = 0; ni < g.nodes.size(); ++ni)
      if (g.nodes[ni].kind == ANodeKind::Decision) by_aux[g.nodes[ni].aux] = ni;
    for (uint32_t ni : by_aux) {  // the build's order, in which each decision's rows used to follow the last's
      const GNode& n = g.nodes[ni];
      layout &= g.round_key[n.aux] == static_cast<uint32_t>(all);
      all += g.node_size(n);
      if (!GameTree::shares_row(n)) {
        own += g.node_size(n);
        continue;
      }
      ++forced[n.player];
      forced_nodes.push_back(ni);
      if (shared[n.player] == UINT64_MAX) {
        shared[n.player] = n.storage;
        shared_q[n.player] = g.qo(n);
      }
      layout &= n.storage == shared[n.player] && g.qo(n) == shared_q[n.player];
    }
    const uint64_t shared_floats = (forced[0] ? g.num_hands(0) : 0) + (forced[1] ? g.num_hands(1) : 0);
    layout &= forced[0] > 0 && forced[1] > 0 && g.node_floats == all && g.storage_floats == own + shared_floats &&
              (compressed ? g.regrets_q.size() : g.regrets.size()) == (mode == 2 ? g.storage_q : g.storage_floats) &&
              g.compact_rows == (mode == 2) && (mode != 2 || g.storage_q < g.storage_floats);
    auto zero = [&] {
      for (int p = 0; p < 2; ++p) {
        const size_t H = g.num_hands(p);
        for (size_t i = 0; i < H; ++i) {
          if (compressed ? g.regrets_q[shared_q[p] + i] != 0 || g.strat_q[shared_q[p] + i] != 0
                         : g.regrets[shared[p] + i] != 0.0f || g.strat[shared[p] + i] != 0.0f)
            return false;
        }
      }
      if (compressed)
        for (uint32_t ni : forced_nodes)
          if (g.rscale[g.nodes[ni].aux] != 0.0f || g.sscale[g.nodes[ni].aux] != 0.0f) return false;
      return true;
    };
    Solver s(g);
    for (int t = 1; t <= 40; ++t) s.iterate(t);  // pruning is on from t > 16
    bool zeros = zero();
    // set_mes: best-response walks that store the pure best response at every decision of the player
    s.write_best_response = true;
    for (int p = 0; p < 2; ++p) {
      std::vector<float> out(g.num_hands(p));
      s.walk(Walk::BestResponse, 0, p, g.init_reach[p].data(), g.init_reach[1 - p].data(), out.data());
    }
    s.write_best_response = false;
    zeros &= zero();
    s.reset_strategy_sums();
    s.symmetrize_root_street(0);
    s.symmetrize_root_street(1);
    for (int t = 41; t <= 50; ++t) s.iterate(t);
    // A writer that goes through the accessors (set_strategy, lock_node, combo_lock_node do) changes nothing.
    {
      const GNode& n = g.nodes[forced_nodes.front()];
      std::vector<float> a(g.node_size(n)), b(g.node_size(n));
      float* R = g.regrets_rw(n, compressed ? a.data() : nullptr);
      float* S = g.strat_rw(n, compressed ? b.data() : nullptr);
      std::fill_n(R, g.node_size(n), 1e7f);
      std::fill_n(S, g.node_size(n), 0.25f);
      g.regrets_commit(n, R);
      g.strat_commit(n, S);
      g.regrets_store(n, R);
      g.strat_store(n, S);
    }
    zeros &= zero();
    bool ones = true;
    for (uint32_t ni : forced_nodes) {
      const GNode& n = g.nodes[ni];
      std::vector<float> c(g.num_hands(n.player)), a(c.size());
      s.current_strategy(ni, c.data());
      s.average_strategy(ni, a.data());
      for (size_t h = 0; h < c.size(); ++h) ones &= c[h] == 1.0f && a[h] == 1.0f;
    }
    const double e = s.root_stats().exploitability;  // after the best-response writes and the reset: a number only
    const bool good = layout && zeros && ones && std::isfinite(e);
    ok &= good;
    std::printf("[one-action rows] %s: %llu + %llu one-action decisions share 2 rows, rows %llu -> %llu floats, "
                "layout %s, shared rows %s, strategies %s, exploitability %.3f: %s\n",
                mode == 2 ? "16-bit compact" : compressed ? "16-bit" : "float32", static_cast<unsigned long long>(forced[0]),
                static_cast<unsigned long long>(forced[1]), static_cast<unsigned long long>(g.node_floats),
                static_cast<unsigned long long>(g.storage_floats), layout ? "ok" : "WRONG", zeros ? "zero" : "WRITTEN",
                ones ? "1" : "WRONG", e, good ? "ok" : "FAILED");
  }
  return ok;
}

// #780: 16-bit storage of a very small, finite row. Its reciprocal scale
// overflows a float. Check the codes themselves, including ties and zero.
static bool row_codes(GameTree& g, const GNode& n, float peak) {
  const uint16_t* keep = g.keep_of(n);
  const float values[] = {0, peak, peak / 2, -peak / 2, -peak, peak / 4};
  const int16_t regrets[] = {0, 32767, 16384, -16384, -32767, 8192};
  const uint16_t sums[] = {0, 65535, 32768, 0, 0, 16384};
  std::vector<float> row(g.node_size(n));
  for (size_t i = 0; i < 6; ++i) row[keep ? keep[i] : i] = values[i];
  g.regrets_store(n, row.data());
  row[keep ? keep[4] : 4] = std::bit_cast<float>(0xff800001u);  // negative NaN, masked as for the max
  g.strat_store(n, row.data());
  return g.rscale[n.aux] == peak / 32767.0f && g.sscale[n.aux] == peak / 65535.0f &&
         std::memcmp(g.regrets_q.data() + g.qo(n), regrets, sizeof(regrets)) == 0 &&
         std::memcmp(g.strat_q.data() + g.qo(n), sums, sizeof(sums)) == 0;
}

// With a fixed seed, shifting all weights by a power of two changes the
// scale alone, even when their reciprocal multiplier would overflow (#817).
static bool tiny_strategy_sums(GameTree& g, const GNode& n) {
  const uint16_t* keep = g.keep_of(n);
  const float pattern[] = {0.f, 1.f, .5f, .25f, .75f, 0.f};
  std::vector<float> row(g.node_size(n)), scaled(row.size());
  for (size_t i = 0; i < row.size(); ++i) row[i] = pattern[i % 6];
  for (size_t i = 0; i < 6; ++i) row[keep ? keep[i] : i] = pattern[i];
  const uint16_t* codes = g.strat_q.data() + g.qo(n);
  for (uint32_t seed = 0; seed < 8; ++seed) {
    g.round_seed = seed;
    g.strat_commit(n, row.data());
    const std::vector<uint16_t> expected(codes, codes + g.stored_size(n));
    for (float peak : {0x1p-113f, 0x1p-118f}) {
      for (size_t i = 0; i < row.size(); ++i) scaled[i] = row[i] * peak;
      g.strat_commit(n, scaled.data(), seed & 1 ? peak : -1.f);
      if (g.sscale[n.aux] != peak / 65535.f || !std::equal(expected.begin(), expected.end(), codes)) return false;
    }
  }
  return true;
}

// A river containing either card of the only combo leaves zero entries.
// Such a row expands to zeros and owns no part of the next row (#794).
static bool empty_compact_rows() {
  GameConfig cfg;
  parse_cards("Qs8d7s4c", cfg.board);
  cfg.pot[2] = 80;
  cfg.eff_stack = 200;
  cfg.lines.add = {{0, 0, 40}, {0, 0, 0, 60}, {40, 40, 100}};
  std::string err;
  for (int p : {0, 1}) {
    if (!parse_range("AhAs", cfg.range[p], err) || !parse_range("JJ,TT,KQs", cfg.range[1 - p], err)) return false;
    GameTree full, compact;
    for (auto* g : {&full, &compact}) {
      if (!g->build(cfg, err, false)) return false;
      g->compressed = true;
      g->select_rows(g == &compact);
      g->allocate_storage();
    }
    std::fill(compact.regrets_q.begin(), compact.regrets_q.end(), 11);
    std::fill(compact.strat_q.begin(), compact.strat_q.end(), 21);
    int empty = 0;
    for (const auto& n : compact.nodes) {
      if (n.kind != ANodeKind::Decision || n.player != p || GameTree::shares_row(n) || compact.row_len(n)) continue;
      if (!compact.keep_of(n)) return false;
      ++empty;
      std::vector<float> row(compact.node_size(n), 1.f), zeros(row.size());
      compact.regrets_commit(n, row.data());
      compact.strat_commit(n, row.data());
      compact.regrets_ro(n, row.data());
      if (!same_bytes(row, zeros)) return false;
      std::fill(row.begin(), row.end(), 1.f);
      compact.strat_ro(n, row.data());
      if (!same_bytes(row, zeros)) return false;
    }
    if (!empty || !std::all_of(compact.regrets_q.begin(), compact.regrets_q.end(), [](int x) { return x == 11; }) ||
        !std::all_of(compact.strat_q.begin(), compact.strat_q.end(), [](int x) { return x == 21; })) return false;
    compact.allocate_strategy_storage();
    Solver a(full), b(compact);
    for (int t = 1; t <= 20; ++t) {
      a.iterate(t);
      b.iterate(t);
    }
    if (!same_bytes(full.rscale, compact.rscale) || !same_bytes(full.sscale, compact.sscale)) return false;
    full.decompress();
    compact.decompress();
    if (!same_bytes(full.regrets, compact.regrets) || !same_bytes(full.strat, compact.strat)) return false;
  }
  std::puts("[compact rows] a fully blocked range leaves adjacent rows intact and solves like full rows");
  return true;
}

// #568: compact 16-bit rows on every CPU build. Each compact river row stored and read back gives the floats a
// twin tree with full rows gives (random values, zeros at the dropped hands as a solve leaves them, every
// keep pattern of the tree's river cards), regrets and strategy sums (stochastically rounded, same seed).
static bool compact_rows_roundtrip() {
  GameConfig cfg;
  parse_cards("Qs8s7d", cfg.board);
  std::string err;
  RangeWeights w;
  if (!parse_range("22+,A2s+,K9s+,QTs+,JTs,ATo+,KJo+,76s,65s", w, err)) return false;
  for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[0][i] = w[i];
  if (!parse_range("22+,A2s+,K9s+,Q9s+,J9s+,T9s,98s,ATo+,KTo+", w, err)) return false;
  for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[1][i] = w[i];
  cfg.pot[2] = 60;
  cfg.eff_stack = 300;
  cfg.lines.add = {{0, 20, 20, 60, 60, 300}, {20, 60, 60, 300}, {0, 0, 30, 30, 90, 300}};
  GameTree gc, gf;
  for (GameTree* g : {&gc, &gf}) {
    if (!g->build(cfg, err, false)) { std::printf("build: %s\n", err.c_str()); return false; }
    g->compressed = true;
    g->select_rows(g == &gc);
    g->allocate_storage();
  }
  uint64_t rng = 0x243f6a8885a308d3ull;
  auto unit = [&] {
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    return static_cast<float>(rng >> 40) / static_cast<float>(1 << 24);
  };
  // Stored last node first, read back after all are stored: a store that ran past its node's rows would show
  // in the node after it.
  std::vector<uint32_t> compact;
  for (uint32_t ni = 0; ni < gc.nodes.size(); ++ni)
    if (gc.nodes[ni].kind == ANodeKind::Decision && gc.nodes[ni].pad) compact.push_back(ni);
  std::sort(compact.begin(), compact.end(), [&](uint32_t x, uint32_t y) { return gc.qo(gc.nodes[x]) > gc.qo(gc.nodes[y]); });
  for (uint32_t ni : compact) {
    const GNode& n = gc.nodes[ni];
    const size_t H = gc.num_hands(n.player), len = gc.node_size(n);
    std::vector<float> r(len), st(len);
    const uint16_t* keep = gc.keep_of(n);
    std::vector<char> kept(H, 0);
    for (size_t j = 0; j < gc.row_len(n); ++j) kept[keep[j]] = 1;
    for (size_t i = 0; i < len; ++i) {
      const bool k = kept[i % H];
      r[i] = k ? (unit() - 0.5f) * 1000.0f : 0.0f;
      st[i] = k ? unit() * 50.0f : 0.0f;
    }
    gc.round_seed = gf.round_seed = static_cast<uint32_t>(ni) * 0x9E3779B1u;
    gc.regrets_store(n, r.data());
    gf.regrets_store(gf.nodes[ni], r.data());
    gc.strat_store(n, st.data());
    gf.strat_store(gf.nodes[ni], st.data());
  }
  long rows = 0, bad = 0;
  auto same = [](const float* x, const float* y, size_t len) {
    for (size_t i = 0; i < len; ++i)
      if (std::bit_cast<uint32_t>(x[i]) != std::bit_cast<uint32_t>(y[i])) return false;
    return true;
  };
  for (uint32_t ni : compact) {
    const GNode& n = gc.nodes[ni];
    const size_t len = gc.node_size(n);
    std::vector<float> a(len), b(len);
    bad += !same(gc.regrets_ro(n, a.data()), gf.regrets_ro(gf.nodes[ni], b.data()), len);
    bad += !same(gc.strat_ro(n, a.data()), gf.strat_ro(gf.nodes[ni], b.data()), len);
    ++rows;
  }
  bool tiny = false;
  for (uint32_t ni : compact) {
    const GNode& n = gc.nodes[ni];
    if (GameTree::shares_row(n) || gc.row_len(n) < 6) continue;
    tiny = tiny_strategy_sums(gc, n) && tiny_strategy_sums(gf, gf.nodes[ni]);
    for (float peak : {1.0f, 0x1p-118f})
      tiny &= row_codes(gc, n, peak) && row_codes(gf, gf.nodes[ni], peak);
    break;
  }
  std::printf("[tiny rows] signed and unsigned codes in full and compact rows: %s\n", tiny ? "ok" : "FAILED");
  const bool ok = gc.compact_rows && !gf.compact_rows && gc.storage_q < gf.storage_q && rows > 100 && bad == 0 && tiny;
  std::printf("[compact rows] %ld compact river nodes, 16-bit rows %llu -> %llu values, stored and read back like full "
              "rows: %ld differ: %s\n",
              rows, static_cast<unsigned long long>(gf.storage_q), static_cast<unsigned long long>(gc.storage_q), bad,
              ok ? "ok" : "FAILED");
  return ok;
}

// Check the lane mapping independently of which batches the tree walk happens to produce (#730).
// Distinct binary fractions keep this exact even on builds that contract multiplies differently.
static bool showdown_job_order(const GameTree& g) {
  if (g.showdowns.empty()) return false;
  for (int p = 0; p < 2; ++p) {
    const int hp = g.num_hands(p), ho = g.num_hands(1 - p);
    constexpr int jobs_max = 16;
    std::vector<float> reach(jobs_max * ho), fold(jobs_max * ho), out(jobs_max * hp), mass(jobs_max * hp);
    std::vector<float> value(hp), compat(hp);
    for (int i = 0; i < jobs_max * ho; ++i) {
      reach[i] = (i * 7 % 31) / 64.f;
      fold[i] = (i * 3 % 23) / 64.f;
    }
    // Each half of a pair must still contribute when the other reach is empty.
    std::fill_n(reach.data() + 3 * ho, ho, 0.f);
    std::fill_n(fold.data() + 5 * ho, ho, 0.f);
    SdJob jobs[jobs_max];
    auto check = [&](const ShowdownBoard& sb, int n, int mask) {
      std::fill(out.begin(), out.end(), -999.f);
      std::fill(mass.begin(), mass.end(), -999.f);
      showdown_batch(sb, p, n, jobs, ho);
      for (int t = 0; t < n; ++t) {
        const SdJob& j = jobs[t];
        const SdFold f{j.xf, j.pay};
        std::fill(value.begin(), value.end(), 0.f);
        std::fill(compat.begin(), compat.end(), 0.f);
        showdown_board_scalar(sb, j.W, j.L, j.T, p, j.ro, value.data(), j.compat ? compat.data() : nullptr,
                              j.xf ? &f : nullptr);
        const bool value_ok = std::memcmp(value.data(), j.out, hp * sizeof(float)) == 0;
        const bool mass_ok = !j.compat || std::memcmp(compat.data(), j.compat, hp * sizeof(float)) == 0;
        if (!value_ok || !mass_ok) {
          std::printf("[river batch] player %d, %d jobs, fold mask %d, job %d: %s DIFFER\n",
                      p, n, mask, t, value_ok ? "mass" : "value");
          return false;
        }
      }
      return true;
    };
    for (int n = 1; n <= jobs_max; ++n) {
      // Exhaust all fold orders through eight jobs. Repeat the mask's low byte for wider
      // batches, exercising folds in the second half and splits across multiple sweeps.
      const int orders = 1 << std::min(8, n);
      // Repeat each order requesting compatible mass even on jobs paired with a fold.
      for (int pattern = 0; pattern < 2 * orders; ++pattern) {
        const bool all_masses = pattern >= orders;
        const int bits = pattern % orders;
        const int mask = (bits | (bits << 8)) & ((1 << n) - 1);
        for (int t = 0; t < n; ++t) {
          const bool fused = (mask >> t) & 1;
          const bool want_mass = all_masses || (!fused && t != n / 2) || (bits == 255 && t == 0);
          jobs[t] = {reach.data() + t * ho, 24.f + t, -12.f - t, 2.f, out.data() + t * hp,
                     want_mass ? mass.data() + t * hp : nullptr,
                     fused ? fold.data() + t * ho : nullptr, 7.f + t};
        }
        if (!check(g.showdowns.front(), n, mask)) return false;
      }
    }

    // Exercise every river with reaches whose sums depend on addition order
    // (#782). Unit coefficients for both rank terms keep the comparison exact
    // even when scalar and vector code contract different products.
    for (int i = 0; i < jobs_max * ho; ++i) {
      reach[i] = (i * 7 % 31) / 37.f;
      fold[i] = (i * 3 % 23) / 29.f;
    }
    for (int n : {3, 4, 5, 7, 9, 11, 12, 16}) {
      const int folds = n < 12 ? n / 2 : 0;
      for (int t = 0; t < n; ++t) {
        jobs[t] = {reach.data() + t * ho, 2.f, 0.f, 1.f, out.data() + t * hp,
                   t < folds ? nullptr : mass.data() + t * hp,
                   t < folds ? fold.data() + t * ho : nullptr, 7.f + t};
      }
      for (const ShowdownBoard& sb : g.showdowns)
        if (!check(sb, n, (1 << folds) - 1)) return false;
    }
  }
  std::printf("[river batch] 1-16 jobs match scalar for both players, every fold order through 8 jobs\n");
  std::printf("[river batch] rank and card sums match scalar on all %zu boards\n", g.showdowns.size());
  return true;
}

// Several lines check down on the same cards. One has live betting on
// the river. Compare the whole solve with and without grouping (#790).
static bool checkdown_batches_match() {
  GameConfig cfg;
  parse_cards("Qs8d7s", cfg.board);
  std::string err;
  if (!parse_range("AA:0.75,KQs,AKs,8h8c", cfg.range[0], err) ||
      !parse_range("JJ,ATs:0.4,9h9c,AdKs", cfg.range[1], err)) return false;
  cfg.pot[2] = 60;
  cfg.eff_stack = 240;
  cfg.lines.add = {{0, 0, 0, 0, 50}, {0, 20, 20, 60, 60}, {20, 20, 20, 60, 60},
                   {0, 40, 40, 120, 120}, {40, 40, 120, 120}};
  for (int mode = 0; mode < 3; ++mode) {
    cfg.iso_flop = mode != 1;
    // Cross the 16-lane batch boundary in the compact case.
    if (mode == 2)
      for (int size = 60; size <= 160; size += 10) cfg.lines.add.push_back({size, size});
    GameTree a, b;
    for (auto* g : {&a, &b}) {
      if (!g->build(cfg, err, false)) return false;
      g->compressed = mode > 0;
      g->select_rows(mode == 2);
      g->allocate_storage();
    }
    Solver plain(a), batch(b);
    plain.river_batch = batch.river_batch = false;
    plain.batch_river_lines = false;
    batch.batch_river_lines = true;
    plain.parallel = false;
    batch.parallel = mode != 1;
    uint32_t edited = 0, deal = 0;
    {
      ArenaScope sc;
      const auto rows = batch.prepare_deals(0, false);
      int grouped = 0, ordinary = 0;
      for (const auto& n : b.nodes) {
        if (n.kind != ANodeKind::Chance || n.board_len != 4) continue;
        if (rows.empty() || !rows[n.aux]) ++ordinary;
        else {
          ++grouped;
          deal = n.aux;
          edited = n.first_child + n.num_children - 1;
        }
      }
      if (grouped < 3 || !ordinary || b.nodes[edited].num_children != 1) return false;
    }
    for (int t = 1; t <= 21; ++t) {
      if (t == 5) {
        PayoffModel pm;
        pm.rake_frac = 0.052;
        pm.rake_cap = 7;
        a.set_payoff(pm);
        b.set_payoff(pm);
      }
      // An edit on the last card must still affect the best response report.
      if (t == 10) {
        for (auto* g : {&a, &b}) {
          g->nodes[edited].flags |= GF_INCENTIVES;
          g->incentives[edited] = {17.f};
        }
        ArenaScope sc;
        const auto rows = batch.prepare_deals(1, true);
        if (!rows.empty() && rows[deal]) return false;
      }
      plain.iterate(t, t % 2);
      batch.iterate(t, t % 2);
      if (!same_bytes(a.regrets, b.regrets) || !same_bytes(a.strat, b.strat) ||
          !same_bytes(a.regrets_q, b.regrets_q) || !same_bytes(a.strat_q, b.strat_q) ||
          !same_bytes(a.rscale, b.rscale) || !same_bytes(a.sscale, b.sscale)) {
        std::printf("[checkdowns] updates differ at step %d, storage mode %d\n", t, mode);
        return false;
      }
      if (t == 1 || t == 5 || t == 10 || t == 21) {
        const auto x = plain.root_stats(), y = batch.root_stats();
        for (int p = 0; p < 2; ++p)
          if (x.ev[p] != y.ev[p] || x.mes[p] != y.mes[p]) return false;
      }
    }
  }
  std::puts("[checkdowns] grouped and ordinary river deals agree on all three layouts");
  return true;
}

// EV queries need each hand's value, including hands the player never reaches.
// Try both the initial reaches and custom ones at the root and its last child.
static bool same_query_values(const GameTree& g, Solver& plain, Solver& batch) {
  for (int p : {0, 1}) {
    const int H = g.num_hands(p);
    std::vector<float> own(H);
    auto opp = g.init_reach[1 - p];
    for (size_t i = 0; i < opp.size(); i += 3) opp[i] = 0.f;
    std::vector<float> expected(H), actual(H);
    for (uint32_t ni : {0u, g.nodes[0].first_child + g.nodes[0].num_children - 1u}) {
      auto compare = [&](const auto& rp, const auto& ro) {
        plain.walk(Walk::Evaluate, ni, p, rp.data(), ro.data(), expected.data());
        // Check each captured action against a new walk with the acting
        // player's reach multiplied by the probability of that action.
        std::vector<std::vector<float>> actions{{-42.f}};
        batch.walk(Walk::Evaluate, ni, p, rp.data(), ro.data(), actual.data(), &actions);
        if (!same_bytes(expected, actual)) return false;
        const GNode& n = g.nodes[ni];
        if (n.kind != ANodeKind::Decision) return actions.empty();
        if (n.num_children == 1 && actions.empty()) return true;
        if (actions.size() != n.num_children) return false;
        const int actor = n.player;
        const int Ha = g.num_hands(actor);
        std::vector<float> strategy(n.num_children * Ha);
        plain.average_strategy(ni, strategy.data());
        for (size_t a = 0; a < actions.size(); ++a) {
          const uint32_t child = n.first_child + static_cast<uint32_t>(a);
          const auto kind = g.nodes[child].kind;
          std::vector<float> reach = actor == p ? rp : ro;
          for (int h = 0; h < Ha; ++h) reach[h] *= strategy[a * Ha + h];
          const bool skip = actor != p && std::all_of(reach.begin(), reach.end(), [](float x) { return x == 0; });
          if (kind == ANodeKind::Fold || kind == ANodeKind::Showdown || skip) {
            if (!actions[a].empty()) return false;
          } else {
            plain.walk(Walk::Evaluate, child, p, (actor == p ? reach : rp).data(),
                       (actor == p ? ro : reach).data(), expected.data());
            if (!same_bytes(expected, actions[a])) {
              std::printf("action value mismatch at %u / %zu for %d\n", ni, a, p);
              return false;
            }
          }
        }
        return true;
      };
      if (!compare(g.init_reach[p], g.init_reach[1 - p]) || !compare(own, opp)) return false;
    }
  }
  return true;
}

// One turn deal leads to three different river lines. Its prepared
// value and all the updated rows must match walking that deal directly.
static bool betting_batches_match() {
  GameConfig cfg;
  parse_cards("Qs8d7s", cfg.board);
  cfg.pot[2] = 60;
  cfg.eff_stack = 200;
  cfg.lines.add = {{0, 0, 0, 0, 50}, {0, 0, 20, 20, 60}, {0, 0, 0, 40, 40, 40, 90}};
  std::string err;
  if (!parse_range("JJ,TT,ATs,KTs:0.7", cfg.range[1], err)) return false;
  for (int mode = 0; mode < 4; ++mode) {
    // A single combo gives zero opponent reach on some turns and rivers.
    if (!parse_range(mode == 2 ? "AhAc" : "AA:0.75,QQ,KQs,AKs,99", cfg.range[0], err)) return false;
    // Include one checkdown with the bets, then enough for a separate group.
    if (mode >= 2) cfg.lines.add.back() = {0, 0, 0, 40, 40};
    if (mode == 3) {
      cfg.lines.add.push_back({0, 0, 50, 50});
      cfg.lines.add.push_back({0, 0, 80, 80});
      cfg.lines.add.push_back({0, 0, 0, 30, 30, 80});
      cfg.lines.add.push_back({0, 0, 0, 90, 90, 150});
      if (!parse_range("22+,A2s+,K5s+,Q8s+,J8s+,T8s+,98s,87s,76s,65s,A8o+,KTo+,QTo+,JTo", cfg.range[0], err) ||
          !parse_range("22+,A2s+,K4s+,Q7s+,J8s+,T8s+,98s,87s,76s,54s,A9o+,KTo+,QTo+,JTo", cfg.range[1], err))
        return false;
    }
    cfg.iso_flop = mode != 1;
    GameTree a, b;
    for (auto* g : {&a, &b}) {
      if (!g->build(cfg, err, false)) return false;
      g->compressed = mode != 0;
      g->select_rows(mode == 2);
      g->allocate_storage();
    }
    Solver plain(a), batch(b);
    plain.river_batch = batch.river_batch = false;
    plain.batch_river_lines = false;
    plain.parallel = false;
    batch.batch_river_lines = true;
    plain.prune_period = batch.prune_period = 3;
    auto same = [&] {
      return same_bytes(a.regrets, b.regrets) && same_bytes(a.strat, b.strat) &&
             same_bytes(a.regrets_q, b.regrets_q) && same_bytes(a.strat_q, b.strat_q) &&
             same_bytes(a.rscale, b.rscale) && same_bytes(a.sscale, b.sscale);
    };
    uint32_t ni = 0;
    while (a.nodes[ni].kind == ANodeKind::Decision && a.nodes[ni].num_children == 1)
      ni = a.nodes[ni].first_child;
    const auto& deal = a.nodes[ni];
    if (deal.kind != ANodeKind::Chance || deal.board_len != 3) return false;
    {
      ArenaScope sc;
      std::vector<float> out(a.num_hands(1));
      plain.walk(Walk::CFR, ni, 1, a.init_reach[1].data(), a.init_reach[0].data(), out.data());
      const auto rows = batch.prepare_deals(1, false, b.init_reach[1].data());
      if (rows.empty() || !rows[deal.aux] || !same() ||
          std::memcmp(out.data(), rows[deal.aux], out.size() * sizeof(float))) return false;
      // Even when the turn or river blocks the only OOP hand, IP
      // must still accumulate strategy at river decisions with a choice.
      if (mode == 2) {
        const uint64_t blocked = combo_mask(b.hands[0][0]);
        bool found = false;
        std::vector<float> scratch;
        for (const auto& n : b.nodes) {
          if (n.kind != ANodeKind::Decision || n.player != 1 || n.board_len != 5 || n.num_children == 1 ||
              !(b.dec_board[n.aux] & blocked)) continue;
          scratch.resize(b.node_size(n));
          const float* sum = b.strat_ro(n, scratch.data());
          if (!std::any_of(sum, sum + scratch.size(), [](float x) { return x > 0; })) return false;
          found = true;
        }
        if (!found) return false;
      }
    }
    for (int t = 1; t <= (mode == 3 ? 3 : 12); ++t) {
      plain.iterate(t, t % 2);
      batch.iterate(t, t % 2);
      if (!same()) {
        std::printf("[river lines] updates differ at step %d, storage mode %d\n", t, mode);
        return false;
      }
    }
    // A report prepares two different rows without updating either player.
    // Check both independent and paired reports, hand by hand.
    ArenaScope report;
    std::vector<const float*> paired[2];
    paired[0] = batch.prepare_deals(0, true, b.init_reach[0].data(), &paired[1]);
    for (int p = 0; p < 2; ++p) {
      ArenaScope sc;
      const int H = a.num_hands(p);
      const float* rp = a.init_reach[p].data();
      const float* ro = a.init_reach[1 - p].data();
      std::vector<float> out(2 * H);
      plain.walk(Walk::Evaluate, ni, p, rp, ro, out.data());
      plain.walk(Walk::BestResponse, ni, p, rp, ro, out.data() + H);
      const auto rows = batch.prepare_deals(p, true, b.init_reach[p].data());
      if (rows.empty() || !rows[deal.aux] || !same() ||
          !std::memcmp(out.data(), out.data() + H, H * sizeof(float)) ||
          std::memcmp(rows[deal.aux], out.data(), out.size() * sizeof(float)) ||
          paired[p].empty() || !paired[p][deal.aux] ||
          std::memcmp(paired[p][deal.aux], out.data(), out.size() * sizeof(float))) {
        std::printf("[river reports] different values for player %d, storage mode %d\n", p, mode);
        return false;
      }
    }
    const auto x = plain.root_stats(), y = batch.root_stats();
    if (!same_query_values(a, plain, batch) || !same()) return false;
    for (int p = 0; p < 2; ++p)
      if (x.ev[p] != y.ev[p] || x.mes[p] != y.mes[p]) return false;
  }
  std::puts("[river reports] EV and best response match separate walks for both players");
  std::puts("[river lines] grouped and ordinary betting lines agree on all three layouts");
  std::puts("[river lines] betting and checkdown groups match separate walks");
  return true;
}

// #186: the two-phase river walk (river_cfr) must reproduce walk_t exactly: same regrets and
// strategy sums, bit for bit, after many iterations with pruning, fold pairing, the opponent's fused
// fold and all-in tables in play. Forced on here so scalar builds test the walk logic too.
static bool river_batch_matches() {
  GameConfig cfg;
  parse_cards("KhQs7d4c", cfg.board);
  std::string err;
  RangeWeights w;
  if (!parse_range("AA,KK,QQ,JJ,TT,99,77,44,AK,AQ,AJ,KQ,KJ,QJ,JT,T9s,98s,87s,A5s,K5s", w, err)) return false;
  for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[0][i] = w[i];
  if (!parse_range("AA,KK,QQ,JJ,TT,88,77,55,AK,AQ,KQ,KT,QJ,QT,JT,J9s,T9s,65s,A4s", w, err)) return false;
  for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[1][i] = w[i];
  cfg.pot[2] = 100;
  cfg.eff_stack = 400;
  cfg.lines.add = {{0, 50, 50, 150, 150}, {0, 0, 50, 150, 400}, {50, 150, 150, 400}, {0, 0, 0, 100, 100}, {0, 100, 400}};
  GameTree g1, g2;
  if (!g1.build(cfg, err) || !g2.build(cfg, err)) { std::printf("build: %s\n", err.c_str()); return false; }
  if (!showdown_job_order(g1)) return false;
  Solver s1(g1), s2(g2);
  s1.river_batch = false;
  s2.river_batch = true;
  for (int t = 1; t <= 60; ++t) {
    s1.iterate(t);
    s2.iterate(t);
  }
  auto same_state = [&] { return same_bytes(g1.regrets, g2.regrets) && same_bytes(g1.strat, g2.strat); };
  if (!same_query_values(g1, s1, s2)) return false;
  const bool same = same_state();
  std::printf("[river batch] two-phase river walk vs walk_t after 60 iterations: %s (%zu floats)\n",
              same ? "identical" : "DIFFER", g1.regrets.size());
  // The exploitability check's river walk (river_evbr) against walk_evbr, on the same strategies.
  const RootStats a = s1.root_stats(), b = s2.root_stats();
  auto identical = [](const RootStats& x, const RootStats& y) {
    return x.ev[0] == y.ev[0] && x.ev[1] == y.ev[1] && x.mes[0] == y.mes[0] && x.mes[1] == y.mes[1] &&
           x.exploitability == y.exploitability;
  };
  const bool same_stats = identical(a, b) && a.exploitability > 0;
  std::printf("[river batch] exploitability check river walk vs walk_evbr: %s (%.9g vs %.9g)\n",
              same_stats ? "identical" : "DIFFER", a.exploitability, b.exploitability);
  for (GameTree* tree : {&g1, &g2}) {
    for (const auto& n : tree->nodes) {
      if (n.kind != ANodeKind::Decision || n.board_len != 4 || n.num_children < 2) continue;
      const int hands = tree->num_hands(n.player);
      float* sums = tree->strat.data() + n.storage;
      std::fill_n(sums, (n.num_children - 1) * hands, 0.f);
      std::fill_n(sums + (n.num_children - 1) * hands, hands, 1.f);
    }
  }
  const auto pure = s1.root_stats();
  const bool same_deviations = identical(pure, s2.root_stats()) && pure.exploitability != a.exploitability;
  std::printf("[river batch] best responses through zero-probability turn actions: %s\n",
              same_deviations ? "identical" : "DIFFER");
  // Force pure river strategies. The opponent walk must preserve each distinct reach
  // until showdown, even when a zero-reach raise precedes the paired call and fold.
  for (GameTree* tree : {&g1, &g2}) {
    for (const auto& n : tree->nodes) {
      if (n.kind != ANodeKind::Decision || n.board_len != 5 || n.num_children < 2) continue;
      const int hands = tree->num_hands(n.player);
      float* regrets = tree->regrets.data() + n.storage;
      std::fill_n(regrets, tree->node_size(n), 0.f);
      std::fill_n(regrets + (n.num_children - 1) * hands, hands, 1.f);
    }
  }
  s1.pruning = s2.pruning = false;  // still walk through the traverser's zero-probability bets
  s1.iterate(61);
  s2.iterate(61);
  if (!same_query_values(g1, s1, s2)) return false;
  const bool same_pure = same_state();
  std::printf("[river batch] zero-reach river actions vs walk_t: %s\n", same_pure ? "identical" : "DIFFER");
  return same && same_stats && same_deviations && same_pure && !g1.regrets.empty();
}

// Unequal, fractional ranges leave partial vectors on both sides. Match the
// ordinary walk at every step across the square-root opening, including the
// four-way river bet/check and the two-way call/fold below it.
static bool river_reach_rows() {
  GameConfig cfg;
  parse_cards("KhQs7d", cfg.board);
  std::string err;
  if (!parse_range("AA:0.75,KQs,AdJd,AhJs", cfg.range[0], err) ||
      !parse_range("JJ,AcTc:0.4,8h8s,AdKs,9c9s,8s6s", cfg.range[1], err)) return false;
  cfg.pot[2] = 100;
  cfg.eff_stack = 240;
  cfg.lines.add = {{0, 0, 0, 0, 40, 120, 240}, {0, 0, 0, 0, 80, 240}, {0, 0, 0, 0, 240},
                   {0, 0, 0, 0, 0, 50, 240}, {0, 0, 0, 0, 0, 240}};
  for (int mode = 0; mode < 3; ++mode) {
    GameTree a, b;
    Solver plain(a), batch(b);
    for (auto* g : {&a, &b}) {
      if (!g->build(cfg, err, false)) return false;
      g->compressed = mode > 0;
      g->select_rows(mode == 2);
      g->allocate_storage();
    }
    plain.river_batch = false;
    plain.batch_river_lines = false;
    batch.river_batch = true;
    for (auto* s : {&plain, &batch}) {
      s->flop_ip_first = true;
      s->set_flop_opening(FlopOpening::SquareRoot);
    }
    for (int t = 1; t <= 12; ++t) {
      // Exercise the regret-only update with populated sums, then resume averaging.
      plain.sums_above_river = batch.sums_above_river = t == 10 || t == 11;
      plain.iterate(t);
      batch.iterate(t);
      if (!same_bytes(a.regrets, b.regrets) || !same_bytes(a.strat, b.strat) ||
          !same_bytes(a.regrets_q, b.regrets_q) || !same_bytes(a.strat_q, b.strat_q) ||
          !same_bytes(a.rscale, b.rscale) || !same_bytes(a.sscale, b.sscale)) {
        std::printf("[river batch] reaches or updates differ at step %d, storage mode %d\n", t, mode);
        return false;
      }
      a.iterations = b.iterations = t;
      plain.update_flop_opening();
      batch.update_flop_opening();
    }
    if (!same_query_values(a, plain, batch)) return false;
  }
  std::puts("[river batch] individual EVs match walk_t for both players on all three layouts");
  std::puts("[child values] action EVs equal separate walks for both players on all three layouts");
  std::printf("[river batch] reaches and updates match walk_t with active, skipped and resumed sums on all three layouts\n");
  return true;
}

// set_info_freq auto across the average's restart (set_avg_delay). Replays the reports of a real
// 115K-node flop solve (the viewer's fast-preview sketch, target 0.165 chips, delay 32): the restart
// at iteration 33 lifts exploitability from 2.2 to 4.9, just under the previous report's 5.25. A
// trend fitted across that reads as no progress and waited the longest gap (to 49, at 0.82 chips);
// starting afresh reported at 41 (1.23 chips), which is when the preview's first threshold is met.
// Since #603 the first report, far above the target before the restart, goes straight to 41; the trend
// starts afresh there (the next at 51).
static bool auto_report_schedule() {
  AutoReportSchedule s;
  const double target = 0.165;
  const long long reset = 33;
  // far above the target before the restart (#603): the next report comes 8 iterations after it, then a
  // fresh trend; near the target the schedule is as before
  long long a = s.next(10, 29.38, target, reset), b = s.next(a, 4.88, target, reset);
  AutoReportSchedule near;
  long long n = near.next(10, 1.0, target, reset);
  AutoReportSchedule old;   // no restart passed: the trend runs across it
  long long od = old.next(old.next(old.next(old.next(10, 29.38, target, 0), 11.74, target, 0), 5.25, target, 0), 4.88, target, 0);
  // Without set_avg_delay the restart test never fires; a restart before the first report neither.
  AutoReportSchedule n1, n2;
  long long e1 = n1.next(n1.next(40, 2.0, target, 0), 1.0, target, 0);
  long long e2 = n2.next(n2.next(40, 2.0, target, 33), 1.0, target, 33);
  AutoReportSchedule sampled;
  sampled.next(168, 1.958466, 1.5, 33, 169);
  const auto recheck = sampled.next(196, 1.517621, 1.5, 33, 197);
  const auto after_miss = sampled.next(197, 1.516, 1.5, 33, 199);
  AutoReportSchedule skipped;
  const auto next_weighted = skipped.next(65, 1.51, 1.5, 33, 69);
  // #634, J94 SRP on CPU and GPU: 1.887 at 171, 1.502 at 196 (rechecked at 199), 1.536 there; the next
  // report follows the earlier trend (205) rather than t/4 (248), and far above the target t/4 still holds
  AutoReportSchedule rose;
  rose.next(171, 1.887, 1.5, 33, 172);
  const auto rose_check = rose.next(196, 1.502, 1.5, 33, 199);
  const auto after_rise = rose.next(rose_check, 1.536, 1.5, 33, 201);
  AutoReportSchedule far;
  far.next(60, 40.0, 1.5, 33);
  const auto far_rise = far.next(far.next(80, 20.0, 1.5, 33), 21.0, 1.5, 33);  // 120 + t/4
  bool ok = a == 41 && b == 51 && n == 15 && od == 49 && e1 == e2 &&
            recheck == 197 && after_miss > 199 && next_weighted == 69 && rose_check == 199 &&
            after_rise > 199 && after_rise <= 206 && far_rise == 150;
  std::printf("[auto reports] after the average restarts: reports at 10, %lld, %lld (old schedule %lld), near the target %lld: %s\n",
              a, b, od, n, ok ? "ok" : "WRONG");
  return ok;
}

static bool report_after_slow_interval() {
  const double target = 1.5;
  AutoReportSchedule srp;
  srp.next(114, 3.85660049, target, 33);
  const auto follow_up = srp.next(164, 2.69101149, target, 33);
  const auto crossing = srp.next(follow_up, 2.00486589, target, 33);

  AutoReportSchedule turn;
  turn.next(114, 5.03810430, target, 33);
  const auto steady = turn.next(171, 2.50236574, target, 33);
  const bool ok = follow_up == 191 && crossing == 207 && steady == 233;
  std::printf("[auto reports] slow SRP interval: %lld then %lld, steady turn: %lld: %s\n",
              follow_up, crossing, steady, ok ? "ok" : "WRONG");
  return ok;
}

// ZeroAlloc: a tree-sized array is zero, keeps its contents through growth, and on macOS spans whole pages it
// can say the size of (the Apple hybrid binds the tree's rows to the GPU without a copy only then)
static bool zero_alloc_large_arrays() {
  bool ok = true;
  auto check = [&](bool cond, const char* what) {
    if (!cond) {
      std::printf("[zero alloc] %s FAILED\n", what);
      ok = false;
    }
  };
  const size_t n = (size_t(32) << 20) / sizeof(float) + 1000;  // past the 32 MiB a block is mapped from
  ZVec<float> big(n);
  check(big[0] == 0 && big[n / 2] == 0 && big[n - 1] == 0, "zero");
  big[0] = 1, big[n - 1] = 2;
#ifdef __APPLE__
  const size_t page = getpagesize();
  check(uintptr_t(big.data()) % page == 0, "page-aligned");
  check(ZeroAlloc<float>::block_bytes(big.data(), big.capacity()) >= n * sizeof(float), "block bytes");
  ZVec<float> small(1000);
  check(ZeroAlloc<float>::block_bytes(small.data(), small.capacity()) == malloc_size(small.data()), "small block");
#endif
  big.push_back(3);  // grows into a new block
  check(big[0] == 1 && big[n - 1] == 2 && big[n] == 3 && big[n / 2] == 0, "growth");
  ZVec<float>().swap(big);
  check(big.empty(), "freed");
  if (ok) std::puts("[zero alloc] OK");
  return ok;
}

// fp16_sums_fit reads only the pages that may hold data (state_transfer.hpp): the same answers, and a fresh array's
// untouched pages stay untouched (on macOS a read would make them resident).
static bool fp16_fit_untouched_pages() {
  bool ok = true;
  auto check = [&](bool cond, const char* what) {
    if (!cond) {
      std::printf("[fp16 fit] %s FAILED\n", what);
      ok = false;
    }
  };
  const size_t n = (size_t(64) << 20) / sizeof(float);  // mapped from the system (ZeroAlloc's large blocks)
  ZVec<float> sums(n);
  check(fp16_sums_fit(sums.data(), n), "zeros fit");
#ifdef __APPLE__
  auto pages = [&] {
    size_t page = 0;
    return pages_with_data(sums.data(), n * sizeof(float), page);
  };
  const auto fresh = pages();
  check(!fresh.empty() && std::count(fresh.begin(), fresh.end(), char(1)) == 0,
        "the check leaves a fresh array untouched");
#endif
  sums[n / 2] = 2000.f;
#ifdef __APPLE__
  // Under Rosetta one write can make four 4 KiB pages resident at once.
  // Compare the actual flags on either side of the scan.
  const auto written = pages();
  check(!written.empty() && written[written.size() / 2], "the middle page holds data");
#endif
  check(!fp16_sums_fit(sums.data(), n), "a sum past fp16's range found");
#ifdef __APPLE__
  check(pages() == written, "the check leaves other pages untouched");
#endif
  sums[n / 2] = 1024.f;
  sums[3] = 5.f;
  check(fp16_sums_fit(sums.data(), n), "sums in range fit");
  sums[n - 1] = -1.f;
  check(!fp16_sums_fit(sums.data(), n), "a negative sum found in the last page");
  sums[n - 1] = 0.f;
  sums[n / 3] = std::numeric_limits<float>::quiet_NaN();
  check(!fp16_sums_fit(sums.data(), n), "a NaN found");
  if (ok) std::puts("[fp16 fit] OK");
  return ok;
}

static bool smart_river_spr() {
  ActionTreeParams params;
  params.dead = 100;
  params.eff_stack = 700;
  LineSet lines;
  for (int bet : {25, 75, 150, 300, 700}) lines.add.push_back({0, 0, 0, 0, bet});
  for (int bet : {350, 475, 600, 700}) lines.add.push_back({0, 0, 300, 300, bet});
  std::string err;
  auto root = build_action_tree(params, lines, err);
  if (!root || !simplify_rivers(*root, params.eff_stack, RiverSizing::Smart)) return false;
  std::vector<ActionNode*> nodes;
  index_action_tree(root.get(), nodes);
  auto bets = [&](const std::vector<int32_t>& line) {
    std::vector<int> out;
    for (auto n : nodes)
      if (n->kind == ANodeKind::Decision && n->line == line)
        for (auto a : n->actions)
          if (a.kind == ActKind::Bet) out.push_back(a.total);
    return out;
  };
  if (bets({0, 0, 0, 0}) != std::vector<int>({700, 150, 25}) ||
      bets({0, 0, 300, 300}) != std::vector<int>({700}) || bets({0, 0}) != std::vector<int>({300})) return false;
  lines.add.push_back({0, 0, 0, 0, 75, 300, 700});
  root = build_action_tree(params, lines, err);
  if (!root || !simplify_rivers(*root, params.eff_stack, RiverSizing::Single)) return false;
  index_action_tree(root.get(), nodes);
  return bets({0, 0, 0, 0}) == std::vector<int>({75}) && bets({0, 0, 0, 0, 75}) == std::vector<int>({300}) &&
         bets({0, 0, 0, 0, 75, 300}).empty() && bets({0, 0}) == std::vector<int>({300});
}

// The wide range spans multiple blocks of runouts. Count wins and ties
// directly for each legal pair. Binary weights keep every sum exact.
static bool equity_by_hand() {
  std::vector<int> board;
  if (!parse_cards("Qh8c7d", board)) return false;
  const uint64_t flop = board_mask(board);
  std::array<float, NUM_COMBOS> hero{}, villain{};
  for (int c = 0; c < NUM_COMBOS; c += 3) hero[c] = (1 + c % 5) / 8.f;
  for (int c = 0; c < NUM_COMBOS; c += 163) villain[c] = (1 + c % 3) / 4.f;

  EquityResult ref;
  double score = 0, weight = 0;
  int cards[7] = {board[0], board[1], board[2]};
  for (int h = 0; h < NUM_COMBOS; ++h) {
    if (!hero[h] || (combo_mask(h) & flop)) continue;
    double points = 0, mass = 0;
    for (int v = 0; v < NUM_COMBOS; ++v) {
      if (!villain[v] || (combo_mask(v) & (flop | combo_mask(h)))) continue;
      ref.matchups[h] += villain[v];
      const uint64_t dead = flop | combo_mask(h) | combo_mask(v);
      auto strength = [&](int c) {
        cards[5] = COMBOS[c].hi;
        cards[6] = COMBOS[c].lo;
        return evaluate(cards, 7);
      };
      for (int x = 0; x < NUM_CARDS; ++x) {
        if (dead & card_bit(x)) continue;
        cards[3] = x;
        for (int y = x + 1; y < NUM_CARDS; ++y) {
          if (dead & card_bit(y)) continue;
          cards[4] = y;
          const auto a = strength(h);
          const auto b = strength(v);
          points += villain[v] * (a > b ? 1.0 : a == b ? 0.5 : 0.0);
          mass += villain[v];
        }
      }
    }
    if (mass) ref.eq[h] = static_cast<float>(points / mass);
    score += hero[h] * points;
    weight += hero[h] * mass;
  }
  ref.total = score / weight;
  auto matches = [&](const EquityResult& e) {
    return e.eq == ref.eq && e.matchups == ref.matchups && e.total == ref.total;
  };
  int threads = pool().threads();
  pool().set_threads(4);
  bool ok = matches(range_equity(board, hero, villain)) && matches(range_equity(board, hero, villain, true));
  pool().set_threads(threads);
  std::printf("[weighted equity] serial and parallel vs all legal hands and runouts: %s\n", ok ? "ok" : "FAILED");
  return ok;
}

int main(int argc, char** argv) {
  init_cards();
  bool big = argc > 1 && std::string(argv[1]) == "big";
  int fails = 0;
  fails += !compatible_hands();
  fails += !preflop_showdowns();
  fails += !regret_matching_rows();
  fails += !bfloat_regret_reports();
  fails += !equity_by_hand();
  if (!equity_prior_startup()) {
    std::puts("[equity prior] FAILED");
    ++fails;
  }
  fails += !sampled_averaging_election();
  fails += !late_pairs_end();
  if (!sums_above_river()) {
    std::puts("[sums above the river] FAILED");
    ++fails;
  }
  fails += !low_reach_average_strategy();
  fails += !parallel_equivalence();
  fails += !auto_report_schedule();
  fails += !report_after_slow_interval();
  fails += !smart_river_spr();
  fails += !zero_alloc_large_arrays();
  fails += !fp16_fit_untouched_pages();
  // #71 convergence experiments still converge: predictive regret matching (PCFR+-style,
  // matching input R + last instantaneous regret) and a delayed strategy average.
  {
    auto pcfr = [&](bool predictive, int delay) {
      GameConfig cfg;
      parse_cards("KhQs7d4c2s", cfg.board);
      std::string err;
      RangeWeights w;
      if (!parse_range("AA,KK,QQ,77,44,22,AK,AQ,KQ,QJs,JTs,T9s,98s,65s,A5s", w, err)) return false;
      for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[0][i] = w[i];
      if (!parse_range("AA,KK,QQ,JJ,TT,AK,AQ,KQ,KJ,QJ,JT,T9s", w, err)) return false;
      for (int i = 0; i < NUM_COMBOS; ++i) cfg.range[1][i] = w[i];
      cfg.pot[2] = 100;
      cfg.eff_stack = 200;
      cfg.lines.add = {{75, 200}, {0, 75, 200}, {0, 50}, {75}};
      GameTree g;
      if (!g.build(cfg, err)) return false;
      if (predictive) g.preds.resize(g.storage_floats);  // what set_predictive allocates
      Solver s(g);
      s.predictive = predictive;
      s.avg_delay = delay;
      for (int t = 1; t <= 300; ++t) s.iterate(t);
      return s.root_stats().exploitability < 0.003 * 100;
    };
    bool ok1 = pcfr(true, 0), ok2 = pcfr(false, 25), ok3 = pcfr(true, 25);
    std::printf("  %s\n", ok1 && ok2 && ok3 ? "ok: predictive / avg_delay converge" : "FAILED: pcfr knobs");
    fails += !(ok1 && ok2 && ok3);
  }
  // River: polar spot, 1 bet size + all-in.
  fails += !run("river", "KhQs7d4c2s", "AA,KK,QQ,77,44,22,AK,AQ,KQ,QJs,JTs,T9s,98s,65s,A5s", "AA,KK,QQ,JJ,TT,AK,AQ,KQ,KJ,QJ,JT,T9s", 100,
                200, {{75, 200}, {0, 75, 200}, {0, 50}, {75}}, 500, 0.003);
  // Turn tree
  fails += !run("turn", "KhQs7d4c", "AA,KK,QQ,77,44,AK,AQ,KQ,QJs,JTs,T9s,98s,A5s,A4s", "AA,KK,QQ,JJ,TT,AK,AQ,KQ,KJ,QJ,JT,T9s,99,88", 100,
                300, {{66, 66, 66 + 132}, {66, 300}, {0, 66, 300}, {0, 0, 66}, {0, 0, 0, 66}}, 300, 0.005);
  // Flop tree, monotone board exercises isomorphism.
  fails += !run("flop-mono", "Kh9h4h", "AA,KK,QQ,JJ,TT,99,AK,AQ,AJ,KQ,KJ,QJ,JT,T9", "AA,KK,QQ,JJ,TT,99,88,AK,AQ,KQ,QJ,JT", 60, 200,
                {{20, 20, 60, 60, 200}, {0, 20, 20, 60, 60}, {0, 0, 40}, {20, 200}}, 200, 0.01);
  fails += !run("flop-mono-noiso", "Kh9h4h", "AA,KK,QQ,JJ,TT,99,AK,AQ,AJ,KQ,KJ,QJ,JT,T9", "AA,KK,QQ,JJ,TT,99,88,AK,AQ,KQ,QJ,JT", 60, 200,
                {{20, 20, 60, 60, 200}, {0, 20, 20, 60, 60}, {0, 0, 40}, {20, 200}}, 200, 0.01, false);
  fails += !run_pruning();
  fails += !pruning_ignores_blocked_hands();
  fails += !blocked_river_folds();
  fails += !zero_reach_discounts();
  fails += !mem_accounting();
  fails += !showdown_kernels_match();
  fails += !decompress_midsolve();
  fails += !late_sums();
  fails += !stochastic_sums();
  fails += !showdown_orders();
  fails += !allin_tables_match();
  fails += !gpu_postflop_allin_table_matches();
  fails += !flop_deal_adds_up();
  fails += !flop_subset_one_weight();
  fails += !compact_float_sums();
  fails += !compact_digit_sums();
  fails += !reach_digits_sums();
  fails += !reach_unit_boundaries();
  fails += !allin_levels();
  fails += !tree_estimates();
  fails += !flop_weights();
  fails += !board_records();
  fails += !rectangular_tables();
  fails += !flop_exit_values();
  fails += !preflop_runout_tables();
  fails += !checkdown_batches_match();
  fails += !betting_batches_match();
  fails += !river_batch_matches();
  fails += !river_reach_rows();
  fails += !checkdowns_collapse();
  fails += !one_action_rows();
  fails += !compact_rows_roundtrip();
  fails += !empty_compact_rows();
  if (big) {
    fails += !run("flop-wide", "Qs8d7s",
                  "22+,A2s+,K2s+,Q4s+,J6s+,T6s+,96s+,85s+,75s+,64s+,54s,A2o+,K8o+,Q9o+,J9o+,T9o",
                  "22+,A2s+,K5s+,Q8s+,J8s+,T7s+,97s+,86s+,76s,65s,A8o+,KTo+,QTo+,JTo", 60, 940,
                  {{0, 20, 20, 60, 60, 160}, {20, 60, 60, 160, 160, 940}, {0, 40, 40, 120, 120, 940}, {0, 0, 40, 40, 120}, {20, 20, 20, 60}},
                  100, 0.02);
  }
  std::printf(fails ? "FAILED (%d)\n" : "ALL PASSED\n", fails);
  return fails ? 1 : 0;
}
