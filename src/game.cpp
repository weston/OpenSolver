#include "game.hpp"
#include "gpu.hpp"
#include "parallel.hpp"
#include "pfh2h.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <functional>
#include <cstdlib>
#include <numeric>
#include <limits>
#include <type_traits>
#include "compact_rows.hpp"

#include "eval.hpp"
#include "strength_order.hpp"

namespace pio {

double IcmModel::value(int p, double stack) const {
  const auto& pts = points[p];
  if (pts.empty()) return stack;
  if (pts.size() == 1) return pts[0].second * (pts[0].first != 0 ? stack / pts[0].first : 1.0);
  size_t i = 1;
  while (i + 1 < pts.size() && pts[i].first < stack) ++i;
  const auto& a = pts[i - 1];
  const auto& b = pts[i];
  double t = (b.first == a.first) ? 0.0 : (stack - a.first) / (b.first - a.first);
  return a.second + t * (b.second - a.second);
}

double GameTree::terminal_payoff(const ActionNode& an, int p, int outcome) const {
  // Investments are absolute (they include set_pot's per-player chips); `dead` is the (sub)tree's
  // dead money. Payoff = share of the final pot - own investment.
  double D = an.dead;
  double chips;
  if (an.kind == ANodeKind::Fold) {
    int f = an.player;
    double matched = an.inv[f];
    double P = D + 2.0 * matched;
    double R = std::min(payoff_.rake_frac * P, payoff_.rake_cap);
    chips = (p == f) ? -static_cast<double>(an.inv[f]) : D + an.inv[f] - R;
  } else {
    double P = D + an.inv[0] + an.inv[1];
    double R = std::min(payoff_.rake_frac * P, payoff_.rake_cap);
    if (outcome > 0) chips = P - R - an.inv[p];
    else if (outcome < 0) chips = -static_cast<double>(an.inv[p]);
    else chips = (P - R) / 2.0 - an.inv[p];
  }
  if (!payoff_.icm.enabled) return chips;
  double s = payoff_.icm.stacks[p];
  return payoff_.icm.value(p, s + chips) - payoff_.icm.value(p, s);
}

void GameTree::fill_term_pay() {
  term_pay_.assign(anodes.size(), TermPay{});
  for (size_t i = 0; i < anodes.size(); ++i) {
    const ActionNode& an = *anodes[i];
    TermPay& tp = term_pay_[i];
    for (int p = 0; p < 2; ++p) {
      if (an.kind == ANodeKind::Fold) {
        tp.w[p] = static_cast<float>(terminal_payoff(an, p, p == an.player ? -1 : 1));
      } else if (an.kind == ANodeKind::Showdown) {
        tp.w[p] = static_cast<float>(terminal_payoff(an, p, 1));
        tp.l[p] = static_cast<float>(terminal_payoff(an, p, -1));
        tp.t[p] = static_cast<float>(terminal_payoff(an, p, 0));
      }
    }
  }
}

double GameTree::river_showdowns_per_root() const {
  if (!aroot) return 0.0;
  long long roots = 0, sds = 0;
  auto count_sd = [&](auto&& self, const ActionNode& a) -> long long {
    if (a.kind == ANodeKind::Showdown) return 1;
    long long c = 0;
    for (const auto& ch : a.children) c += self(self, *ch);
    return c;
  };
  auto walk = [&](auto&& self, const ActionNode& a, bool after_chance) -> void {
    if (a.kind == ANodeKind::Decision && a.board_len == 5 && after_chance) {
      ++roots;
      sds += count_sd(count_sd, a);
      return;
    }
    for (const auto& ch : a.children) self(self, *ch, a.kind == ANodeKind::Chance);
  };
  walk(walk, *aroot, false);
  return roots ? static_cast<double>(sds) / static_cast<double>(roots) : 0.0;
}

int GameTree::showdown_board_id(const std::vector<int>& board) {
  uint64_t mask = board_mask(board);
  auto it = showdown_index_.find(mask);
  if (it != showdown_index_.end()) return it->second;
  int id = static_cast<int>(showdowns.size());
  showdowns.emplace_back().mask = mask;
  showdown_index_[mask] = id;
  return id;
}

namespace {
std::array<int, 5> showdown_cards(uint64_t mask) {
  std::array<int, 5> cards;
  for (int& card : cards) {
    card = std::countr_zero(mask);
    mask &= mask - 1;
  }
  return cards;
}
}  // namespace

std::vector<uint16_t> GameTree::showdown_hands() const {
  std::vector<uint16_t> combined;
  combined.reserve(std::min<size_t>(NUM_COMBOS, hands[0].size() + hands[1].size()));
  for (int c = 0; c < NUM_COMBOS; ++c)
    if (local[0][c] >= 0 || local[1][c] >= 0) combined.push_back(static_cast<uint16_t>(c));
  return combined;
}

void GameTree::rank_showdown_boards(size_t first) {
  if (first == showdowns.size()) return;
  const auto combined = showdown_hands();
  pool().parallel_for(static_cast<int>(showdowns.size() - first), [&](int offset) {
    rank_showdown_board(showdowns[first + offset], combined);
  });
}

void GameTree::rank_showdown_board(ShowdownBoard& sb, const std::vector<uint16_t>& combined) const {
  // Grow the temporary lists once per worker. Allocate the board's
  // lists only when we know their final sizes.
  thread_local std::vector<uint16_t> blocked[2];
  blocked[0].clear();
  blocked[1].clear();
  const uint64_t mask = sb.mask;
  BoardOrder order(showdown_cards(mask).data());
  for (uint16_t c : combined) {
    if (combo_mask(c) & mask) {
      for (int p = 0; p < 2; ++p)
        if (local[p][c] >= 0) blocked[p].push_back(static_cast<uint16_t>(local[p][c]));
      continue;
    }
    order.add(c);
  }
  thread_local std::vector<RankedHand> ranked;
  order.sorted(ranked);
  for (int p = 0; p < 2; ++p) {
    sb.blocked[p].assign(blocked[p].begin(), blocked[p].end());
    sb.ent[p].clear();
    sb.ent[p].reserve(hands[p].size() - sb.blocked[p].size());
  }
  thread_local std::vector<std::pair<uint16_t, uint16_t>> groups[2];
  groups[0].clear();
  groups[1].clear();
  size_t i = 0;
  while (i < ranked.size()) {
    const auto strength = ranked[i].first;
    do {
      const auto c = ranked[i++].second;
      for (int p = 0; p < 2; ++p) {
        if (local[p][c] < 0) continue;
        const auto h = static_cast<uint16_t>(local[p][c]);
        sb.ent[p].push_back({h, COMBOS[c].hi, COMBOS[c].lo, static_cast<int16_t>(local[1 - p][c])});
      }
    } while (i < ranked.size() && ranked[i].first == strength);
    const auto a = static_cast<uint16_t>(sb.ent[0].size());
    const auto b = static_cast<uint16_t>(sb.ent[1].size());
    groups[0].emplace_back(a, b);
    groups[1].emplace_back(b, a);
  }
  for (int p = 0; p < 2; ++p)
    sb.groups[p].assign(groups[p].begin(), groups[p].end());
}

// Flop-deal normalization tables. Over the suit-symmetrized subset (variant weight w = weight / (W*|G|)),
// for each hand h of player p: total compatible weight W_h, per card c the compatible weight of variants
// containing c, and per opponent combo the compatible weight of variants containing both its cards.
// Then the exact pair weight is N(h,o) = W_h - n(h,c1) - n(h,c2) + n(h,c1&c2) (inclusion-exclusion).
void GameTree::compute_flop_compat() {
  double W = 0;
  for (auto& f : cfg.subset) W += f.weight;
  const double gn = 1.0 / static_cast<double>(perm_all.size());
  // Keep the original subset order, including the permutations of each
  // flop, so the counts for a hand add up in the same order on any worker.
  struct Deal {
    uint64_t mask;
    double weight;
    uint16_t pair[3];
    uint8_t card[3];
  };
  std::vector<Deal> deals;
  deals.reserve(cfg.subset.size() * perm_all.size());
  for (const auto& f : cfg.subset) {
    const double w = f.weight / W * gn;
    for (uint8_t pm : perm_all) {
      Deal& d = deals.emplace_back();
      d.weight = w;
      d.mask = 0;
      for (int k = 0; k < 3; ++k) {
        d.card[k] = static_cast<uint8_t>(PERM_CARD[pm][f.cards[k]]);
        d.mask |= card_bit(d.card[k]);
      }
      d.pair[0] = static_cast<uint16_t>(combo_index(d.card[0], d.card[1]));
      d.pair[1] = static_cast<uint16_t>(combo_index(d.card[0], d.card[2]));
      d.pair[2] = static_cast<uint16_t>(combo_index(d.card[1], d.card[2]));
    }
  }
  for (int p = 0; p < 2; ++p) {
    // With identical hand lists the board weights in both
    // orientations are identical, even if the reaches differ.
    if (p && same_hands) {
      flop_compat[1] = flop_compat[0];
      continue;
    }
    const int o = 1 - p;
    const int blocks = (num_hands(p) + kFlopBlock - 1) / kFlopBlock;
    flop_compat[p].assign(size_t(blocks) * num_hands(o) * kFlopBlock, kBlockedPair);
    pool().parallel_for(blocks, [&](int block) {
      const int first = block * kFlopBlock;
      const int end = std::min(first + kFlopBlock, num_hands(p));
      constexpr int width = 4;
      for (int t = first; t < end; t += width) {
        double total[width]{}, cards[NUM_CARDS][width]{}, pairs[NUM_COMBOS][width]{};
        uint64_t mask[width]{};
        const int n = std::min(end - t, width);
        for (int q = 0; q < n; ++q) mask[q] = combo_mask(hands[p][t + q]);
        for (const Deal& d : deals) {
          for (int q = 0; q < width; ++q) {
            const double w = (mask[q] & d.mask) ? 0.0 : d.weight;
            total[q] += w;
            for (int k = 0; k < 3; ++k) {
              cards[d.card[k]][q] += w;
              pairs[d.pair[k]][q] += w;
            }
          }
        }
        for (int j = 0; j < num_hands(o); ++j) {
          const int hand = hands[o][j];
          const uint64_t other = combo_mask(hand);
          for (int q = 0; q < n; ++q) {
            if (mask[q] & other) continue;
            flop_compat[p][flop_index(p, t + q, j)] = float(total[q]) - float(cards[hcard[o][0][j]][q]) -
                                                      float(cards[hcard[o][1][j]][q]) + float(pairs[hand][q]);
          }
        }
      }
    });
  }
  for (int p = 0; p < 2; ++p) flop_scale[p].clear();
  if (!cfg.zero_sum_subset) return;
  // The factors (#513). A pair (h, o) is dealt the subset's flops with weight N(h,o), which is one number
  // for every pair only when every flop is in the tree. A game with one value needs one weight per pair
  // for both players, or the two values do not add up to the dead money (dividing each player's hand by
  // its own mean of N, as is done without the switch, gives a pair two weights). Any a_h * N(h,o) * b_o
  // is one weight; these a and b are the ones with which every hand of either player meets, against the
  // opponent's starting range, exactly its share of deals: sum_o r_o a_h N(h,o) b_o = sum_o r_o over the
  // opponent hands o that share no card with h, and the same for b. Found by scaling the two sides in
  // turn (Sinkhorn). With positive N on every compatible pair these margins are feasible. A sparse
  // subset can make them infeasible. The bounded fit still gives both players the same pair weight.
  // On all flops N is one number and a_h * b_o is 1 / N.
  std::vector<double> scale[2];
  for (int p = 0; p < 2; ++p) scale[p].assign(hands[p].size(), 1.0);
  for (int round = 0; round < 200; ++round) {
    double moved = 0;
    for (int p = 0; p < 2; ++p) {
      const int o = 1 - p;
      const auto& reach = init_reach[o];
      for (int first = 0; first < num_hands(p); first += kFlopBlock) {
        const auto sums = flop_totals(p, first / kFlopBlock, reach.data(),
                                      [&](int j) { return double(reach[j]) * scale[o][j]; });
        const int count = std::min(kFlopBlock, num_hands(p) - first);
        for (int i = 0; i < count; ++i) {
          const int h = first + i;
          const double num = sums.dealt[i], den = sums.total[i];
          // Disconnected hands can require incompatible margins. Their factors
          // then diverge in opposite directions even though the pair products
          // stay finite. Bound both sides before they enter the float walk.
          constexpr double eps = std::numeric_limits<float>::epsilon();
          const double v = num > 0 ? std::clamp(den / num, eps, 1.0 / eps) : 1.0;
          moved = std::max(moved, std::fabs(v - scale[p][h]) / v);
          scale[p][h] = v;
        }
      }
    }
    if (moved < 1e-9) break;  // the factors are kept as floats
  }
  // Hands that are one hand under a suit symmetry of the ranges get one factor to the last bit: the sums
  // above run in hand order and differ by rounding, which CFR turns into different strategies (#300).
  for (int p = 0; p < 2; ++p) {
    flop_scale[p].resize(hands[p].size());
    for (size_t h = 0; h < hands[p].size(); ++h) {
      double sum = 0;
      for (uint8_t pm : perm_all) sum += scale[p][perm_hand[p][pm][h]];
      flop_scale[p][h] = static_cast<float>(sum / static_cast<double>(perm_all.size()));
    }
  }
}

namespace {
// The runouts of an all-in before the river, in the order their values are summed: the terminal's
// board, then every river (a turn all-in) or every turn and river (a flop all-in) of the cards left.
template <class F>
void for_each_runout(const AllinRunouts& ar, F&& f) {
  std::vector<int> b(ar.cards.begin(), ar.cards.end());
  const uint64_t mask = board_mask(b);
  std::vector<int> avail;
  for (int c = 0; c < NUM_CARDS; ++c)
    if (!(mask & card_bit(c))) avail.push_back(c);
  if (b.size() == 4) {
    for (int c : avail) {
      b.push_back(c);
      f(b);
      b.pop_back();
    }
    return;
  }
  for (size_t x = 0; x < avail.size(); ++x)
    for (size_t y = x + 1; y < avail.size(); ++y) {
      b.push_back(avail[x]);
      b.push_back(avail[y]);
      f(b);
      b.pop_back();
      b.pop_back();
    }
}
}  // namespace

void GameTree::store_allin_boards(AllinRunouts& ar) {
  if (ar.exact || !ar.boards.empty()) return;
  ar.boards.reserve(ar.runouts);
  for_each_runout(ar, [&](const std::vector<int>& b) { ar.boards.push_back(static_cast<uint32_t>(showdown_board_id(b))); });
}

void GameTree::restore_allin_boards() {
  const size_t first = showdowns.size();
  for (AllinRunouts& ar : allins) store_allin_boards(ar);
  rank_showdown_boards(first);
}

int GameTree::allin_runouts_id(const std::vector<int>& board) {
  uint64_t mask = board_mask(board);
  auto it = allin_index_.find(mask);
  if (it != allin_index_.end()) return it->second;
  AllinRunouts ar;
  if (board.empty()) {
    // Preflop all-in (or a pure preflop tree's exits): exact equity via the hand-vs-hand table
    // (Solver::showdown_value handles `exact` entries; no sampled boards).
    ar.exact = true;
    ar.scale = 1.0f;
    // Load or generate the table now, on the building thread. Generating it lazily from inside a
    // solver worker would deadlock: generation uses the thread pool, whose other workers would be
    // blocked on this static initialiser.
    (void)pf_table();
  } else {
    ar.cards.assign(board.begin(), board.end());
    const size_t left = static_cast<size_t>(NUM_CARDS) - board.size();
    const double k = static_cast<double>(left - 4);  // cards a pair of hands leaves for the runout
    if (board.size() == 4) {
      ar.runouts = static_cast<uint16_t>(left);
      ar.scale = 1.0f / static_cast<float>(left - 4);  // rivers compatible with both hands
    } else {
      ar.runouts = static_cast<uint16_t>(left * (left - 1) / 2);
      ar.scale = static_cast<float>(2.0 / (k * (k - 1.0)));  // 1 / C(k, 2)
    }
    // A postflop tree has its boards and a table for every set, as it always had. A preflop tree has
    // a set per flop of its subset, which is most of its memory: plan_allins decides once all exist.
    if (!cfg.preflop) {
      store_allin_boards(ar);
      ar.table = true;
    }
  }
  int id = static_cast<int>(allins.size());
  allins.push_back(std::move(ar));
  allin_index_[mask] = id;
  return id;
}

namespace {
// Subtract blocked hands once. A hand containing two board cards
// was taken off twice, so put it back once.
int unblocked(const GameTree& t, int p, const uint8_t* cards, int count) {
  if (t.num_hands(p) == NUM_COMBOS) return (NUM_CARDS - count) * (NUM_CARDS - count - 1) / 2;
  int left = t.num_hands(p);
  for (int i = 0; i < count; ++i) {
    left -= static_cast<int>(t.hands_with_card[p][cards[i]].size());
    for (int j = 0; j < i; ++j) left += t.local[p][combo_index(cards[i], cards[j])] >= 0;
  }
  return left;
}
}  // namespace

// What a stored board takes at least: an entry per hand it does not block (its strength groups, which
// need the evaluator, are left out, so a tie in bytes goes to the boards' side by a little).
uint64_t GameTree::showdown_board_bytes(uint64_t m) const {
  uint8_t cs[5];
  int n = 0;
  for (; m; m &= m - 1) cs[n++] = static_cast<uint8_t>(std::countr_zero(m));
  const int live = unblocked(*this, 0, cs, n) + unblocked(*this, 1, cs, n);
  return live * sizeof(SdEntry) + sizeof(ShowdownBoard);
}

int GameTree::allin_live_hands(const AllinRunouts& ar) const {
  return unblocked(*this, 0, ar.cards.data(), static_cast<int>(ar.cards.size()));
}

uint64_t GameTree::allin_boards_missing_bytes() const {
  std::vector<uint64_t> need;
  for (const AllinRunouts& ar : allins) {
    if (ar.exact || !ar.boards.empty()) continue;
    for_each_runout(ar, [&](const std::vector<int>& b) {
      const uint64_t m = board_mask(b);
      if (!showdown_index_.count(m)) need.push_back(m);
    });
  }
  std::sort(need.begin(), need.end());
  need.erase(std::unique(need.begin(), need.end()), need.end());
  uint64_t bytes = 0;
  for (uint64_t m : need) bytes += showdown_board_bytes(m);
  return bytes;
}

int GameTree::allin_levels() const {
  if (payoff_.icm.enabled) return 0;
  if (allin_plan >= 0) return allin_plan & 3;
  uint64_t tab[2] = {0, 0};
  for (const AllinRunouts& ar : allins) {
    if (ar.exact) continue;
    const int lvl = ar.cards.size() == 4;
    tab[lvl] += allin_table_bytes(ar);
  }
  // If every table fits, no board used only by an all-in will be
  // stored. There is no need to enumerate those boards to price them.
  // No set has a table yet, so the tree's memory excludes both levels.
  if (table_limit && memory_bytes_for(limit_compress, limit_preds) + tab[0] + tab[1] <= table_limit)
    return 3;

  // With full ranges and only flop all-ins, each set contributes 1,176
  // runouts. A five-card board has only ten three-card subsets, so even
  // sharing as much as possible costs at least 117 boards per set. Their
  // 117 * 2 * 1,081 entries alone take over 1.5 MB per set. A compact
  // table costs 1,384,152 bytes including the list of 1,176 hands.
  if (!tab[1] && showdowns.empty() && same_hands && num_hands(0) == NUM_COMBOS) return 3;

  // Boards that only all-ins read (no river showdown of the tree has them), by the level that reads
  // them: [0] flop sets, [1] turn sets. A flop set's runouts are also those of its flop's turn sets.
  std::vector<uint64_t> need[2];
  for (const AllinRunouts& ar : allins) {
    if (ar.exact) continue;
    const int lvl = ar.cards.size() == 4;
    for_each_runout(ar, [&](const std::vector<int>& b) {
      const uint64_t m = board_mask(b);
      if (!showdown_index_.count(m)) need[lvl].push_back(m);
    });
  }
  for (auto& v : need) {
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
  }
  auto board_bytes = [&](uint64_t m) { return showdown_board_bytes(m); };
  uint64_t only[2] = {0, 0}, both = 0;
  for (size_t i = 0, j = 0; i < need[0].size() || j < need[1].size();) {
    if (j == need[1].size() || (i < need[0].size() && need[0][i] < need[1][j])) only[0] += board_bytes(need[0][i++]);
    else if (i == need[0].size() || need[1][j] < need[0][i]) only[1] += board_bytes(need[1][j++]);
    else both += board_bytes(need[0][i]), ++i, ++j;
  }
  // The tree's bytes for each choice of levels with tables (bit 0: flop sets, bit 1: turn sets): the
  // tables, and the boards a level without tables still reads. The smallest wins, tables on a tie
  // (they are also the faster way to value a set). ICM values every runout on its board.
  const uint64_t cost[4] = {only[0] + only[1] + both, tab[0] + only[1] + both, tab[1] + only[0] + both, tab[0] + tab[1]};
  int best = 0;
  for (int k = 1; k < 4; ++k)
    if (cost[k] <= cost[best]) best = k;
  return best;
}

void GameTree::plan_allins(bool rank) {
  if (!cfg.preflop) return;
  const int best = allin_levels();
  const size_t first = showdowns.size();
  for (AllinRunouts& ar : allins) {
    if (ar.exact) continue;
    ar.table = (best >> (ar.cards.size() == 4)) & 1;
    if (!ar.table) store_allin_boards(ar);
  }
  if (rank) rank_showdown_boards(first);
}

namespace {

uint64_t index_bytes(uint64_t nodes, uint64_t masks, uint64_t keys, uint64_t chances) {
  return nodes * sizeof(GNode) + masks * sizeof(uint64_t) + keys * sizeof(uint32_t) +
         chances * (sizeof(ChanceInfo) + 64);
}

bool use_isomorphism(const GameConfig& cfg) {
  return (cfg.board.size() == 3 && cfg.iso_flop) || (cfg.board.size() == 4 && cfg.iso_turn);
}

struct Filler {
  GameTree& g;
  bool iso;
  std::unordered_map<uint32_t, uint16_t> keep_index;  // cards dealt after the root board -> GNode::pad

  // #239: the compact 16-bit row set of a decision node on `board` (0: full rows). River nodes of
  // postflop trees only. In a preflop tree the hand lists span every flop. At turn nodes the blocked
  // hands' regrets are not 0 (a flop tree, 60 iterations: up to 25,000 at 245 of 539 turn nodes), and
  // they set the node's 16-bit scale, so dropping them would change results; turn rows are ~1% of storage.
  uint16_t keep_set(const std::vector<int>& board) {
    const size_t root = g.cfg.board.size();
    if (!PIO_COMPACT_ROWS || g.cfg.preflop || board.size() != 5 || board.size() <= root) return 0;
    uint32_t key = 0;
    for (size_t k = root; k < board.size(); ++k) key = key * 53u + static_cast<uint32_t>(board[k] + 1);
    auto it = keep_index.find(key);
    if (it != keep_index.end()) return it->second;
    uint16_t id = 0;
    if (g.keep_sets.size() < 65535) {
      // Only the counts here (select_rows(true) lists the hands): H minus the hands holding either card,
      // plus the one holding both, which was taken off twice.
      GameTree::KeepSet ks;
      for (size_t k = root; k < board.size() && k - root < 2; ++k) ks.card[k - root] = board[k];
      bool any = false;
      for (int p = 0; p < 2; ++p) {
        int64_t kept = static_cast<int64_t>(g.hands[p].size());
        for (int c : ks.card)
          if (c >= 0) kept -= static_cast<int64_t>(g.hands_with_card[p][c].size());
        if (ks.card[1] >= 0)
          for (uint16_t h : g.hands_with_card[p][ks.card[0]])
            kept += g.hcard[p][0][h] == ks.card[1] || g.hcard[p][1][h] == ks.card[1];
        ks.kept[p] = static_cast<uint32_t>(kept);
        any |= ks.kept[p] < g.hands[p].size();
      }
      if (any) {
        g.keep_sets.push_back(std::move(ks));
        id = static_cast<uint16_t>(g.keep_sets.size());
      }
    }
    keep_index.emplace(key, id);
    return id;
  }

  // The showdown that `an` leads to when nobody has a choice left on the way: decisions with one action
  // and the deals between them. nullptr if any decision below has more, or if the path crosses a flop
  // deal (which is over the subset's flops, not every runout).
  std::vector<int8_t> forced_known;        // per action node: 0 not looked at, 1 a forced path, 2 not
  std::vector<const ActionNode*> forced_end;
  // #567: the row every decision of a player with one action shares (UINT64_MAX until the first one).
  uint64_t shared_row[2] = {UINT64_MAX, UINT64_MAX};
  const ActionNode* forced_showdown(const ActionNode* an) {
    const size_t id = static_cast<size_t>(an->id);
    if (forced_known.size() <= id) {
      forced_known.resize(g.anodes.size(), 0);
      forced_end.resize(g.anodes.size(), nullptr);
    }
    if (!forced_known[id]) {
      const ActionNode* end = nullptr;
      if (an->kind == ANodeKind::Showdown) end = an;
      else if (an->children.size() == 1 &&
               (an->kind == ANodeKind::Decision || (an->kind == ANodeKind::Chance && !an->preflop_exit)))
        end = forced_showdown(an->children[0].get());
      forced_end[id] = end;
      forced_known[id] = end ? 1 : 2;
    }
    return forced_end[id];
  }

  const ActionNode* checkdown(const ActionNode* an, size_t depth) {
    if (!g.cfg.collapse_checkdowns || depth < 3) return nullptr;
    if (an->kind != ANodeKind::Decision && an->kind != ANodeKind::Chance) return nullptr;
    return forced_showdown(an);
  }

  ChanceInfo next_cards(const std::vector<int>& board) const {
    ChanceInfo ci{};
    uint64_t bm = board_mask(board);
    ci.board_mask = bm;
    ci.num_possible = static_cast<uint8_t>(NUM_CARDS - board.size() - 4);
    ci.cards.reserve(NUM_CARDS - board.size());
    ci.iso.reserve(NUM_CARDS - board.size());
    // The identity cannot lower a card or reach a distinct copy.
    int group[NUM_SUIT_PERMS], count = 0;
    if (iso || (g.cfg.preflop && g.cfg.iso_flop && board.size() >= 3)) {
      for (int p = 1; p < NUM_SUIT_PERMS; ++p) {
        if (!g.perm_ok[p]) continue;
        uint64_t img = 0;
        for (int c : board) img |= card_bit(PERM_CARD[p][c]);
        if (img == bm) group[count++] = p;
      }
    }
    for (int c = 0; c < NUM_CARDS; ++c) {
      ci.slot[c] = -1;
      ci.perm[c] = IDENTITY_PERM;
    }
    for (int c = 0; c < NUM_CARDS; ++c) {
      if (bm & card_bit(c)) continue;
      // canonical = smallest card in orbit
      int canon = c, via = IDENTITY_PERM;
      for (int i = 0; i < count; ++i) {
        int img = PERM_CARD[group[i]][c];
        if (img < canon) canon = img;
      }
      if (canon == c) {
        ci.slot[c] = static_cast<int8_t>(ci.cards.size());
        ci.cards.push_back(static_cast<uint8_t>(c));
        ci.iso.emplace_back();
      } else {
        for (int i = 0; i < count; ++i)
          if (PERM_CARD[group[i]][canon] == c) {
            via = group[i];
            break;
          }
        int s = ci.slot[canon];
        ci.slot[c] = static_cast<int8_t>(s);
        ci.perm[c] = static_cast<uint8_t>(via);
        ci.iso[s].push_back({static_cast<uint8_t>(c), static_cast<uint8_t>(via)});
      }
    }
    return ci;
  }

  // Each line reaching a given street sees the same canonical boards.
  // Count its betting nodes once, then multiply by the number of boards.
  // Strategy rows span the root hand lists. Blockers affect the
  // showdown records, which we count separately for each distinct board.
  uint64_t count_records() {
    struct Street {
      uint64_t boards = 0, nodes = 0, decisions = 0, chances = 0;
      uint64_t floats = 0, shared[2] = {};
      bool showdown = false;
    } street[6]{};
    auto actions = [&](auto&& self, const ActionNode* an, int depth) -> void {
      Street& s = street[depth];
      ++s.nodes;
      if (checkdown(an, depth)) {
        s.showdown = true;
        return;
      }
      if (an->kind == ANodeKind::Decision) {
        ++s.decisions;
        const auto n = an->children.size();
        s.floats += n * g.hands[an->player].size();
        if (GameTree::shares_row(n)) ++s.shared[an->player];
      } else if (an->kind == ANodeKind::Chance) {
        if (an->children.empty()) return;  // pure preflop exit
        ++s.chances;
        depth = an->preflop_exit ? 3 : depth + 1;
      } else if (an->kind == ANodeKind::Showdown)
        s.showdown = true;
      for (const auto& child : an->children) self(self, child.get(), depth);
    };
    auto boards = [&](auto&& self, std::vector<int>& board) -> void {
      Street& s = street[board.size()];
      ++s.boards;
      if (s.showdown) {
        if (board.size() == 5) g.showdown_board_id(board);
        else if (!board.empty()) g.allin_runouts_id(board);
      }
      if (!s.chances) return;
      if (board.empty()) {
        for (const auto& f : g.cfg.subset) {
          std::vector<int> flop{f.cards[0], f.cards[1], f.cards[2]};
          self(self, flop);
        }
      } else {
        for (uint8_t c : next_cards(board).cards) {
          board.push_back(c);
          self(self, board);
          board.pop_back();
        }
      }
    };
    auto board = g.cfg.board;
    actions(actions, g.aroot.get(), static_cast<int>(board.size()));
    boards(boards, board);
    uint64_t nodes = 0, chances = 0, shared[2]{};
    for (const auto& s : street) {
      nodes += s.nodes * s.boards;
      chances += s.chances * s.boards;
      g.num_decisions += s.decisions * s.boards;
      g.node_floats += s.floats * s.boards;
      for (int p = 0; p < 2; ++p) shared[p] += s.shared[p] * s.boards;
    }
    // Like fill, keep one row per player for one-action decisions.
    g.storage_floats = g.node_floats;
    for (int p = 0; p < 2; ++p)
      if (shared[p]) g.storage_floats -= (shared[p] - 1) * g.hands[p].size();
    const uint64_t keys = g.storage_floats == g.node_floats ? 0 : g.num_decisions;
    return index_bytes(nodes, g.num_decisions, keys, chances);
  }

  // A postflop betting line has the same tree on every canonical
  // board of its street. Count those boards once to reserve the node
  // and decision arrays. A chance node belongs to the preceding street.
  void reserve(const std::vector<int>& board) {
    if (g.cfg.preflop || g.cfg.collapse_checkdowns || board.size() == 5) return;
    size_t copies[6]{};
    copies[board.size()] = 1;
    if (!iso || g.perm_all.size() == 1) {
      for (size_t n = board.size(); n < 5; ++n) copies[n + 1] = copies[n] * (NUM_CARDS - n);
    } else {
      const auto next = next_cards(board);
      copies[board.size() + 1] = next.cards.size();
      if (board.size() == 3) {
        auto turn = board;
        turn.push_back(0);
        for (auto c : next.cards) {
          turn.back() = c;
          copies[5] += next_cards(turn).cards.size();
        }
      }
    }
    size_t nodes = 0, decisions = 0, chances = 0;
    for (auto an : g.anodes) {
      const size_t count = copies[an->board_len - (an->kind == ANodeKind::Chance)];
      nodes += count;
      if (an->kind == ANodeKind::Decision) decisions += count;
      if (an->kind == ANodeKind::Chance) chances += count;
    }
    g.nodes.reserve(nodes);
    g.dec_board.reserve(decisions);
    g.round_key.reserve(decisions);
    g.keep_cand.reserve(decisions);
    g.chances.reserve(chances);
  }

  // Betting and folding leave the board unchanged. Resolve the
  // board's row set and terminal ordering once per deal, on demand.
  struct BoardInfo {
    uint64_t mask;
    int keep = -1;
    int terminal = -1;
  };

  void fill(uint32_t idx, const ActionNode* an, std::vector<int>& board) {
    BoardInfo current{board_mask(board)};
    fill(idx, an, board, current);
  }

  void fill(uint32_t idx, const ActionNode* an, std::vector<int>& board, BoardInfo& current) {
    auto showdown = [&] {
      if (current.terminal < 0)
        current.terminal = board.size() == 5 ? g.showdown_board_id(board) : g.allin_runouts_id(board);
      return static_cast<uint32_t>(current.terminal);
    };
    GNode n{};
    n.kind = an->kind;
    n.player = an->player;
    n.board_len = static_cast<uint8_t>(board.size());
    n.anode = static_cast<uint32_t>(an->id);
    // A check-down (#484): from here to the showdown nobody decides anything, so the node is that
    // showdown on every runout of this board, which is what an all-in here is. One node instead of a
    // subtree of one-action decisions, each of which stores a regret and a strategy row per hand.
    if (const ActionNode* end = checkdown(an, board.size())) {
      ++g.checkdowns;
      n.kind = ANodeKind::Showdown;
      n.player = end->player;
      n.anode = static_cast<uint32_t>(end->id);
      n.aux = showdown();
      g.nodes[idx] = n;
      return;
    }
    switch (an->kind) {
      case ANodeKind::Decision: {
        n.aux = static_cast<uint32_t>(g.num_decisions++);
        g.dec_board.push_back(current.mask);
        n.num_children = static_cast<uint16_t>(an->children.size());
        g.round_key.push_back(static_cast<uint32_t>(g.node_floats));
        g.node_floats += an->children.size() * g.hands[an->player].size();
        if (GameTree::shares_row(n)) {
          // One action, one strategy: nothing to store (#567). The node reads the player's shared row,
          // which nothing writes, so it stays zero, as the node's own rows did.
          if (shared_row[an->player] == UINT64_MAX) {
            shared_row[an->player] = g.storage_floats;
            g.storage_floats += g.hands[an->player].size();
            g.storage_compact += g.hands[an->player].size();
          }
          n.storage = shared_row[an->player];
          g.keep_cand.push_back(0);
        } else {
          n.storage = g.storage_floats;
          g.storage_floats += an->children.size() * g.hands[an->player].size();
          if (current.keep < 0) current.keep = keep_set(board);
          const auto c = static_cast<uint16_t>(current.keep);
          g.keep_cand.push_back(c);
          g.storage_compact += an->children.size() * (c ? g.keep_sets[c - 1].kept[an->player]
                                                         : g.hands[an->player].size());
        }
        n.first_child = static_cast<uint32_t>(g.nodes.size());
        g.nodes.resize(g.nodes.size() + an->children.size());
        g.nodes[idx] = n;
        for (size_t i = 0; i < an->children.size(); ++i)
          fill(n.first_child + static_cast<uint32_t>(i), an->children[i].get(), board, current);
        return;
      }
      case ANodeKind::Chance: {
        if (an->preflop_exit) {
          if (an->children.empty()) {  // pure preflop tree: the exit is evaluated by equity
            n.kind = ANodeKind::Showdown;
            n.aux = showdown();
            g.nodes[idx] = n;
            return;
          }
          ChanceInfo ci{};
          ci.flop_deal = true;
          for (int c = 0; c < NUM_CARDS; ++c) ci.slot[c] = -1;
          double W = 0;
          for (auto& f : g.cfg.subset) W += f.weight;
          const double frac = 17296.0 / 22100.0;  // C(48,3) / C(52,3): flops compatible with two hands
          (void)frac;
          for (auto& f : g.cfg.subset) {
            ci.flops.push_back({static_cast<uint8_t>(f.cards[0]), static_cast<uint8_t>(f.cards[1]),
                                static_cast<uint8_t>(f.cards[2])});
            ci.fweight.push_back(static_cast<float>(f.weight / W));
          }
          if (g.flop_compat[0].empty()) g.compute_flop_compat();
          size_t k = ci.flops.size();
          n.aux = static_cast<uint32_t>(g.chances.size());
          n.num_children = static_cast<uint16_t>(k);
          n.first_child = static_cast<uint32_t>(g.nodes.size());
          auto flops = ci.flops;
          g.chances.push_back(std::move(ci));
          g.nodes.resize(g.nodes.size() + k);
          g.nodes[idx] = n;
          const ActionNode* child = an->children[0].get();
          for (size_t i = 0; i < k; ++i) {
            std::vector<int> fb = {flops[i][0], flops[i][1], flops[i][2]};
            fill(n.first_child + static_cast<uint32_t>(i), child, fb);
          }
          return;
        }
        ChanceInfo ci = next_cards(board);
        size_t k = ci.cards.size();
        n.aux = static_cast<uint32_t>(g.chances.size());
        n.num_children = static_cast<uint16_t>(k);
        n.first_child = static_cast<uint32_t>(g.nodes.size());
        g.chances.push_back(std::move(ci));
        g.nodes.resize(g.nodes.size() + k);
        g.nodes[idx] = n;
        const ActionNode* child = an->children[0].get();
        for (size_t i = 0; i < k; ++i) {
          board.push_back(g.chances[n.aux].cards[i]);
          fill(n.first_child + static_cast<uint32_t>(i), child, board);
          board.pop_back();
        }
        return;
      }
      case ANodeKind::Showdown:
        n.aux = showdown();
        g.nodes[idx] = n;
        return;
      case ANodeKind::Fold:
        g.nodes[idx] = n;
        return;
    }
  }
};

// Entry and group storage beyond the ShowdownBoard object itself.
// Each strength has a pair of end indices from each player's perspective.
uint64_t order_bytes(uint64_t entries, uint64_t groups) {
  return entries * sizeof(SdEntry) + groups * 4;
}
}  // namespace

uint64_t GameTree::estimate_orders() const {
  if (showdowns.empty()) return 0;
  const auto combined = showdown_hands();
  // Several boards per job to amortize the scheduling cost.
  constexpr size_t chunk = 16;
  std::vector<uint64_t> bytes((showdowns.size() + chunk - 1) / chunk);
  pool().parallel_for(static_cast<int>(bytes.size()), [&](int job) {
    const size_t first = static_cast<size_t>(job) * chunk;
    const size_t end = std::min(first + chunk, showdowns.size());
    uint64_t total = 0;
    for (size_t i = first; i < end; ++i) {
      const uint64_t mask = showdowns[i].mask;
      BoardOrder order(showdown_cards(mask).data());
      for (uint16_t c : combined) {
        if (combo_mask(c) & mask) continue;
        order.add(c);
      }
      total += showdown_board_bytes(mask) - sizeof(ShowdownBoard);
      total += order_bytes(0, 2 * order.group_count());
    }
    bytes[job] = total;
  });
  uint64_t sum = 0;
  for (uint64_t b : bytes) sum += b;
  return sum;
}

std::optional<GameTree::Estimate> GameTree::estimate(const GameConfig& c, std::string& err, bool predictive,
                                                      const PayoffModel& payoff, int plan) {
  GameTree t;
  t.set_payoff(payoff);
  t.allin_plan = plan;
  // Estimates always use a zero table limit. Which boards we keep
  // is therefore independent of the space taken by their hand lists.
  if (!t.prepare(c, err)) return std::nullopt;
  Filler f{t, use_isomorphism(t.cfg), {}, {}, {}};
  const auto records = f.count_records();
  t.plan_allins(false);
  // memory_bytes_for sees the row sizes, table plan and empty board
  // objects. Supply the missing node records and board contents here.
  const auto extra = records + t.estimate_orders();
  return Estimate{t.memory_bytes_for(false, predictive) + extra, t.memory_bytes_for(true, predictive) + extra};
}

bool GameTree::prepare(const GameConfig& c, std::string& err) {
  cfg = c;
  nodes.clear();
  chances.clear();
  showdowns.clear();
  showdown_index_.clear();
  allins.clear();
  allin_index_.clear();
  for (int p = 0; p < 2; ++p) {
    flop_compat[p].clear();
    flop_scale[p].clear();
  }
  regrets.clear();
  regrets.shrink_to_fit();
  strat.clear();
  strat.shrink_to_fit();
  combo_lock.clear();
  combo_lock_s.clear();
  incentives.clear();
  storage_floats = 0;
  node_floats = 0;
  round_key.clear();
  num_decisions = 0;
  checkdowns = 0;
  keep_sets.clear();
  keep_cand.clear();
  qoff.clear();
  storage_q = 0;
  storage_compact = 0;
  compact_rows = false;
  dec_board.clear();
  incomplete = false;

  int bl = static_cast<int>(cfg.board.size());
  if (cfg.preflop) {
    cfg.board.clear();
    bl = 0;
  } else if (bl < 3 || bl > 5) {
    err = "board must have 3, 4 or 5 cards";
    return false;
  }
  uint64_t bm = board_mask(cfg.board);
  for (int p = 0; p < 2; ++p) {
    hands[p].clear();
    init_reach[p].clear();
    local[p].assign(NUM_COMBOS, -1);
    for (int ci = 0; ci < NUM_COMBOS; ++ci) {
      float w = cfg.range[p][ci];
      // With union_hands, a hand only in the opponent's range is kept with reach 0: it
      // contributes nothing to anyone's values but gains a slot, so queries can report a
      // counterfactual value for it instead of a bare inf.
      bool keep = w > 0.0f || (cfg.union_hands && cfg.range[1 - p][ci] > 0.0f);
      if (!keep || (combo_mask(ci) & bm)) continue;
      local[p][ci] = static_cast<int32_t>(hands[p].size());
      hands[p].push_back(static_cast<uint16_t>(ci));
      init_reach[p].push_back(w);
    }
    if (hands[p].empty()) {
      err = std::string("range of ") + (p == 0 ? "OOP" : "IP") + " is empty";
      return false;
    }
    if (hands[p].size() > 65535) {
      err = "too many hands";
      return false;
    }
    for (int k = 0; k < 2; ++k) hcard[p][k].resize(hands[p].size());
    hands_with_card[p].assign(NUM_CARDS, {});
    for (size_t h = 0; h < hands[p].size(); ++h) {
      const Combo& cb = COMBOS[hands[p][h]];
      hcard[p][0][h] = cb.hi;
      hcard[p][1][h] = cb.lo;
      hands_with_card[p][cb.hi].push_back(static_cast<uint16_t>(h));
      hands_with_card[p][cb.lo].push_back(static_cast<uint16_t>(h));
    }
  }
  for (int p = 0; p < 2; ++p) {
    same_hand[p].assign(hands[p].size(), -1);
    for (size_t h = 0; h < hands[p].size(); ++h) same_hand[p][h] = local[1 - p][hands[p][h]];
  }
  same_hands = hands[0] == hands[1];
  // Symmetries that preserve the root board and both ranges.
  for (int pm = 0; pm < NUM_SUIT_PERMS; ++pm) {
    uint64_t img = 0;
    for (int cc : cfg.board) img |= card_bit(PERM_CARD[pm][cc]);
    bool ok = img == bm;
    for (int p = 0; p < 2 && ok; ++p)
      for (int ci = 0; ci < NUM_COMBOS && ok; ++ci)
        if (cfg.range[p][ci] != cfg.range[p][PERM_COMBO[pm][ci]]) ok = false;
    perm_ok[pm] = ok;
  }
  for (int p = 0; p < 2; ++p) {
    perm_hand[p].assign(NUM_SUIT_PERMS, {});
    for (int pm = 0; pm < NUM_SUIT_PERMS; ++pm) {
      if (!perm_ok[pm]) continue;
      auto& v = perm_hand[p][pm];
      v.resize(hands[p].size());
      for (size_t h = 0; h < hands[p].size(); ++h) v[h] = static_cast<uint16_t>(local[p][PERM_COMBO[pm][hands[p][h]]]);
    }
  }

  perm_all.clear();
  for (int pm = 0; pm < NUM_SUIT_PERMS; ++pm)
    if (perm_ok[pm]) perm_all.push_back(static_cast<uint8_t>(pm));

  ActionTreeParams ap;
  ap.board_len = bl;
  ap.eff_stack = cfg.eff_stack;
  ap.start_inv[0] = cfg.pot[0];
  ap.start_inv[1] = cfg.pot[1];
  ap.dead = cfg.pot[2];
  aroot = build_action_tree(ap, cfg.lines, err);
  if (!aroot) return false;
  smart_turns = false;
  if (bl == 3 && cfg.river_sizing != RiverSizing::Full) {
    smart_turns = simplify_rivers(*aroot, cfg.eff_stack, cfg.river_sizing);
    if (cfg.geometric_turns) smart_turns |= simplify_turns(*aroot, cfg.eff_stack);
    if (!cfg.rare_lines.empty()) smart_turns |= simplify_rare_lines(*aroot, cfg.eff_stack, cfg.rare_lines);
  }
  if (!smart_turns) cfg.river_sizing = RiverSizing::Full;
  schematic_roots.clear();
  if (cfg.full_preflop()) {
    if (cfg.subset.empty()) {
      err = "no flop subset available";
      return false;
    }
    // Attach a schematic postflop tree to every preflop exit.
    std::vector<ActionNode*> all;
    index_action_tree(aroot.get(), all);
    for (ActionNode* x : all) {
      if (!x->preflop_exit) continue;
      const Schematic* sch = nullptr;
      for (auto& s : cfg.schematics)
        if (s.exit_line == x->line) sch = &s;
      // An exit without a schematic stays a pure preflop exit, evaluated by exact equity (the Filler's
      // childless case), as Pio 3.10.1 does: its add_all_flops accepts missing schematics and shows
      // those exits as END_NODE (#306).
      if (!sch) continue;
      ActionTreeParams sp;
      sp.board_len = 3;
      sp.eff_stack = sch->eff_stack;
      sp.start_inv[0] = sch->pot[0];
      sp.start_inv[1] = sch->pot[1];
      sp.dead = sch->pot[2];
      // The schematic's pot stands for the preflop chips: its per-player chips are
      // investments that payoffs subtract and its dead money is free, exactly as Pio takes
      // set_pot literally. (For whole-hand chips, give each player's preflop investment in
      // set_pot, e.g. `set_pot 100 100 0` after a 3-bet to 100.)
      // Like Pio, the schematic's set_pot is taken literally: its per-player chips are investments that
      // payoffs subtract, its dead money is free money. (For whole-hand chips, give each player's
      // preflop investment in set_pot, e.g. `set_pot 100 100 0` after a 3-bet to 100.)
      auto sroot = build_action_tree(sp, sch->lines, err);
      if (!sroot) return false;
      x->children.push_back(std::move(sroot));
    }
  }
  index_action_tree(aroot.get(), anodes);
  fill_term_pay();

  return true;
}

bool GameTree::build(const GameConfig& c, std::string& err, bool allocate) {
  if (!prepare(c, err)) return false;
  nodes.reserve(1024);
  nodes.resize(1);
  std::vector<int> board = cfg.board;
  Filler f{*this, use_isomorphism(cfg), {}, {}, {}};
  f.reserve(board);
  f.fill(0, aroot.get(), board);
  if (storage_floats == node_floats) std::vector<uint32_t>().swap(round_key);  // no shared row: n.storage is the key
  rank_showdown_boards(0);
  plan_allins();
  select_rows(false);
  if (allocate) allocate_storage();
  return true;
}

void GameTree::select_rows(bool compact) {
  compact_rows = compact && PIO_COMPACT_ROWS && !keep_sets.empty();
  for (KeepSet& ks : keep_sets)
    for (int p = 0; p < 2; ++p) {
      ks.keep[p].clear();
      ks.bits[p].clear();
      if (!compact_rows) continue;
      const size_t H = hands[p].size();
      ks.bits[p].assign((H + 31) / 32, 0u);
      for (size_t h = 0; h < H; ++h) {
        const int c0 = hcard[p][0][h], c1 = hcard[p][1][h];
        if (c0 == ks.card[0] || c1 == ks.card[0] || c0 == ks.card[1] || c1 == ks.card[1]) continue;
        ks.keep[p].push_back(static_cast<uint16_t>(h));
        ks.bits[p][h / 32] |= 1u << (h % 32);
      }
      if (ks.keep[p].size() != ks.kept[p]) {  // the build's count is what the layout uses: never differ
        select_rows(false);
        return;
      }
    }
  qoff.clear();
  if (compact_rows) qoff.resize(num_decisions);
  storage_q = 0;
  uint64_t shared_q[2] = {UINT64_MAX, UINT64_MAX};  // the one-action decisions' full row (#567)
  for (GNode& n : nodes) {
    if (n.kind != ANodeKind::Decision) continue;
    n.pad = compact_rows ? keep_cand[n.aux] : 0;
    if (!compact_rows) continue;
    if (shares_row(n)) {
      if (shared_q[n.player] == UINT64_MAX) {
        shared_q[n.player] = storage_q;
        storage_q += stored_size(n);
      }
      qoff[n.aux] = shared_q[n.player];
      continue;
    }
    qoff[n.aux] = storage_q;
    storage_q += stored_size(n);
  }
  if (!compact_rows) storage_q = storage_floats;
}

namespace {
// Each hand has one byte per runout. A fixed board has at most 91
// rank pairs, plus at most 1 + 13 + 78 flush values from zero, one or
// two cards of the only suit that can make a flush. Zero on the left
// and 255 on the right make a blocked hand or unused column score zero.
template <int B, class E, class T>
void fill_allin_table(const GameTree& g, const AllinRunouts& ar, std::vector<E>& e2, std::vector<T>& triangle) {
  static_assert(B * 2 <= UINT8_MAX);
  using Row = std::array<uint8_t, B>;
  const int H0 = g.num_hands(0), H1 = g.num_hands(1);
  const int blocks = (ar.runouts + B - 1) / B;
  Row missing{};
  missing.fill(UINT8_MAX);
  std::vector<Row> oop(blocks * H0), ip(blocks * H1, missing);
  std::vector<uint16_t> combined;
  std::vector<std::array<int, 5>> boards;
  if (ar.boards.empty()) {
    // Without stored boards, rank a hand just once even if both players have it.
    combined.reserve(std::min(NUM_COMBOS, H0 + H1));
    for (int c = 0; c < NUM_COMBOS; ++c)
      if (g.local[0][c] >= 0 || g.local[1][c] >= 0) combined.push_back(static_cast<uint16_t>(c));
    boards.reserve(ar.runouts);
    for_each_runout(ar, [&](const std::vector<int>& board) {
      std::copy(board.begin(), board.end(), boards.emplace_back().begin());
    });
  }
  auto rank = [&](int part) {
    const int first = part * B;
    const int count = std::min<int>(B, ar.runouts - first);
    Row* left = oop.data() + part * H0;
    Row* right = ip.data() + part * H1;
    for (int k = 0; k < count; ++k) {
      if (!ar.boards.empty()) {
        uint8_t value = 0;
        const auto& sb = g.showdowns[ar.boards[first + k]];
        int i = 0, j = 0;
        for (auto [a, b] : sb.groups[0]) {
          ++value;
          while (i < a) left[sb.ent[0][i++].idx][k] = value;
          while (j < b) right[sb.ent[1][j++].idx][k] = value;
        }
      } else {
        const auto& cards = boards[first + k];
        uint64_t mask = 0;
        for (int card : cards) mask |= card_bit(card);
        BoardOrder order(cards.data());
        for (uint16_t c : combined)
          if (!(combo_mask(c) & mask)) order.add(c);
        order.for_each_rank([&](uint16_t c, uint8_t rank) {
          const int h = g.local[0][c], o = g.local[1][c];
          if (h >= 0) left[h][k] = rank;
          if (o >= 0) right[o][k] = rank;
        });
      }
    }
  };
  pool().parallel_for(blocks, rank);

  // A compact table needs only the live hands below the diagonal.
  // Accumulate a single row in local hand order and pack it on the way out.
  const bool tri = g.compact_tables();
  const int rows = tri ? static_cast<int>(ar.live.size()) : H0;
  if (tri) triangle.resize(rows * (rows - 1) / 2);
  else e2.assign(static_cast<size_t>(H0) * H1, 0);
  auto fill = [&](int i) {
    if (tri && i == 0) return;
    const int h = tri ? ar.live[i] : i;
    const int limit = tri ? h : H1;
    E buffer[NUM_COMBOS];
    E* row = tri ? buffer : e2.data() + static_cast<size_t>(h) * H1;
    if (tri) std::fill_n(buffer, limit, E{});
    for (int part = 0; part < blocks; ++part) {
      const Row& left = oop[part * H0 + h];
      const Row* right = ip.data() + part * H1;
      for (int o = 0; o < limit; ++o) {
        uint8_t add = 0;
        for (int k = 0; k < B; ++k) {
          const auto x = left[k], y = right[o][k];
          add += (x > y) + (x >= y);  // two per win, one per tie
        }
        row[o] = static_cast<E>(row[o] + add);
      }
    }
    // For disjoint pairs, subtracting valid converts twice the win
    // count plus ties to wins minus losses. Shared cards always score 0.
    for (int k = 0; k < 2; ++k)
      for (uint16_t o : g.hands_with_card[1][g.hcard[0][k][h]]) row[o] = tri ? static_cast<E>(ar.valid) : 0;
    if (tri) {
      T* dest = triangle.data() + i * (i - 1) / 2;
      for (int j = 0; j < i; ++j) dest[j] = static_cast<T>(row[ar.live[j]] - ar.valid);
    }
  };
  // Scheduling individual rows costs more than it saves on turn
  // tables and small ranges. Different tables already run in parallel.
  if (blocks > 1 && H0 * H1 >= 65536) pool().parallel_for(rows, fill);
  else
    for (int i = 0; i < rows; ++i) fill(i);
}

}  // namespace

void GameTree::build_allin_tables() {
  const int H0 = num_hands(0), H1 = num_hands(1);
  const bool tri = compact_tables();
  const bool wide_postflop = !cfg.preflop && H0 * H1 >= 64 * 1024;
  auto eligible = [&](const AllinRunouts& ar) {
    return ar.cards.size() == 3 && ((tri && ar.boards.empty()) || wide_postflop);
  };
  bool need_device = false;
  std::vector<uint32_t> todo;
  bool built = false;
  for (uint32_t i = 0; i < allins.size(); ++i) {
    if (!allins[i].table) continue;
    todo.push_back(i);
    if (eligible(allins[i])) need_device = true;
    built |= allins[i].built();
  }
  if (todo.empty() || built) return;
  const bool use_gpu = need_device && (gpu_tables.has_value() ? *gpu_tables && gpu_available() : gpu_preferred());
  std::function<void(int)> fn = [&](int k) {
    AllinRunouts& ar = allins[todo[static_cast<size_t>(k)]];
    ar.valid = static_cast<int>(std::lround(1.0 / static_cast<double>(ar.scale)));
    const bool small = ar.runouts <= 127;  // 2 * 127 fits uint8
    if (tri) {
      uint64_t mask = 0;
      for (uint8_t card : ar.cards) mask |= card_bit(card);
      ar.live.clear();
      for (int h = 0; h < H0; ++h)
        if (!(combo_mask(hands[0][h]) & mask)) ar.live.push_back(static_cast<uint16_t>(h));
    }
    if (use_gpu && eligible(ar)) {
      std::vector<std::array<uint32_t, 4>> boards;
      boards.reserve(ar.runouts);
      for_each_runout(ar, [&](const std::vector<int>& cards) {
        std::array<uint32_t, 4> suits{};
        for (int card : cards) suits[card & 3] |= 1u << (card >> 2);
        boards.push_back(suits);
      });
      try {
        gpu_flop_table(*this, ar, boards);
        return;
      } catch (const std::exception&) {
        if (tri) throw;
      }
    }
    if (small) fill_allin_table<48>(*this, ar, ar.e2b, ar.tri8);
    else fill_allin_table<96>(*this, ar, ar.e2, ar.tri16);
  };
  pool().parallel_for(static_cast<int>(todo.size()), fn);
}

uint64_t GameTree::memory_bytes_for(bool compress, bool with_preds, bool compact) const {
  const uint64_t q = compact && PIO_COMPACT_ROWS && !keep_sets.empty() ? storage_compact : storage_floats;
  uint64_t b = compress ? q * 4 + num_decisions * (8 + sizeof(uint64_t)) : storage_floats * sizeof(float) * 2;
  // Predictive CFR's `preds` is never compressed and is allocated after the build, so the
  // pre-allocation check has to be told about it (#98).
  if (with_preds || !preds.empty()) b += storage_floats * sizeof(float);
  b += index_bytes(nodes.size(), dec_board.size(), round_key.size(), chances.size());
  for (auto& s : showdowns)
    b += order_bytes(s.ent[0].size() + s.ent[1].size(), s.groups[0].size() + s.groups[1].size()) + sizeof(ShowdownBoard);
  for (auto& a : allins)
    if (a.table) b += allin_table_bytes(a);  // built by allocate_storage, counted before as after
  return b;
}

void GameTree::allocate_storage() {
  // The all-in outcome tables belong with the storage: built only for a tree that will be solved,
  // not for estimate_tree's throwaway build or a build the memory check rejects (#185 review).
  build_allin_tables();
  allocate_strategy_storage();
}

void GameTree::allocate_strategy_storage() {
  regrets.clear();
  regrets.shrink_to_fit();
  strat.clear();
  strat.shrink_to_fit();
  regrets_q.clear();
  regrets_q.shrink_to_fit();
  strat_q.clear();
  strat_q.shrink_to_fit();
  // resize() on an empty ZVec is a fresh calloc: zero pages, committed only when touched.
  if (compressed) {
    regrets_q.resize(storage_q);
    strat_q.resize(storage_q);
    rscale.assign(num_decisions, 0.0f);
    sscale.assign(num_decisions, 0.0f);
  } else {
    regrets.resize(storage_floats);
    strat.resize(storage_floats);
  }
}

void GameTree::decompress() {
  if (!compressed) return;
  regrets.resize(storage_floats);
  strat.resize(storage_floats);
  for (const GNode& n : nodes) {
    if (n.kind != ANodeKind::Decision) continue;
    decode_rows(n, regrets_q.data() + qo(n), rscale[n.aux], regrets.data() + n.storage);
    decode_rows(n, strat_q.data() + qo(n), sscale[n.aux], strat.data() + n.storage);
  }
  compressed = false;
  regrets_q.clear();
  regrets_q.shrink_to_fit();
  strat_q.clear();
  strat_q.shrink_to_fit();
}

void GameTree::clear_storage() {
  lazy.reset();  // everything is zero now: nothing left to read from a save file
  std::fill(regrets.begin(), regrets.end(), 0.0f);
  std::fill(strat.begin(), strat.end(), 0.0f);
  std::fill(preds.begin(), preds.end(), 0.0f);
  std::fill(regrets_q.begin(), regrets_q.end(), int16_t(0));
  std::fill(strat_q.begin(), strat_q.end(), uint16_t(0));
  std::fill(rscale.begin(), rscale.end(), 0.0f);
  std::fill(sscale.begin(), sscale.end(), 0.0f);
}

// 16-bit rows (compact or full, #239) -> the node's full A x H floats; dropped hands read 0 (+0, like a
// stored 0 times a scale >= 0).
template <class Q>
void GameTree::decode_rows(const GNode& n, const Q* q, float s, float* out) const {
  const uint16_t* k = keep_of(n);
  if (!k) {
    const size_t len = node_size(n);
    for (size_t i = 0; i < len; ++i) out[i] = static_cast<float>(q[i]) * s;
    return;
  }
#if PIO_COMPACT_ROWS_AVX512
  // Expand-load 32 kept values at a time into their hands' lanes (dropped hands 0), then convert like
  // the loop above: int -> float, times s (the same single multiply, so the same floats).
  const size_t H = hands[n.player].size();
  const uint32_t* bits = keep_bits(n);
  const __m512 sv = _mm512_set1_ps(s);
  const Q* src = q;  // the rows are consecutive, each popcount(bits) = row_len values long
  for (size_t a = 0; a < n.num_children; ++a) {
    float* o = out + a * H;
    for (size_t h = 0; h < H; h += 32) {
      const __mmask32 m = bits[h / 32];
      const __m512i v = expand32(m, src);
      src += __builtin_popcount(m);
      const __m256i v0 = _mm512_castsi512_si256(v), v1 = _mm512_extracti64x4_epi64(v, 1);
      __m512i w0, w1;
      if constexpr (std::is_signed_v<Q>) {
        w0 = _mm512_cvtepi16_epi32(v0);
        w1 = _mm512_cvtepi16_epi32(v1);
      } else {
        w0 = _mm512_cvtepu16_epi32(v0);
        w1 = _mm512_cvtepu16_epi32(v1);
      }
      const size_t rem = H - h;
      const __mmask16 m0 = rem >= 16 ? 0xffff : static_cast<__mmask16>((1u << rem) - 1);
      const __mmask16 m1 = rem >= 32 ? 0xffff : rem > 16 ? static_cast<__mmask16>((1u << (rem - 16)) - 1) : 0;
      _mm512_mask_storeu_ps(o + h, m0, _mm512_mul_ps(_mm512_cvtepi32_ps(w0), sv));
      if (m1) _mm512_mask_storeu_ps(o + h + 16, m1, _mm512_mul_ps(_mm512_cvtepi32_ps(w1), sv));
    }
  }
#elif PIO_COMPACT_ROWS_NEON
  // 8 hands at a time: a table lookup puts the kept values in their lanes (0 elsewhere), then the loop
  // below's single multiply. A block whose 16-byte read would pass the node's last value goes one by one.
  (void)k;
  const size_t H = hands[n.player].size();
  const uint32_t* bits = keep_bits(n);
  const Q* src = q;
  const Q* const end = q + static_cast<size_t>(n.num_children) * row_len(n);
  for (size_t a = 0; a < n.num_children; ++a) {
    float* o = out + a * H;
    for (size_t h = 0; h < H; h += 8) {
      const unsigned m = (bits[h / 32] >> (h % 32)) & 0xffu;
      const size_t rem = H - h;
      if (rem >= 8 && end - src >= 8) {
        const uint16x8_t v = expand8(m, src);
        float32x4_t lo, hi;
        if constexpr (std::is_signed_v<Q>) {
          const int16x8_t w = vreinterpretq_s16_u16(v);
          lo = vcvtq_f32_s32(vmovl_s16(vget_low_s16(w)));
          hi = vcvtq_f32_s32(vmovl_s16(vget_high_s16(w)));
        } else {
          lo = vcvtq_f32_u32(vmovl_u16(vget_low_u16(v)));
          hi = vcvtq_f32_u32(vmovl_u16(vget_high_u16(v)));
        }
        vst1q_f32(o + h, vmulq_n_f32(lo, s));
        vst1q_f32(o + h + 4, vmulq_n_f32(hi, s));
        src += __builtin_popcount(m);
      } else {
        for (size_t i = 0; i < 8 && i < rem; ++i) o[h + i] = (m >> i) & 1 ? static_cast<float>(*src++) * s : 0.0f;
      }
    }
  }
#else
  const size_t H = hands[n.player].size(), L = row_len(n);
  for (size_t a = 0; a < n.num_children; ++a) {
    float* o = out + a * H;
    const Q* qa = q + a * L;
    std::fill(o, o + H, 0.0f);
    for (size_t j = 0; j < L; ++j) o[k[j]] = static_cast<float>(qa[j]) * s;
  }
#endif
}
template void GameTree::decode_rows<int16_t>(const GNode&, const int16_t*, float, float*) const;
template void GameTree::decode_rows<uint16_t>(const GNode&, const uint16_t*, float, float*) const;

// Compact nodes encode with their usual full-row loops into this per-thread buffer, then compress_rows
// keeps the kept hands' values: the arithmetic is the full-row code's, by construction.
template <class Q>
static Q* full_rows_tmp(size_t len) {
  thread_local std::vector<Q> buf;
  if (buf.size() < len) buf.resize(len);
  return buf.data();
}

// A node's full 16-bit rows -> its compact stored rows (q[a * L + j] = full[a * H + keep[j]]).
template <class Q>
static void compress_rows(const GameTree& g, const GNode& n, const Q* full, Q* q) {
  const size_t H = g.hands[n.player].size();
#if PIO_COMPACT_ROWS_AVX512
  const uint32_t* bits = g.keep_bits(n);
  for (size_t a = 0; a < n.num_children; ++a) {
    const Q* src = full + a * H;
    for (size_t h = 0; h < H; h += 32) {
      const __mmask32 m = bits[h / 32];
      const size_t rem = H - h;
      q += compress32(m, _mm512_maskz_loadu_epi16(low_bits32(static_cast<int>(rem)), src + h), q);
    }
  }
#elif PIO_COMPACT_ROWS_NEON
  // 8 hands at a time, packed by a table lookup into 16 bytes at q, of which the next block overwrites what
  // is past its kept values. A block whose store would pass the node's last value goes one by one, so no
  // other node's rows are touched.
  const uint32_t* bits = g.keep_bits(n);
  Q* const end = q + static_cast<size_t>(n.num_children) * g.row_len(n);
  for (size_t a = 0; a < n.num_children; ++a) {
    const Q* src = full + a * H;
    for (size_t h = 0; h < H; h += 8) {
      const unsigned m = (bits[h / 32] >> (h % 32)) & 0xffu;
      const size_t rem = H - h;
      if (rem >= 8 && end - q >= 8) {
        vst1q_u16(reinterpret_cast<uint16_t*>(q), compress8(m, vld1q_u16(reinterpret_cast<const uint16_t*>(src + h))));
        q += __builtin_popcount(m);
      } else {
        for (size_t i = 0; i < 8 && i < rem; ++i)
          if ((m >> i) & 1) *q++ = src[h + i];
      }
    }
  }
#else
  const uint16_t* k = g.keep_of(n);
  const size_t L = g.row_len(n);
  for (size_t a = 0; a < n.num_children; ++a)
    for (size_t j = 0; j < L; ++j) q[a * L + j] = full[a * H + k[j]];
#endif
}

const float* GameTree::regrets_ro(const GNode& n, float* scratch) const {
  ensure_loaded(n);
  if (!compressed) return regrets.data() + n.storage;
  decode_rows(n, regrets_q.data() + qo(n), rscale[n.aux], scratch);
  return scratch;
}

const float* GameTree::strat_ro(const GNode& n, float* scratch) const {
  ensure_loaded(n);
  if (!compressed) return strat.data() + n.storage;
  decode_rows(n, strat_q.data() + qo(n), sscale[n.aux], scratch);
  return scratch;
}

namespace {
// #567: what regrets_rw / strat_rw hand out for a decision with one action, whose rows are shared and must
// stay zero: a per-thread copy of those zeros that the caller may overwrite. Its commit stores nothing.
float* shared_row_sink(int which, size_t len, float* scratch) {
  thread_local std::vector<float> sink[2];
  if (!scratch) {
    sink[which].resize(len);
    scratch = sink[which].data();
  }
  std::fill_n(scratch, len, 0.0f);
  return scratch;
}
}  // namespace

float* GameTree::regrets_rw(const GNode& n, float* scratch) {
  ensure_loaded(n);
  if (shares_row(n)) return shared_row_sink(0, node_size(n), scratch);
  if (!compressed) return regrets.data() + n.storage;
  regrets_ro(n, scratch);
  return scratch;
}

float* GameTree::strat_rw(const GNode& n, float* scratch) {
  ensure_loaded(n);
  if (shares_row(n)) return shared_row_sink(1, node_size(n), scratch);
  if (!compressed) return strat.data() + n.storage;
  strat_ro(n, scratch);
  return scratch;
}

void GameTree::regrets_commit(const GNode& n, const float* data, float maxabs) {
  if (!compressed) return;
  ensure_loaded(n);
  regrets_store(n, data, maxabs);
}

// Use the same sign mask as the strategy maximum. Negative entries, even a
// negative NaN in an unfinished stream, must contribute exactly zero.
static float nonnegative_sum(float x) {
  return std::bit_cast<float>(nonneg_bits(x));
}

// A finite, positive maximum can be so small that the float multiplier
// overflows. Multiply first in double so even zero and half steps round
// correctly. The stored scale and layout are the same as for ordinary rows.
template <class Q>
static void store_tiny_row(const GameTree& g, const GNode& n, const float* data, float peak, Q* q) {
  const size_t len = g.node_size(n);
  Q* dst = g.keep_of(n) ? full_rows_tmp<Q>(len) : q;
  for (size_t i = 0; i < len; ++i) {
    const double x = std::is_unsigned_v<Q> ? nonnegative_sum(data[i]) : data[i];
    dst[i] = static_cast<Q>(std::round(x * std::numeric_limits<Q>::max() / peak));
  }
  if (dst != q) compress_rows(g, n, dst, q);
}

void GameTree::regrets_store(const GNode& n, const float* data, float maxabs) {
  if (shares_row(n)) return;
  const size_t len = node_size(n);
  float m = maxabs;
  if (m < 0) {
    uint32_t mb = 0;
    for (size_t i = 0; i < len; ++i) mb = std::max(mb, abs_bits(data[i]));
    m = std::bit_cast<float>(mb);
  }
  int16_t* q = regrets_q.data() + qo(n);
  if (!(m > 0) || !std::isfinite(m)) {
    rscale[n.aux] = 0;
    std::fill(q, q + stored_size(n), int16_t(0));
    return;
  }
  rscale[n.aux] = m / 32767.0f;
  const float inv = 32767.0f / m;
  if (!std::isfinite(inv)) [[unlikely]] return store_tiny_row(*this, n, data, m, q);
  const bool compact = keep_of(n) != nullptr;
  int16_t* dst = compact ? full_rows_tmp<int16_t>(len) : q;
  for (size_t i = 0; i < len; ++i) {
    float x = data[i] * inv;
    dst[i] = static_cast<int16_t>(x + (x >= 0.0f ? 0.5f : -0.5f));
  }
  if (compact) compress_rows(*this, n, dst, q);
}

// The kRoundTable points (k + 0.5) / kRoundTable of [0, 1) in a fixed shuffled order, repeated once so a
// block of up to kRoundTable reads never wraps. An exact grid, not random draws: a table of random
// draws has a fixed empirical bias (4096 draws: about 5% in the share above 0.9), which every rounding
// would then inherit; the grid's bias is at most half a grid step.
static const float* rounding_uniforms() {
  static const std::vector<float> t = [] {
    constexpr size_t N = GameTree::kRoundTable;
    std::vector<float> v(2 * N);
    for (size_t k = 0; k < N; ++k) v[k] = (static_cast<float>(k) + 0.5f) / static_cast<float>(N);
    uint64_t s = 0x243F6A8885A308D3ull;
    for (size_t k = N - 1; k > 0; --k) {  // Fisher-Yates with splitmix64
      s += 0x9E3779B97F4A7C15ull;
      uint64_t z = s;
      z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
      z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
      z ^= z >> 31;
      std::swap(v[k], v[z % (k + 1)]);
    }
    for (size_t k = 0; k < N; ++k) v[k + N] = v[k];
    return v;
  }();
  return t.data();
}

void GameTree::ensure_combo_lock_copies() {
  if (!compressed) return;
  std::vector<float> buf;
  for (auto& [ni, mask] : combo_lock) {
    if (combo_lock_s.count(ni) || ni >= nodes.size()) continue;
    const GNode& n = nodes[ni];
    buf.resize(node_size(n));
    const float* s = strat_ro(n, buf.data());
    combo_lock_s[ni].assign(s, s + node_size(n));
  }
}

void GameTree::strat_commit(const GNode& n, const float* data, float maxval) {
  if (!compressed || shares_row(n)) return;
  ensure_loaded(n);
  const size_t len = node_size(n);
  std::vector<float> fixed;
  if (n.flags & GF_COMBO_LOCKED) {
    // locked entries from their exact copy, not re-rounded from last iteration's quantized value (#380)
    const size_t ni = static_cast<size_t>(&n - nodes.data());
    auto c = ni < nodes.size() ? combo_lock_s.find(static_cast<uint32_t>(ni)) : combo_lock_s.end();
    auto mk = ni < nodes.size() ? combo_lock.find(static_cast<uint32_t>(ni)) : combo_lock.end();
    if (c != combo_lock_s.end() && mk != combo_lock.end() && c->second.size() == len) {
      const size_t H = hands[n.player].size();
      fixed.assign(data, data + len);
      for (size_t h = 0; h < H && h < mk->second.size(); ++h)
        if (mk->second[h])
          for (size_t a = 0; a < static_cast<size_t>(n.num_children); ++a) fixed[a * H + h] = c->second[a * H + h];
      data = fixed.data();
      maxval = -1.0f;
    }
  }
  float m = maxval;
  if (m < 0) {
    uint32_t mb = 0;
    for (size_t i = 0; i < len; ++i) mb = std::max(mb, nonneg_bits(data[i]));
    m = std::bit_cast<float>(mb);
  }
  uint16_t* q = strat_q.data() + qo(n);
  if (!(m > 0) || !std::isfinite(m)) {
    sscale[n.aux] = 0;
    std::fill(q, q + stored_size(n), uint16_t(0));
    return;
  }
  sscale[n.aux] = m / 65535.0f;
  float inv = 65535.0f / m;
  if (!std::isfinite(inv)) [[unlikely]] {
    // Shift both operands by the same power of two. Even the smallest positive
    // float then has a finite multiplier. Keep the original scale and draws.
    constexpr float shift = 0x1p64f;
    float* scaled = full_rows_tmp<float>(len);
    for (size_t i = 0; i < len; ++i) scaled[i] = nonnegative_sum(data[i]) * shift;
    data = scaled;
    inv = 65535.0f / (m * shift);
  }
  // Stochastic rounding (see round_seed): floor(x + u), u uniform in [0, 1) read from a fixed table of
  // uniforms at an offset that a hash of the node's slot and the iteration's seed picks.
  const float* U = rounding_uniforms();
  uint32_t h = (round_key.empty() ? static_cast<uint32_t>(n.storage) : round_key[n.aux]) * 0x9E3779B1u ^ round_seed;
  h ^= h >> 16;
  h *= 0x85EBCA6Bu;
  h ^= h >> 13;
  h *= 0xC2B2AE35u;
  h ^= h >> 16;
  // Compact rows (#239) round in full-row order too, so every value draws the uniform it always drew.
  const bool compact = keep_of(n) != nullptr;
  uint16_t* dst = compact ? full_rows_tmp<uint16_t>(len) : q;
  size_t i = 0;
  while (i < len) {
    const size_t start = (h + i) & (kRoundTable - 1), blk = std::min(len - i, kRoundTable);
    const float* u = U + start;
    for (size_t k = 0; k < blk; ++k)
      dst[i + k] = static_cast<uint16_t>(std::min(65535.0f, std::max(0.0f, data[i + k]) * inv + u[k]));
    i += blk;
  }
  if (compact) compress_rows(*this, n, dst, q);
}

void GameTree::strat_store(const GNode& n, const float* data, float maxval) {
  if (shares_row(n)) return;
  const size_t len = node_size(n);
  float m = maxval;
  if (m < 0) {
    uint32_t mb = 0;
    for (size_t i = 0; i < len; ++i) mb = std::max(mb, nonneg_bits(data[i]));
    m = std::bit_cast<float>(mb);
  }
  uint16_t* q = strat_q.data() + qo(n);
  if (!(m > 0) || !std::isfinite(m)) {
    sscale[n.aux] = 0;
    std::fill(q, q + stored_size(n), uint16_t(0));
    return;
  }
  sscale[n.aux] = m / 65535.0f;
  const float inv = 65535.0f / m;
  if (!std::isfinite(inv)) [[unlikely]] return store_tiny_row(*this, n, data, m, q);
  const bool compact = keep_of(n) != nullptr;
  uint16_t* dst = compact ? full_rows_tmp<uint16_t>(len) : q;
  for (size_t i = 0; i < len; ++i) dst[i] = static_cast<uint16_t>(nonnegative_sum(data[i]) * inv + 0.5f);
  if (compact) compress_rows(*this, n, dst, q);
}

StreetSegments GameTree::street_segments() const {
  StreetSegments r;
  r.node_seg.assign(nodes.size(), UINT32_MAX);
  if (nodes.empty()) return r;
  // Depth-first from the root; a decision node reached from a chance node starts a new segment.
  std::vector<std::pair<uint32_t, uint32_t>> st{{0u, UINT32_MAX}};  // (node, segment of its parent decision)
  while (!st.empty()) {
    auto [ni, ps] = st.back();
    st.pop_back();
    const GNode& n = nodes[ni];
    uint32_t seg = UINT32_MAX;
    if (n.kind == ANodeKind::Decision) {
      seg = ps;
      if (seg == UINT32_MAX) {
        seg = static_cast<uint32_t>(r.segs.size());
        r.segs.emplace_back();
      }
      r.node_seg[ni] = seg;
      r.segs[seg].push_back(ni);
    } else if (n.kind != ANodeKind::Chance) {
      continue;
    }
    for (int k = n.num_children - 1; k >= 0; --k) st.push_back({n.first_child + static_cast<uint32_t>(k), seg});
  }
  return r;
}

void GameTree::lazy_touch(uint32_t node) const {
  LazyStore& L = *lazy;
  const uint32_t s = L.seg.node_seg[node];
  if (s == UINT32_MAX || L.loaded[s].load(std::memory_order_acquire)) return;
  std::unique_ptr<LazyStore::Reader> reader;
  L.touch(*this, s, reader);
}

void LazyStore::touch(const GameTree& tree, uint32_t s, std::unique_ptr<Reader>& reader) {
  std::lock_guard<std::mutex> g(mu[s % 64]);
  if (loaded[s].load(std::memory_order_relaxed)) return;
  try {
    if (!reader) reader = open(tree, *this);
    reader->read(s);
  } catch (const std::exception& e) {
    // Leave the segment unloaded (zeros for now, retried on next access) and report via take_lazy_error.
    reader.reset();
    std::lock_guard<std::mutex> eg(err_mu);
    if (!failed.exchange(true)) error = e.what();
    return;
  } catch (...) {  // nothing may escape into a pool worker (#360)
    reader.reset();
    std::lock_guard<std::mutex> eg(err_mu);
    if (!failed.exchange(true)) error = "segment read failed";
    return;
  }
  loaded[s].store(1, std::memory_order_release);
  remaining.fetch_sub(1);
}

bool GameTree::take_lazy_error(std::string& err) {
  if (!lazy || !lazy->failed.load()) return false;
  std::lock_guard<std::mutex> eg(lazy->err_mu);
  err = lazy->error;
  lazy->failed = false;
  return true;
}

bool GameTree::load_all(std::string& err, size_t max_readers) {
  if (!lazy) return true;
  LazyStore& L = *lazy;
  // Each worker reuses a reader for runs of adjacent segments. Short runs
  // balance large members, and a limit of 31 spreads the starts across mu[64].
  const size_t n = L.seg.segs.size();
  const size_t threads = std::clamp<size_t>(max_readers, 1, pool().threads());
  const int jobs = static_cast<int>(std::min(L.remaining.load(), threads));
  const size_t chunk = std::clamp<size_t>(n / (4 * threads), 1, 31);
  std::atomic<size_t> next{0};
  pool().parallel_for(jobs, [&](int) {
    std::unique_ptr<LazyStore::Reader> reader;
    for (;;) {
      const size_t begin = next.fetch_add(chunk, std::memory_order_relaxed);
      if (begin >= n) return;
      const size_t end = std::min(n, begin + chunk);
      for (size_t s = begin; s < end; ++s) {
        if (!L.loaded[s].load(std::memory_order_acquire)) L.touch(*this, static_cast<uint32_t>(s), reader);
      }
    }
  });
  if (take_lazy_error(err)) return false;
  lazy.reset();
  return true;
}

}  // namespace pio
