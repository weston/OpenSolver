// Exact preflop hand-vs-hand table (pfh2h.*): invariants and agreement with direct board
// enumeration for a sample of matchups. NOTE: the first run on a machine generates the table
// (multithreaded, cached under ~/.cache/wsolver afterwards).
#include <cstdint>
#include <cstdio>

#include "../src/cards.hpp"
#include "../src/pfh2h.hpp"

using namespace pio;

static int fails = 0;
#define CHECK(cond, msg)                              \
  do {                                                \
    if (!(cond)) {                                    \
      std::printf("FAIL: %s\n", msg);                 \
      ++fails;                                        \
    }                                                 \
  } while (0)

int main() {
  init_cards();
  const PfTable& t = pf_table();
  const size_t n = NUM_COMBOS;
  CHECK(t.win.size() == n * n && t.tie.size() == n * n, "table dimensions");

  // Check the whole expansion, including swaps of a matchup that are
  // themselves suit permutations. No blocked entries may be populated.
  int blocked = 0, totals = 0, suits = 0;
  for (int h = 0; h < NUM_COMBOS; ++h)
    for (int o = 0; o < NUM_COMBOS; ++o) {
      uint32_t w = t.win[h * n + o], ti = t.tie[h * n + o];
      if (combo_mask(h) & combo_mask(o)) {
        blocked += w != 0 || ti != 0;
        continue;
      }
      if (h > o) continue;
      totals += ti != t.tie[o * n + h] || w + ti + t.win[o * n + h] != PF_BOARDS_PER_PAIR;
      for (int s = 0; s < NUM_SUIT_PERMS; ++s) {
        const size_t image = PERM_COMBO[s][h] * n + PERM_COMBO[s][o];
        suits += t.win[image] != w || t.tie[image] != ti;
      }
    }
  CHECK(blocked == 0, "blocked pairs unused");
  CHECK(totals == 0, "ties symmetric and win+tie+lose cover all boards");
  CHECK(suits == 0, "all suit images have the same win and tie counts");
  if (!fails) std::printf("test_pfh2h: all matchups and suit images agree\n");

  // Agreement with direct enumeration for representative matchups (pair vs pair with 0/1/2
  // shared suits, suited vs suited same/different suits, offsuit vs offsuit, connected lows).
  for (auto& [hs, os] : {std::pair<const char*, const char*>{"AsAh", "KcKd"},
                         {"AsAh", "KsKh"},
                         {"AsAh", "AcAd"},
                         {"AsAd", "KhKs"},
                         {"AcKd", "QhJs"},
                         {"AsKs", "QsJs"},
                         {"AsKs", "QhJh"},
                         {"2c3d", "AhKs"}}) {
    int h = parse_combo(hs), o = parse_combo(os);
    auto [dw, dt] = pf_pair_direct(h, o);
    CHECK(dw == t.win[h * n + o] && dt == t.tie[h * n + o], hs);
    auto [rw, rt] = pf_pair_direct(o, h);
    CHECK(rw == t.win[o * n + h] && rt == t.tie[o * n + h], os);
  }

  // Plausibility: AA vs KK equity ~0.81 (the exact recorded PioSOLVER range-vs-range numbers
  // are checked in tests/test_upi.py).
  int aa = parse_combo("AsAh"), kk = parse_combo("KcKd");
  double eq = (t.win[aa * n + kk] + 0.5 * t.tie[aa * n + kk]) / PF_BOARDS_PER_PAIR;
  CHECK(eq > 0.80 && eq < 0.83, "AA vs KK equity plausible");

  if (fails) {
    std::printf("test_pfh2h: %d FAILURES\n", fails);
    return 1;
  }
  std::printf("test_pfh2h: OK\n");
  return 0;
}
