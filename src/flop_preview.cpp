#include "flop_preview.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <numeric>

#include "parallel.hpp"
#include "solver.hpp"

namespace pio {
namespace {

constexpr int kRiver = 32;              // strength steps of a river hand
constexpr float kRare = 1e-4f;          // a line the opponent takes with less of its range than this is not walked
constexpr double kAlpha = 1.5, kGamma = 6;  // DCFR's exponents; negative regrets halve each iteration (beta 0)

// The betting tree, cards left out. Children are contiguous.
struct Node {
  ANodeKind kind;
  uint8_t player = 0;
  int actions = 0, first = 0;
  int row = -1;       // decision: its first action's row in its street's tables
  int exit = -1;      // a flop or turn line that ends: its index in Street exits
  int root = -1;      // such an exit with cards to come and betting: the next street's first node,
  int end = -1;       // and one past the last of its nodes, which are contiguous
  float w[2] = {}, l[2] = {}, t[2] = {};  // what each player gets: winning (or, a fold), losing, tying
};

struct Exit {
  int node;
  int turn_first = 0, turn_last = 0;  // a flop exit: its turn exits
};

inline uint32_t mix(uint32_t h) {
  h ^= h >> 16; h *= 0x85EBCA6Bu; h ^= h >> 13; h *= 0xC2B2AE35u; h ^= h >> 16;
  return h;
}

// Regret matching over rows [actions][width].
void match(const float* r, float* s, int actions, int width) {
  float sum[NUM_COMBOS];
  std::fill_n(sum, width, 0.f);
  for (int a = 0; a < actions; ++a)
    for (int i = 0; i < width; ++i) {
      const float x = std::max(0.f, r[a * width + i]);
      s[a * width + i] = x;
      sum[i] += x;
    }
  const float even = 1.f / static_cast<float>(actions);
  for (int i = 0; i < width; ++i) sum[i] = sum[i] > 0.f ? 1.f / sum[i] : 0.f;
  for (int a = 0; a < actions; ++a)
    for (int i = 0; i < width; ++i) s[a * width + i] = sum[i] > 0.f ? s[a * width + i] * sum[i] : even;
}

}  // namespace

class FlopPreview {
 public:
  bool setup(const GameConfig& cfg, std::string& err);
  bool run(const FlopPreviewOptions& opt, std::chrono::steady_clock::time_point start, FlopPreviewResult& out, std::string& err);

 private:
  int H(int p) const { return g_.num_hands(p); }
  int compile(const ActionNode& a, int at);
  void rank_boards();
  void update(int p, const std::vector<int>& turns, int rivers);

  // One player's update on one dealt turn card: what every flop exit's betting is worth beyond checking down.
  struct Deal {
    int p, card;
    std::vector<int> rivers;
    float per_turn;                       // chance weight of a dealt turn card, and of a river on it
    float per_river;
    std::vector<float> value;             // [flop exit][hand of p]
    float *turn, *river;                  // the card's own regrets
    float positive;                       // their DCFR discount (negative ones halve)
    const float *turn_mix, *river_mix;    // and the strategies they give
  };
  void deal(Deal& d, const std::vector<float>& reach);
  void turn_down(const Node& n, const Deal& d, const float* ro, float* at_exit);
  void turn_up(const Node& n, const Deal& d, const float* values, const float* ro, float* out);
  void river_walk(const Node& n, const Deal& d, const float* ro, float* out, float* gain) const;
  void compat(int p, const float* ro, float* out) const;

  GameTree g_;
  std::vector<Node> nodes_;
  std::vector<uint8_t> street_;           // by node: 0 flop, 1 turn, 2 river
  std::vector<Exit> exits_[2];            // flop, turn
  int rows_[3] = {0, 0, 0};               // flop (one row: the larger range), turn, river
  int width_ = 0;
  std::vector<std::string> ids_;          // flop decisions
  std::vector<int> flop_decisions_;
  LineSet flop_lines_;

  std::vector<int> deck_;                 // the 49 cards the flop leaves
  std::vector<ShowdownBoard> boards_;
  std::vector<int> board_at_;             // [turn * 52 + river]
  std::vector<uint8_t> strength_[2];      // [board][hand]: river step; kRiver for a hand the board blocks
  std::vector<float> win_;                // [OOP hand][IP hand]: OOP's share of the showdowns, 0 for a shared card

  std::vector<float> regret_, sigma_, average_;  // the flop's: [row][hand]
  // The later streets' regrets, a table per turn card: the turn by hand, the river by strength step, shared by
  // the card's rivers. Cards dealt in one iteration differ, so each has its table to itself.
  ZVec<float> turn_, river_;
  std::vector<int> visits_;               // by place in deck_
  int t_ = 0;
};

int FlopPreview::compile(const ActionNode& a, int at) {
  Node n;
  n.kind = a.kind;
  n.player = a.player;
  const int street = std::clamp(a.board_len - 3, 0, 2);
  if (a.kind == ANodeKind::Fold || a.kind == ANodeKind::Showdown) {
    const auto& pay = g_.term_pay_[static_cast<size_t>(a.id)];
    for (int p = 0; p < 2; ++p) n.w[p] = pay.w[p], n.l[p] = pay.l[p], n.t[p] = pay.t[p];
    if (a.kind == ANodeKind::Showdown && street < 2) {
      n.exit = static_cast<int>(exits_[street].size());
      exits_[street].push_back({at});
    }
  } else if (a.kind == ANodeKind::Chance) {
    // the card after this street: checked down from here, the pot goes to the better hand
    const int before = street - 1;
    n.exit = static_cast<int>(exits_[before].size());
    exits_[before].push_back({at});
    for (int p = 0; p < 2; ++p) {
      const auto pot = static_cast<float>(a.inv[0] + a.inv[1] + a.dead), own = static_cast<float>(a.inv[p]);
      n.w[p] = pot - own, n.l[p] = -own, n.t[p] = pot * .5f - own;
    }
    const int first = static_cast<int>(exits_[1].size());
    n.root = static_cast<int>(nodes_.size());
    nodes_.emplace_back();
    nodes_[static_cast<size_t>(n.root)].kind = ANodeKind::Fold;
    compile(*a.children[0], n.root);
    n.end = static_cast<int>(nodes_.size());
    if (!before) {
      exits_[0][static_cast<size_t>(n.exit)].turn_first = first;
      exits_[0][static_cast<size_t>(n.exit)].turn_last = static_cast<int>(exits_[1].size());
    }
  } else {
    n.actions = static_cast<int>(a.children.size());
    n.row = rows_[street];
    rows_[street] += n.actions;
    n.first = static_cast<int>(nodes_.size());
    nodes_.resize(nodes_.size() + a.children.size());
    for (int i = 0; i < n.actions; ++i) compile(*a.children[static_cast<size_t>(i)], n.first + i);
  }
  nodes_[static_cast<size_t>(at)] = n;
  street_.resize(nodes_.size());
  street_[static_cast<size_t>(at)] = static_cast<uint8_t>(street);
  return at;
}

bool FlopPreview::setup(const GameConfig& cfg, std::string& err) {
  if (cfg.preflop || cfg.board.size() != 3) {
    err = "needs a flop";
    return false;
  }
  if (!g_.prepare(cfg, err)) return false;
  width_ = std::max(H(0), H(1));
  // Terminal payoffs count chips won and lost since the start of the hand, as compile's check-downs do
  nodes_.resize(1);
  compile(*g_.aroot, 0);
  // the flop's decisions and their names, parents first
  std::vector<std::pair<const ActionNode*, std::pair<int, std::string>>> todo{{g_.aroot.get(), {0, "r:0"}}};
  for (size_t i = 0; i < todo.size(); ++i) {
    const auto [a, at] = todo[i];
    if (a->kind != ANodeKind::Decision) continue;
    flop_decisions_.push_back(at.first);
    ids_.push_back(at.second);
    for (size_t k = 0; k < a->children.size(); ++k)
      todo.push_back({a->children[k].get(), {nodes_[static_cast<size_t>(at.first)].first + static_cast<int>(k),
                                            at.second + ":" + action_label(*a, a->actions[k])}});
  }
  for (const auto& item : todo)
    if (item.first->kind == ANodeKind::Decision)
      for (size_t k = 0; k < item.first->actions.size(); ++k)
        if (item.first->actions[k].kind == ActKind::Bet) flop_lines_.add.push_back(item.first->children[k]->line);
  rank_boards();
  const size_t later = deck_.size() * (static_cast<size_t>(rows_[1]) * width_ + static_cast<size_t>(rows_[2]) * kRiver);
  if (later > (size_t(1) << 28)) {  // 1 GB: an iteration of such a tree takes too long as well
    err = "the tree is too large for a preview";
    return false;
  }
  regret_.assign(static_cast<size_t>(rows_[0]) * width_, 0.f);
  sigma_ = average_ = regret_;
  turn_.resize(deck_.size() * rows_[1] * width_);
  river_.resize(deck_.size() * rows_[2] * kRiver);
  visits_.assign(deck_.size(), 0);
  return true;
}

void FlopPreview::rank_boards() {
  const uint64_t flop = board_mask(g_.cfg.board);
  for (int c = 0; c < NUM_CARDS; ++c)
    if (!(flop & card_bit(c))) deck_.push_back(c);
  board_at_.assign(NUM_CARDS * NUM_CARDS, -1);
  for (size_t i = 0; i < deck_.size(); ++i)
    for (size_t j = i + 1; j < deck_.size(); ++j) {
      board_at_[deck_[i] * NUM_CARDS + deck_[j]] = board_at_[deck_[j] * NUM_CARDS + deck_[i]] =
          static_cast<int>(boards_.size());
      boards_.emplace_back().mask = flop | card_bit(deck_[i]) | card_bit(deck_[j]);
    }
  const int B = static_cast<int>(boards_.size());
  std::vector<uint8_t> rank[2];                 // [hand][board]: its strength group; 0 / 255 where the board blocks it
  std::vector<float> share[2];                  // [board][hand]: the part of both ranges it beats, ties by half
  for (int p = 0; p < 2; ++p) {
    strength_[p].assign(static_cast<size_t>(B) * H(p), kRiver);
    share[p].assign(static_cast<size_t>(B) * H(p), -1.f);
    rank[p].assign(static_cast<size_t>(B) * H(p), p ? 255 : 0);
  }
  const auto combined = g_.showdown_hands();
  pool().parallel_for(B, [&](int b) {
    ShowdownBoard& sb = boards_[static_cast<size_t>(b)];
    g_.rank_showdown_board(sb, combined);
    double mass[2] = {0, 0};
    for (int p = 0; p < 2; ++p)
      for (const auto& e : sb.ent[p]) mass[p] += g_.init_reach[p][e.idx];
    double below[2] = {0, 0};
    size_t i[2] = {0, 0};
    int group = 0;
    for (const auto& [end0, end1] : sb.groups[0]) {
      const size_t end[2] = {end0, end1}, from[2] = {i[0], i[1]};
      double here[2] = {0, 0};
      for (int p = 0; p < 2; ++p)
        for (; i[p] < end[p]; ++i[p]) here[p] += g_.init_reach[p][sb.ent[p][i[p]].idx];
      double f = 0;
      for (int p = 0; p < 2; ++p) f += mass[p] > 0 ? .5 * (below[p] + .5 * here[p]) / mass[p] : .25;
      ++group;
      for (int p = 0; p < 2; ++p) {
        for (size_t k = from[p]; k < end[p]; ++k) {
          const size_t h = sb.ent[p][k].idx;
          share[p][static_cast<size_t>(b) * H(p) + h] = static_cast<float>(f);
          strength_[p][static_cast<size_t>(b) * H(p) + h] =
              static_cast<uint8_t>(std::clamp(static_cast<int>(f * kRiver), 0, kRiver - 1));
          rank[p][h * B + b] = static_cast<uint8_t>(group);
        }
        below[p] += here[p];
      }
    }
  });
  // OOP's share of the showdowns against each hand, over the 990 runouts the two leave
  win_.assign(static_cast<size_t>(H(0)) * H(1), 0.f);
  pool().parallel_for(H(0), [&](int h) {
    const uint8_t* a = rank[0].data() + static_cast<size_t>(h) * B;
    for (int o = 0; o < H(1); ++o) {
      if (combo_mask(g_.hands[0][h]) & combo_mask(g_.hands[1][o])) continue;
      const uint8_t* b = rank[1].data() + static_cast<size_t>(o) * B;
      int sum = 0;
      for (int k = 0; k < B; ++k) sum += 2 * (a[k] > b[k] && b[k] != 255) + (a[k] == b[k]);
      win_[static_cast<size_t>(h) * H(1) + o] = static_cast<float>(sum) / (2.f * 990.f);
    }
  });
}

// out[h] = the reach of the opponent's hands that share no card with h.
void FlopPreview::compat(int p, const float* ro, float* out) const {
  const int o = 1 - p;
  float card[NUM_CARDS] = {}, total = 0;
  for (int k = 0; k < H(o); ++k) {
    total += ro[k];
    card[g_.hcard[o][0][k]] += ro[k];
    card[g_.hcard[o][1][k]] += ro[k];
  }
  for (int h = 0; h < H(p); ++h) {
    const int32_t same = g_.same_hand[p][h];
    out[h] = total - card[g_.hcard[p][0][h]] - card[g_.hcard[p][1][h]] + (same >= 0 ? ro[same] : 0.f);
  }
}

void FlopPreview::turn_down(const Node& n, const Deal& d, const float* ro, float* at_exit) {
  const int o = 1 - d.p;
  if (n.exit >= 0) {
    std::memcpy(at_exit + static_cast<size_t>(n.exit) * width_, ro, sizeof(float) * H(o));
    return;
  }
  if (n.kind != ANodeKind::Decision) return;
  if (n.player != o) {
    for (int a = 0; a < n.actions; ++a) turn_down(nodes_[n.first + a], d, ro, at_exit);
    return;
  }
  ArenaScope sc;
  float* next = sc.a.alloc(H(o));
  for (int a = 0; a < n.actions; ++a) {
    const float* s = d.turn_mix + static_cast<size_t>(n.row + a) * width_;
    for (int h = 0; h < H(o); ++h) next[h] = ro[h] * s[h];
    turn_down(nodes_[n.first + a], d, next, at_exit);
  }
}

void FlopPreview::turn_up(const Node& n, const Deal& d, const float* values, const float* ro, float* out) {
  const int p = d.p, o = 1 - p, Hp = H(p);
  if (n.exit >= 0) {
    std::memcpy(out, values + static_cast<size_t>(n.exit) * width_, sizeof(float) * Hp);
    return;
  }
  if (n.kind == ANodeKind::Fold) {
    compat(p, ro, out);
    for (int h = 0; h < Hp; ++h) out[h] *= n.w[p];
    for (uint16_t h : g_.hands_with_card[p][d.card]) out[h] = 0.f;
    return;
  }
  ArenaScope sc;
  float* v = sc.a.alloc(static_cast<size_t>(n.actions) * Hp);
  std::fill_n(out, Hp, 0.f);
  if (n.player != p) {
    float* next = sc.a.alloc(H(o));
    for (int a = 0; a < n.actions; ++a) {
      const float* s = d.turn_mix + static_cast<size_t>(n.row + a) * width_;
      for (int h = 0; h < H(o); ++h) next[h] = ro[h] * s[h];
      turn_up(nodes_[n.first + a], d, values, next, v);
      for (int h = 0; h < Hp; ++h) out[h] += v[h];
    }
    return;
  }
  for (int a = 0; a < n.actions; ++a) {
    float* va = v + static_cast<size_t>(a) * Hp;
    const float* s = d.turn_mix + static_cast<size_t>(n.row + a) * width_;
    turn_up(nodes_[n.first + a], d, values, ro, va);
    for (int h = 0; h < Hp; ++h) out[h] += s[h] * va[h];
  }
  for (int a = 0; a < n.actions; ++a) {
    const float* va = v + static_cast<size_t>(a) * Hp;
    float* r = d.turn + static_cast<size_t>(n.row + a) * width_;
    for (int h = 0; h < Hp; ++h) r[h] = r[h] * (r[h] > 0 ? d.positive : .5f) + va[h] - out[h];
  }
}

// The river between strength steps: a hand beats the steps below its own and ties with it. Cards held are left
// out here; the exact part of the value (deal) has them.
void FlopPreview::river_walk(const Node& n, const Deal& d, const float* ro, float* out, float* gain) const {
  const int p = d.p;
  if (n.kind == ANodeKind::Fold) {
    float total = 0;
    for (int i = 0; i < kRiver; ++i) total += ro[i];
    std::fill_n(out, kRiver, total * n.w[p]);
    return;
  }
  if (n.kind == ANodeKind::Showdown) {
    float total = 0, below = 0;
    for (int i = 0; i < kRiver; ++i) total += ro[i];
    for (int i = 0; i < kRiver; ++i) {
      out[i] = n.w[p] * below + n.t[p] * ro[i] + n.l[p] * (total - below - ro[i]);
      below += ro[i];
    }
    return;
  }
  alignas(64) float v[kRiver];
  const float* s = d.river_mix + static_cast<size_t>(n.row) * kRiver;
  std::fill_n(out, kRiver, 0.f);
  if (n.player != p) {
    alignas(64) float next[kRiver];
    for (int a = 0; a < n.actions; ++a) {
      for (int i = 0; i < kRiver; ++i) next[i] = ro[i] * s[a * kRiver + i];
      river_walk(nodes_[n.first + a], d, next, v, gain);
      for (int i = 0; i < kRiver; ++i) out[i] += v[i];
    }
    return;
  }
  ArenaScope sc;
  float* each = sc.a.alloc(static_cast<size_t>(n.actions) * kRiver);
  for (int a = 0; a < n.actions; ++a) {
    float* va = each + a * kRiver;
    river_walk(nodes_[n.first + a], d, ro, va, gain);
    for (int i = 0; i < kRiver; ++i) out[i] += s[a * kRiver + i] * va[i];
  }
  float* r = gain + static_cast<size_t>(n.row) * kRiver;
  for (int a = 0; a < n.actions; ++a)
    for (int i = 0; i < kRiver; ++i) r[a * kRiver + i] += each[a * kRiver + i] - out[i];
}

void FlopPreview::deal(Deal& d, const std::vector<float>& reach) {
  const int p = d.p, o = 1 - p, Hp = H(p), Ho = H(o);
  const size_t F = exits_[0].size(), T = exits_[1].size();
  d.value.assign(F * width_, 0.f);
  ArenaScope sc;
  const size_t turn_size = static_cast<size_t>(rows_[1]) * width_, river_size = static_cast<size_t>(rows_[2]) * kRiver;
  float* turn_mix = sc.a.alloc(turn_size);
  float* river_mix = sc.a.alloc(river_size);
  float* gain = sc.a.alloc(river_size);
  d.turn_mix = turn_mix, d.river_mix = river_mix;
  float* ro = sc.a.alloc(F * width_);              // at the turn's start, without the hands that hold its card
  float* at_exit = sc.a.alloc_zero(T * width_);    // at its exits
  float* values = sc.a.alloc_zero(T * width_);
  float* down = sc.a.alloc_zero(F * width_);       // the same rivers checked down from the flop
  for (size_t e = 0; e < F; ++e) {
    const Node& n = nodes_[exits_[0][e].node];
    if (n.root < 0) continue;
    for (int i = n.root; i < n.end; ++i) {
      const Node& k = nodes_[i];
      if (k.kind != ANodeKind::Decision || street_[i] != 1) continue;
      const size_t row = static_cast<size_t>(k.row) * width_;
      match(d.turn + row, turn_mix + row, k.actions, width_);
    }
    float* r = ro + e * width_;
    std::memcpy(r, reach.data() + e * width_, sizeof(float) * Ho);
    for (uint16_t h : g_.hands_with_card[o][d.card]) r[h] = 0.f;
    turn_down(nodes_[n.root], d, r, at_exit);
  }
  // the turn's exits that the opponent gets to, and the river strategies behind them
  float all = 0;
  for (float x : g_.init_reach[o]) all += x;
  std::vector<int> live;
  for (size_t x = 0; x < T; ++x) {
    const float* rx = at_exit + x * width_;
    float sum = 0;
    for (int h = 0; h < Ho; ++h) sum += rx[h];
    if (sum < kRare * all) continue;
    live.push_back(static_cast<int>(x));
    const Node& n = nodes_[exits_[1][x].node];
    for (int i = n.root; i >= 0 && i < n.end; ++i) {
      const Node& k = nodes_[i];
      if (k.kind != ANodeKind::Decision) continue;
      const size_t row = static_cast<size_t>(k.row) * kRiver;
      match(d.river + row, river_mix + row, k.actions, kRiver);
      if (k.player == p) std::fill_n(gain + row, static_cast<size_t>(k.actions) * kRiver, 0.f);
    }
  }
  std::vector<SdJob> jobs;
  float* sd = sc.a.alloc((T + F) * width_);
  float* mass = sc.a.alloc(T * width_);
  for (int river : d.rivers) {
    const int b = board_at_[d.card * NUM_CARDS + river];
    const ShowdownBoard& sb = boards_[static_cast<size_t>(b)];
    jobs.clear();
    for (int x : live) {
      const Node& n = nodes_[exits_[1][x].node];
      jobs.push_back({at_exit + x * width_, n.w[p], n.l[p], n.t[p], sd + x * width_,
                      n.root >= 0 ? mass + x * width_ : nullptr, nullptr, 0.f});
    }
    for (size_t e = 0; e < F; ++e) {
      const Node& n = nodes_[exits_[0][e].node];
      if (n.root >= 0)
        jobs.push_back({ro + e * width_, n.w[p], n.l[p], n.t[p], sd + (T + e) * width_, nullptr, nullptr, 0.f});
    }
    showdown_batch(sb, p, static_cast<int>(jobs.size()), jobs.data(), Ho);
    const uint8_t* mine = strength_[p].data() + static_cast<size_t>(b) * Hp;
    const uint8_t* theirs = strength_[o].data() + static_cast<size_t>(b) * Ho;
    for (int x : live) {
      const Node& n = nodes_[exits_[1][x].node];
      float* v = values + x * width_;
      const float* s = sd + x * width_;
      if (n.root < 0) {
        for (int h = 0; h < Hp; ++h) v[h] += s[h] * d.per_river;
        continue;
      }
      // (hand order, two sums: neighbours in strength order would wait for each other's addition)
      alignas(64) float steps[kRiver + 1] = {}, odd[kRiver + 1] = {}, bet[kRiver + 1];
      const float* rx = at_exit + x * width_;
      int h = 0;
      for (; h + 2 <= Ho; h += 2) steps[theirs[h]] += rx[h], odd[theirs[h + 1]] += rx[h + 1];
      if (h < Ho) steps[theirs[h]] += rx[h];
      float total = 0;
      for (int i = 0; i < kRiver; ++i) steps[i] += odd[i], total += steps[i];
      if (total <= 0) {
        for (h = 0; h < Hp; ++h) v[h] += s[h] * d.per_river;
        continue;
      }
      river_walk(nodes_[n.root], d, steps, bet, gain);
      float below = 0;
      for (int i = 0; i < kRiver; ++i) {
        const float check = n.w[p] * below + n.t[p] * steps[i] + n.l[p] * (total - below - steps[i]);
        below += steps[i];
        bet[i] = (bet[i] - check) / total;
      }
      bet[kRiver] = 0;
      const float* m = mass + x * width_;
      for (h = 0; h < Hp; ++h) v[h] += (s[h] + bet[mine[h]] * m[h]) * d.per_river;
    }
    for (size_t e = 0; e < F; ++e) {
      if (nodes_[exits_[0][e].node].root < 0) continue;
      float* v = down + e * width_;
      const float* s = sd + (T + e) * width_;
      for (int h = 0; h < Hp; ++h) v[h] += s[h] * d.per_river;
    }
  }
  float* top = sc.a.alloc(Hp);
  for (size_t e = 0; e < F; ++e) {
    const Node& n = nodes_[exits_[0][e].node];
    if (n.root < 0) continue;
    turn_up(nodes_[n.root], d, values, ro + e * width_, top);
    float* out = d.value.data() + e * width_;
    for (int h = 0; h < Hp; ++h) out[h] = (top[h] - down[e * width_ + h]) * d.per_turn;
  }
  for (int x : live) {
    const Node& n = nodes_[exits_[1][x].node];
    for (int i = n.root; i >= 0 && i < n.end; ++i) {
      const Node& c = nodes_[i];
      if (c.kind != ANodeKind::Decision || c.player != p) continue;
      const size_t row = static_cast<size_t>(c.row) * kRiver;
      for (size_t k = row; k < row + static_cast<size_t>(c.actions) * kRiver; ++k)
        d.river[k] = d.river[k] * (d.river[k] > 0 ? d.positive : .5f) + gain[k];
    }
  }
}

void FlopPreview::update(int p, const std::vector<int>& turns, int rivers) {
  const int o = 1 - p, Hp = H(p), Ho = H(o);
  const size_t F = exits_[0].size();
  // the flop, top down: both reaches at every node
  std::vector<float> reach(F * width_, 0.f);
  ArenaScope sc;
  float* r[2] = {sc.a.alloc(nodes_.size() ? static_cast<size_t>(rows_[0] + 1) * width_ : 1), nullptr};
  r[1] = sc.a.alloc(static_cast<size_t>(rows_[0] + 1) * width_);
  // a flop node's slot: 0 for the root, 1 + row for the child an action leads to
  std::vector<int> slot(nodes_.size(), -1);
  slot[0] = 0;
  for (int q = 0; q < 2; ++q) std::copy(g_.init_reach[q].begin(), g_.init_reach[q].end(), r[q]);
  for (int at : flop_decisions_) {
    const Node& n = nodes_[at];
    for (int a = 0; a < n.actions; ++a) {
      slot[n.first + a] = 1 + n.row + a;
      for (int q = 0; q < 2; ++q) {
        const float* from = r[q] + static_cast<size_t>(slot[at]) * width_;
        float* to = r[q] + static_cast<size_t>(1 + n.row + a) * width_;
        if (q != n.player) std::memcpy(to, from, sizeof(float) * H(q));
        else {
          const float* s = sigma_.data() + static_cast<size_t>(n.row + a) * width_;
          for (int h = 0; h < H(q); ++h) to[h] = from[h] * s[h];
        }
      }
    }
  }
  for (size_t e = 0; e < F; ++e)
    std::memcpy(reach.data() + e * width_, r[o] + static_cast<size_t>(slot[exits_[0][e].node]) * width_, sizeof(float) * Ho);

  // the exits: checked down exactly, and what betting adds on the dealt cards
  std::vector<float> value(F * width_, 0.f);
  const bool later = !exits_[1].empty();
  std::vector<Deal> deals(later ? turns.size() : 0);
  const int jobs = static_cast<int>(F + deals.size());
  pool().parallel_for(jobs, [&](int j) {
    if (j < static_cast<int>(deals.size())) {
      Deal& d = deals[static_cast<size_t>(j)];
      d.p = p;
      d.card = turns[static_cast<size_t>(j)];
      d.per_turn = static_cast<float>(deck_.size()) / static_cast<float>(turns.size()) / 45.f;
      d.per_river = 48.f / static_cast<float>(rivers) / 44.f;
      const size_t place = static_cast<size_t>(std::lower_bound(deck_.begin(), deck_.end(), d.card) - deck_.begin());
      d.turn = turn_.data() + place * rows_[1] * width_;
      d.river = river_.data() + place * rows_[2] * kRiver;
      if (p == 0) ++visits_[place];
      const int visit = visits_[place] - 1;
      const double tv = std::pow(visit + 1, kAlpha);
      d.positive = static_cast<float>(tv / (tv + 1));
      // the rivers of this card in a shuffled order of its own, a few each time it comes
      std::vector<int> order;
      for (int c : deck_) if (c != d.card) order.push_back(c);
      const int per = std::max(1, 48 / rivers);
      const auto seed = static_cast<uint32_t>(d.card * 977 + visit / per * 7919 + 13);
      for (int i = 47; i > 0; --i) std::swap(order[i], order[mix(seed + static_cast<uint32_t>(i) * 0x9E3779B1u) % (i + 1)]);
      for (int i = 0; i < rivers; ++i) d.rivers.push_back(order[(visit % per * rivers + i) % 48]);
      deal(d, reach);
      return;
    }
    const size_t e = static_cast<size_t>(j) - deals.size();
    const Node& n = nodes_[exits_[0][e].node];
    const float* ro = reach.data() + e * width_;
    float* v = value.data() + e * width_;
    compat(p, ro, v);
    if (p == 0) {
      for (int h = 0; h < Hp; ++h) {
        const float* w = win_.data() + static_cast<size_t>(h) * Ho;
        float s = 0;
        for (int k = 0; k < Ho; ++k) s += w[k] * ro[k];
        v[h] = n.l[p] * v[h] + (n.w[p] - n.l[p]) * s;
      }
    } else {  // IP's share is what OOP's leaves
      ArenaScope in;
      float* s = in.a.alloc_zero(Hp);
      for (int k = 0; k < Ho; ++k) {
        if (ro[k] == 0.f) continue;
        const float* w = win_.data() + static_cast<size_t>(k) * Hp;
        for (int h = 0; h < Hp; ++h) s[h] += w[h] * ro[k];
      }
      for (int h = 0; h < Hp; ++h) v[h] = n.w[p] * v[h] - (n.w[p] - n.l[p]) * s[h];
    }
  });
  // suit-symmetric hands are one hand: their sampled parts are averaged over the symmetries
  const auto& G = g_.perm_all;
  pool().parallel_for(static_cast<int>(F), [&](int e) {
    std::vector<float> sum(Hp, 0.f);
    for (const Deal& d : deals)
      for (int h = 0; h < Hp; ++h) sum[h] += d.value[static_cast<size_t>(e) * width_ + h];
    float* v = value.data() + static_cast<size_t>(e) * width_;
    if (G.size() <= 1)
      for (int h = 0; h < Hp; ++h) v[h] += sum[h];
    else
      for (uint8_t pm : G)
        for (int h = 0; h < Hp; ++h) v[h] += sum[g_.perm_hand[p][pm][h]] / static_cast<float>(G.size());
  });

  // bottom up, and the flop's own regrets and average
  const double ta = std::pow(t_, kAlpha);
  const auto positive = static_cast<float>(ta / (ta + 1));
  const auto fade = static_cast<float>(std::pow(t_ / (t_ + 1.0), kGamma));
  std::vector<float> at_node(static_cast<size_t>(rows_[0] + 1) * width_, 0.f);
  for (size_t i = flop_decisions_.size(); i-- > 0;) {
    const int at = flop_decisions_[i];
    const Node& n = nodes_[at];
    float* out = at_node.data() + static_cast<size_t>(slot[at]) * width_;
    for (int a = 0; a < n.actions; ++a) {
      const Node& c = nodes_[n.first + a];
      float* v = at_node.data() + static_cast<size_t>(1 + n.row + a) * width_;
      if (c.exit >= 0) std::memcpy(v, value.data() + static_cast<size_t>(c.exit) * width_, sizeof(float) * Hp);
      else if (c.kind == ANodeKind::Fold) {
        compat(p, r[o] + static_cast<size_t>(1 + n.row + a) * width_, v);
        for (int h = 0; h < Hp; ++h) v[h] *= c.w[p];
      }
      if (n.player == p) {
        const float* s = sigma_.data() + static_cast<size_t>(n.row + a) * width_;
        for (int h = 0; h < Hp; ++h) out[h] += s[h] * v[h];
      } else {
        for (int h = 0; h < Hp; ++h) out[h] += v[h];
      }
    }
    if (n.player != p) continue;
    const float* own = r[p] + static_cast<size_t>(slot[at]) * width_;
    for (int a = 0; a < n.actions; ++a) {
      const float* v = at_node.data() + static_cast<size_t>(1 + n.row + a) * width_;
      const size_t row = static_cast<size_t>(n.row + a) * width_;
      float *R = regret_.data() + row, *S = average_.data() + row;
      const float* s = sigma_.data() + row;
      for (int h = 0; h < Hp; ++h) {
        S[h] = S[h] * fade + own[h] * s[h];
        R[h] = R[h] * (R[h] > 0 ? positive : .5f) + v[h] - out[h];
      }
    }
    match(regret_.data() + static_cast<size_t>(n.row) * width_, sigma_.data() + static_cast<size_t>(n.row) * width_,
          n.actions, width_);
  }
}

bool FlopPreview::run(const FlopPreviewOptions& opt, std::chrono::steady_clock::time_point start, FlopPreviewResult& out,
                      std::string& err) {
  const auto now = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(); };
  out.setup_seconds = now();
  const int turns = std::clamp(opt.turns ? opt.turns : 24, 1, 49), rivers = std::clamp(opt.rivers ? opt.rivers : 1, 1, 48);
  for (int at : flop_decisions_) {
    const size_t row = static_cast<size_t>(nodes_[at].row) * width_;
    match(regret_.data() + row, sigma_.data() + row, nodes_[at].actions, width_);
  }
  std::vector<int> deck = deck_, hand;
  size_t next = deck.size();
  uint32_t seed = 1;
  for (;;) {
    ++t_;
    hand.clear();
    while (static_cast<int>(hand.size()) < turns) {  // every turn card once before any comes again
      if (next == deck.size()) {
        for (size_t i = deck.size() - 1; i > 0; --i) std::swap(deck[i], deck[mix(seed++ * 0x9E3779B1u) % (i + 1)]);
        next = 0;
      }
      const int c = deck[next++];
      if (std::find(hand.begin(), hand.end(), c) == hand.end()) hand.push_back(c);
    }
    for (int p = 0; p < 2; ++p) update(p, hand, rivers);
    if (opt.iterations > 0 && t_ >= opt.iterations) break;
    const double spent = now();
    if (spent < opt.seconds || (t_ < opt.kEnough && spent < opt.kPatience * opt.seconds)) continue;
    if (t_ >= opt.kLeast) break;
    err = "the tree is too large for a preview in this time";
    return false;
  }
  out.iterations = t_;
  out.flop_lines = flop_lines_;
  for (size_t i = 0; i < flop_decisions_.size(); ++i) {
    const Node& n = nodes_[flop_decisions_[i]];
    FlopPreviewResult::Node r{ids_[i], n.player, n.actions, std::vector<float>(static_cast<size_t>(n.actions) * NUM_COMBOS, 0.f)};
    const float* S = average_.data() + static_cast<size_t>(n.row) * width_;
    const float* s = sigma_.data() + static_cast<size_t>(n.row) * width_;
    for (int h = 0; h < H(n.player); ++h) {
      float sum = 0;
      for (int a = 0; a < n.actions; ++a) sum += S[static_cast<size_t>(a) * width_ + h];
      for (int a = 0; a < n.actions; ++a) {
        const size_t k = static_cast<size_t>(a) * width_ + h;
        r.strategy[static_cast<size_t>(a) * NUM_COMBOS + g_.hands[n.player][h]] = sum > 0 ? S[k] / sum : s[k];
      }
    }
    out.nodes.push_back(std::move(r));
  }
  out.bytes += sizeof(float) * (3 * average_.size() + win_.size() + turn_.size() + river_.size()) + strength_[0].size() + strength_[1].size() +
               boards_.size() * sizeof(SdEntry) * static_cast<size_t>(H(0) + H(1));
  out.seconds = now();
  return true;
}

bool flop_preview(const GameConfig& cfg, const FlopPreviewOptions& opt, FlopPreviewResult& out, std::string& err) {
  const auto start = std::chrono::steady_clock::now();
  out = {};
  FlopPreview f;
  if (!f.setup(cfg, err)) return false;
  return f.run(opt, start, out, err);
}

}  // namespace pio
