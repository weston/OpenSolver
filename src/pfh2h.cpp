#include "pfh2h.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

#include <unistd.h>

#include "eval.hpp"
#include "parallel.hpp"
#include "strength_order.hpp"

namespace pio {

namespace {

constexpr uint32_t kMagic = 0x57483231;    // "WH21"
constexpr uint32_t kVersion = 1;

// Derived from kVersion rather than restated: if the two drift apart, two binaries with
// different table layouts fight over one path, each rejecting the other's file on the
// header check and regenerating it, so every run silently pays table generation. Keeping
// them tied means differing versions get differing files and simply coexist. A stale
// pf_h2h_v<N>.bin from an older version is then safe to delete by hand.
std::string cache_file_name() { return "pf_h2h_v" + std::to_string(kVersion) + ".bin"; }

// A 5-card board up to suit permutation (canonical = lexicographically smallest sorted tuple
// among the 24 suit images).
struct CBoard {
  std::array<uint8_t, 5> cards;  // ascending card indices
  uint64_t mask;
  uint32_t stab;  // # suit permutations mapping the 5-card set to itself
};

void sort5(uint8_t* c) {
  for (int i = 1; i < 5; ++i) {
    uint8_t v = c[i];
    int j = i;
    while (j > 0 && c[j - 1] > v) {
      c[j] = c[j - 1];
      --j;
    }
    c[j] = v;
  }
}

int key5_cmp(const uint8_t* a, const uint8_t* b) {
  for (int i = 0; i < 5; ++i)
    if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
  return 0;
}

std::vector<CBoard> canonical_boards() {
  std::vector<std::vector<CBoard>> buckets(NUM_CARDS);
  pool().parallel_for(NUM_CARDS, [&](int i) {
    auto& out = buckets[i];
    uint8_t i0 = static_cast<uint8_t>(i);
    for (uint8_t i1 = i0 + 1; i1 < NUM_CARDS; ++i1)
      for (uint8_t i2 = i1 + 1; i2 < NUM_CARDS; ++i2)
        for (uint8_t i3 = i2 + 1; i3 < NUM_CARDS; ++i3)
          for (uint8_t i4 = i3 + 1; i4 < NUM_CARDS; ++i4) {
            uint8_t c[5] = {i0, i1, i2, i3, i4};
            bool minimal = true;
            uint32_t stab = 0;
            for (int p = 0; p < NUM_SUIT_PERMS; ++p) {
              uint8_t d[5];
              for (int k = 0; k < 5; ++k) d[k] = PERM_CARD[p][c[k]];
              sort5(d);
              int cmp = key5_cmp(d, c);
              if (cmp < 0) {
                minimal = false;
                break;
              }
              stab += cmp == 0;
            }
            if (!minimal) continue;
            CBoard b;
            b.cards = {i0, i1, i2, i3, i4};
            b.mask = card_bit(i0) | card_bit(i1) | card_bit(i2) | card_bit(i3) | card_bit(i4);
            b.stab = stab;
            out.push_back(b);
          }
  });
  std::vector<CBoard> out;
  out.reserve(140000);
  for (const auto& part : buckets) out.insert(out.end(), part.begin(), part.end());
  return out;
}

// Keep one unordered matchup per suit orbit, with its ordered images for
// counting wins and for filling both sides of the final dense table.
using Image = std::pair<uint16_t, uint16_t>;
struct Matchup {
  std::array<Image, NUM_SUIT_PERMS> images;
  int count;
};

std::vector<Matchup> canonical_pairs() {
  std::vector<Matchup> pairs;
  pairs.reserve(48000);
  for (int h = 0; h < NUM_COMBOS; ++h) {
    for (int o = h + 1; o < NUM_COMBOS; ++o) {
      if (combo_mask(h) & combo_mask(o)) continue;
      bool first = true;
      for (int s = 0; s < NUM_SUIT_PERMS; ++s) {
        int a = PERM_COMBO[s][h], b = PERM_COMBO[s][o];
        if (a > b) std::swap(a, b);
        if (a < h || (a == h && b < o)) {
          first = false;
          break;
        }
      }
      if (!first) continue;
      Matchup p;
      for (int s = 0; s < NUM_SUIT_PERMS; ++s) p.images[s] = {PERM_COMBO[s][h], PERM_COMBO[s][o]};
      std::sort(p.images.begin(), p.images.end());
      p.count = static_cast<int>(std::unique(p.images.begin(), p.images.end()) - p.images.begin());
      pairs.push_back(p);
    }
  }
  return pairs;
}

// On one board there are at most 91 non-flush strengths (the rank
// pairs, including pocket pairs). Only one suit can make a flush. Its
// zero, one or two extra ranks give at most 1 + 13 + 78 more values.
// Thus a byte suffices with zero reserved for an unavailable hand.
constexpr int kBatch = 128;
static_assert(kBatch <= UINT8_MAX);  // Per-row win and tie counts fit in bytes.
using Scores = std::array<uint8_t, kBatch>;

void rank_board(const CBoard& b, int column, std::vector<Scores>& scores, std::vector<RankedHand>& hands) {
  int cards[7];
  std::copy(b.cards.begin(), b.cards.end(), cards);
  hands.clear();
  for (int c = 0; c < NUM_COMBOS; ++c) {
    if (combo_mask(c) & b.mask) continue;
    cards[5] = COMBOS[c].hi;
    cards[6] = COMBOS[c].lo;
    hands.emplace_back(evaluate(cards, 7), static_cast<uint16_t>(c));
  }
  sort_strengths(hands);
  uint32_t last = 0;
  uint8_t rank = 0;
  for (auto [value, c] : hands) {
    if (value != last) ++rank;
    last = value;
    scores[c][column] = rank;
  }
}

PfTable generate_table() {
  auto t0 = std::chrono::steady_clock::now();
  init_cards();
  std::vector<CBoard> boards = canonical_boards();
  const auto pairs = canonical_pairs();
  const int nb = static_cast<int>(boards.size());
  const int np = static_cast<int>(pairs.size());
  std::fprintf(stderr,
               "pf_h2h: generating exact preflop equity table (one-time): %d canonical boards x %d "
               "canonical matchups on %d threads\n",
               nb, np, pool().threads());
  std::fflush(stderr);

  // All boards in a batch have the same stabilizer size. Counting in
  // integers lets us divide once per matchup and batch, in any order.
  std::sort(boards.begin(), boards.end(), [](const CBoard& a, const CBoard& b) { return a.stab < b.stab; });
  std::vector<int> start;
  for (int i = 0; i < nb;) {
    start.push_back(i);
    const int begin = i++;
    while (i < nb && i < begin + kBatch && boards[i].stab == boards[begin].stab) ++i;
  }
  start.push_back(nb);

  std::vector<uint32_t> win(np), tie(np);
  std::mutex acc_mu;
  pool().parallel_for(static_cast<int>(start.size()) - 1, [&](int i) {
    std::vector<Scores> scores(NUM_COMBOS);
    std::vector<RankedHand> hands;
    hands.reserve(NUM_COMBOS);
    for (int j = start[i]; j < start[i + 1]; ++j) rank_board(boards[j], j - start[i], scores, hands);

    // An unavailable hand (also the unused tail of a short batch)
    // is weaker than any opponent in scores and stronger in other.
    // Thus it never wins or ties, even when both are unavailable.
    auto other = scores;
    for (auto& row : other)
      for (auto& score : row)
        if (score == 0) score = 255;
    std::vector<uint32_t> wins(np), ties(np);
    const uint32_t stab = boards[start[i]].stab;
    for (int p = 0; p < np; ++p) {
      uint32_t w = 0, t = 0;
      for (int j = 0; j < pairs[p].count; ++j) {
        auto [a, b] = pairs[p].images[j];
        uint8_t won = 0, tied = 0;
        for (int k = 0; k < kBatch; ++k) {
          const uint8_t x = scores[a][k], y = other[b][k];
          won += x > y;
          tied += x == y;
        }
        w += won;
        t += tied;
      }
      // Each distinct ordered image occurs equally often among the
      // 24 permutations. The board stabilizer counts duplicate boards.
      const uint32_t weight = NUM_SUIT_PERMS / pairs[p].count;
      wins[p] = w * weight / stab;
      ties[p] = t * weight / stab;
    }
    std::lock_guard<std::mutex> lk(acc_mu);
    for (int p = 0; p < np; ++p) {
      win[p] += wins[p];
      tie[p] += ties[p];
    }
  });

  // Expand to the dense 1326x1326 table.
  PfTable t;
  t.win.assign(static_cast<size_t>(NUM_COMBOS) * NUM_COMBOS, 0);
  t.tie.assign(static_cast<size_t>(NUM_COMBOS) * NUM_COMBOS, 0);
  for (int p = 0; p < np; ++p) {
    for (int j = 0; j < pairs[p].count; ++j) {
      auto [a, b] = pairs[p].images[j];
      const size_t ab = static_cast<size_t>(a) * NUM_COMBOS + b;
      const size_t ba = static_cast<size_t>(b) * NUM_COMBOS + a;
      t.win[ab] = win[p];
      t.win[ba] = PF_BOARDS_PER_PAIR - win[p] - tie[p];
      t.tie[ab] = t.tie[ba] = tie[p];
    }
  }

  // Verify a sample of pairs by independent direct enumeration before trusting the table.
  constexpr std::pair<const char*, const char*> checks[] = {
      {"AsAh", "KcKd"}, {"AsAh", "KsKh"}, {"AcKd", "QhJs"},
      {"AsKs", "QsJs"}, {"AsKs", "QhJh"}, {"2c3d", "AhKs"}};
  pool().parallel_for(static_cast<int>(std::size(checks)), [&](int i) {
    auto [hs, os] = checks[i];
    int h = parse_combo(hs), o = parse_combo(os);
    auto [dw, dt] = pf_pair_direct(h, o);
    uint32_t tww = t.win[static_cast<size_t>(h) * NUM_COMBOS + o];
    uint32_t ttt = t.tie[static_cast<size_t>(h) * NUM_COMBOS + o];
    if (dw != tww || dt != ttt)
      throw std::runtime_error("pf_h2h: generated table failed direct verification (" + std::string(hs) + " vs " +
                               os + ")");
  });

  auto t1 = std::chrono::steady_clock::now();
  double secs = std::chrono::duration<double>(t1 - t0).count();
  std::fprintf(stderr, "pf_h2h: table generated and verified in %.1fs\n", secs);
  std::fflush(stderr);
  return t;
}

std::string cache_dir() {
  if (const char* d = std::getenv("WSOLVER_CACHE_DIR")) return d;
  if (const char* x = std::getenv("XDG_CACHE_HOME")) return std::string(x) + "/wsolver";
  if (const char* h = std::getenv("HOME")) return std::string(h) + "/.cache/wsolver";
  if (const char* w = std::getenv("LOCALAPPDATA")) return std::string(w) + "/wsolver";  // Windows
  return {};
}

bool load_table_cache(const std::string& path, PfTable& t) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  uint32_t hdr[2] = {0, 0};
  bool ok = std::fread(hdr, 4, 2, f) == 2 && hdr[0] == kMagic && hdr[1] == kVersion;
  const size_t n = static_cast<size_t>(NUM_COMBOS) * NUM_COMBOS;
  if (ok) {
    t.win.resize(n);
    t.tie.resize(n);
    ok = std::fread(t.win.data(), 4, n, f) == n && std::fread(t.tie.data(), 4, n, f) == n;
  }
  std::fclose(f);
  if (!ok) {
    t.win.clear();
    t.tie.clear();
  }
  return ok;
}

void save_table_cache(const std::string& dir, const PfTable& t) {
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec) return;
  std::string tmp = dir + "/.pf_h2h.tmp." + std::to_string(static_cast<long long>(::getpid()));
  FILE* f = std::fopen(tmp.c_str(), "wb");
  if (!f) return;
  uint32_t hdr[2] = {kMagic, kVersion};
  const size_t n = static_cast<size_t>(NUM_COMBOS) * NUM_COMBOS;
  bool ok = std::fwrite(hdr, 4, 2, f) == 2 && std::fwrite(t.win.data(), 4, n, f) == n &&
            std::fwrite(t.tie.data(), 4, n, f) == n && std::fflush(f) == 0;
  std::fclose(f);
  if (!ok) {
    std::filesystem::remove(tmp, ec);
    return;
  }
  std::filesystem::rename(tmp, dir + "/" + cache_file_name(), ec);  // same directory: atomic
  if (ec) std::filesystem::remove(tmp, ec);
}

PfTable load_or_generate() {
  init_cards();
  std::string dir = cache_dir();
  PfTable t;
  if (!dir.empty() && load_table_cache(dir + "/" + cache_file_name(), t)) return t;
  t = generate_table();
  if (!dir.empty()) {
    save_table_cache(dir, t);
    std::fprintf(stderr, "pf_h2h: cached %s (%.1f MB); later runs load instantly\n",
                 (dir + "/" + cache_file_name()).c_str(),
                 (2 * sizeof(uint32_t) * NUM_COMBOS * NUM_COMBOS) / 1048576.0);
    std::fflush(stderr);
  }
  return t;
}

}  // namespace

const PfTable& pf_table() {
  static const PfTable t = load_or_generate();
  return t;
}

std::pair<uint32_t, uint32_t> pf_pair_direct(int h, int o) {
  uint64_t m = combo_mask(h) | combo_mask(o);
  int avail[NUM_CARDS];
  int n = 0;
  for (int c = 0; c < NUM_CARDS; ++c)
    if (!(m & card_bit(c))) avail[n++] = c;
  int cs[7] = {COMBOS[h].hi, COMBOS[h].lo, 0, 0, 0, 0, 0};
  int os[7] = {COMBOS[o].hi, COMBOS[o].lo, 0, 0, 0, 0, 0};
  uint32_t win = 0, tie = 0;
  for (int a = 0; a < n - 4; ++a)
    for (int b = a + 1; b < n - 3; ++b)
      for (int c = b + 1; c < n - 2; ++c)
        for (int d = c + 1; d < n - 1; ++d)
          for (int e = d + 1; e < n; ++e) {
            cs[2] = os[2] = avail[a];
            cs[3] = os[3] = avail[b];
            cs[4] = os[4] = avail[c];
            cs[5] = os[5] = avail[d];
            cs[6] = os[6] = avail[e];
            uint32_t sh = evaluate(cs, 7), sv = evaluate(os, 7);
            win += sh > sv;
            tie += sh == sv;
          }
  return {win, tie};
}

}  // namespace pio
