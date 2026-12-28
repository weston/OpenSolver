#include "solver.hpp"
#include "triangle_sums.hpp"
#include "bfloat_regrets.hpp"
#include "fp16_sums.hpp"
#include "compact_rows.hpp"

#include <algorithm>
#include <chrono>
#include <bit>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <type_traits>

#if PIO_SHOWDOWN_AVX512 || PIO_SHOWDOWN_AVX2
#include <immintrin.h>
#endif

#include "parallel.hpp"
#if PIO_SHOWDOWN_NEON
#include <arm_neon.h>
#endif
#include "pfh2h.hpp"

namespace pio {

namespace {

// A decision with one action that the walks may pass straight through: no lock, incentive or elimination
// to apply on the way. Its strategy is 1 whatever its flags, and it stores nothing (GameTree::shares_row).
inline bool forced_action(const GNode& n) {
  return n.num_children == 1 && !n.flags;
}

// With no choice left on this line, every decision uses a shared
// row (#567). Even a zero-reach walk has nothing to update.
inline bool forced_showdown(const ActionNode& start) {
  const ActionNode* a = &start;
  while (a->children.size() == 1 && !a->preflop_exit) a = a->children.front().get();
  return a->kind == ANodeKind::Showdown;
}

// A pruned call leaves its fold to be evaluated without the showdown table.
// Match the table's zeros for that fold and for incentives. A blocked hand
// with nonzero regret can set the scale for all hands in a 16-bit row.
void clear_blocked_river(const GameTree& g, const GNode& decision, int p, float* values) {
  if (decision.board_len != 5) return;
  for (uint64_t cards = g.dec_board[decision.aux]; cards; cards &= cards - 1)
    for (uint16_t h : g.hands_with_card[p][std::countr_zero(cards)]) values[h] = 0.0f;
}

inline bool all_zero(const float* v, int n) {
  for (int i = 0; i < n; ++i)
    if (v[i] != 0.0f) return false;
  return true;
}

// Regret-update rows, one straight loop per (predictive, accumulate) combination. GCC unswitches
// these loop-invariant conditions by itself, but clang (macOS) does not, and its cost model then
// rejects vectorizing the predicated stores: on the Mac the update ran scalar (20% of an iteration
// on threebet_mono). Same expressions as before, so the floats are identical.
template <bool PR, bool ACC>
inline void regret_row(float* __restrict r, float* __restrict s, float* __restrict pr, const float* __restrict c,
                       const float* __restrict out, const float* __restrict rp, const float* __restrict sa, int Hp,
                       float pm, float nm, float sm) {
  for (int h = 0; h < Hp; ++h) {
    float x = r[h];
    x *= x > 0.0f ? pm : nm;
    const float inst = c[h] - out[h];
    r[h] = x + inst;
    if constexpr (PR) pr[h] = inst;
    if constexpr (ACC) s[h] = s[h] * sm + rp[h] * sa[h];
  }
}

// The 16-bit storage form: also the maxima for the quantisation scales (abs_bits / nonneg_bits).
template <bool PR, bool ACC>
inline void regret_row_max(float* __restrict r, float* __restrict s, float* __restrict pr, const float* __restrict c,
                           const float* __restrict out, const float* __restrict rp, const float* __restrict sa, int Hp,
                           float pm, float nm, float sm, uint32_t& mr_out, uint32_t& ms_out) {
  uint32_t mr = mr_out, ms = ms_out;
  for (int h = 0; h < Hp; ++h) {
    float x = r[h];
    x *= x > 0.0f ? pm : nm;
    const float inst = c[h] - out[h];
    x = x + inst;
    r[h] = x;
    if constexpr (PR) pr[h] = inst;
    mr = std::max(mr, abs_bits(x));
    if constexpr (ACC) {
      float y = s[h] * sm + rp[h] * sa[h];
      s[h] = y;
      ms = std::max(ms, nonneg_bits(y));
    }
  }
  mr_out = mr;
  ms_out = ms;
}

// regret_row_max reading 16-bit full rows (#239's compact ones go through the decode) instead of rows
// GameTree::decode_rows wrote into scratch: the same q * scale for each value, so the same floats, without
// a pass that writes the decoded row and another that reads it back. r and s receive the new values.
template <bool PR, bool ACC>
inline void regret_row_max_q(float* __restrict r, const int16_t* __restrict qr, float rs, float* __restrict s,
                             const uint16_t* __restrict qs, float ss, float* __restrict pr, const float* __restrict c,
                             const float* __restrict out, const float* __restrict rp, const float* __restrict sa,
                             int Hp, float pm, float nm, float sm, uint32_t& mr_out, uint32_t& ms_out) {
  uint32_t mr = mr_out, ms = ms_out;
  for (int h = 0; h < Hp; ++h) {
    float x = static_cast<float>(qr[h]) * rs;
    x *= x > 0.0f ? pm : nm;
    const float inst = c[h] - out[h];
    x = x + inst;
    r[h] = x;
    if constexpr (PR) pr[h] = inst;
    mr = std::max(mr, abs_bits(x));
    if constexpr (ACC) {
      const float sd = static_cast<float>(qs[h]) * ss;  // decode_rows' value, its own statement: no fma
      float y = sd * sm + rp[h] * sa[h];                 // with what follows, as in regret_row_max
      s[h] = y;
      ms = std::max(ms, nonneg_bits(y));
    }
  }
  mr_out = mr;
  ms_out = ms;
}

}  // namespace

// Regret-based pruning skips an action that no hand which can occur at the node plays. A hand sharing a
// card with the node's board (a dealt turn or river card) never occurs there: its regrets stay 0, so it
// plays every action uniformly, and counting it blocked nearly every prune below the flop (threebet_mono,
// 150 iterations: 7,454 of 48.7M river action rows pruned; ignoring these hands, 757,403).
bool Solver::prunable_row(uint32_t ni, int p, const float* row) const {
  const GNode& n = g_.nodes[ni];
  const uint64_t bm = g_.dec_board[n.aux];
  const uint16_t* hs = g_.hands[p].data();
  const int Hp = g_.num_hands(p);
  for (int h = 0; h < Hp; ++h)
    if (row[h] != 0.0f && !(combo_mask(hs[h]) & bm)) return false;
  return true;
}

// calc_results, calc_ev and the best responses count an incentive as payoff, as Pio's do (#439): action a of
// an incentivised node is worth its incentive times the hand's compatible opponent mass on top (the bonus the
// regret update adds). The solve itself is unchanged.
void Solver::add_incentives(uint32_t ni, int p, const float* ro, float* rows) const {
  auto it = g_.incentives.find(ni);
  if (it == g_.incentives.end()) return;
  const int Hp = g_.num_hands(p);
  ArenaScope sc;
  float* mass = sc.a.alloc(Hp);
  compat_mass(p, ro, mass);
  clear_blocked_river(g_, g_.nodes[ni], p, mass);
  const int A = g_.nodes[ni].num_children;
  for (int a = 0; a < A && a < static_cast<int>(it->second.size()); ++a) {
    const float ia = it->second[a];
    if (ia == 0.0f) continue;
    float* r = rows + static_cast<size_t>(a) * Hp;
    for (int h = 0; h < Hp; ++h) r[h] += ia * mass[h];
  }
}

void Solver::compat_mass(int p, const float* ro, float* out) const {
  const int o = 1 - p;
  const int Hp = g_.num_hands(p), Ho = g_.num_hands(o);
  float cs[NUM_CARDS] = {0};
  float total = 0;
  // With full ranges both hand lists are in combo order. On the
  // row with high card hi the low cards run from zero to hi - 1.
  // This is the first row that contributes to cs[hi].
  if (Hp == NUM_COMBOS && Ho == NUM_COMBOS) {
    int first = 0;
    for (int hi = 1; hi < NUM_CARDS; ++hi) {
      float high = 0;
      for (int lo = 0; lo < hi; ++lo) {
        const float r = ro[first + lo];
        total += r;
        high += r;
        cs[lo] += r;
      }
      cs[hi] = high;
      first += hi;
    }
    first = 0;
    for (int hi = 1; hi < NUM_CARDS; ++hi) {
      const float left = total - cs[hi];
      for (int lo = 0; lo < hi; ++lo)
        out[first + lo] = left - cs[lo] + ro[first + lo];
      first += hi;
    }
    return;
  }
  const uint8_t* oc1 = g_.hcard[o][0].data();
  const uint8_t* oc2 = g_.hcard[o][1].data();
  for (int k = 0; k < Ho; ++k) {
    float r = ro[k];
    total += r;
    cs[oc1[k]] += r;
    cs[oc2[k]] += r;
  }
  const uint8_t* pc1 = g_.hcard[p][0].data();
  const uint8_t* pc2 = g_.hcard[p][1].data();
  const int32_t* same = g_.same_hand[p].data();
  for (int h = 0; h < Hp; ++h) {
    float v = total - cs[pc1[h]] - cs[pc2[h]];
    if (same[h] >= 0) v += ro[same[h]];
    out[h] = v;
  }
}

double Solver::root_matchups() const {
  ArenaScope sc;
  int Hp = g_.num_hands(0);
  float* m = sc.a.alloc(Hp);
  compat_mass(0, g_.init_reach[1].data(), m);
  double s = 0;
  for (int h = 0; h < Hp; ++h) s += static_cast<double>(g_.init_reach[0][h]) * m[h];
  return s;
}

void Solver::fold_value(const GNode& n, int p, const float* ro, float* out) const {
  const float pay = g_.term_pay(n).w[p];
  compat_mass(p, ro, out);
  const int Hp = g_.num_hands(p);
  for (int h = 0; h < Hp; ++h) out[h] *= pay;
}

#if PIO_SHOWDOWN_AVX512
// AVX-512 form of the showdown kernel (#89): same values as showdown_board_scalar, bit for bit
// (tests/test_solver.cpp compares the two on every board of several trees). It needs AVX-512F, BW
// and VBMI (Ice Lake / Zen 4 and later); without VBMI the entry fields would have to be gathered,
// and gathers make it slower than scalar (measurements in #89).
//
// Why it pays at all when the loops are this short:
//  - p's strength groups average ~6.5 hands, so one masked 16-lane step covers a whole group with no
//    scalar tail, and the group's card indices are reused between the "lt" and "le" queries;
//  - the 6-byte entries are unpacked with two contiguous masked loads and one vpermt2b, not gathers;
//  - cs[] (52 floats) lives in 4 zmm registers: lookups are vpermt2ps, and the opponent pass adds
//    into the registers under a lane mask (one add per touched lane, in the same order as scalar);
//  - the final pass is computed 16 hands at a time; only its `out[idx] +=` stays scalar, because a
//    gather + scatter there costs more than it saves.
// The opponent pass itself stays sequential: cum and cs[] are running sums, and reassociating them
// would change the results.
static inline __mmask16 sd_tail_mask(int n) { return static_cast<__mmask16>(n >= 16 ? 0xffff : (1u << n) - 1); }

// Dword k = 4 bytes of entry k starting at byte `boff` (0: idx | c1 | c2, 4: same | ...), for the
// first popcount(m) entries at e (m is a prefix mask, <= 16 entries = 96 bytes). Bytes past them are
// not read (masked loads); lanes outside m hold garbage and every caller masks them.
static inline __m512i sd_words(const SdEntry* e, __mmask16 m, int boff) {
  struct Tbl {
    alignas(64) uint8_t b[2][64];
  };
  static const Tbl tbl = [] {
    Tbl t{};
    for (int o = 0; o < 2; ++o)
      for (int j = 0; j < 64; ++j) t.b[o][j] = static_cast<uint8_t>(6 * (j / 4) + j % 4 + 4 * o);
    return t;
  }();
  static_assert(sizeof(SdEntry) == 6);
  const int nb = 6 * std::popcount(static_cast<unsigned>(m));
  const __mmask64 m0 = nb >= 64 ? ~0ull : (1ull << nb) - 1;
  const __mmask64 m1 = nb > 64 ? (1ull << (nb - 64)) - 1 : 0;
  const char* p = reinterpret_cast<const char*>(e);
  const __m512i lo = _mm512_maskz_loadu_epi8(m0, p), hi = _mm512_maskz_loadu_epi8(m1, p + 64);
  return _mm512_permutex2var_epi8(lo, _mm512_load_si512(tbl.b[boff ? 1 : 0]), hi);
}

// cs[0..63] in 4 registers (cards 52..63 stay 0).
struct CsRegs {
  __m512 r[4] = {_mm512_setzero_ps(), _mm512_setzero_ps(), _mm512_setzero_ps(), _mm512_setzero_ps()};
  __m512 operator()(__m512i c) const {
    const __m512 lo = _mm512_permutex2var_ps(r[0], c, r[1]);
    const __m512 hi = _mm512_permutex2var_ps(r[2], c, r[3]);
    return _mm512_mask_blend_ps(_mm512_test_epi32_mask(c, _mm512_set1_epi32(32)), lo, hi);
  }
  // cs[c1] += x; cs[c2] += x (c1 != c2).
  void add2(int c1, int c2, float x) {
    const uint64_t m = (1ull << c1) | (1ull << c2);
    const __m512 vx = _mm512_set1_ps(x);
    for (int k = 0; k < 4; ++k) r[k] = _mm512_mask_add_ps(r[k], static_cast<__mmask16>(m >> (16 * k)), r[k], vx);
  }
};

void showdown_board_avx512(const ShowdownBoard& sb, float W, float L, float T, int p, const float* ro, float* out,
                           float* compat_out, const SdFold* fold) {
  // The walk requests these separately. The AVX-512 scratch row can hold only one
  // mass, so use the scalar implementation for a direct request for both (#762).
  if (fold && compat_out) return showdown_board_scalar(sb, W, L, T, p, ro, out, compat_out, fold);
  const int o = 1 - p;
  const SdEntry* pe = sb.ent[p].data();
  const SdEntry* oe = sb.ent[o].data();
  const int np = static_cast<int>(sb.ent[p].size());
  const auto* gr = sb.groups[p].data();
  const int ng = static_cast<int>(sb.groups[p].size());

  ArenaScope sc;
  float* ltv = sc.a.alloc(static_cast<size_t>(np) * 2);
  float* lev = ltv + np;
  CsRegs cs, csf;  // csf / cumf: the opponent-fold mass (fold != nullptr)
  float cum = 0, cumf = 0;
  const float* xf = fold ? fold->xf : nullptr;
  const __m512i b8 = _mm512_set1_epi32(0xff);
  int i0 = 0, j0 = 0;
  for (int g = 0; g < ng; ++g) {
    const int i1 = gr[g].first, j1 = gr[g].second;
    __m512i c1 = _mm512_setzero_si512(), c2 = c1;
    if (i0 < i1) {
      const __m512 vc = _mm512_set1_ps(cum);
      for (int i = i0; i < i1; i += 16) {
        const __mmask16 m = sd_tail_mask(i1 - i);
        const __m512i w = sd_words(pe + i, m, 0);
        c1 = _mm512_and_si512(_mm512_srli_epi32(w, 16), b8);
        c2 = _mm512_srli_epi32(w, 24);
        _mm512_mask_storeu_ps(ltv + i, m, _mm512_sub_ps(_mm512_sub_ps(vc, cs(c1)), cs(c2)));
      }
    }
    if (fold) {
      for (int j = j0; j < j1; ++j) {
        const SdEntry q = oe[j];
        const float r = ro[q.idx], f = xf[q.idx];
        cum += r;
        cs.add2(q.c1, q.c2, r);
        cumf += f;
        csf.add2(q.c1, q.c2, f);
      }
    } else {
      for (int j = j0; j < j1; ++j) {
        const SdEntry q = oe[j];
        const float r = ro[q.idx];
        cum += r;
        cs.add2(q.c1, q.c2, r);
      }
    }
    if (i0 < i1) {
      const __m512 vc = _mm512_set1_ps(cum);
      if (i1 - i0 <= 16) {  // the common case: c1/c2 still hold this group's cards
        _mm512_mask_storeu_ps(lev + i0, sd_tail_mask(i1 - i0), _mm512_sub_ps(_mm512_sub_ps(vc, cs(c1)), cs(c2)));
      } else {
        for (int i = i0; i < i1; i += 16) {
          const __mmask16 m = sd_tail_mask(i1 - i);
          const __m512i w = sd_words(pe + i, m, 0);
          c1 = _mm512_and_si512(_mm512_srli_epi32(w, 16), b8);
          c2 = _mm512_srli_epi32(w, 24);
          _mm512_mask_storeu_ps(lev + i, m, _mm512_sub_ps(_mm512_sub_ps(vc, cs(c1)), cs(c2)));
        }
      }
    }
    i0 = i1;
    j0 = j1;
  }
  if (cum == 0.0f && cumf == 0.0f) return;
  // The scalar line `out += a*ltv + b*le + L*compat` is contracted by the compiler (GCC's default
  // -ffp-contract=fast for C++) to fma(L, compat, fma(a, ltv, b*le)); this is the same sequence.
  const __m512 vc = _mm512_set1_ps(cum), va = _mm512_set1_ps(W - T), vb = _mm512_set1_ps(T - L),
               vl = _mm512_set1_ps(L), vcf = _mm512_set1_ps(cumf);
  for (int i = 0; i < np; i += 16) {
    const __mmask16 m = sd_tail_mask(np - i);
    const __m512i w = sd_words(pe + i, m, 0);
    const __m512i k1 = _mm512_and_si512(_mm512_srli_epi32(w, 16), b8);
    const __m512i k2 = _mm512_srli_epi32(w, 24);
    const __m512i same = _mm512_srai_epi32(_mm512_slli_epi32(sd_words(pe + i, m, 4), 16), 16);  // int16
    const __m512 sr =
        _mm512_mask_i32gather_ps(_mm512_setzero_ps(), _mm512_mask_cmpge_epi32_mask(m, same, _mm512_setzero_si512()),
                                 same, ro, 4);
    const __m512 le = _mm512_add_ps(_mm512_maskz_loadu_ps(m, lev + i), sr);
    const __m512 compat = _mm512_add_ps(_mm512_sub_ps(_mm512_sub_ps(vc, cs(k1)), cs(k2)), sr);
    const __m512 v =
        _mm512_fmadd_ps(vl, compat, _mm512_fmadd_ps(va, _mm512_maskz_loadu_ps(m, ltv + i), _mm512_mul_ps(vb, le)));
    _mm512_mask_storeu_ps(ltv + i, m, v);  // ltv[i..i+15] is consumed: reuse it for the values
    if (compat_out) _mm512_mask_storeu_ps(lev + i, m, compat);  // and lev[] for the compatible mass
    if (fold) {  // lev[] holds the fold's compatible mass instead (compat_out is not used with fold)
      const __mmask16 sm = _mm512_mask_cmpge_epi32_mask(m, same, _mm512_setzero_si512());
      const __m512 fs = _mm512_mask_i32gather_ps(_mm512_setzero_ps(), sm, same, xf, 4);
      _mm512_mask_storeu_ps(lev + i, m, _mm512_add_ps(_mm512_sub_ps(_mm512_sub_ps(vcf, csf(k1)), csf(k2)), fs));
    }
  }
  if (fold) {
    const float pay = fold->pay;
    for (int i = 0; i < np; ++i) {
      const int idx = pe[i].idx;
      out[idx] += ltv[i];
      out[idx] = std::fma(pay, lev[i], out[idx]);
    }
    return;
  }
  if (compat_out) {
    for (int i = 0; i < np; ++i) {
      const int idx = pe[i].idx;
      out[idx] += ltv[i];
      compat_out[idx] = lev[i];
    }
  } else {
    for (int i = 0; i < np; ++i) out[pe[i].idx] += ltv[i];
  }
}
// #186: up to NT showdown terminals of one board in one sweep; job fi (if >= 0) carries the opponent's
// fused fold. Each job runs exactly the operations showdown_board_avx512 runs for it, in the same
// order (bit-identical outputs); shared are the decode of p's entries, each opponent entry's load and
// card masks, and the final pass's decode. Microbenchmark on srp_big boards, 5 mixed jobs: 0.75x.
template <int NT>
void showdown_batch_avx512(const ShowdownBoard& sb, int p, const SdJob* job, int fi) {
  const int o = 1 - p;
  const SdEntry* pe = sb.ent[p].data();
  const SdEntry* oe = sb.ent[o].data();
  const int np = static_cast<int>(sb.ent[p].size());
  const auto* gr = sb.groups[p].data();
  const int ng = static_cast<int>(sb.groups[p].size());
  ArenaScope sc;
  float* buf = sc.a.alloc(static_cast<size_t>(np) * 2 * NT);
  float* ltv[NT];
  float* lev[NT];
  for (int t = 0; t < NT; ++t) {
    ltv[t] = buf + static_cast<size_t>(2 * t) * np;
    lev[t] = ltv[t] + np;
  }
  CsRegs cs[NT], csf;
  float cum[NT] = {}, cumf = 0;
  const float* xf = fi >= 0 ? job[fi].xf : nullptr;
  const __m512i b8 = _mm512_set1_epi32(0xff);
  int i0 = 0, j0 = 0;
  for (int g = 0; g < ng; ++g) {
    const int i1 = gr[g].first, j1 = gr[g].second;
    __m512i c1 = _mm512_setzero_si512(), c2 = c1;
    if (i0 < i1) {
      for (int i = i0; i < i1; i += 16) {
        const __mmask16 m = sd_tail_mask(i1 - i);
        const __m512i w = sd_words(pe + i, m, 0);
        c1 = _mm512_and_si512(_mm512_srli_epi32(w, 16), b8);
        c2 = _mm512_srli_epi32(w, 24);
        for (int t = 0; t < NT; ++t)
          _mm512_mask_storeu_ps(ltv[t] + i, m, _mm512_sub_ps(_mm512_sub_ps(_mm512_set1_ps(cum[t]), cs[t](c1)), cs[t](c2)));
      }
    }
    for (int j = j0; j < j1; ++j) {
      const SdEntry q = oe[j];
      const uint64_t mm = (1ull << q.c1) | (1ull << q.c2);
      const __mmask16 k0 = static_cast<__mmask16>(mm), k1 = static_cast<__mmask16>(mm >> 16),
                      k2 = static_cast<__mmask16>(mm >> 32), k3 = static_cast<__mmask16>(mm >> 48);
      for (int t = 0; t < NT; ++t) {
        const float r = job[t].ro[q.idx];
        cum[t] += r;
        const __m512 vx = _mm512_set1_ps(r);
        cs[t].r[0] = _mm512_mask_add_ps(cs[t].r[0], k0, cs[t].r[0], vx);
        cs[t].r[1] = _mm512_mask_add_ps(cs[t].r[1], k1, cs[t].r[1], vx);
        cs[t].r[2] = _mm512_mask_add_ps(cs[t].r[2], k2, cs[t].r[2], vx);
        cs[t].r[3] = _mm512_mask_add_ps(cs[t].r[3], k3, cs[t].r[3], vx);
      }
      if (xf) {
        const float f = xf[q.idx];
        cumf += f;
        const __m512 vf = _mm512_set1_ps(f);
        csf.r[0] = _mm512_mask_add_ps(csf.r[0], k0, csf.r[0], vf);
        csf.r[1] = _mm512_mask_add_ps(csf.r[1], k1, csf.r[1], vf);
        csf.r[2] = _mm512_mask_add_ps(csf.r[2], k2, csf.r[2], vf);
        csf.r[3] = _mm512_mask_add_ps(csf.r[3], k3, csf.r[3], vf);
      }
    }
    if (i0 < i1) {
      if (i1 - i0 <= 16) {  // c1/c2 still hold this group's cards
        for (int t = 0; t < NT; ++t)
          _mm512_mask_storeu_ps(lev[t] + i0, sd_tail_mask(i1 - i0),
                                _mm512_sub_ps(_mm512_sub_ps(_mm512_set1_ps(cum[t]), cs[t](c1)), cs[t](c2)));
      } else {
        for (int i = i0; i < i1; i += 16) {
          const __mmask16 m = sd_tail_mask(i1 - i);
          const __m512i w = sd_words(pe + i, m, 0);
          c1 = _mm512_and_si512(_mm512_srli_epi32(w, 16), b8);
          c2 = _mm512_srli_epi32(w, 24);
          for (int t = 0; t < NT; ++t)
            _mm512_mask_storeu_ps(lev[t] + i, m, _mm512_sub_ps(_mm512_sub_ps(_mm512_set1_ps(cum[t]), cs[t](c1)), cs[t](c2)));
        }
      }
    }
    i0 = i1;
    j0 = j1;
  }
  bool live[NT];
  for (int t = 0; t < NT; ++t) live[t] = !(cum[t] == 0.0f && (t != fi || cumf == 0.0f));
  for (int i = 0; i < np; i += 16) {
    const __mmask16 m = sd_tail_mask(np - i);
    const __m512i w = sd_words(pe + i, m, 0);
    const __m512i k1 = _mm512_and_si512(_mm512_srli_epi32(w, 16), b8);
    const __m512i k2 = _mm512_srli_epi32(w, 24);
    const __m512i same = _mm512_srai_epi32(_mm512_slli_epi32(sd_words(pe + i, m, 4), 16), 16);  // int16
    const __mmask16 sm = _mm512_mask_cmpge_epi32_mask(m, same, _mm512_setzero_si512());
    for (int t = 0; t < NT; ++t) {
      if (!live[t]) continue;
      const __m512 sr = _mm512_mask_i32gather_ps(_mm512_setzero_ps(), sm, same, job[t].ro, 4);
      const __m512 le = _mm512_add_ps(_mm512_maskz_loadu_ps(m, lev[t] + i), sr);
      const __m512 compat = _mm512_add_ps(_mm512_sub_ps(_mm512_sub_ps(_mm512_set1_ps(cum[t]), cs[t](k1)), cs[t](k2)), sr);
      const __m512 v = _mm512_fmadd_ps(_mm512_set1_ps(job[t].L), compat,
                                       _mm512_fmadd_ps(_mm512_set1_ps(job[t].W - job[t].T), _mm512_maskz_loadu_ps(m, ltv[t] + i),
                                                       _mm512_mul_ps(_mm512_set1_ps(job[t].T - job[t].L), le)));
      _mm512_mask_storeu_ps(ltv[t] + i, m, v);
      if (job[t].compat) _mm512_mask_storeu_ps(lev[t] + i, m, compat);
      if (t == fi) {
        const __m512 fs = _mm512_mask_i32gather_ps(_mm512_setzero_ps(), sm, same, xf, 4);
        _mm512_mask_storeu_ps(lev[t] + i, m, _mm512_add_ps(_mm512_sub_ps(_mm512_sub_ps(_mm512_set1_ps(cumf), csf(k1)), csf(k2)), fs));
      }
    }
  }
  for (int t = 0; t < NT; ++t) {
    if (!live[t]) continue;
    float* out = job[t].out;
    if (t == fi) {
      const float pay = job[t].pay;
      for (int i = 0; i < np; ++i) {
        const int idx = pe[i].idx;
        out[idx] += ltv[t][i];
        out[idx] = std::fma(pay, lev[t][i], out[idx]);
      }
    } else if (float* cmp = job[t].compat) {
      for (int i = 0; i < np; ++i) {
        const int idx = pe[i].idx;
        out[idx] += ltv[t][i];
        cmp[idx] = lev[t][i];
      }
    } else {
      for (int i = 0; i < np; ++i) out[pe[i].idx] += ltv[t][i];
    }
  }
}

#endif  // PIO_SHOWDOWN_AVX512

#if PIO_SHOWDOWN_AVX512 || PIO_SHOWDOWN_AVX2
// Showdown jobs as SIMD lanes (#209): one 256-bit lane per job, plus one per fused fold, for batches
// of 3-8 lanes. showdown_batch_avx512 keeps a CsRegs set (4 zmm) per job and adds every opponent
// entry into each with four masked adds; here cs[] is 52 x 8 floats in memory, card-major, so one
// opponent entry is one row load and three adds for all jobs, and p's queries are plain row loads
// instead of vpermt2ps. Every lane runs exactly the scalar kernel's operations in the same order
// (cum and cs[] accumulate the same entries in the same order; lt / le / compat / value use the
// same expressions as showdown_board_avx512), so the outputs are bit-identical; test_solver's
// [river batch] check covers it. The reach rows are transposed hand-major first (8x8 register
// transposes), which replaces gathers: on Zen 5 a 256-bit gather per entry cost more than all of
// the adds it fed. Microbenchmark on srp_big boards (483 / 315 entries): 0.43-0.68x the time of
// showdown_batch_avx512 for 4-14 lanes; 1-3 lanes stay on it (0.86-1.45x there).
// It is plain AVX2 + FMA code (256-bit), so AVX2-only builds use it as well (#225).
static void showdown_lanes_256(const ShowdownBoard& sb, int p, int n, const SdJob* job, int ho) {
  const int o = 1 - p;
  const SdEntry* pe = sb.ent[p].data();
  const SdEntry* oe = sb.ent[o].data();
  const int np = static_cast<int>(sb.ent[p].size());
  const auto* gr = sb.groups[p].data();
  const int ng = static_cast<int>(sb.groups[p].size());
  const float* src[8];
  alignas(32) float va[8] = {}, vb[8] = {}, vl[8] = {}, vpay[8] = {};
  alignas(32) int32_t fsrc[8];
  int lanes = n;
  for (int t = 0; t < 8; ++t) {
    src[t] = job[0].ro;  // unused lanes: any readable row of length ho
    fsrc[t] = t;
  }
  for (int t = 0; t < n; ++t) {
    src[t] = job[t].ro;
    va[t] = job[t].W - job[t].T;
    vb[t] = job[t].T - job[t].L;
    vl[t] = job[t].L;
    if (job[t].xf) {
      src[lanes] = job[t].xf;
      fsrc[t] = lanes;
      vpay[t] = job[t].pay;
      ++lanes;
    }
  }
  ArenaScope sc;
  float* buf = sc.a.alloc(static_cast<size_t>(2 * np + ho + 1) * 8 + 8);
  float* ltT = reinterpret_cast<float*>((reinterpret_cast<uintptr_t>(buf) + 31) & ~uintptr_t(31));
  float* leT = ltT + static_cast<size_t>(np) * 8;
  float* roH = leT + static_cast<size_t>(np) * 8;  // (ho + 1) x 8: each lane's reach by opponent hand; row ho = 0
  int h0 = 0;
  for (; h0 + 8 <= ho; h0 += 8) {
    const __m256 r0 = _mm256_loadu_ps(src[0] + h0), r1 = _mm256_loadu_ps(src[1] + h0);
    const __m256 r2 = _mm256_loadu_ps(src[2] + h0), r3 = _mm256_loadu_ps(src[3] + h0);
    const __m256 r4 = _mm256_loadu_ps(src[4] + h0), r5 = _mm256_loadu_ps(src[5] + h0);
    const __m256 r6 = _mm256_loadu_ps(src[6] + h0), r7 = _mm256_loadu_ps(src[7] + h0);
    const __m256 t0 = _mm256_unpacklo_ps(r0, r1), t1 = _mm256_unpackhi_ps(r0, r1);
    const __m256 t2 = _mm256_unpacklo_ps(r2, r3), t3 = _mm256_unpackhi_ps(r2, r3);
    const __m256 t4 = _mm256_unpacklo_ps(r4, r5), t5 = _mm256_unpackhi_ps(r4, r5);
    const __m256 t6 = _mm256_unpacklo_ps(r6, r7), t7 = _mm256_unpackhi_ps(r6, r7);
    const __m256 u0 = _mm256_shuffle_ps(t0, t2, 0x44), u1 = _mm256_shuffle_ps(t0, t2, 0xEE);
    const __m256 u2 = _mm256_shuffle_ps(t1, t3, 0x44), u3 = _mm256_shuffle_ps(t1, t3, 0xEE);
    const __m256 u4 = _mm256_shuffle_ps(t4, t6, 0x44), u5 = _mm256_shuffle_ps(t4, t6, 0xEE);
    const __m256 u6 = _mm256_shuffle_ps(t5, t7, 0x44), u7 = _mm256_shuffle_ps(t5, t7, 0xEE);
    float* d = roH + static_cast<size_t>(8) * h0;
    _mm256_store_ps(d + 0, _mm256_permute2f128_ps(u0, u4, 0x20));
    _mm256_store_ps(d + 8, _mm256_permute2f128_ps(u1, u5, 0x20));
    _mm256_store_ps(d + 16, _mm256_permute2f128_ps(u2, u6, 0x20));
    _mm256_store_ps(d + 24, _mm256_permute2f128_ps(u3, u7, 0x20));
    _mm256_store_ps(d + 32, _mm256_permute2f128_ps(u0, u4, 0x31));
    _mm256_store_ps(d + 40, _mm256_permute2f128_ps(u1, u5, 0x31));
    _mm256_store_ps(d + 48, _mm256_permute2f128_ps(u2, u6, 0x31));
    _mm256_store_ps(d + 56, _mm256_permute2f128_ps(u3, u7, 0x31));
  }
  for (; h0 < ho; ++h0)
    for (int t = 0; t < 8; ++t) roH[8 * h0 + t] = src[t][h0];
  _mm256_store_ps(roH + static_cast<size_t>(8) * ho, _mm256_setzero_ps());

  alignas(32) float cs[NUM_CARDS][8];
  for (int c = 0; c < NUM_CARDS; ++c) _mm256_store_ps(cs[c], _mm256_setzero_ps());
  __m256 cum = _mm256_setzero_ps();
  auto query = [&](const SdEntry& q) {
    return _mm256_sub_ps(_mm256_sub_ps(cum, _mm256_load_ps(cs[q.c1])), _mm256_load_ps(cs[q.c2]));
  };
  int i0 = 0, j0 = 0;
  for (int g = 0; g < ng; ++g) {
    const int i1 = gr[g].first, j1 = gr[g].second;
    for (int i = i0; i < i1; ++i) _mm256_store_ps(ltT + 8 * i, query(pe[i]));
    for (int j = j0; j < j1; ++j) {
      const SdEntry q = oe[j];
      const __m256 v = _mm256_load_ps(roH + 8 * q.idx);
      cum = _mm256_add_ps(cum, v);
      _mm256_store_ps(cs[q.c1], _mm256_add_ps(_mm256_load_ps(cs[q.c1]), v));
      _mm256_store_ps(cs[q.c2], _mm256_add_ps(_mm256_load_ps(cs[q.c2]), v));
    }
    for (int i = i0; i < i1; ++i) _mm256_store_ps(leT + 8 * i, query(pe[i]));
    i0 = i1;
    j0 = j1;
  }
  // Same sequence as showdown_board_avx512: v = fma(L, compat, fma(a, lt, b*le)); out = 0 + v (the jobs'
  // out rows start zeroed and the kernels add into them); a fused fold then does out = fma(pay, cf, out)
  // with cf the fold lane's compat. Lanes without a fold get pay 0, and fma(0, x, out) == out exactly
  // (out is never -0 after the + 0, and compat is finite).
  const __m256 A = _mm256_load_ps(va), B = _mm256_load_ps(vb), Lv = _mm256_load_ps(vl), PAY = _mm256_load_ps(vpay);
  const __m256i FS = _mm256_load_si256(reinterpret_cast<const __m256i*>(fsrc));
  for (int i = 0; i < np; ++i) {
    const SdEntry q = pe[i];
    const __m256 sr = _mm256_load_ps(roH + 8 * (q.same >= 0 ? q.same : ho));
    const __m256 le = _mm256_add_ps(_mm256_load_ps(leT + 8 * i), sr);
    const __m256 compat = _mm256_add_ps(query(q), sr);
    __m256 v = _mm256_fmadd_ps(Lv, compat, _mm256_fmadd_ps(A, _mm256_load_ps(ltT + 8 * i), _mm256_mul_ps(B, le)));
    v = _mm256_add_ps(_mm256_setzero_ps(), v);
    v = _mm256_fmadd_ps(PAY, _mm256_permutevar8x32_ps(compat, FS), v);
    _mm256_store_ps(ltT + 8 * i, v);
    _mm256_store_ps(leT + 8 * i, compat);
  }
  for (int t = 0; t < n; ++t) {
    float* out = job[t].out;
    for (int i = 0; i < np; ++i) out[pe[i].idx] = ltT[8 * i + t];
    if (float* cmp = job[t].compat)
      for (int i = 0; i < np; ++i) cmp[pe[i].idx] = leT[8 * i + t];
  }
}

#endif

#if PIO_SHOWDOWN_NEON
// Across the river cards of one turn the reaches are constant. Pack them
// on the first board and accumulate values with the same lane per line.
struct CheckdownRows {
  float* reach;
  float* sums;
  float* copy;  // unblocked values for this card's isomorphic deals, if any
  bool first;
};

// The first n of W lanes hold showdown reaches. Paired folds occupy lanes at the
// other end, in reverse order. Compute compatible mass across all W lanes, but if
// the last four hold only folds or padding, omit that vector from both rank rows
// (R = W - 4). Keep the scalar kernel's accumulation and payoff order in each lane.
template <int W, int R = W, bool Checks = false>
static void showdown_lanes_neon(const ShowdownBoard& sb, int p, int n, const SdJob* job, int ho, int folds,
                                CheckdownRows group = {}) {
  static_assert(W == 4 || W == 8 || W == 12 || W == 16);
  static_assert(R > 0 && (R == W || R == W - 4));
  static_assert(!Checks || R == W);
  constexpr int NH = W / 4, NR = R / 4;  // vectors in each reach row and each rank row
  const int o = 1 - p;
  const SdEntry* pe = sb.ent[p].data();
  const SdEntry* oe = sb.ent[o].data();
  const int np = static_cast<int>(sb.ent[p].size());
  const auto* gr = sb.groups[p].data();
  const int ng = static_cast<int>(sb.groups[p].size());
  const float* src[W];
  alignas(16) float va[R] = {}, vb[R] = {}, vl[R] = {};
  // Put jobs with a fused fold first, ordinary jobs next and those returning compatible mass
  // last. The fold reach for job j goes in lane W - 1 - j. This makes both source lanes known at
  // compile time in the final pass, regardless of the order in which the walk queued the jobs.
  float* out[R] = {};
  float* cmp[R] = {};
  float pay[W / 2] = {};
  int f = 0, regular = folds, last = n;
  bool fold_with_compat = false;
  for (int t = 0; t < W; ++t) src[t] = job[0].ro;  // unused lanes: any readable row of length ho
  for (int t = 0; t < n; ++t) {
    const SdJob& a = job[t];
    const int j = a.xf ? f++ : (a.compat ? --last : regular++);
    src[j] = a.ro;
    va[j] = a.W - a.T;
    vb[j] = a.T - a.L;
    vl[j] = a.L;
    out[j] = a.out;
    cmp[j] = a.compat;
    if (a.xf) {
      src[W - 1 - j] = a.xf;
      pay[j] = a.pay;
      fold_with_compat |= a.compat != nullptr;
    }
  }
  ArenaScope sc;
  const size_t rank_size = static_cast<size_t>(np) * R;
  float* buf = sc.a.alloc(2 * rank_size + (Checks ? 0 : (static_cast<size_t>(ho) + 1) * W) + 4);
  float* ltT = reinterpret_cast<float*>((reinterpret_cast<uintptr_t>(buf) + 15) & ~uintptr_t(15));
  float* leT = ltT + rank_size;
  // Put the zero row at index -1, the same sentinel as SdEntry::same.
  float* roH = Checks ? group.reach : leT + rank_size + W;
  if (!Checks || group.first) {
    int h0 = 0;
    for (; h0 + 4 <= ho; h0 += 4) {
      for (int half = 0; half < NH; ++half) {
        const float* const* s4 = src + 4 * half;
        const float32x4_t r0 = vld1q_f32(s4[0] + h0), r1 = vld1q_f32(s4[1] + h0);
        const float32x4_t r2 = vld1q_f32(s4[2] + h0), r3 = vld1q_f32(s4[3] + h0);
        const float64x2_t t0 = vreinterpretq_f64_f32(vtrn1q_f32(r0, r1)), t1 = vreinterpretq_f64_f32(vtrn2q_f32(r0, r1));
        const float64x2_t t2 = vreinterpretq_f64_f32(vtrn1q_f32(r2, r3)), t3 = vreinterpretq_f64_f32(vtrn2q_f32(r2, r3));
        float* d = roH + static_cast<size_t>(W) * h0 + 4 * half;
        vst1q_f32(d, vreinterpretq_f32_f64(vtrn1q_f64(t0, t2)));
        vst1q_f32(d + W, vreinterpretq_f32_f64(vtrn1q_f64(t1, t3)));
        vst1q_f32(d + 2 * W, vreinterpretq_f32_f64(vtrn2q_f64(t0, t2)));
        vst1q_f32(d + 3 * W, vreinterpretq_f32_f64(vtrn2q_f64(t1, t3)));
      }
    }
    for (; h0 < ho; ++h0)
      for (int t = 0; t < W; ++t) roH[W * h0 + t] = src[t][h0];
    for (int t = 0; t < W; ++t) roH[t - W] = 0.0f;
  }

  alignas(16) float cs[NUM_CARDS][W];
  std::memset(cs, 0, sizeof(cs));
  float32x4_t cum[NH];
  for (int k = 0; k < NH; ++k) cum[k] = vdupq_n_f32(0.0f);
  auto qh = [&](const SdEntry& q, int k) {
    return vsubq_f32(vsubq_f32(cum[k], vld1q_f32(cs[q.c1] + 4 * k)), vld1q_f32(cs[q.c2] + 4 * k));
  };
  int i0 = 0, j0 = 0;
  for (int g = 0; g < ng; ++g) {
    const int i1 = gr[g].first, j1 = gr[g].second;
    if (j0 == j1) {
      // No opponent tied this strength, so the two rank queries are identical.
      for (int i = i0; i < i1; ++i)
        for (int k = 0; k < NR; ++k) {
          const float32x4_t v = qh(pe[i], k);
          vst1q_f32(ltT + R * i + 4 * k, v);
          vst1q_f32(leT + R * i + 4 * k, v);
        }
    } else {
      for (int i = i0; i < i1; ++i)
        for (int k = 0; k < NR; ++k) vst1q_f32(ltT + R * i + 4 * k, qh(pe[i], k));
      // Hands of the same strength often share the high card (#782). Keep
      // its sum in registers for each run. Every low card in the run differs
      // from hi, so its updates cannot read or overwrite that sum.
      int j = j0;
      do {
        const int hi = oe[j].c1;
        float32x4_t high[NH];
        for (int k = 0; k < NH; ++k) high[k] = vld1q_f32(cs[hi] + 4 * k);
        do {
          const SdEntry q = oe[j];
          for (int k = 0; k < NH; ++k) {
            const float32x4_t v = vld1q_f32(roH + W * q.idx + 4 * k);
            cum[k] = vaddq_f32(cum[k], v);
            high[k] = vaddq_f32(high[k], v);
            vst1q_f32(cs[q.c2] + 4 * k, vaddq_f32(vld1q_f32(cs[q.c2] + 4 * k), v));
          }
          ++j;
        } while (j < j1 && oe[j].c1 == hi);
        for (int k = 0; k < NH; ++k) vst1q_f32(cs[hi] + 4 * k, high[k]);
      } while (j < j1);
      for (int i = i0; i < i1; ++i)
        for (int k = 0; k < NR; ++k) vst1q_f32(leT + R * i + 4 * k, qh(pe[i], k));
    }
    i0 = i1;
    j0 = j1;
  }
  float32x4_t Av[NR], Bv[NR], Lv[NR];
  for (int k = 0; k < NR; ++k) {
    Av[k] = vld1q_f32(va + 4 * k);
    Bv[k] = vld1q_f32(vb + 4 * k);
    Lv[k] = vld1q_f32(vl + 4 * k);
  }
  const float32x4_t Z = vdupq_n_f32(0.0f);
  // Write each hand straight from the vectors. Specialize just this loop for the common counts
  // of jobs, folds and compatible rows, so the stores need no per-hand branches (#730).
  // A negative compat_count leaves each job to request its own compatible mass.
  auto finish = [&](int count, int paired, int compat_count) __attribute__((always_inline)) {
    if (n != count || folds != paired || (compat_count >= 0 && (fold_with_compat || n - last != compat_count)))
      return false;
    for (int i = 0; i < np; ++i) {
      float32x4_t val[NR], mass[NH];
      const SdEntry q = pe[i];
      const float* sr = roH + W * q.same;
      for (int k = 0; k < NR; ++k) {
        const float32x4_t srk = vld1q_f32(sr + 4 * k);
        const float32x4_t le = vaddq_f32(vld1q_f32(leT + R * i + 4 * k), srk);
        const float32x4_t c = vaddq_f32(qh(q, k), srk);
        // fma(L, compat, fma(a, lt, b*le)), then 0 + v (the scalar kernel adds into a zeroed row)
        const float32x4_t v = vfmaq_f32(
            vfmaq_f32(vmulq_f32(Bv[k], le), Av[k], vld1q_f32(ltT + R * i + 4 * k)), Lv[k], c);
        val[k] = vaddq_f32(Z, v);
        mass[k] = c;
      }
      if constexpr (Checks) {
        for (int k = 0; k < NR; ++k) {
          float* dst = group.sums + W * q.idx + 4 * k;
          vst1q_f32(dst, vaddq_f32(vld1q_f32(dst), val[k]));
          if (group.copy) vst1q_f32(group.copy + W * q.idx + 4 * k, val[k]);
        }
        continue;
      }
      for (int k = NR; k < NH; ++k) mass[k] = vaddq_f32(qh(q, k), vld1q_f32(sr + 4 * k));
#if defined(__clang__)
#pragma clang loop unroll(full)
#elif defined(__GNUC__)
#pragma GCC unroll 16
#endif
      for (int t = 0; t < R; ++t) {
        if (t >= count) continue;
        float v = val[t / 4][t % 4];
        const int fold_lane = W - 1 - t;
        if (t < W / 2 && t < paired) v = std::fma(pay[t], mass[fold_lane / 4][fold_lane % 4], v);
        out[t][q.idx] = v;
        if (compat_count < 0 ? cmp[t] != nullptr : t >= count - compat_count) cmp[t][q.idx] = mass[t / 4][t % 4];
      }
    }
    return true;
  };
  if constexpr (Checks) {
    finish(n, 0, 0);
    return;
  }
  // One bet size on each line gives two showdowns and a fold. Our
  // folds use compatible rows, the opponent's folds use extra lanes.
  if constexpr (R == W) {
    if (finish(R, 0, R / 2)) return;
    if constexpr (R >= 8)
      if (finish(R - 2, 0, R / 2 - 1)) return;
  } else {
    if constexpr (R <= 8)
      if (finish(R, R / 2, 0)) return;
    if constexpr (R >= 8)
      if (finish(R - 2, R / 2 - 1, 0)) return;
  }
  if constexpr (W == 4) {
    if (finish(2, 1, 0) || finish(3, 1, 1) || finish(2, 0, 1)) return;
  } else if constexpr (W == 8 && R == 4) {
    if (finish(4, 1, 2) || finish(4, 2, 1) || finish(3, 2, 0)) return;
  } else if constexpr (W == 8) {
    if (finish(5, 2, 2) || finish(6, 2, 3) || finish(5, 2, 3) ||
        finish(5, 3, 2) || finish(6, 2, 4) || finish(5, 3, 1)) return;
  } else if constexpr (W == 12 && R == 8) {
    if (finish(7, 3, 3) || finish(6, 3, 2) || finish(8, 4, 3) || finish(8, 3, 4) || finish(6, 4, 1)) return;
  } else if constexpr (W == 16 && R == 12) {
    if (finish(11, 5, 6) || finish(11, 5, 5) || finish(9, 4, 4) ||
        finish(10, 5, 5) || finish(10, 5, 4) || finish(10, 4, 5)) return;
  }
  finish(n, folds, -1);  // any mix, including a job with both outputs and a fused fold
}
#endif

// showdown_batch's callers hand it unzeroed rows. The lanes kernels store `out` and `compat` at every
// unblocked hand, with no early exit, so before them only the board-blocked hands need a zero. The other
// kernels add into `out` and skip a job whose opponent mass is zero without writing anything, so their
// rows are zeroed whole, as the walk used to. (M4, 25bb fixture: zeroing whole rows in the walk was 2.7%
// of the samples.)
static void zero_rows(const ShowdownBoard& sb, int p, const SdJob* job, int n, bool store) {
  const auto& bl = sb.blocked[p];
  const size_t hp = sb.ent[p].size() + bl.size();
  for (int t = 0; t < n; ++t) {
    float* c = job[t].compat;
    if (store) {
      for (uint16_t h : bl) job[t].out[h] = 0.0f;
      if (c)
        for (uint16_t h : bl) c[h] = 0.0f;
    } else {
      std::memset(job[t].out, 0, sizeof(float) * hp);
      if (c) std::memset(c, 0, sizeof(float) * hp);
    }
  }
}

void showdown_batch(const ShowdownBoard& sb, int p, int n, const SdJob* job, int ho) {
#if PIO_SHOWDOWN_AVX512
  // Packs of up to 8 lanes (a job, plus one more for a fused fold) go to showdown_lanes_256. Packs of
  // 1-3 lanes (at most one fused fold), where its fixed cost does not pay, use showdown_batch_avx512 as
  // before; the small bench trees have nothing else (flop_3bet: 1 job per board; deep, flop_srp_2: 1-2).
  int k = 0;
  while (k < n) {
    int lanes = 0, m = 0, fi = -1;
    while (k + m < n && lanes + 1 + (job[k + m].xf ? 1 : 0) <= 8) {
      if (job[k + m].xf) fi = m;
      lanes += 1 + (job[k + m].xf ? 1 : 0);
      ++m;
    }
    // The small AVX-512 kernel reuses the compatible mass row for the fold.
    // If a job needs both, the lanes kernel keeps the two masses separate.
    const bool use_lanes = lanes >= 4 || (fi >= 0 && job[k + fi].compat);
    zero_rows(sb, p, job + k, m, use_lanes);
    switch (use_lanes ? 0 : m) {
      case 1: showdown_batch_avx512<1>(sb, p, job + k, fi); break;
      case 2: showdown_batch_avx512<2>(sb, p, job + k, fi); break;
      case 3: showdown_batch_avx512<3>(sb, p, job + k, fi); break;
      default: showdown_lanes_256(sb, p, m, job + k, ho); break;
    }
    k += m;
  }
#elif PIO_SHOWDOWN_NEON || PIO_SHOWDOWN_AVX2
  // ARM can batch up to sixteen lanes including folds. Even with full ranges,
  // avoiding another board pass pays for the larger scratch rows (#762).
  // A lone job without a fold stays on the scalar kernel.
  constexpr int max_lanes = PIO_SHOWDOWN_NEON ? 16 : 8;
  int k = 0;
  while (k < n) {
    int lanes = 0, m = 0;
    while (k + m < n && lanes + 1 + (job[k + m].xf ? 1 : 0) <= max_lanes) {
      lanes += 1 + (job[k + m].xf ? 1 : 0);
      ++m;
    }
    zero_rows(sb, p, job + k, m, lanes >= 2);
    if (lanes >= 2) {
#if PIO_SHOWDOWN_NEON
      if (lanes <= 4) showdown_lanes_neon<4>(sb, p, m, job + k, ho, lanes - m);
      else if (lanes <= 8 && m <= 4) showdown_lanes_neon<8, 4>(sb, p, m, job + k, ho, lanes - m);
      else if (lanes <= 8) showdown_lanes_neon<8>(sb, p, m, job + k, ho, lanes - m);
      else if (lanes <= 12 && m <= 8) showdown_lanes_neon<12, 8>(sb, p, m, job + k, ho, lanes - m);
      else if (lanes <= 12) showdown_lanes_neon<12>(sb, p, m, job + k, ho, lanes - m);
      else if (m <= 12) showdown_lanes_neon<16, 12>(sb, p, m, job + k, ho, lanes - m);
      else showdown_lanes_neon<16>(sb, p, m, job + k, ho, lanes - m);
#else
      showdown_lanes_256(sb, p, m, job + k, ho);
#endif
    } else {
      for (int i = k; i < k + m; ++i) {
        const SdFold f{job[i].xf, job[i].pay};
        showdown_board_scalar(sb, job[i].W, job[i].L, job[i].T, p, job[i].ro, job[i].out, job[i].compat,
                              job[i].xf ? &f : nullptr);
      }
    }
    k += m;
  }
#else
  (void)ho;
  zero_rows(sb, p, job, n, false);
  for (int i = 0; i < n; ++i) {
    const SdFold f{job[i].xf, job[i].pay};
    showdown_board_scalar(sb, job[i].W, job[i].L, job[i].T, p, job[i].ro, job[i].out, job[i].compat,
                          job[i].xf ? &f : nullptr);
  }
#endif
}

void Solver::showdown_board(const ShowdownBoard& sb, float W, float L, float T, int p, const float* ro, float* out,
                            float* compat, const SdFold* fold) const {
#if PIO_SHOWDOWN_AVX512
  showdown_board_avx512(sb, W, L, T, p, ro, out, compat, fold);
#else
  showdown_board_scalar(sb, W, L, T, p, ro, out, compat, fold);
#endif
}

void showdown_board_scalar(const ShowdownBoard& sb, float W, float L, float T, int p, const float* ro, float* out,
                           float* compat_out, const SdFold* fold) {
  const int o = 1 - p;
  const SdEntry* pe = sb.ent[p].data();
  const SdEntry* oe = sb.ent[o].data();
  const int np = static_cast<int>(sb.ent[p].size());
  const int no = static_cast<int>(sb.ent[o].size());
  const auto* gr = sb.groups[p].data();
  const int ng = static_cast<int>(sb.groups[p].size());

  // One pass in strength order (see ShowdownBoard::groups): cumulative opponent mass and per-card mass
  // give, for each of p's hands, the mass of strictly weaker (lt) and weaker-or-equal (le) opponents.
  ArenaScope sc;
  float* ltv = sc.a.alloc(static_cast<size_t>(np) * 2);
  float* lev = ltv + np;
  float cs[NUM_CARDS] = {0}, csf[NUM_CARDS] = {0};
  float cum = 0, cumf = 0;
  // Consecutive hands often share their high card. As in the NEON batch,
  // keep its sum in a register until the run ends. The low cards are
  // distinct from it, so each card still sees its additions in order.
  auto accumulate = [&](int j, int end, const float* reach, float& total, float* cards) {
    while (j < end) {
      const int hi = oe[j].c1;
      float high = cards[hi];
      do {
        const SdEntry q = oe[j];
        const float r = reach[q.idx];
        total += r;
        high += r;
        cards[q.c2] += r;
      } while (++j < end && oe[j].c1 == hi);
      cards[hi] = high;
    }
  };
  // A hand with no showdown reach can still fold.
  if (fold) accumulate(0, no, fold->xf, cumf, csf);

  // Both rank sums are zero below the weakest live opponent.
  int i0 = 0, j0 = 0, g = 0;
  while (j0 < no && ro[oe[j0].idx] == 0.f) ++j0;
  while (g < ng && gr[g].second <= j0) ++g;
  if (g) i0 = gr[g - 1].first;
  if (i0) {
    std::fill_n(ltv, i0, 0.f);
    std::fill_n(lev, i0, 0.f);
  }
  auto mass = [&](const SdEntry& q) { return cum - cs[q.c1] - cs[q.c2]; };
  for (; g < ng; ++g) {
    const int i1 = gr[g].first, j1 = gr[g].second;
    // Ignore leading hands with no reach. Without a live opponent at
    // this strength the two rank queries give the same result (#788).
    while (j0 < j1 && ro[oe[j0].idx] == 0.f) ++j0;
    if (j0 == j1) {
      for (int i = i0; i < i1; ++i) ltv[i] = lev[i] = mass(pe[i]);
    } else {
      for (int i = i0; i < i1; ++i) ltv[i] = mass(pe[i]);
      accumulate(j0, j1, ro, cum, cs);
      for (int i = i0; i < i1; ++i) lev[i] = mass(pe[i]);
    }
    i0 = i1;
    j0 = j1;
  }
  if (cum == 0.0f && cumf == 0.0f) return;
  // value = W*lt + L*(compat - le) + T*(le - lt) = (W - T)*lt + (T - L)*le + L*compat; the identical combo
  // (equal strength, inside "le") is subtracted twice by inclusion-exclusion and added back once.
  const float a = W - T, b = T - L;
  // Select the address before the load for hands with no identical
  // opponent combo. The same zero also serves the fold calculation.
  const float zero = 0.f;
  for (int i = 0; i < np; ++i) {
    const SdEntry q = pe[i];
    const int s = q.same;
    const float sr = *(s >= 0 ? ro + s : &zero);
    const float le = lev[i] + sr;
    const float compat = mass(q) + sr;
    out[q.idx] += a * ltv[i] + b * le + L * compat;
    if (compat_out) compat_out[q.idx] = compat;
    if (fold) {
      const float fs = *(s >= 0 ? fold->xf + s : &zero);
      const float cf = cumf - csf[q.c1] - csf[q.c2] + fs;
      out[q.idx] = std::fma(fold->pay, cf, out[q.idx]);
    }
  }
}

#if defined(__APPLE__) && defined(__aarch64__) && defined(__clang__)
// As with the compact tables, GCC can round a product differently
// in a batch. Keep its original loop below.
namespace {
// Each hand keeps its own sixteen partial sums. The short final group
// precedes those sums in the reduction, as in a single-row product.
template <int rows, class E>
[[gnu::noinline]] void table_product(const E* table, const float* reach, int n, const int* start,
                                    int count, float* out) {
  float part[rows][16]{};
  for (int g = 0; g < count; ++g) {
    const int j = start[g];
    for (int a = 0; a < rows; ++a) {
      const E* row = table + a * n;
      for (int i = 0; i < 16; ++i) part[a][i] += reach[j + i] * static_cast<float>(row[j + i]);
    }
  }
  for (int a = 0; a < rows; ++a) {
    const E* row = table + a * n;
    float d = 0.f;
    for (int j = n - n % 16; j < n; ++j) d += reach[j] * static_cast<float>(row[j]);
    for (int i = 0; i < 16; ++i) d += part[a][i];
    out[a] = d;
  }
}

// Two live rows share the same output. Apply them in hand order.
template <class E>
[[gnu::noinline]] void two_rows(float* __restrict s, int n, const E* row, float a, const E* next, float b) {
  for (int j = 0; j < n; ++j) {
    s[j] += a * static_cast<float>(row[j]);
    s[j] += b * static_cast<float>(next[j]);
  }
}
}  // namespace
#endif

template <class E>
void Solver::allin_table_value(const AllinRunouts& ar, const E* e2, float W, float L, int p, const float* ro,
                               float* out) const {
  const int H0 = g_.num_hands(0), H1 = g_.num_hands(1);
  const int Hp = g_.num_hands(p);
  const float half = 0.5f * (W - L) * ar.scale;
  const float twoV = 2.0f * static_cast<float>(ar.valid);
  ArenaScope sc;
  float* cm = sc.a.alloc(Hp);
  compat_mass(p, ro, cm);
  if (p == 0) {
#if defined(__APPLE__) && defined(__aarch64__) && defined(__clang__)
    const triangle::ReachBlocks used(ro, H1);
    int count = 0;
    while (used.start[count] < H1) ++count;
    int h = 0;
    for (; h + 4 <= H0; h += 4)
      table_product<4>(e2 + h * H1, ro, H1, used.start, count, out + h);
    for (; h < H0; ++h)
      table_product<1>(e2 + h * H1, ro, H1, used.start, count, out + h);
    for (int j = 0; j < H0; ++j) out[j] = half * out[j] + L * cm[j];
#else
    for (int h = 0; h < H0; ++h) {
      const E* row = e2 + static_cast<size_t>(h) * H1;
      float part[16] = {};
      int o = 0;
      for (; o + 16 <= H1; o += 16)
        for (int l = 0; l < 16; ++l) part[l] += ro[o + l] * static_cast<float>(row[o + l]);
      float d = 0.0f;
      for (; o < H1; ++o) d += ro[o] * static_cast<float>(row[o]);
      for (int l = 0; l < 16; ++l) d += part[l];
      out[h] = half * d + L * cm[h];
    }
#endif
  } else {
    float* acc = sc.a.alloc_zero(H1);
#if defined(__APPLE__) && defined(__aarch64__) && defined(__clang__)
    int prev = -1;
    for (int h = 0; h < H0; ++h) {
      if (ro[h] == 0.f) continue;
      if (prev < 0) {
        prev = h;
      } else {
        two_rows(acc, H1, e2 + prev * H1, ro[prev], e2 + h * H1, ro[h]);
        prev = -1;
      }
    }
    if (prev >= 0) triangle::tri_axpy(acc, ro[prev], e2 + prev * H1, H1);
#else
    for (int h = 0; h < H0; ++h) {
      const float r = ro[h];
      if (r == 0.0f) continue;  // most opponent hands have no reach at an all-in
      const E* row = e2 + static_cast<size_t>(h) * H1;
      for (int o = 0; o < H1; ++o) acc[o] += r * static_cast<float>(row[o]);
    }
#endif
    for (int j = 0; j < H1; ++j) out[j] = half * (twoV * cm[j] - acc[j]) + L * cm[j];
  }
}

// The same value from a compact table (AllinRunouts::tri8): with c = e2 - V antisymmetric,
// sum_o ro[o] * e2[h][o] = S[h] + V * compat(h), S[h] = sum_o ro[o] * c[h][o], and the IP player's count
// against OOP's hand h, 2V - e2[h][x] = V + c[x][h], gives the same expression: one function for both.
// A row of the triangle serves twice, as the part of S[i] under the diagonal and, negated, as column i
// of the rows above it.
template <class E>
void Solver::allin_tri_value(const AllinRunouts& ar, const E* tri, float W, float L, int p, const float* ro,
                             float* out) const {
  const int n = static_cast<int>(ar.live.size());
  const uint16_t* live = ar.live.data();
  const float half = 0.5f * (W - L) * ar.scale;
  const float V = static_cast<float>(ar.valid);
  ArenaScope sc;
  float* cm = sc.a.alloc(g_.num_hands(p));
  compat_mass(p, ro, cm);
  float* r = sc.a.alloc(n);
  float* s = sc.a.alloc_zero(n);
  for (int i = 0; i < n; ++i) r[i] = ro[live[i]];
  triangle::sum(tri, r, s, n, allin_digits);
  for (int i = 0; i < n; ++i) {
    const int h = live[i];
    out[h] = half * (s[i] + V * cm[h]) + L * cm[h];
  }
}

// Keep the preflop table product out of the postflop showdown path.
[[gnu::noinline]]
static void exact_preflop_value(const GameTree& g, int p, const float* ro, float* out,
                                float W, float L, float T) {
  // Preflop all-in / pure preflop exit: exact equity via the hand-vs-hand table. For hand h,
  // value(h) = sum_o ro[o] * (W*win(h,o) + T*tie(h,o) + L*lose(h,o)) / C(48,5) over disjoint o;
  // with unit payoff u = L + (W - L)*win/N + (T - L)*tie/N this is a matrix-vector product.
  const PfTable& t = pf_table();
  const int o = 1 - p;
  const int Hp = g.num_hands(p);
  const int Ho = g.num_hands(o);
  const uint16_t* phands = g.hands[p].data();
  const uint16_t* ohands = g.hands[o].data();
  const double a = static_cast<double>(W - L) / PF_BOARDS_PER_PAIR;
  const double b = static_cast<double>(T - L) / PF_BOARDS_PER_PAIR;
  int h = 0;
  if (Hp >= 4 && Ho >= 4) {
    static const auto masks = [] {
      std::array<uint64_t, NUM_COMBOS> result;
      for (int c = 0; c < NUM_COMBOS; ++c) result[c] = combo_mask(c);
      return result;
    }();

    // Compact nonzero reaches once in opponent order. The bets and
    // deals above this leaf can run in parallel.
    struct Opponent {
      uint64_t mask;
      uint32_t hand;
      float reach;
    };
    std::vector<Opponent> live;
    live.reserve(Ho);
    for (int j = 0; j < Ho; ++j) {
      if (ro[j] == 0.0f) continue;
      live.push_back({masks[ohands[j]], ohands[j], ro[j]});
    }

    // Read a whole row per opponent when most hands are needed, or
    // when few enough rows are live. Opponent wins are our losses.
    // Recover our wins in integers before doing the same arithmetic.
    if (Hp >= 3 * NUM_COMBOS / 4 || (Hp >= NUM_COMBOS / 2 && live.size() < NUM_COMBOS / 8)) {
      std::vector<double> totals(2 * NUM_COMBOS);
      double* acc = totals.data();
      double* compat = acc + NUM_COMBOS;
      for (const Opponent& x : live) {
        const uint32_t* losses = t.win.data() + x.hand * NUM_COMBOS;
        const uint32_t* ties = t.tie.data() + x.hand * NUM_COMBOS;
        for (int k = 0; k < NUM_COMBOS; ++k) {
          const double r = (masks[k] & x.mask) ? 0.0 : x.reach;
          const uint32_t win = PF_BOARDS_PER_PAIR - losses[k] - ties[k];
          compat[k] += r;
          acc[k] += r * (a * win + b * ties[k]);
        }
      }
      for (int k = 0; k < Hp; ++k) {
        const int id = phands[k];
        out[k] = static_cast<float>(acc[id] + compat[id] * L);
      }
      return;
    }

    // For a short range, read only its own rows. Several hands can
    // share the same list of opponents and keep independent sums.
    constexpr int width = 4;
    for (; h + width <= Hp; h += width) {
      uint64_t blocked[width];
      const uint32_t *win[width], *tie[width];
      for (int i = 0; i < width; ++i) {
        const int hand = phands[h + i];
        blocked[i] = masks[hand];
        win[i] = t.win.data() + hand * NUM_COMBOS;
        tie[i] = t.tie.data() + hand * NUM_COMBOS;
      }
      double acc[width]{}, compat[width]{};
      for (const Opponent& x : live) {
        for (int i = 0; i < width; ++i) {
          const double r = (x.mask & blocked[i]) ? 0.0 : x.reach;
          compat[i] += r;
          acc[i] += r * (a * win[i][x.hand] + b * tie[i][x.hand]);
        }
      }
      for (int i = 0; i < width; ++i) out[h + i] = static_cast<float>(acc[i] + compat[i] * L);
    }
  }

  // Small ranges and the last few rows need no temporary list.
  for (; h < Hp; ++h) {
    const uint64_t m = combo_mask(phands[h]);
    const uint32_t* wrow = t.win.data() + static_cast<size_t>(phands[h]) * NUM_COMBOS;
    const uint32_t* trow = t.tie.data() + static_cast<size_t>(phands[h]) * NUM_COMBOS;
    double acc = 0.0, compat = 0.0;
    for (int j = 0; j < Ho; ++j) {
      const float r = ro[j];
      if (r == 0.0f) continue;
      const uint32_t oc = ohands[j];
      if (combo_mask(oc) & m) continue;  // card removal
      compat += r;
      acc += r * (a * wrow[oc] + b * trow[oc]);
    }
    out[h] = static_cast<float>(acc + compat * L);
  }
}

void Solver::showdown_value(const GNode& n, int p, const float* ro, float* out) const {
  const GameTree::TermPay& tp = g_.term_pay(n);
  const float W = tp.w[p], L = tp.l[p], T = tp.t[p];
  const int Hp = g_.num_hands(p);
  std::memset(out, 0, sizeof(float) * Hp);
  if (n.board_len == 5) {
    showdown_board(g_.showdowns[n.aux], W, L, T, p, ro, out);
    return;
  }
  // All-in before the river: average the showdown over every runout.
  const AllinRunouts& ar = g_.allins[n.aux];
  if (ar.exact) {
    exact_preflop_value(g_, p, ro, out, W, L, T);
    return;
  }
  // (`allin_tables` off is for tests, which compare the two ways; a set without boards has only its table.)
  if ((allin_tables || ar.boards.empty()) && ar.built() && !g_.payoff().icm.enabled) {
    // value(h) = scale * sum_o ro[o] * (W*wins + T*ties + L*losses) over the runouts. Without ICM a
    // tie pays the midpoint, so with e2 = 2*wins + ties and V = runouts per disjoint pair,
    // value(h) = (W - L) / (2V) * sum_o ro[o] * e2[h][o] + L * compat(h). For IP the table is read
    // transposed: 2*wins_IP + ties = 2V - e2 on compatible pairs.
    if (!ar.tri8.empty()) allin_tri_value(ar, ar.tri8.data(), W, L, p, ro, out);
    else if (!ar.tri16.empty()) allin_tri_value(ar, ar.tri16.data(), W, L, p, ro, out);
    else if (!ar.e2b.empty()) allin_table_value(ar, ar.e2b.data(), W, L, p, ro, out);
    else allin_table_value(ar, ar.e2.data(), W, L, p, ro, out);
    return;
  }
  const int nb = static_cast<int>(ar.boards.size());
  const int chunks = parallel ? std::min(nb, 4 * pool().threads()) : 1;
  ArenaScope sc;
  float* acc = sc.a.alloc_zero(static_cast<size_t>(chunks) * Hp);
  auto task = [&](int k) {
    float* dst = acc + static_cast<size_t>(k) * Hp;
    for (int b = k; b < nb; b += chunks) showdown_board(g_.showdowns[ar.boards[b]], W, L, T, p, ro, dst);
  };
  if (chunks > 1) {
    std::function<void(int)> fn = task;
    pool().parallel_for(chunks, fn);
  } else {
    task(0);
  }
  for (int k = 0; k < chunks; ++k) {
    const float* src = acc + static_cast<size_t>(k) * Hp;
    for (int h = 0; h < Hp; ++h) out[h] += src[h];
  }
  for (int h = 0; h < Hp; ++h) out[h] *= ar.scale;
}

bool Solver::call_and_fold(const GNode& sd, const GNode& fold, int p, const float* ro, float* sd_out,
                           float* fold_out) const {
  if (sd.kind != ANodeKind::Showdown || fold.kind != ANodeKind::Fold || sd.board_len != 5) return false;
  const GameTree::TermPay& tp = g_.term_pay(sd);
  const float W = tp.w[p], L = tp.l[p], T = tp.t[p];
  const int Hp = g_.num_hands(p);
  std::memset(sd_out, 0, sizeof(float) * Hp);
  std::memset(fold_out, 0, sizeof(float) * Hp);
  showdown_board(g_.showdowns[sd.aux], W, L, T, p, ro, sd_out, fold_out);
  const float pay = g_.term_pay(fold).w[p];
  for (int h = 0; h < Hp; ++h) fold_out[h] *= pay;
  return true;
}

bool Solver::call_with_opp_fold(const GNode& sd, const GNode& fold, int p, const float* xc, const float* ro,
                                const float* sfold, float* xf, float* out) const {
  if (sd.kind != ANodeKind::Showdown || fold.kind != ANodeKind::Fold || sd.board_len != 5) return false;
  const GameTree::TermPay& tp = g_.term_pay(sd);
  const float W = tp.w[p], L = tp.l[p], T = tp.t[p];
  const int Ho = g_.num_hands(1 - p);
  for (int k = 0; k < Ho; ++k) xf[k] = ro[k] * sfold[k];
  const SdFold f{xf, g_.term_pay(fold).w[p]};
  std::memset(out, 0, sizeof(float) * g_.num_hands(p));
  showdown_board(g_.showdowns[sd.aux], W, L, T, p, xc, out, nullptr, &f);
  return true;
}

static float expand_regret(float value) { return value; }
static float expand_regret(uint16_t value) { return std::bit_cast<float>(bfloat_regret_bits(value)); }

#if PIO_SHOWDOWN_NEON
// Regret matching for a decision with A actions, 8 hands a step with every action's two vectors in
// registers (the run-time-A loop in Solver::current_strategy keeps its rows on the stack and pays a loop
// per action). The same operations in the same order as that loop: max(r, +0) (FMAX orders -0 below +0, so
// this is its r + 0 then max), optional square root, sum in action order, 1/sum, add + v * inv.
template <int A, bool Q16, bool Reach = false>
static void match_neon(const float* R, const int16_t* Q, float qs, int H, float* out, bool square_root,
                       const float* reach = nullptr) {
  const float32x4_t z = vdupq_n_f32(0.0f), one = vdupq_n_f32(1.0f), uni = vdupq_n_f32(1.0f / static_cast<float>(A));
  auto block = [&](int h) {
    float32x4_t v0[A], v1[A];
    for (int a = 0; a < A; ++a) {
      const size_t off = static_cast<size_t>(a) * H + h;
      float32x4_t x0, x1;
      if constexpr (Q16) {
        const int16x8_t q = vld1q_s16(Q + off);
        x0 = vmulq_n_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(q))), qs);
        x1 = vmulq_n_f32(vcvtq_f32_s32(vmovl_high_s16(q)), qs);
      } else {
        x0 = vld1q_f32(R + off);
        x1 = vld1q_f32(R + off + 4);
      }
      v0[a] = vmaxq_f32(x0, z);
      v1[a] = vmaxq_f32(x1, z);
    }
    if (square_root) {
      for (int a = 0; a < A; ++a) {
        v0[a] = vsqrtq_f32(v0[a]);
        v1[a] = vsqrtq_f32(v1[a]);
      }
    }
    float32x4_t s0 = v0[0], s1 = v1[0];  // 0 + v0[0] is v0[0]: it is >= +0
    for (int a = 1; a < A; ++a) {
      s0 = vaddq_f32(s0, v0[a]);
      s1 = vaddq_f32(s1, v1[a]);
    }
    const uint32x4_t p0 = vcgtq_f32(s0, z), p1 = vcgtq_f32(s1, z);
    const float32x4_t i0 = vbslq_f32(p0, vdivq_f32(one, s0), z), i1 = vbslq_f32(p1, vdivq_f32(one, s1), z);
    const float32x4_t d0 = vbslq_f32(p0, z, uni), d1 = vbslq_f32(p1, z, uni);
    float32x4_t r0, r1;
    if constexpr (Reach) {
      r0 = vld1q_f32(reach + h);
      r1 = vld1q_f32(reach + h + 4);
    }
    for (int a = 0; a < A; ++a) {
      float* o = out + static_cast<size_t>(a) * H + h;
      float32x4_t x = vfmaq_f32(d0, v0[a], i0), y = vfmaq_f32(d1, v1[a], i1);
      if constexpr (Reach) {
        x = vmulq_f32(x, r0);
        y = vmulq_f32(y, r1);
      }
      vst1q_f32(o, x);
      vst1q_f32(o + 4, y);
    }
  };
  int h = 0;
  for (; h + 8 <= H; h += 8) block(h);
  // A separate output row lets the last eight hands overlap the previous block. Each hand uses
  // only its own regrets, so the overlapping lanes store identical values without reading past H.
  if (h < H) block(H - 8);
}

template <int A>
static void river_reaches_neon(const GameTree& g, const GNode& n, const float* ro, float* out, bool square_root) {
  const int H = g.num_hands(n.player);
  if (g.compressed)
    match_neon<A, true, true>(nullptr, g.regrets_q.data() + g.qo(n), g.rscale[n.aux], H, out, square_root, ro);
  else
    match_neon<A, false, true>(g.regrets.data() + n.storage, nullptr, 0.f, H, out, square_root, ro);
}
#endif

void Solver::current_strategy(uint32_t ni, float* out) const {
  const GNode& n = g_.nodes[ni];
  const int A = n.num_children;
  const int H = g_.num_hands(n.player);
  if (GameTree::shares_row(n)) {
    g_.ensure_loaded(n);
    std::fill_n(out, H, 1.f);
    return;
  }
#if PIO_SHOWDOWN_NEON
  const bool fixed_actions = A <= 6 && H >= 8;
  auto match_rows = [&](const float* R, const int16_t* Q, float qs) {
    switch ((Q ? 16 : 0) + A) {
      case 2: return match_neon<2, false>(R, Q, qs, H, out, sqrt_weights_);
      case 3: return match_neon<3, false>(R, Q, qs, H, out, sqrt_weights_);
      case 4: return match_neon<4, false>(R, Q, qs, H, out, sqrt_weights_);
      case 5: return match_neon<5, false>(R, Q, qs, H, out, sqrt_weights_);
      case 6: return match_neon<6, false>(R, Q, qs, H, out, sqrt_weights_);
      case 18: return match_neon<2, true>(R, Q, qs, H, out, sqrt_weights_);
      case 19: return match_neon<3, true>(R, Q, qs, H, out, sqrt_weights_);
      case 20: return match_neon<4, true>(R, Q, qs, H, out, sqrt_weights_);
      case 21: return match_neon<5, true>(R, Q, qs, H, out, sqrt_weights_);
      case 22: return match_neon<6, true>(R, Q, qs, H, out, sqrt_weights_);
    }
  };
  // Full rows in the ordinary solve need no scratch storage. Leave locks, predictive regrets
  // and rows requiring a temporary conversion to the paths below.
  if (fixed_actions && !n.flags && !predictive && !report_bfloat16_regrets_ && (!g_.compressed || !n.pad)) {
    g_.ensure_loaded(n);
    if (g_.compressed) return match_rows(nullptr, g_.regrets_q.data() + g_.qo(n), g_.rscale[n.aux]);
    return match_rows(g_.regrets.data() + n.storage, nullptr, 0.f);
  }
#endif
  ArenaScope sc;
  const bool need_s = (n.flags & (GF_LOCKED | GF_COMBO_LOCKED)) != 0;
  const float* S = need_s ? g_.strat_ro(n, g_.compressed ? sc.a.alloc(static_cast<size_t>(A) * H) : nullptr) : nullptr;
  if (n.flags & GF_LOCKED) {
    std::memcpy(out, S, sizeof(float) * A * H);
    if (n.flags & GF_ELIMINATED) apply_elimination(ni, out);
    return;
  }
  // Predictive (PCFR+-style, #71): match on R + the last instantaneous regret as an
  // optimistic guess of the next one. Preds are transient solver state (zero until the
  // node's first update), so this reduces to plain regret matching at t=1.
  auto float_regrets = [&]() -> const float* {
    if (!report_bfloat16_regrets_) return g_.regrets.data() + n.storage;
    const auto* source = report_bfloat16_regrets_ + n.storage;
    const size_t size = static_cast<size_t>(A) * H;
    auto* decoded = sc.a.alloc(size);
    for (size_t i = 0; i < size; ++i) decoded[i] = expand_regret(source[i]);
    return decoded;
  };
  const float* P = (predictive && !g_.preds.empty()) ? g_.preds.data() + n.storage : nullptr;
#if PIO_SHOWDOWN_AVX512
  // (compact rows, #568: this pass expands them only where AVX-512 VBMI2 does; elsewhere the generic loops)
  if (!P && !sqrt_weights_ && A <= 16 && (PIO_COMPACT_ROWS_AVX512 || !g_.compressed || !n.pad)) {
    // One pass per 16 hands with every action's row in registers: positive parts, their sum, then
    // normalise (uniform where all regrets are <= 0). The same operations in the same order as the
    // generic three-pass loops below (sum over actions in order, 1/sum, o * inv + add as an fma), so
    // the floats are identical; no arena sum/add rows, and 16-bit regrets decode in registers.
    g_.ensure_loaded(n);
    const bool q16 = g_.compressed;
    const float* R = q16 ? nullptr : float_regrets();
    const int16_t* Q = q16 ? g_.regrets_q.data() + g_.qo(n) : nullptr;
#if PIO_COMPACT_ROWS_AVX512
    // Compact rows (#239): row a starts at a * L, and each 16 hands take popcount of their kept bits. An
    // expand-load puts the kept values in their hands' lanes and 0 elsewhere, which is what the full row
    // held there, so the floats are the full-row ones.
    const uint32_t* kb = q16 ? g_.keep_bits(n) : nullptr;
    const size_t L = q16 ? g_.row_len(n) : static_cast<size_t>(H);
    size_t used = 0;  // compact values before hand h in every row
#endif
    const __m512 qs = _mm512_set1_ps(q16 ? g_.rscale[n.aux] : 0.0f), z = _mm512_setzero_ps(),
                 one = _mm512_set1_ps(1.0f), uni = _mm512_set1_ps(1.0f / static_cast<float>(A));
    __m512 v[16];
    for (int h = 0; h < H; h += 16) {
      const __mmask16 m = static_cast<__mmask16>(H - h >= 16 ? 0xffff : (1u << (H - h)) - 1);
#if PIO_COMPACT_ROWS_AVX512
      const __mmask16 km = kb ? static_cast<__mmask16>(kb[h / 32] >> (h % 32)) : 0;
#endif
      __m512 sum = z;
      for (int a = 0; a < A; ++a) {
        const size_t off = static_cast<size_t>(a) * H + h;
        __m256i q = _mm256_setzero_si256();
#if PIO_COMPACT_ROWS_AVX512
        if (kb) {
          const int16_t* qa = Q + static_cast<size_t>(a) * L + used;
          _mm_prefetch(reinterpret_cast<const char*>(qa) + 256, _MM_HINT_T0);
          q = expand16(km, qa);
        } else
#endif
        if (q16) {
          // the rows are read interleaved: prefetch each one ahead (one stream per row per thread)
          _mm_prefetch(reinterpret_cast<const char*>(Q + off) + 256, _MM_HINT_T0);
          q = _mm256_maskz_loadu_epi16(m, Q + off);
        } else {
          _mm_prefetch(reinterpret_cast<const char*>(R + off) + 512, _MM_HINT_T0);
        }
        __m512 x = q16 ? _mm512_mul_ps(_mm512_cvtepi32_ps(_mm512_cvtepi16_epi32(q)), qs)
                       : _mm512_maskz_loadu_ps(m, R + off);
        x = _mm512_max_ps(x, z);  // v > 0 ? v : 0 (x is never NaN here)
        v[a] = x;
        sum = _mm512_add_ps(sum, x);
      }
      const __mmask16 pos = _mm512_cmp_ps_mask(sum, z, _CMP_GT_OQ);
      const __m512 inv = _mm512_maskz_div_ps(pos, one, sum);
      const __m512 add = _mm512_mask_blend_ps(pos, uni, z);
      for (int a = 0; a < A; ++a)
        _mm512_mask_storeu_ps(out + static_cast<size_t>(a) * H + h, m, _mm512_fmadd_ps(v[a], inv, add));
#if PIO_COMPACT_ROWS_AVX512
      used += static_cast<size_t>(__builtin_popcount(km));
#endif
    }
  } else
#endif
#if PIO_SHOWDOWN_AVX2
  if (!P && !sqrt_weights_ && A <= 16) {
    // AVX2 form of the single pass (#175 / NEON #222) for x86 builds without AVX-512: 8 hands at a
    // time with every action's row in registers. The generic loops' operations in the same order.
    g_.ensure_loaded(n);
    // 16-bit full rows decode in registers; compact ones (#239) are expanded into scratch by regrets_ro
    // first (dropped hands read 0, as stored zeros would), then matched like float32 rows.
    const bool q16 = g_.compressed && !n.pad;
    const float* R = q16 ? nullptr
                         : g_.compressed ? g_.regrets_ro(n, sc.a.alloc(static_cast<size_t>(A) * H))
                                         : float_regrets();
    const int16_t* Q = q16 ? g_.regrets_q.data() + g_.qo(n) : nullptr;
    const __m256 qs = _mm256_set1_ps(q16 ? g_.rscale[n.aux] : 0.0f), z = _mm256_setzero_ps(),
                 one = _mm256_set1_ps(1.0f), uni = _mm256_set1_ps(1.0f / static_cast<float>(A));
    __m256 v[16];
    int h = 0;
    for (; h + 8 <= H; h += 8) {
      __m256 sum = z;
      for (int a = 0; a < A; ++a) {
        const size_t off = static_cast<size_t>(a) * H + h;
        __m256 x = q16 ? _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_cvtepi16_epi32(
                                           _mm_loadu_si128(reinterpret_cast<const __m128i*>(Q + off)))),
                                       qs)
                       : _mm256_loadu_ps(R + off);
        x = _mm256_add_ps(x, z);  // the generic loop's r + 0 (turns -0 into +0)
        x = _mm256_max_ps(x, z);  // v > 0 ? v : 0 (maxps returns its second operand, +0, for -0/+0 and 0)
        v[a] = x;
        sum = _mm256_add_ps(sum, x);
      }
      const __m256 pos = _mm256_cmp_ps(sum, z, _CMP_GT_OQ);
      const __m256 inv = _mm256_and_ps(pos, _mm256_div_ps(one, sum));
      const __m256 add = _mm256_andnot_ps(pos, uni);
      for (int a = 0; a < A; ++a) _mm256_storeu_ps(out + static_cast<size_t>(a) * H + h, _mm256_fmadd_ps(v[a], inv, add));
    }
    for (; h < H; ++h) {  // the generic loops' operations, one hand
      float sum = 0.0f, vv[16];
      for (int a = 0; a < A; ++a) {
        const size_t off = static_cast<size_t>(a) * H + h;
        float x = (q16 ? static_cast<float>(Q[off]) * g_.rscale[n.aux] : R[off]) + 0.0f;
        x = x > 0.0f ? x : 0.0f;
        vv[a] = x;
        sum += x;
      }
      const bool pos = sum > 0.0f;
      const float inv = pos ? 1.0f / sum : 0.0f, add = pos ? 0.0f : 1.0f / static_cast<float>(A);
      for (int a = 0; a < A; ++a) out[static_cast<size_t>(a) * H + h] = std::fma(vv[a], inv, add);
    }
  } else
#endif
#if PIO_SHOWDOWN_NEON
  if (!P && A <= 16) {
    // NEON form of the AVX-512 single pass above (#175): 4 hands at a time with every action's row in
    // registers, instead of three passes through arena rows. The generic loops' operations in the same
    // order (r + 0, max with 0, sum over actions in order, 1/sum, fma(v, inv, add)): identical floats.
    // M4, 10 threads: -2 to -5% on every bench tree (threebet_mono 6.12 -> 5.95 s).
    g_.ensure_loaded(n);
    // 16-bit full rows decode in registers; compact ones (#239) are expanded into scratch by regrets_ro
    // first (dropped hands read 0, as stored zeros would), then matched like float32 rows.
    const bool q16 = g_.compressed && !n.pad;
    const float* R = q16 ? nullptr
                         : g_.compressed ? g_.regrets_ro(n, sc.a.alloc(static_cast<size_t>(A) * H))
                                         : float_regrets();
    const int16_t* Q = q16 ? g_.regrets_q.data() + g_.qo(n) : nullptr;
    const float qs = q16 ? g_.rscale[n.aux] : 0.0f;
    const float32x4_t z = vdupq_n_f32(0.0f), one = vdupq_n_f32(1.0f), uni = vdupq_n_f32(1.0f / static_cast<float>(A));
    float32x4_t v[16];
    int h = 0;
    if (fixed_actions) {
      match_rows(R, Q, qs);
      h = H;
    }
    for (; h + 4 <= H; h += 4) {
      float32x4_t sum = z;
      for (int a = 0; a < A; ++a) {
        const size_t off = static_cast<size_t>(a) * H + h;
        float32x4_t x = q16 ? vmulq_n_f32(vcvtq_f32_s32(vmovl_s16(vld1_s16(Q + off))), qs) : vld1q_f32(R + off);
        x = vaddq_f32(x, z);   // the generic loop's r + 0 (turns -0 into +0)
        x = vmaxq_f32(x, z);   // v > 0 ? v : 0
        if (sqrt_weights_) x = vsqrtq_f32(x);
        v[a] = x;
        sum = vaddq_f32(sum, x);
      }
      const uint32x4_t pos = vcgtq_f32(sum, z);
      const float32x4_t inv = vbslq_f32(pos, vdivq_f32(one, sum), z);
      const float32x4_t add = vbslq_f32(pos, z, uni);
      for (int a = 0; a < A; ++a) vst1q_f32(out + static_cast<size_t>(a) * H + h, vfmaq_f32(add, v[a], inv));
    }
    for (; h < H; ++h) {  // the generic loops' operations, one hand
      float sum = 0.0f, vv[16];
      for (int a = 0; a < A; ++a) {
        const size_t off = static_cast<size_t>(a) * H + h;
        float x = (q16 ? static_cast<float>(Q[off]) * qs : R[off]) + 0.0f;
        x = x > 0.0f ? x : 0.0f;
        if (sqrt_weights_) x = std::sqrt(x);
        vv[a] = x;
        sum += x;
      }
      const bool pos = sum > 0.0f;
      const float inv = pos ? 1.0f / sum : 0.0f, add = pos ? 0.0f : 1.0f / static_cast<float>(A);
      for (int a = 0; a < A; ++a) out[static_cast<size_t>(a) * H + h] = std::fma(vv[a], inv, add);
    }
  } else
#endif
  {
  const float* R = report_bfloat16_regrets_ ? float_regrets()
      : g_.regrets_ro(n, g_.compressed ? sc.a.alloc(static_cast<size_t>(A) * H) : nullptr);
  float* sum = sc.a.alloc_zero(H);
  for (int a = 0; a < A; ++a) {
    const float* r = R + static_cast<size_t>(a) * H;
    const float* pr = P ? P + static_cast<size_t>(a) * H : nullptr;
    float* o = out + static_cast<size_t>(a) * H;
    for (int h = 0; h < H; ++h) {
      float v = r[h] + (pr ? pr[h] : 0.0f);
      v = v > 0.0f ? v : 0.0f;
      if (sqrt_weights_) v = std::sqrt(v);
      o[h] = v;
      sum[h] += v;
    }
  }
  const float uni = 1.0f / static_cast<float>(A);
  // inv = 1/sum, or 0 when all regrets are non-positive (then the strategy is uniform: add `uni`).
  float* add = sc.a.alloc(H);
  for (int h = 0; h < H; ++h) {
    const bool pos = sum[h] > 0.0f;
    add[h] = pos ? 0.0f : uni;
    sum[h] = pos ? 1.0f / sum[h] : 0.0f;
  }
  for (int a = 0; a < A; ++a) {
    float* o = out + static_cast<size_t>(a) * H;
    for (int h = 0; h < H; ++h) o[h] = o[h] * sum[h] + add[h];
  }
  }
  if (n.flags & GF_COMBO_LOCKED) {
    auto it = g_.combo_lock.find(ni);
    if (it != g_.combo_lock.end()) {
      const auto& mask = it->second;
      for (int h = 0; h < H; ++h)
        if (mask[h])
          for (int a = 0; a < A; ++a) out[static_cast<size_t>(a) * H + h] = S[static_cast<size_t>(a) * H + h];
    }
  }
  if (n.flags & GF_ELIMINATED) apply_elimination(ni, out);
}

void Solver::apply_elimination(uint32_t ni, float* out) const {
  auto it = g_.eliminated.find(ni);
  if (it == g_.eliminated.end()) return;
  const GNode& n = g_.nodes[ni];
  const int A = n.num_children;
  const int H = g_.num_hands(n.player);
  const uint32_t mask = it->second;
  int live = 0;
  for (int a = 0; a < A; ++a) live += !((mask >> a) & 1u);
  if (live == 0) return;
  for (int h = 0; h < H; ++h) {
    float sum = 0;
    for (int a = 0; a < A; ++a) {
      float& v = out[static_cast<size_t>(a) * H + h];
      if ((mask >> a) & 1u) v = 0.0f;
      sum += v;
    }
    for (int a = 0; a < A; ++a) {
      float& v = out[static_cast<size_t>(a) * H + h];
      if ((mask >> a) & 1u) continue;
      v = sum > 0.0f ? v / sum : 1.0f / static_cast<float>(live);
    }
  }
}

static float normalization_weight(float x) { return x; }
static float normalization_weight(uint16_t x) { return scaled_fp16_sum_value(x); }

#if PIO_SHOWDOWN_NEON
static float32x4_t load_average4(const float* p) { return vld1q_f32(p); }
static float32x4_t load_average4(const uint16_t* p) { return vcvt_f32_f16(vreinterpret_f16_u16(vld1_u16(p))); }
static float32x4_t load_regret4(const float* p) { return vld1q_f32(p); }
static float32x4_t load_regret4(const uint16_t* p) { return vreinterpretq_f32_u32(vshll_n_u16(vld1_u16(p), 16)); }
#endif

template <int actions, class Sum, class Regret>
static void average_float_strategy(const Sum* sums, const Regret* regrets, float* out, int hands) {
  uint32_t max_sum_bits = 0;
  for (int h = 0; h < hands; ++h) {
    float sum = 0;
    for (int a = 0; a < actions; ++a) sum += normalization_weight(sums[a * hands + h]);
    if constexpr (std::is_same_v<Sum, uint16_t>) out[h] = sum;
    max_sum_bits = std::max(max_sum_bits, std::bit_cast<uint32_t>(std::max(0.f, sum)));
  }
  const float threshold = std::bit_cast<float>(max_sum_bits) * 1e-4f;
  int h = 0;
#if PIO_SHOWDOWN_NEON
  const auto zero = vdupq_n_f32(0.f), one = vdupq_n_f32(1.f);
  for (; h + 4 <= hands; h += 4) {
    float32x4_t weights[actions], total = zero;
    for (int a = 0; a < actions; ++a) {
      weights[a] = load_average4(sums + a * hands + h);
      if constexpr (!std::is_same_v<Sum, uint16_t>) total = vaddq_f32(total, weights[a]);
    }
    if constexpr (std::is_same_v<Sum, uint16_t>) total = vld1q_f32(out + h);
    const auto use_average = vcgtq_f32(total, vdupq_n_f32(threshold));
    if (vminvq_u32(use_average)) {
      for (int a = 0; a < actions; ++a) vst1q_f32(out + a * hands + h, vdivq_f32(weights[a], total));
      continue;
    }
    float32x4_t pos[actions], sum = zero;
    for (int a = 0; a < actions; ++a) {
      pos[a] = vmaxnmq_f32(zero, load_regret4(regrets + a * hands + h));
      sum = vaddq_f32(sum, pos[a]);
    }
    const auto positive = vcgtq_f32(sum, zero);
    const auto inv = vbslq_f32(positive, vdivq_f32(one, vbslq_f32(positive, sum, one)), zero);
    const auto uniform = vbslq_f32(positive, zero, vdupq_n_f32(1.f / actions));
    const auto denominator = vbslq_f32(use_average, total, one);
    for (int a = 0; a < actions; ++a) {
      const auto current = vfmaq_f32(uniform, pos[a], inv);
      vst1q_f32(out + a * hands + h, vbslq_f32(use_average, vdivq_f32(weights[a], denominator), current));
    }
  }
#endif
  for (; h < hands; ++h) {
    float total = 0;
    if constexpr (std::is_same_v<Sum, uint16_t>) {
      total = out[h];
    } else {
      for (int a = 0; a < actions; ++a) total += normalization_weight(sums[a * hands + h]);
    }
    if (total > threshold) {
      for (int a = 0; a < actions; ++a) out[a * hands + h] = normalization_weight(sums[a * hands + h]) / total;
    } else {
      float pos[actions], sum = 0;
      for (int a = 0; a < actions; ++a) {
        pos[a] = std::max(0.f, expand_regret(regrets[a * hands + h]));
        sum += pos[a];
      }
      const float inv = sum > 0 ? 1.f / sum : 0.f;
      const float uniform = sum > 0 ? 0.f : 1.f / actions;
      for (int a = 0; a < actions; ++a) out[a * hands + h] = std::fma(pos[a], inv, uniform);
    }
  }
}

void Solver::average_strategy(uint32_t ni, float* out) const {
  const GNode& n = g_.nodes[ni];
  const int A = n.num_children;
  const int H = g_.num_hands(n.player);
  if (GameTree::shares_row(n)) {
    g_.ensure_loaded(n);
    std::fill_n(out, H, 1.f);
    return;
  }
  ArenaScope sc;
  const float* S = g_.strat_ro(n, g_.compressed ? sc.a.alloc(static_cast<size_t>(A) * H) : nullptr);
  const uint16_t* half = report_fp16_sums_ ? report_fp16_sums_ + n.storage : nullptr;
  if (!n.flags && !g_.compressed && !predictive && !sqrt_weights_ && A <= 4) {
    const auto read_average = [&](const auto* sums, const auto* regrets) {
      switch (A) {
        case 2: return average_float_strategy<2>(sums, regrets, out, H);
        case 3: return average_float_strategy<3>(sums, regrets, out, H);
        case 4: return average_float_strategy<4>(sums, regrets, out, H);
      }
    };
    if (half) {
      if (report_bfloat16_regrets_) return read_average(half, report_bfloat16_regrets_ + n.storage);
      return read_average(half, g_.regrets.data() + n.storage);
    }
    if (report_bfloat16_regrets_) return read_average(S, report_bfloat16_regrets_ + n.storage);
    return read_average(S, g_.regrets.data() + n.storage);
  }
  if (half) {
    const size_t count = static_cast<size_t>(A) * H;
    auto* decoded = sc.a.alloc(count);
    for (size_t i = 0; i < count; ++i) decoded[i] = fp16_sum_value(half[i]);
    S = decoded;
  }
  if (n.flags & GF_LOCKED) {
    std::memcpy(out, S, sizeof(float) * A * H);
    return;
  }
  float* sum = sc.a.alloc_zero(H);
  for (int a = 0; a < A; ++a) {
    const float* s = S + static_cast<size_t>(a) * H;
    for (int h = 0; h < H; ++h) sum[h] += s[h];
  }
  float maxsum = 0;
  for (int h = 0; h < H; ++h) maxsum = std::max(maxsum, sum[h]);
  // Hands that (almost) never reach this node have no meaningful average; like PioSOLVER's
  // regret-derived display, use their current regret-matching strategy instead.
  const float thresh = maxsum * 1e-4f;
  bool need_current = false;
  for (int h = 0; h < H; ++h) need_current |= !(sum[h] > thresh);
  float* cur = nullptr;
  if (need_current) {
    cur = sc.a.alloc(static_cast<size_t>(A) * H);
    current_strategy(ni, cur);
  }
  for (int a = 0; a < A; ++a) {
    const float* s = S + static_cast<size_t>(a) * H;
    float* o = out + static_cast<size_t>(a) * H;
    const float* c = cur ? cur + static_cast<size_t>(a) * H : nullptr;
    for (int h = 0; h < H; ++h) o[h] = sum[h] > thresh ? s[h] / sum[h] : c[h];
  }
  if (n.flags & GF_ELIMINATED) apply_elimination(ni, out);
}

void Solver::walk(Walk mode, uint32_t ni, int p, const float* rp, const float* ro, float* out,
                  std::vector<std::vector<float>>* actions) {
  if (actions) actions->clear();
  switch (mode) {
    case Walk::CFR: walk_t<Walk::CFR>(ni, p, rp, ro, out); break;
    case Walk::BestResponse: walk_t<Walk::BestResponse>(ni, p, rp, ro, out); break;
    case Walk::Evaluate: {
      ArenaScope sc;
      std::vector<const float*> prepared;
      // A root query can carry different ranges from the ones used to build the tree.
      if (!ni && !write_best_response && g_.incentives.empty())
        prepared = prepare_deals(p, true, rp, nullptr, ro);
      walk_t<Walk::Evaluate>(ni, p, rp, ro, out, prepared.empty() ? nullptr : prepared.data(), actions);
      break;
    }
  }
}

void Solver::set_sum_carry(bool on) {
  if (on && !g_.compressed) sum_carry_.assign(g_.storage_floats, 0.0f);
  else ZVec<float>().swap(sum_carry_);
}

void Solver::add_sums_carried(const GNode& n, const float* rp, const float* sigma, const uint8_t* lockmask,
                              const uint8_t* pruned) {
  const int H = g_.num_hands(n.player);
  float* S = g_.strat_rw(n, nullptr);
  float* C = sum_carry_.data() + n.storage;
  const double sm = strat_mult_;
  for (int a = 0; a < n.num_children; ++a) {
    const size_t row = static_cast<size_t>(a) * H;
    float* __restrict s = S + row;
    float* __restrict c = C + row;
    const float* sa = rp && !(pruned && pruned[a]) ? sigma + row : nullptr;
    for (int h = 0; h < H; ++h) {
      if (lockmask && lockmask[h]) continue;
      const double add = sa ? static_cast<double>(rp[h]) * sa[h] : 0.0;
      const double y = std::max(0.0, (static_cast<double>(s[h]) + c[h]) * sm + add);
      s[h] = static_cast<float>(y);
      c[h] = static_cast<float>(y - s[h]);
    }
  }
}

// The traverser's regret and strategy-sum update at a decision node (extracted from walk_t so the
// two-phase river walk, #186, runs exactly the same code). out is the node's value under sigma.
void Solver::traverser_update(const GNode& n, uint32_t ni, int p, const float* rp, const float* ro, const float* sigma,
                              const float* cfv, const uint8_t* pruned, const float* out) {
  if (GameTree::shares_row(n)) return;
  const int A = n.num_children;
  const int Hp = g_.num_hands(p);
  ArenaScope sc;
  const uint8_t* lockmask = nullptr;
  if (n.flags & GF_COMBO_LOCKED) {
    auto it = g_.combo_lock.find(ni);
    if (it != g_.combo_lock.end()) lockmask = it->second.data();
  }
  // 16-bit full rows with no lock or incentive: the update loop reads them itself (regret_row_max_q)
  const bool from_q = g_.compressed && !g_.keep_of(n) && !lockmask && !(n.flags & GF_INCENTIVES);
  if (from_q) g_.ensure_loaded(n);
  float* R = from_q ? sc.a.alloc(static_cast<size_t>(A) * Hp)
                    : g_.regrets_rw(n, g_.compressed ? sc.a.alloc(static_cast<size_t>(A) * Hp) : nullptr);
  // Strategy-sum accumulation (accumulate_). With avg_reset (default) it runs from t = 1 and
  // Solver::iterate zeroes the sums at t = avg_delay + 1 (#135); without it, it is skipped until
  // t > avg_delay and S stays untouched (zero) until then. A 16-bit row is decoded only when this
  // iteration adds to it (sampled averaging skips most early iterations): otherwise S is scratch no
  // loop reads.
  const bool carried = sum_carry() && accumulates(n);  // the sums are updated apart (#517)
  if (carried) add_sums_carried(n, rp, sigma, lockmask, pruned);
  const bool accum = !carried && accumulates(n);
  float* S = (accum || !g_.compressed) && !from_q
                  ? g_.strat_rw(n, g_.compressed ? sc.a.alloc(static_cast<size_t>(A) * Hp) : nullptr)
                  : sc.a.alloc(static_cast<size_t>(A) * Hp);
  const int16_t* QR = from_q ? g_.regrets_q.data() + g_.qo(n) : nullptr;
  const uint16_t* QS = from_q ? g_.strat_q.data() + g_.qo(n) : nullptr;
  const float qrs = from_q ? g_.rscale[n.aux] : 0.0f, qss = from_q ? g_.sscale[n.aux] : 0.0f;
  // Predictive CFR stores each round's instantaneous regret for the next round's
  // matching input; keep the array fresh whenever it is allocated.
  float* P = !g_.preds.empty() ? g_.preds.data() + n.storage : nullptr;
  const float pm = pos_mult_, nm = neg_mult_, sm = strat_mult_;
  const float* inc = nullptr;
  float* mass = nullptr;
  if (n.flags & GF_INCENTIVES) {
    auto it = g_.incentives.find(ni);
    if (it != g_.incentives.end()) {
      inc = it->second.data();
      mass = sc.a.alloc(Hp);
      compat_mass(p, ro, mass);
      clear_blocked_river(g_, n, p, mass);
    }
  }
  uint32_t mr = 0, ms = 0;  // max |regret| and max strategy sum as float bits (abs_bits, game.hpp)
  const bool fast = !lockmask && !inc;
  for (int a = 0; a < A; ++a) {
    float* r = R + static_cast<size_t>(a) * Hp;
    float* s = S + static_cast<size_t>(a) * Hp;
    float* pr = P ? P + static_cast<size_t>(a) * Hp : nullptr;
    const float* c = cfv + static_cast<size_t>(a) * Hp;
    const float* sa = sigma + static_cast<size_t>(a) * Hp;
    const float ia = inc ? inc[a] : 0.0f;
    if (pruned && pruned[a] && from_q) {
      // the row keeps its values: decode it as GameTree::decode_rows would, for the commit
      const int16_t* qa = QR + static_cast<size_t>(a) * Hp;
      for (int h = 0; h < Hp; ++h) r[h] = static_cast<float>(qa[h]) * qrs;
      if (accum) {
        const uint16_t* sq = QS + static_cast<size_t>(a) * Hp;
        for (int h = 0; h < Hp; ++h) s[h] = static_cast<float>(sq[h]) * qss;
      }
    }
    if (pruned && pruned[a]) {
      // RBP pruned: the regret row is NOT touched (not even discounted). Discounting a frozen
      // row makes it forget its magnitude exponentially (at beta=0 it halves every iteration)
      // while the true update would keep it near its (negative) fixed point, so discounted
      // frozen rows churn back into play at every revisiting iteration. A completely frozen row
      // instead stays below the unpruned value until genuinely re-measured, so pruning only ever
      // DELAYS a re-entry, never invents one. The strategy sum gets its usual discount: with
      // sigma == 0 on the whole row that is exactly the unpruned update. (Skip it during the
      // avg_delay phase, exactly like the unpruned rows do.) The maxima only matter for 16-bit storage.
      if (accum)
        for (int h = 0; h < Hp; ++h) s[h] *= sm;
      if (g_.compressed) {
        if (accum)
          for (int h = 0; h < Hp; ++h) ms = std::max(ms, nonneg_bits(s[h]));
        for (int h = 0; h < Hp; ++h) mr = std::max(mr, abs_bits(r[h]));
      }
      continue;
    }
    if (fast && !g_.compressed) {
      // float32 storage: plain update (no max tracking needed)
      if (pr) {
        if (accum) regret_row<true, true>(r, s, pr, c, out, rp, sa, Hp, pm, nm, sm);
        else regret_row<true, false>(r, s, pr, c, out, rp, sa, Hp, pm, nm, sm);
      } else {
        if (accum) regret_row<false, true>(r, s, pr, c, out, rp, sa, Hp, pm, nm, sm);
        else regret_row<false, false>(r, s, pr, c, out, rp, sa, Hp, pm, nm, sm);
      }
    } else if (from_q) {
      const int16_t* qa = QR + static_cast<size_t>(a) * Hp;
      const uint16_t* sq = QS + static_cast<size_t>(a) * Hp;
      if (pr) {
        if (accum) regret_row_max_q<true, true>(r, qa, qrs, s, sq, qss, pr, c, out, rp, sa, Hp, pm, nm, sm, mr, ms);
        else regret_row_max_q<true, false>(r, qa, qrs, s, sq, qss, pr, c, out, rp, sa, Hp, pm, nm, sm, mr, ms);
      } else {
        if (accum) regret_row_max_q<false, true>(r, qa, qrs, s, sq, qss, pr, c, out, rp, sa, Hp, pm, nm, sm, mr, ms);
        else regret_row_max_q<false, false>(r, qa, qrs, s, sq, qss, pr, c, out, rp, sa, Hp, pm, nm, sm, mr, ms);
      }
    } else if (fast) {
      if (pr) {
        if (accum) regret_row_max<true, true>(r, s, pr, c, out, rp, sa, Hp, pm, nm, sm, mr, ms);
        else regret_row_max<true, false>(r, s, pr, c, out, rp, sa, Hp, pm, nm, sm, mr, ms);
      } else {
        if (accum) regret_row_max<false, true>(r, s, pr, c, out, rp, sa, Hp, pm, nm, sm, mr, ms);
        else regret_row_max<false, false>(r, s, pr, c, out, rp, sa, Hp, pm, nm, sm, mr, ms);
      }
    } else {
      for (int h = 0; h < Hp; ++h) {
        if (lockmask && lockmask[h]) continue;
        float x = r[h];
        x *= x > 0.0f ? pm : nm;
        float bonus = inc ? ia * mass[h] : 0.0f;
        const float inst = c[h] + bonus - out[h];
        r[h] = x + inst;
        if (pr) pr[h] = inst;
        if (accum) s[h] = s[h] * sm + rp[h] * sa[h];
      }
    }
  }
  g_.regrets_commit(n, R, fast ? std::bit_cast<float>(mr) : -1.0f);
  if (accum) g_.strat_commit(n, S, fast ? std::bit_cast<float>(ms) : -1.0f);
}


// ---- #186 two-phase river walk ---------------------------------------------------------------
namespace {
struct RNode {
  uint32_t ni;
  bool own;              // actor is the traverser
  const float* rp;       // traverser reach at the node
  const float* ro;       // opponent reach at the node
  float* sigma;          // own: current strategy, A x Hp. Opponent: null
  float* rows;           // own: cfv per action; opponent: contribution per action (A x Hp)
  uint8_t* flag;         // own: pruned (or null); opponent: used
  float* out;            // the node's value row (in the parent's rows, or the caller's)
};
struct ENode {
  uint32_t ni;
  bool own;
  float* sigma;   // average strategy, A x H[actor]
  float* cev;     // per action: on-policy value of the child (A x Hp)
  float* cbr;     // per action: best-response value of the child (A x Hp)
  uint8_t* kind;  // per action: 0 unused (opponent nodes only), 1 terminal (cbr = cev), 2 subtree
  float* ev;
  float* br;
};
template <class Node>
struct RiverBatch {
  std::vector<Node> nodes;
  std::vector<SdJob> jobs;
  std::vector<std::pair<float*, float>> scale;  // call_and_fold's fold rows: compat * pay
  const ShowdownBoard* sb = nullptr;
  bool busy = false;

  void begin() {
    busy = true;
    nodes.clear();
    jobs.clear();
    scale.clear();
    sb = nullptr;
  }
};
using RiverWork = RiverBatch<RNode>;
struct EvbrWork : RiverBatch<ENode> {
  std::vector<std::pair<uint32_t, float*>> shared_policies;

  // A report can reuse each average policy in the other player's walk.
  // The rows live in the caller's arena through both passes over the card.
  const auto& policies(bool live = true) {
    shared_policies.clear();
    if (live) {
      for (const auto& n : nodes) shared_policies.emplace_back(n.ni, n.sigma);
      std::sort(shared_policies.begin(), shared_policies.end(),
                [](const auto& a, const auto& b) { return a.first < b.first; });
    }
    return shared_policies;
  }
};
thread_local RiverWork tl_rw;
thread_local EvbrWork tl_ew;
}  // namespace

void Solver::river_down(uint32_t ni, int p, const float* rp, const float* ro, float* out) {
  RiverWork& w = tl_rw;
  Arena& ar = arena();
  const GNode& n = g_.nodes[ni];
  const int o = 1 - p;
  const int Hp = g_.num_hands(p), Ho = g_.num_hands(o);
  const int A = n.num_children;
  const int actor = n.player;
  if (forced_action(n) && !g_.lazy && g_.nodes[n.first_child].kind == ANodeKind::Decision &&
      !(actor == p && prune_this_iter_)) {
    river_down(n.first_child, p, rp, ro, out);
    return;
  }
  const int Ha = g_.num_hands(actor);
  // The strategy, value rows and per-action flags all live until the batch is backed up.
  const size_t probs = static_cast<size_t>(A) * Ha;
  const size_t values = static_cast<size_t>(A) * Hp;
  float* sigma = ar.alloc(probs + values + (A + 3) / 4);
  float* rows = sigma + probs;
  uint8_t* flags = reinterpret_cast<uint8_t*>(rows + values);
  // dst and compat go to showdown_batch unzeroed: it zeroes what its kernel needs (zero_rows).
  auto showdown_job = [&](const GNode& sd, const float* reach, float* dst, float* compat, const float* xf, float pay) {
    const GameTree::TermPay& tp = g_.term_pay(sd);
    w.sb = &g_.showdowns[sd.aux];
    w.jobs.push_back({reach, tp.w[p], tp.l[p], tp.t[p], dst, compat, xf, pay});
  };
  if (actor == p) {
    current_strategy(ni, sigma);
    // Start fetching this node's strategy-sum rows now: the update reads and writes them on the
    // way back up, after the whole subtree and its showdown batch, and by then they have arrived
    // instead of stalling the update (threebet_mono, M4: -6% at 1 and 10 threads; Zen 5: -9% at 1
    // and 8 threads, -7% at 32). The regrets need no hint: current_strategy has just read them.
    if (accumulates(n) && !forced_action(n)) {
      if (g_.compressed) {
        const size_t len = g_.stored_size(n);
        const char* b = reinterpret_cast<const char*>(g_.strat_q.data() + g_.qo(n));
        for (size_t off = 0; off < len * 2; off += 64) __builtin_prefetch(b + off, 1, 3);
      } else {
        const size_t len = static_cast<size_t>(A) * Hp;
        const char* b = reinterpret_cast<const char*>(g_.strat.data() + n.storage);
        for (size_t off = 0; off < len * 4; off += 64) __builtin_prefetch(b + off, 1, 3);
      }
    }
    uint8_t* pruned = nullptr;
    if (can_prune(n)) {
      pruned = flags;
      for (int a = 0; a < A; ++a) pruned[a] = prunable_row(ni, p, sigma + static_cast<size_t>(a) * Hp) ? 1 : 0;
    }
    float* cfv = rows;
    w.nodes.push_back({ni, true, rp, ro, sigma, cfv, pruned, out});
    int paired_f = -1, paired_s = -1;
    if (A >= 2) {
      for (int a = 0; a < A; ++a) {
        const ANodeKind k = g_.nodes[n.first_child + static_cast<uint32_t>(a)].kind;
        if (k == ANodeKind::Fold) paired_f = a;
        else if (k == ANodeKind::Showdown) paired_s = a;
      }
      if (paired_f >= 0 && paired_s >= 0 && !(pruned && (pruned[paired_f] || pruned[paired_s]))) {
        float* cs = cfv + static_cast<size_t>(paired_s) * Hp;
        float* cf = cfv + static_cast<size_t>(paired_f) * Hp;
        showdown_job(g_.nodes[n.first_child + static_cast<uint32_t>(paired_s)], ro, cs, cf, nullptr, 0.0f);
        w.scale.push_back({cf, g_.term_pay(g_.nodes[n.first_child + static_cast<uint32_t>(paired_f)]).w[p]});
      } else {
        paired_f = paired_s = -1;
      }
    }
    for (int a = 0; a < A; ++a) {
      if (pruned && pruned[a]) continue;
      if (a == paired_f || a == paired_s) continue;
      const uint32_t ci = n.first_child + static_cast<uint32_t>(a);
      float* ca = cfv + static_cast<size_t>(a) * Hp;
      const GNode& child = g_.nodes[ci];
      if (child.kind == ANodeKind::Fold) {
        fold_value(child, p, ro, ca);
        clear_blocked_river(g_, n, p, ca);
      } else if (child.kind == ANodeKind::Showdown) {
        showdown_job(child, ro, ca, nullptr, nullptr, 0.0f);
      } else {
        const float* sa = sigma + static_cast<size_t>(a) * Hp;
        // Only a nonterminal child needs its own reach row.
        float* rp2 = ar.alloc(Hp);
        for (int h = 0; h < Hp; ++h) rp2[h] = rp[h] * sa[h];
        river_down(ci, p, rp2, ro, ca);
      }
    }
    return;
  }
  // An opponent backup only sums contributions. Each row is consumed once,
  // so it can hold the action reach instead of the probability.
  float* contrib = rows;
  uint8_t* used = flags;
  w.nodes.push_back({ni, false, rp, ro, nullptr, contrib, used, out});
  int opp_f = -1, opp_s = -1;
  if (A >= 2) {
    for (int a = 0; a < A; ++a) {
      const ANodeKind k = g_.nodes[n.first_child + static_cast<uint32_t>(a)].kind;
      if (k == ANodeKind::Fold) opp_f = a;
      else if (k == ANodeKind::Showdown) opp_s = a;
    }
  }
#if PIO_SHOWDOWN_NEON
  // On full, unedited opponent rows, form reaches before the first store.
  // A lone fold needs the probabilities for the identical-hand correction.
  const bool weighted = A >= 2 && A <= 4 && Ho >= 8 && (opp_f < 0 || opp_s >= 0) &&
                        !n.flags && !predictive && !report_bfloat16_regrets_ && (!g_.compressed || !n.pad);
  if (weighted) {
    g_.ensure_loaded(n);
    if (A == 2) river_reaches_neon<2>(g_, n, ro, sigma, sqrt_weights_);
    else if (A == 3) river_reaches_neon<3>(g_, n, ro, sigma, sqrt_weights_);
    else river_reaches_neon<4>(g_, n, ro, sigma, sqrt_weights_);
  }
#else
  constexpr bool weighted = false;
#endif
  if (!weighted) current_strategy(ni, sigma);
  if (opp_f < 0 || opp_s < 0) opp_f = opp_s = -1;
  for (int a = 0; a < A; ++a) {
    used[a] = 0;
    if (a == opp_f) continue;
    float* sa = sigma + static_cast<size_t>(a) * Ho;
    const uint32_t ci = n.first_child + static_cast<uint32_t>(a);
    float* tmp = contrib + static_cast<size_t>(a) * Hp;
    const GNode& child = g_.nodes[ci];
    if (a == opp_s) {
      float* xf = sigma + static_cast<size_t>(opp_f) * Ho;
      if (!weighted) {
        for (int k = 0; k < Ho; ++k) sa[k] = ro[k] * sa[k];
        for (int k = 0; k < Ho; ++k) xf[k] = ro[k] * xf[k];
      }
      showdown_job(child, sa, tmp, nullptr, xf,
                   g_.term_pay(g_.nodes[n.first_child + static_cast<uint32_t>(opp_f)]).w[p]);
      used[a] = 1;
      continue;
    }
    if (child.kind == ANodeKind::Fold) {
      const float pay = g_.term_pay(child).w[p];
      const uint8_t* oc1 = g_.hcard[o][0].data();
      const uint8_t* oc2 = g_.hcard[o][1].data();
      float cs[NUM_CARDS] = {0};
      float total = 0;
      for (int k = 0; k < Ho; ++k) {
        const float v = ro[k] * sa[k];
        total += v;
        cs[oc1[k]] += v;
        cs[oc2[k]] += v;
      }
      if (total == 0.0f) {
        strategy_only(ci, p, rp);
        continue;
      }
      const uint8_t* pc1 = g_.hcard[p][0].data();
      const uint8_t* pc2 = g_.hcard[p][1].data();
      const int32_t* same = g_.same_hand[p].data();
      for (int h = 0; h < Hp; ++h) {
        float m = total - cs[pc1[h]] - cs[pc2[h]];
        if (same[h] >= 0) m += ro[same[h]] * sa[same[h]];
        tmp[h] = pay * m;
      }
      used[a] = 1;
      continue;
    }
    bool any = false;
    if (weighted) {
      // Stop at the first live hand. A paired call and fold always run together.
      any = !all_zero(sa, Ho);
    } else {
      for (int k = 0; k < Ho; ++k) {
        float v = ro[k] * sa[k];
        sa[k] = v;
        any |= v != 0.0f;
      }
    }
    if (!any) {
      strategy_only(ci, p, rp);
      continue;
    }
    if (child.kind == ANodeKind::Showdown) {
      showdown_job(child, sa, tmp, nullptr, nullptr, 0.0f);
    } else {
      river_down(ci, p, rp, sa, tmp);
    }
    used[a] = 1;
  }
}

namespace {
bool all_zero_flags(const uint8_t* f, int A) {
  for (int a = 0; a < A; ++a)
    if (f[a]) return false;
  return true;
}
// Sum strategy times action value in river_cfr's action order. Keep the
// initial addition to +0 too, so negative zeros match the row-by-row loop.
template <int A>
inline float hand_value(const float* sg, const float* cv, size_t H, size_t h) {
  float x = 0.0f + sg[h] * cv[h];
  for (int a = 1; a < A; ++a) x += sg[a * H + h] * cv[a * H + h];
  return x;
}

template <int A>
void back_up_own(const float* __restrict sg, const float* __restrict cv, int Hp, float* __restrict out) {
  const size_t H = static_cast<size_t>(Hp);
  for (size_t h = 0; h < H; ++h) out[h] = hand_value<A>(sg, cv, H, h);
}

struct Discounts {
  float positive, negative, average;
};

// Combine back_up_own and traverser_update in one pass over the hands.
// Full 16-bit rows need floats until the per-node maxima are known. Once
// a hand's value is computed, each action's last use of cv and sg is its
// own update. Reuse those slots for the new regrets and sums until commit.
template <bool Q, bool ACC>
void update_river(GameTree& g, const GNode& n, size_t H, float* __restrict sg, float* __restrict cv,
                  const float* __restrict rp, float* __restrict out, Discounts d) {
  g.ensure_loaded(n);
  const size_t off = Q ? g.qo(n) : n.storage;
  float* const r = Q ? cv : g.regrets.data() + off;
  float* const s = ACC ? (Q ? sg : g.strat.data() + off) : nullptr;
  const int16_t* qr = Q ? g.regrets_q.data() + off : nullptr;
  const uint16_t* qs = Q && ACC ? g.strat_q.data() + off : nullptr;
  const float rs = Q ? g.rscale[n.aux] : 0.f, ss = Q && ACC ? g.sscale[n.aux] : 0.f;
  auto run = [&]<int A>() {
    uint32_t mr = 0, ms = 0;
    for (size_t h = 0; h < H; ++h) {
      const float value = hand_value<A>(sg, cv, H, h);
      out[h] = value;
      for (int a = 0; a < A; ++a) {
        const size_t j = a * H + h;
        float x = Q ? static_cast<float>(qr[j]) * rs : r[j];
        x *= x > 0.0f ? d.positive : d.negative;
        x += cv[j] - value;
        r[j] = x;
        if constexpr (Q) mr = std::max(mr, abs_bits(x));
        if constexpr (ACC) {
          const float prior = Q ? static_cast<float>(qs[j]) * ss : s[j];
          // Match regret_row directly. Moving the products to a shared
          // helper made GCC fuse the other multiplication on x86.
          const float y = prior * d.average + rp[h] * sg[j];
          s[j] = y;
          if constexpr (Q) ms = std::max(ms, nonneg_bits(y));
        }
      }
    }
    if constexpr (Q) {
      g.regrets_commit(n, r, std::bit_cast<float>(mr));
      if constexpr (ACC) g.strat_commit(n, s, std::bit_cast<float>(ms));
    }
  };
  if (n.num_children == 2) run.template operator()<2>();
  else if (n.num_children == 3) run.template operator()<3>();
  else run.template operator()<4>();
}
}  // namespace

void Solver::river_cfr(uint32_t root, int p, const float* rp, const float* ro, float* out) {
  tl_rw.begin();
  river_down(root, p, rp, ro, out);
  river_up(p);
}

void Solver::river_up(int p) {
  RiverWork& w = tl_rw;
  if (!w.jobs.empty()) showdown_batch(*w.sb, p, static_cast<int>(w.jobs.size()), w.jobs.data(), g_.num_hands(1 - p));
  const int Hp = g_.num_hands(p);
  for (auto& [row, pay] : w.scale)
    for (int h = 0; h < Hp; ++h) row[h] *= pay;
  for (size_t i = w.nodes.size(); i-- > 0;) {
    const RNode& r = w.nodes[i];
    const GNode& n = g_.nodes[r.ni];
    const int A = n.num_children;
    // The first summed row is written as 0 + x rather than added to a zeroed row: the same floats
    // (0 + x also turns -0 into +0), one pass fewer.
    bool first = true;
    if (r.own && A >= 2 && A <= 4 && !(r.flag && !all_zero_flags(r.flag, A))) {
      // every row: the loop below's sums in one pass over the hands (the same statements per value)
      float* sg = r.sigma;
      float* cv = r.rows;
      // Leave edits, predictive regrets and compact rows to traverser_update.
      if (!n.flags && g_.preds.empty() && (!g_.compressed || !n.pad)) {
        const Discounts d{pos_mult_, neg_mult_, strat_mult_};
        const bool carried = sum_carry() && accumulates(n);
        if (carried) add_sums_carried(n, r.rp, sg, nullptr, nullptr);
        const bool accum = !carried && accumulates(n);
        if (g_.compressed) {
          if (accum) update_river<true, true>(g_, n, Hp, sg, cv, r.rp, r.out, d);
          else update_river<true, false>(g_, n, Hp, sg, cv, r.rp, r.out, d);
        } else {
          if (accum) update_river<false, true>(g_, n, Hp, sg, cv, r.rp, r.out, d);
          else update_river<false, false>(g_, n, Hp, sg, cv, r.rp, r.out, d);
        }
        continue;
      }
      switch (A) {
        case 2: back_up_own<2>(sg, cv, Hp, r.out); break;
        case 3: back_up_own<3>(sg, cv, Hp, r.out); break;
        default: back_up_own<4>(sg, cv, Hp, r.out); break;
      }
      if (!(n.flags & GF_LOCKED)) traverser_update(n, r.ni, p, r.rp, r.ro, r.sigma, r.rows, r.flag, r.out);
    } else if (r.own) {
      for (int a = 0; a < A; ++a) {
        if (r.flag && r.flag[a]) continue;
        const float* sa = r.sigma + static_cast<size_t>(a) * Hp;
        const float* c = r.rows + static_cast<size_t>(a) * Hp;
        if (first) {
          for (int h = 0; h < Hp; ++h) r.out[h] = 0.0f + sa[h] * c[h];
          first = false;
        } else {
          for (int h = 0; h < Hp; ++h) r.out[h] += sa[h] * c[h];
        }
      }
      if (first) std::memset(r.out, 0, sizeof(float) * Hp);
      if (!(n.flags & GF_LOCKED)) traverser_update(n, r.ni, p, r.rp, r.ro, r.sigma, r.rows, r.flag, r.out);
    } else {
      for (int a = 0; a < A; ++a) {
        if (!r.flag[a]) continue;
        const float* c = r.rows + static_cast<size_t>(a) * Hp;
        if (first) {
          for (int h = 0; h < Hp; ++h) r.out[h] = 0.0f + c[h];
          first = false;
        } else {
          for (int h = 0; h < Hp; ++h) r.out[h] += c[h];
        }
      }
      if (first) std::memset(r.out, 0, sizeof(float) * Hp);
    }
  }
  w.busy = false;
}

// Keep the card masks and the order of additions identical in the
// ordinary walk and when a worker finishes several lines on one board.
static float* deal_reach(Arena& a, const GameTree& g, int p, int card, const float* from) {
  const int H = g.num_hands(p);
  float* r = a.alloc(H);
  std::memcpy(r, from, H * sizeof(float));
  for (uint16_t h : g.hands_with_card[p][card]) r[h] = 0.f;
  return r;
}

static void add_card(const GameTree& g, int p, const ChanceInfo& ci, size_t k, const float* row, float* out) {
  const int H = g.num_hands(p);
  for (int h = 0; h < H; ++h) out[h] += row[h];
  for (const auto& cp : ci.iso[k]) {
    const auto& ph = g.perm_hand[p][PERM_INV[cp.second]];
    for (int h = 0; h < H; ++h) out[h] += row[ph[h]];
  }
}

static void average_cards(const GameTree& g, int p, const ChanceInfo& ci, const float* rows, float* out,
                          float* br = nullptr, int width = 0) {
  const int H = g.num_hands(p);
  if (!width) width = br ? 2 * H : H;
  const float inv = 1.f / float(ci.num_possible);
  auto collect = [&](const float* src, float* dst) {
    std::fill_n(dst, H, 0.f);
    for (size_t k = 0; k < ci.cards.size(); ++k) add_card(g, p, ci, k, src + k * width, dst);
    for (int h = 0; h < H; ++h) dst[h] *= inv;
  };
  collect(rows, out);
  if (br) collect(rows + H, br);
}

// Note (#186): in the CFR walk, river subtrees are walked by Solver::river_cfr / river_down on builds
// where river_batch is on. Any change to the river semantics below (decision nodes at board_len 5,
// fold pairing, fused opponent folds, pruning, strategy_only) must be mirrored there; test_solver's
// [river batch] check compares the two walks bit for bit.
template <Walk M>
void Solver::walk_t(uint32_t ni, int p, const float* rp, const float* ro, float* out,
                    const float* const* prepared, std::vector<std::vector<float>>* actions) {
  const GNode& n = g_.nodes[ni];
  const int o = 1 - p;
  const int Hp = g_.num_hands(p), Ho = g_.num_hands(o);
  switch (n.kind) {
    case ANodeKind::Fold:
      fold_value(n, p, ro, out);
      return;
    case ANodeKind::Showdown:
      showdown_value(n, p, ro, out);
      return;
    case ANodeKind::Chance: {
      const ChanceInfo& ci = g_.chances[n.aux];
      if (prepared && prepared[n.aux]) {
        // A report row starts with the values for this player.
        std::copy_n(prepared[n.aux], Hp, out);
        return;
      }
      if (ci.flop_deal) {
        flop_deal(n, ci, M, p, rp, ro, out);
        return;
      }
      const int K = n.num_children;
      ArenaScope sc;
      float* res = sc.a.alloc(static_cast<size_t>(K) * Hp);
      auto task = [&](int k) {
        ArenaScope tsc;
        int card = ci.cards[k];
        float* rk = res + static_cast<size_t>(k) * Hp;
        if (M == Walk::CFR && subtrees && n.board_len == 3) {  // a hybrid pass's turn roots: walked already
          const uint32_t child = n.first_child + static_cast<uint32_t>(k);
          const float* v = nullptr;
          if (const int j = subtrees->root(child); j >= 0) v = subtrees->values(j);
          else if (auto it = cpu_root_index_.find(child); it != cpu_root_index_.end())
            v = cpu_root_values_.data() + static_cast<size_t>(it->second) * cpu_root_stride_;
          if (v) {
            std::memcpy(rk, v, sizeof(float) * Hp);
            for (uint16_t h : g_.hands_with_card[p][card]) rk[h] = 0.0f;
            return;
          }
        }
        const auto* ro2 = deal_reach(tsc.a, g_, o, card, ro);
        const auto* rp2 = deal_reach(tsc.a, g_, p, card, rp);
        if (all_zero(ro2, Ho) && !(M == Walk::BestResponse && write_best_response)) {
          std::memset(rk, 0, sizeof(float) * Hp);
          if (M == Walk::CFR) strategy_only(n.first_child + static_cast<uint32_t>(k), p, rp2, prepared != nullptr);
          return;
        }
        const auto child = n.first_child + static_cast<uint32_t>(k);
        const bool batch = river_batch && n.board_len == 4 && g_.nodes[child].kind == ANodeKind::Decision;
        if (M == Walk::CFR && batch && !tl_rw.busy)
          river_cfr(child, p, rp2, ro2, rk);  // #186
        else if (M == Walk::Evaluate && batch && !tl_ew.busy && !write_best_response && g_.incentives.empty())
          river_evbr(child, p, ro2, rk, nullptr);
        else
          walk_t<M>(child, p, rp2, ro2, rk, prepared);
        for (uint16_t h : g_.hands_with_card[p][card]) rk[h] = 0.0f;
      };
      // The turns of a prepared pass already run in parallel. Keep
      // any ungrouped rivers and zero-reach updates on that worker.
      if (parallel && K > 1 && (!prepared || n.board_len != 4)) {
        std::function<void(int)> fn = task;
        pool().parallel_for(K, fn);
      } else {
        for (int k = 0; k < K; ++k) task(k);
      }
      average_cards(g_, p, ci, res, out);
      return;
    }
    case ANodeKind::Decision: break;
  }

  if (forced_action(n) && !g_.lazy && !(M == Walk::BestResponse && write_best_response) &&
      !(M == Walk::CFR && n.player == p && prune_this_iter_) && (n.player == p || !all_zero(ro, Ho))) {
    walk_t<M>(n.first_child, p, rp, ro, out, prepared);
    return;
  }
  const int A = n.num_children;
  // Copy only after all child tasks have finished. Our incentives at
  // this decision are not part of the EV at any of its children.
  auto keep_actions = [&](const float* results, const uint8_t* used) {
    if (!actions) return;
    actions->resize(A);
    for (int a = 0; a < A; ++a) {
      if (used && !used[a]) continue;
      const auto kind = g_.nodes[n.first_child + static_cast<uint32_t>(a)].kind;
      if (kind == ANodeKind::Fold || kind == ANodeKind::Showdown) continue;
      const float* row = results + static_cast<size_t>(a) * Hp;
      (*actions)[a].assign(row, row + Hp);
    }
  };
  const int actor = n.player;
  const int Ha = g_.num_hands(actor);
  ArenaScope sc;
  float* sigma = sc.a.alloc(static_cast<size_t>(A) * Ha);
  if (M == Walk::CFR) current_strategy(ni, sigma);
  else if (actor == o || M == Walk::Evaluate || (n.flags & (GF_LOCKED | GF_COMBO_LOCKED))) average_strategy(ni, sigma);

  if (actor == p) {
    // Regret-based pruning (#51): in the CFR walk, an action whose current strategy is zero for
    // every one of p's hands that can occur here (prunable_row, #435) contributes exactly nothing
    // to this iteration's strategy, cfv aggregate or strategy-sum rows of those hands; the only
    // work lost by skipping its subtree is re-measuring
    // its instantaneous regret, which is Brown & Sandholm's bounded approximation (solver.hpp).
    // Never prune nodes whose update semantics must not change: locked, combo-locked, incentivised
    // (rake/ICM bonuses are added to the regret update) or eliminated.
    uint8_t* pruned = nullptr;
    if (M == Walk::CFR && can_prune(n)) {
      pruned = reinterpret_cast<uint8_t*>(sc.a.alloc(static_cast<size_t>((A + 3) / 4)));
      for (int a = 0; a < A; ++a) pruned[a] = prunable_row(ni, p, sigma + static_cast<size_t>(a) * Hp) ? 1 : 0;
    }
    float* cfv = sc.a.alloc(static_cast<size_t>(A) * Hp);
    float* rpa = sc.a.alloc(static_cast<size_t>(A) * Hp);  // per-action reach: actions may run in parallel
    // River fold + call: both rows from one showdown kernel call (call_and_fold).
    int paired_f = -1, paired_s = -1;
    if (n.board_len == 5 && A >= 2) {
      for (int a = 0; a < A; ++a) {
        const ANodeKind k = g_.nodes[n.first_child + static_cast<uint32_t>(a)].kind;
        if (k == ANodeKind::Fold) paired_f = a;
        else if (k == ANodeKind::Showdown) paired_s = a;
      }
      if (paired_f >= 0 && paired_s >= 0 && !(pruned && (pruned[paired_f] || pruned[paired_s])) &&
          call_and_fold(g_.nodes[n.first_child + static_cast<uint32_t>(paired_s)],
                        g_.nodes[n.first_child + static_cast<uint32_t>(paired_f)], p, ro,
                        cfv + static_cast<size_t>(paired_s) * Hp, cfv + static_cast<size_t>(paired_f) * Hp)) {
      } else {
        paired_f = paired_s = -1;
      }
    }
    auto act = [&](int a) {
      if (pruned && pruned[a]) return;  // cfv[a] intentionally left undefined
      if (a == paired_f || a == paired_s) return;  // filled by call_and_fold
      const uint32_t ci = n.first_child + static_cast<uint32_t>(a);
      float* ca = cfv + static_cast<size_t>(a) * Hp;
      const GNode& child = g_.nodes[ci];
      if (child.kind == ANodeKind::Fold) {
        // Our own fold: opponent reach is unchanged, so this is just payoff * compatible mass.
        fold_value(child, p, ro, ca);
        clear_blocked_river(g_, n, p, ca);
        return;
      }
      const float* sa = sigma + static_cast<size_t>(a) * Hp;
      float* rp2 = rpa + static_cast<size_t>(a) * Hp;
      if (M == Walk::BestResponse) std::memcpy(rp2, rp, sizeof(float) * Hp);
      else
        for (int h = 0; h < Hp; ++h) rp2[h] = rp[h] * sa[h];
      walk_t<M>(ci, p, rp2, ro, ca, prepared);
    };
    run_actions(n, A, act, prepared != nullptr);
    if constexpr (M == Walk::Evaluate) keep_actions(cfv, nullptr);
    if (M != Walk::CFR && (n.flags & GF_INCENTIVES)) add_incentives(ni, p, ro, cfv);
    if (M == Walk::BestResponse) {
      std::memcpy(out, cfv, sizeof(float) * Hp);
      for (int a = 1; a < A; ++a) {
        const float* c = cfv + static_cast<size_t>(a) * Hp;
        for (int h = 0; h < Hp; ++h) out[h] = std::max(out[h], c[h]);
      }
      // A best response cannot deviate where the strategy is locked (whole node or locked combos);
      // this is what makes MES / exploitability meaningful in node-locking workflows (Pio does the same).
      if (n.flags & (GF_LOCKED | GF_COMBO_LOCKED)) {
        const uint8_t* lockmask = nullptr;
        if (!(n.flags & GF_LOCKED)) {
          auto it = g_.combo_lock.find(ni);
          if (it != g_.combo_lock.end()) lockmask = it->second.data();
        }
        for (int h = 0; h < Hp; ++h) {
          if (lockmask && !lockmask[h]) continue;
          float v = 0.0f;
          for (int a = 0; a < A; ++a) v += sigma[static_cast<size_t>(a) * Hp + h] * cfv[static_cast<size_t>(a) * Hp + h];
          out[h] = v;
        }
        // set_mes: the unlocked hands of a combo-locked node play their best response too (#380: it
        // returned before writing anything here)
        if (write_best_response && lockmask) {
          float* R = g_.regrets_rw(n, g_.compressed ? sc.a.alloc(static_cast<size_t>(A) * Hp) : nullptr);
          float* S = g_.strat_rw(n, g_.compressed ? sc.a.alloc(static_cast<size_t>(A) * Hp) : nullptr);
          for (int h = 0; h < Hp; ++h) {
            if (lockmask[h]) continue;
            int best = 0;
            for (int a = 1; a < A; ++a)
              if (cfv[static_cast<size_t>(a) * Hp + h] >= cfv[static_cast<size_t>(best) * Hp + h]) best = a;
            for (int a = 0; a < A; ++a) {
              float v = a == best ? 1.0f : 0.0f;
              R[static_cast<size_t>(a) * Hp + h] = v * br_regret_scale;
              S[static_cast<size_t>(a) * Hp + h] = v;
            }
          }
          g_.regrets_commit(n, R);
          g_.strat_commit(n, S);
        }
        return;
      }
      if (write_best_response && !(n.flags & GF_LOCKED)) {
        // set_mes: store the pure best response as both strategy and regrets.
        float* R = g_.regrets_rw(n, g_.compressed ? sc.a.alloc(static_cast<size_t>(A) * Hp) : nullptr);
        float* S = g_.strat_rw(n, g_.compressed ? sc.a.alloc(static_cast<size_t>(A) * Hp) : nullptr);
        for (int h = 0; h < Hp; ++h) {
          int best = 0;
          for (int a = 1; a < A; ++a)
            if (cfv[static_cast<size_t>(a) * Hp + h] >= cfv[static_cast<size_t>(best) * Hp + h]) best = a;  // ties: last action
          for (int a = 0; a < A; ++a) {
            float v = a == best ? 1.0f : 0.0f;
            R[static_cast<size_t>(a) * Hp + h] = v * br_regret_scale;
            S[static_cast<size_t>(a) * Hp + h] = v;
          }
        }
        g_.regrets_commit(n, R);
        g_.strat_commit(n, S);
      }
      return;
    }
    std::memset(out, 0, sizeof(float) * Hp);
    for (int a = 0; a < A; ++a) {
      if (pruned && pruned[a]) continue;  // zero for every hand that can occur here: their sums are exact
      const float* sa = sigma + static_cast<size_t>(a) * Hp;
      const float* c = cfv + static_cast<size_t>(a) * Hp;
      for (int h = 0; h < Hp; ++h) out[h] += sa[h] * c[h];
    }
    if (M != Walk::CFR) return;
    if (n.flags & GF_LOCKED) return;
    traverser_update(n, ni, p, rp, ro, sigma, cfv, pruned, out);
    return;
  }

  // Opponent node. Each action's contribution goes to its own row (actions may run in parallel)
  // and the rows are summed in action order afterwards, so the result does not depend on the
  // thread count.
  float* ro2s = sc.a.alloc(static_cast<size_t>(A) * Ho);
  float* contrib = sc.a.alloc(static_cast<size_t>(A) * Hp);
  uint8_t* used = reinterpret_cast<uint8_t*>(sc.a.alloc(static_cast<size_t>((A + 3) / 4)));
  // River fold + call of the opponent: one kernel call for both (call_with_opp_fold).
  int opp_f = -1, opp_s = -1;
  if (n.board_len == 5 && A >= 2) {
    for (int a = 0; a < A; ++a) {
      const ANodeKind k = g_.nodes[n.first_child + static_cast<uint32_t>(a)].kind;
      if (k == ANodeKind::Fold) opp_f = a;
      else if (k == ANodeKind::Showdown) opp_s = a;
    }
    if (opp_f < 0 || opp_s < 0) opp_f = opp_s = -1;
  }
  auto act = [&](int a) {
    used[a] = 0;
    if (a == opp_f) return;  // added by the call's kernel below
    const float* sa = sigma + static_cast<size_t>(a) * Ho;
    const uint32_t ci = n.first_child + static_cast<uint32_t>(a);
    float* tmp = contrib + static_cast<size_t>(a) * Hp;
    if (a == opp_s) {
      float* ro2 = ro2s + static_cast<size_t>(a) * Ho;
      for (int k = 0; k < Ho; ++k) ro2[k] = ro[k] * sa[k];
      used[a] = call_with_opp_fold(g_.nodes[ci], g_.nodes[n.first_child + static_cast<uint32_t>(opp_f)], p, ro2, ro,
                                   sigma + static_cast<size_t>(opp_f) * Ho, ro2s + static_cast<size_t>(opp_f) * Ho, tmp);
      return;
    }
    if (g_.nodes[ci].kind == ANodeKind::Fold) {
      // Opponent folds: value = payoff * compatible mass of (ro * sigma_fold), fused into one pass
      // over the opponent's hands (no reach vector, no temporary, no extra add pass).
      const float pay = g_.term_pay(g_.nodes[ci]).w[p];
      const uint8_t* oc1 = g_.hcard[o][0].data();
      const uint8_t* oc2 = g_.hcard[o][1].data();
      float cs[NUM_CARDS] = {0};
      float total = 0;
      for (int k = 0; k < Ho; ++k) {
        const float v = ro[k] * sa[k];
        total += v;
        cs[oc1[k]] += v;
        cs[oc2[k]] += v;
      }
      if (total == 0.0f) {
        if (M == Walk::CFR) strategy_only(ci, p, rp);
        return;
      }
      const uint8_t* pc1 = g_.hcard[p][0].data();
      const uint8_t* pc2 = g_.hcard[p][1].data();
      const int32_t* same = g_.same_hand[p].data();
      for (int h = 0; h < Hp; ++h) {
        float m = total - cs[pc1[h]] - cs[pc2[h]];
        if (same[h] >= 0) m += ro[same[h]] * sa[same[h]];
        tmp[h] = pay * m;
      }
      used[a] = 1;
      return;
    }
    float* ro2 = ro2s + static_cast<size_t>(a) * Ho;
    bool any = false;
    for (int k = 0; k < Ho; ++k) {
      float v = ro[k] * sa[k];
      ro2[k] = v;
      any |= v != 0.0f;
    }
    if (!any) {
      if (M == Walk::CFR) strategy_only(n.first_child + static_cast<uint32_t>(a), p, rp, prepared != nullptr);
      // set_mes writes a best response everywhere, also where the opponent never goes (like Pio).
      if (!(M == Walk::BestResponse && write_best_response)) return;
    }
    walk_t<M>(n.first_child + static_cast<uint32_t>(a), p, rp, ro2, tmp, prepared);
    used[a] = 1;
  };
  run_actions(n, A, act, prepared != nullptr);
  if constexpr (M == Walk::Evaluate) keep_actions(contrib, used);
  std::memset(out, 0, sizeof(float) * Hp);
  for (int a = 0; a < A; ++a) {
    if (!used[a]) continue;
    const float* c = contrib + static_cast<size_t>(a) * Hp;
    for (int h = 0; h < Hp; ++h) out[h] += c[h];
  }
}

// Sibling actions above the river walk disjoint subtrees (their own regret/strategy rows and
// chance nodes), so they can run as parallel tasks: this exposes work between the turn/river
// fan-outs, where threads otherwise idle at every chance-node join (#53). River decisions have
// small subtrees, as do decisions above prepared deals. Dispatch costs more than it saves there.
template <typename F>
void Solver::run_actions(const GNode& n, int A, F& act, bool prepared) {
  bool publish = !prepared && parallel && A > 1 && n.board_len < 5 && pool().threads() > 1;
  // Betting-only trees can share the exact products of sibling
  // bets. A fold adds no such work. Allow for the cost per hand of
  // gathering reaches and writing results as well as the pair count.
  if (publish && n.board_len == 0 && g_.chances.empty()) {
    const bool fold = g_.nodes[n.first_child + A - 1].kind == ANodeKind::Fold;
    const int extra = A - (fold ? 2 : 1);
    const uint64_t work = (g_.num_hands(0) + 4) * (g_.num_hands(1) + 4);
    publish = work * extra > 2048u * std::min(pool().threads() - 1, 32);
  }
  // Sibling actions expose several preflop exits at once, but the
  // pool counts just one exit's flops towards its parallel width.
  // If the flops already fill the pool, keep their short bets in the
  // flop task. Share actions as usual when there are later deals.
  if (publish && n.board_len == 3 && g_.cfg.preflop && g_.chances.size() > 1 &&
      g_.chances.size() * g_.cfg.subset.size() >= static_cast<size_t>(pool().threads()))
    publish = std::any_of(g_.chances.begin(), g_.chances.end(), [](const ChanceInfo& c) { return !c.flop_deal; });
  if (publish) {
    std::function<void(int)> fn = act;
    pool().parallel_for(A, fn, /*widen=*/false);
  } else {
    for (int a = 0; a < A; ++a) act(a);
  }
}

// Both players' reaches into the device's turn subtrees (#582), as walk_t<CFR> carries them down: a
// decision multiplies its actor's reach by the current strategy, a deal removes the card. Only the flop
// street is walked; the CPU's own turn subtrees are left to walk_t.
void Solver::device_reach(uint32_t ni, const float* r0, const float* r1, bool average) {
  const GNode& n = g_.nodes[ni];
  if (n.kind == ANodeKind::Chance) {
    const ChanceInfo& ci = g_.chances[n.aux];
    if (ci.flop_deal) return;
    for (int k = 0; k < n.num_children; ++k) {
      const uint32_t child = n.first_child + static_cast<uint32_t>(k);
      const int j = subtrees->root(child);
      auto it = j < 0 ? cpu_root_index_.find(child) : cpu_root_index_.end();
      if (j < 0 && it == cpu_root_index_.end()) continue;
      const float* r[2] = {r0, r1};
      for (int q = 0; q < 2; ++q) {
        float* dst = j >= 0 ? subtrees->reach(q, j) : cpu_root_reach_[q].data() + static_cast<size_t>(it->second) * cpu_root_stride_;
        std::memcpy(dst, r[q], sizeof(float) * g_.num_hands(q));
        for (uint16_t h : g_.hands_with_card[q][ci.cards[k]]) dst[h] = 0.0f;
      }
    }
    return;
  }
  if (n.kind != ANodeKind::Decision || n.board_len > 3) return;
  const int A = n.num_children, actor = n.player, Ha = g_.num_hands(actor);
  if (A == 1) {
    device_reach(n.first_child, r0, r1, average);
    return;
  }
  ArenaScope sc;
  float* sigma = sc.a.alloc(static_cast<size_t>(A) * Ha);
  if (average) average_strategy(ni, sigma);
  else current_strategy(ni, sigma);
  float* ra = sc.a.alloc(Ha);
  const float* own = actor == 0 ? r0 : r1;
  for (int a = 0; a < A; ++a) {
    const float* sa = sigma + static_cast<size_t>(a) * Ha;
    for (int h = 0; h < Ha; ++h) ra[h] = own[h] * sa[h];
    device_reach(n.first_child + static_cast<uint32_t>(a), actor == 0 ? ra : r0, actor == 0 ? r1 : ra, average);
  }
}

// The CPU's turn subtrees of a hybrid pass (#582), each as walk_t<CFR>'s turn deal walks a child, into
// cpu_root_values_. Listed on first use: every turn-deal child that is a decision and not the device's.
void Solver::hybrid_turns(int p) {
  const int o = 1 - p, Hp = g_.num_hands(p), Ho = g_.num_hands(o);
  const int n_roots = static_cast<int>(cpu_roots_.size());
  auto task = [&](int i) {
    const HybridRoot& r = cpu_roots_[i];
    const float* rp = cpu_root_reach_[p].data() + static_cast<size_t>(i) * cpu_root_stride_;
    const float* ro = cpu_root_reach_[o].data() + static_cast<size_t>(i) * cpu_root_stride_;
    float* rk = cpu_root_values_.data() + static_cast<size_t>(i) * cpu_root_stride_;
    if (all_zero(ro, Ho)) {
      std::memset(rk, 0, sizeof(float) * Hp);
      strategy_only(r.node, p, rp);
    } else {
      walk_t<Walk::CFR>(r.node, p, rp, ro, rk);
    }
    for (uint16_t h : g_.hands_with_card[p][r.card]) rk[h] = 0.0f;
  };
  if (parallel && n_roots > 1) {
    std::function<void(int)> fn = task;
    pool().parallel_for(n_roots, fn);
  } else {
    for (int i = 0; i < n_roots; ++i) task(i);
  }
}

// Subtree the opponent never reaches this iteration: counterfactual values (and so instantaneous
// regrets) are exactly zero, but the traverser's regrets must still be discounted and its average
// strategy accumulated, otherwise the average is biased toward iterations where the opponent enters.
void Solver::strategy_only(uint32_t ni, int p, const float* rp, bool prepared) {
  const GNode& n = g_.nodes[ni];
  const int Hp = g_.num_hands(p);
  if (n.kind == ANodeKind::Fold || n.kind == ANodeKind::Showdown) return;
  // A branch that neither player reaches can become live again. Its old
  // weights still decay (#802). Pass a null reach when only discounts are
  // needed so the descendants skip regret matching and reach propagation.
  if (!accumulates(n) || (rp && all_zero(rp, Hp))) rp = nullptr;
  if (n.kind == ANodeKind::Chance) {
    if (prepared && forced_showdown(g_.an(n))) return;
    const ChanceInfo& ci = g_.chances[n.aux];
    const int K = n.num_children;
    auto task = [&](int k) {
      const uint32_t child = n.first_child + static_cast<uint32_t>(k);
      if (subtrees && n.board_len == 3 && (subtrees->root(child) >= 0 || cpu_root_index_.count(child)))
        return;  // a hybrid pass walked it already (#582)
      if (!rp) return strategy_only(child, p, nullptr, prepared);
      ArenaScope tsc;
      float* rp2 = tsc.a.alloc(Hp);
      std::memcpy(rp2, rp, sizeof(float) * Hp);
      if (ci.flop_deal) {
        for (uint8_t c : ci.flops[k])
          for (uint16_t h : g_.hands_with_card[p][c]) rp2[h] = 0.0f;
      } else {
        for (uint16_t h : g_.hands_with_card[p][ci.cards[k]]) rp2[h] = 0.0f;
      }
      strategy_only(child, p, rp2, prepared);
    };
    if (parallel && K > 1 && (!prepared || n.board_len != 4)) {
      std::function<void(int)> fn = task;
      pool().parallel_for(K, fn);
    } else {
      for (int k = 0; k < K; ++k) task(k);
    }
    return;
  }
  if (forced_action(n) && !g_.lazy) {
    strategy_only(n.first_child, p, rp, prepared);
    return;
  }
  const int A = n.num_children;
  if (n.player != p) {
    for (int a = 0; a < A; ++a) strategy_only(n.first_child + static_cast<uint32_t>(a), p, rp, prepared);
    return;
  }
  ArenaScope sc;
  float* sigma = rp ? sc.a.alloc(static_cast<size_t>(A) * Hp) : nullptr;
  if (rp) current_strategy(ni, sigma);
  // (one action, flagged or lazily loaded: nothing to update, and its shared rows, preds too, stay zero: #567)
  if (!(n.flags & GF_LOCKED) && !GameTree::shares_row(n)) {
    float* R = g_.regrets_rw(n, g_.compressed ? sc.a.alloc(static_cast<size_t>(A) * Hp) : nullptr);
    const bool carried = sum_carry() && accumulates(n);
    const bool accum = !carried && accumulates(n);
    float* S = accum ? g_.strat_rw(n, g_.compressed ? sc.a.alloc(static_cast<size_t>(A) * Hp) : nullptr) : nullptr;
    // An unreached node had zero counterfactual values this round, so its instantaneous
    // regret is zero: the prediction must not reuse a stale one from an earlier round.
    float* P = !g_.preds.empty() ? g_.preds.data() + n.storage : nullptr;
    const uint8_t* lockmask = nullptr;
    if (n.flags & GF_COMBO_LOCKED) {
      auto it = g_.combo_lock.find(ni);
      if (it != g_.combo_lock.end()) lockmask = it->second.data();
    }
    if (carried) add_sums_carried(n, rp, sigma, lockmask, nullptr);
    const float pm = pos_mult_, nm = neg_mult_, sm = strat_mult_;
    for (int a = 0; a < A; ++a) {
      float* r = R + static_cast<size_t>(a) * Hp;
      float* s = S ? S + static_cast<size_t>(a) * Hp : nullptr;
      float* pr = P ? P + static_cast<size_t>(a) * Hp : nullptr;
      const float* sa = rp ? sigma + static_cast<size_t>(a) * Hp : nullptr;
      if (!lockmask && !pr) {  // the common case as straight loops (clang does not unswitch; see regret_row)
        for (int h = 0; h < Hp; ++h) r[h] *= r[h] > 0.0f ? pm : nm;
        if (rp && accum) {
          for (int h = 0; h < Hp; ++h) s[h] = s[h] * sm + rp[h] * sa[h];
        } else if (accum) {
          for (int h = 0; h < Hp; ++h) s[h] *= sm;
        }
        continue;
      }
      for (int h = 0; h < Hp; ++h) {
        if (lockmask && lockmask[h]) continue;
        float x = r[h];
        r[h] = x * (x > 0.0f ? pm : nm);
        if (pr) pr[h] = 0.0f;
        if (rp && accum) s[h] = s[h] * sm + rp[h] * sa[h];
        else if (accum) s[h] *= sm;
      }
    }
    g_.regrets_commit(n, R);
    if (accum) g_.strat_commit(n, S);
  }
  for (int a = 0; a < A; ++a) {
    const uint32_t child = n.first_child + static_cast<uint32_t>(a);
    const auto kind = g_.nodes[child].kind;
    if (kind == ANodeKind::Fold || kind == ANodeKind::Showdown) continue;
    float* next = rp ? sigma + static_cast<size_t>(a) * Hp : nullptr;
    if (rp)
      for (int h = 0; h < Hp; ++h) next[h] *= rp[h];
    strategy_only(child, p, next, prepared);
  }
}

namespace {

struct FlopOpponent {
  unsigned index;
  float reach;
};

// A legal pair with no possible flop in the subset contributes
// its reach to the total. Only a shared card excludes it from both
// sums. Keep the product in float before adding it in double.
[[gnu::noinline]]
GameTree::FlopTotals ordinary_flops(const GameTree& game, int p, int block,
                                    const std::vector<FlopOpponent>& active) {
  constexpr int width = GameTree::kFlopBlock;
  GameTree::FlopTotals sums;
  const float* start = game.flop_compat[p].data() + size_t(block) * game.num_hands(1 - p) * width;
  for (const auto& item : active) {
    const float* row = start + size_t(item.index) * width;
    const float r = item.reach;
#if PIO_SHOWDOWN_NEON
    static_assert(width % 4 == 0);
    for (int i = 0; i < width; i += 4) {
      const auto weights = vld1q_f32(row + i);
      const auto blocked = vceqq_f32(weights, vdupq_n_f32(GameTree::kBlockedPair));
      const auto legal = vbslq_f32(blocked, vdupq_n_f32(0.f), vdupq_n_f32(r));
      auto increment = [](double* sum, float32x4_t amount) {
        vst1q_f64(sum, vld1q_f64(sum) + vcvt_f64_f32(vget_low_f32(amount)));
        vst1q_f64(sum + 2, vld1q_f64(sum + 2) + vcvt_high_f64_f32(amount));
      };
      increment(sums.total + i, legal);
      increment(sums.dealt + i, legal * weights);
    }
#else
    for (int i = 0; i < width; ++i) {
      const float compatible = row[i] == GameTree::kBlockedPair ? 0.f : r;
      sums.total[i] += compatible;
      sums.dealt[i] += compatible * row[i];
    }
#endif
  }
  return sums;
}

}  // namespace

// Preflop exit: deal one of the subset flops. Each subset flop stands for its whole suit-isomorphism
// class, so its values are averaged over every suit permutation valid for the ranges; this keeps the
// preflop game suit-symmetric (and postflop isomorphism valid).
//
// With cfg.zero_sum_subset (#513) a pair of hands (h, o) is dealt with the weight a_h * N(h,o) * b_o for
// both players (GameTree::flop_scale): N is the weight of the flops that hold no card of either hand,
// which the walk below applies by itself, and the factors go on the opponent's reach before it and on
// the hand's value after. The values are net of what a player put in, so with one weight per pair the
// two players' values add up to the dead money times that weight; the dead money a pair's weight leaves
// undealt (or deals twice) is split between the two, and the game is constant-sum at every pair of
// strategies, as it is on all flops. Without the switch a hand's value is divided by its own mean of N
// over the opponent's reach: each hand's total deal probability is exact (and its value, whenever N
// does not vary across opponents), and a pair has one weight for each player.
void Solver::flop_deal(const GNode& n, const ChanceInfo& ci, Walk mode, int p, const float* rp, const float* ro,
                       float* out, float* br) {
  const int o = 1 - p;
  const int Hp = g_.num_hands(p), Ho = g_.num_hands(o);
  const int K = n.num_children;
  ArenaScope sc;
  const size_t entries = static_cast<size_t>(K) * Hp;
  float* res = sc.a.alloc(entries);
  float* best = br ? sc.a.alloc(entries) : nullptr;
  const bool one_weight = g_.cfg.zero_sum_subset;
  const float* sp = g_.flop_scale[p].data();
  const float* so = g_.flop_scale[o].data();
  auto zero_flop = [&](int pl, float* v, const std::array<uint8_t, 3>& f) {
    for (uint8_t c : f)
      for (uint16_t h : g_.hands_with_card[pl][c]) v[h] = 0.0f;
  };
  auto task = [&](int k) {
    ArenaScope tsc;
    const auto& f = ci.flops[k];
    const size_t start = static_cast<size_t>(k) * Hp;
    float* rk = res + start;
    float* ro2 = tsc.a.alloc(Ho);
    if (one_weight) {
      for (int j = 0; j < Ho; ++j) ro2[j] = ro[j] * so[j];
    } else {
      std::memcpy(ro2, ro, sizeof(float) * Ho);
    }
    zero_flop(o, ro2, f);
    float* rp2 = tsc.a.alloc(Hp);
    std::memcpy(rp2, rp, sizeof(float) * Hp);
    zero_flop(p, rp2, f);
    uint32_t child = n.first_child + static_cast<uint32_t>(k);
    if (all_zero(ro2, Ho) && !(mode == Walk::BestResponse && write_best_response)) {
      std::memset(rk, 0, sizeof(float) * Hp);
      if (best) std::memset(best + start, 0, sizeof(float) * Hp);
      if (mode == Walk::CFR) strategy_only(child, p, rp2);
      return;
    }
    if (best) {
      walk_evbr(child, p, rp2, ro2, rk, best + start);
      zero_flop(p, best + start, f);
    } else {
      walk(mode, child, p, rp2, ro2, rk);
    }
    zero_flop(p, rk, f);
  };
  if (parallel && K > 1) {
    std::function<void(int)> fn = task;
    pool().parallel_for(K, fn);
  } else {
    for (int k = 0; k < K; ++k) task(k);
  }
  const auto& G = g_.perm_all;
  const float gn = 1.0f / static_cast<float>(G.size());
  // In double: on all flops this is a sum of 42,120 values, and a float sum of them moved a flop exit's
  // value by 9e-5 of the dead money at the most where it was measured, three exits of one spot (#505).
  constexpr int width = GameTree::kFlopBlock;
  constexpr int chunk = 2 * width;
  const int blocks = (Hp + chunk - 1) / chunk;
  const uint16_t* map[NUM_SUIT_PERMS];
  int perms = 0;
  for (uint8_t pm : G) map[perms++] = g_.perm_hand[p][PERM_INV[pm]].data();
  // The dead money (an ante) that one weight a pair leaves undealt: half of it to each player. Under ICM
  // that is what winning half of it is worth to the player, as a terminal's chips are (the game is not
  // constant-sum there on all flops either; where a chip is worth a chip it is the game without ICM).
  // The attached schematic supplies the terminal payoffs. Its dead money can
  // differ from the preflop exit's when set_pot includes the preflop bets.
  double half_dead = one_weight ? 0.5 * g_.an(n).children.front()->dead : 0.0;
  if (const IcmModel& icm = g_.payoff().icm; icm.enabled && half_dead != 0.0)
    half_dead = icm.value(p, icm.stacks[p] + half_dead) - icm.value(p, icm.stacks[p]);
  // Without scaling the same reach contributes to both sums.
  // Skip empty hands once per deal. Each hand block sees the other
  // hands in the original order. Mask the reach once for both sums
  // unless a nonfinite weight needs the original multiply by zero.
  std::vector<FlopOpponent> active;
  bool finite = true;
  if (!one_weight) {
    active.reserve(Ho);
    for (int j = 0; j < Ho; ++j) {
      const float r = ro[j];
      if (r != 0.f) active.push_back({unsigned(j), r});
      if (!std::isfinite(r)) {
        finite = false;
        break;
      }
    }
  }
  auto ordinary = [&](int block) {
    if (!finite) return g_.flop_totals(p, block, ro, [&](int j) { return ro[j]; });
    return ordinary_flops(g_, p, block, active);
  };
  // Each block visits the same deals and suit permutations in the same
  // order. Only the hands are split between workers.
  auto apply = [&](int task) {
    const int first = task * chunk, count = std::min(chunk, Hp - first);
    auto reduce = [&](const float* values, float* dst) {
      double acc[chunk] = {};
      for (int k = 0; k < K; ++k) {
        const float* rk = values + static_cast<size_t>(k) * Hp;
        const double w = static_cast<double>(ci.fweight[k]) * gn;
        for (int m = 0; m < perms; ++m) {
          const uint16_t* ph = map[m] + first;
          if (count == chunk) {
            for (int i = 0; i < chunk; ++i) acc[i] += w * rk[ph[i]];
          } else {
            for (int i = 0; i < count; ++i) acc[i] += w * rk[ph[i]];
          }
        }
      }
      for (int i = 0; i < count; ++i)
        dst[first + i] = static_cast<float>(one_weight ? acc[i] * sp[first + i] : acc[i]);
    };
    reduce(res, out);
    if (br) reduce(best, br);
    if (one_weight && half_dead == 0.0) return;

    for (int begin = first; begin < first + count; begin += width) {
      const int block = begin / width, length = std::min(width, Hp - begin);
      // Without the switch, divide by the opponent-reach-weighted mean of N.
      // With it, split the undealt part of the schematic's dead money.
      const auto sums = one_weight
          ? g_.flop_totals(p, block, ro, [&](int j) { return double(ro[j]) * so[j]; })
          : ordinary(block);
      for (int i = 0; i < length; ++i) {
        const int h = begin + i;
        const double dealt = sums.dealt[i], total = sums.total[i];
        auto normalize = [&](float& value) {
          if (one_weight)
            value += static_cast<float>(half_dead * (total - dealt * sp[h]));
          else if (value != 0.f)
            value = dealt > 0 ? static_cast<float>(value * total / dealt) : 0.0f;
        };
        normalize(out[h]);
        if (br) normalize(br[h]);
      }
    }
  };
  // A small deal with no normalization is cheaper than another pool round.
  const bool normalize = !one_weight || half_dead != 0.0;
  if (parallel && blocks > 1 && (normalize || K * G.size() * Hp >= 512 * 1024))
    pool().parallel_for(blocks, apply);
  else
    for (int block = 0; block < blocks; ++block) apply(block);
}

// The showdown entries exclude both players' blocked hands. The same
// opponent reach therefore serves every river on this turn. Keep both the
// packed reach and the running sum in hand order across all those boards.
#if PIO_SHOWDOWN_NEON
template <int W>
static void checkdown_group(const GameTree& g, int p, const ChanceInfo& ci, const ShowdownBoard* const* boards,
                            std::span<const SdJob> jobs) {
  const int Hp = g.num_hands(p), Ho = g.num_hands(1 - p);
  ArenaScope sc;
  float* sums = sc.a.alloc_zero(size_t(Hp) * W);
  float* copy = sc.a.alloc(size_t(Hp) * W);
  float* reach = sc.a.alloc(size_t(Ho + 1) * W) + W;
  for (size_t k = 0; k < ci.cards.size(); ++k) {
    const ShowdownBoard& sb = *boards[k];
    CheckdownRows rows{reach, sums, ci.iso[k].empty() ? nullptr : copy, k == 0};
    showdown_lanes_neon<W, W, true>(sb, p, static_cast<int>(jobs.size()), jobs.data(), Ho, 0, rows);
    // Add each equivalent deal after its canonical one, as in walk_t.
    // Scatter by the forward permutation so only unblocked hands are read.
    for (auto [card, perm] : ci.iso[k]) {
      const auto& ph = g.perm_hand[p][perm];
      for (const auto& q : sb.ent[p]) {
        const float* src = copy + W * q.idx;
        float* dst = sums + W * ph[q.idx];
        for (int t = 0; t < W; t += 4)
          vst1q_f32(dst + t, vaddq_f32(vld1q_f32(dst + t), vld1q_f32(src + t)));
      }
    }
  }
  const float inv = 1.f / static_cast<float>(ci.num_possible);
  for (size_t j = 0; j < jobs.size(); ++j)
    for (int h = 0; h < Hp; ++h) jobs[j].out[h] = sums[W * h + j] * inv;
}
#endif

static void checkdown_sums(const GameTree& g, int p, const ChanceInfo& ci, const ShowdownBoard* const* boards,
                           std::span<const SdJob> jobs) {
#if PIO_SHOWDOWN_NEON
  while (jobs.size() > 16) {
    checkdown_group<16>(g, p, ci, boards, jobs.first(16));
    jobs = jobs.subspan(16);
  }
  if (jobs.size() <= 4) checkdown_group<4>(g, p, ci, boards, jobs);
  else if (jobs.size() <= 8) checkdown_group<8>(g, p, ci, boards, jobs);
  else if (jobs.size() <= 12) checkdown_group<12>(g, p, ci, boards, jobs);
  else checkdown_group<16>(g, p, ci, boards, jobs);
#else
  const int Hp = g.num_hands(p), Ho = g.num_hands(1 - p);
  ArenaScope sc;
  std::vector<SdJob> batch(jobs.begin(), jobs.end());
  for (auto& job : batch) {
    std::fill_n(job.out, Hp, 0.f);
    job.out = sc.a.alloc(Hp);
  }
  for (size_t k = 0; k < ci.cards.size(); ++k) {
    showdown_batch(*boards[k], p, static_cast<int>(batch.size()), batch.data(), Ho);
    for (size_t j = 0; j < jobs.size(); ++j) {
      const float* rk = batch[j].out;
      float* out = jobs[j].out;
      for (int h = 0; h < Hp; ++h) out[h] += rk[h];
      for (auto [card, perm] : ci.iso[k]) {
        const auto& ph = g.perm_hand[p][PERM_INV[perm]];
        for (int h = 0; h < Hp; ++h) out[h] += rk[ph[h]];
      }
    }
  }
  const float inv = 1.f / static_cast<float>(ci.num_possible);
  for (const auto& job : jobs)
    for (int h = 0; h < Hp; ++h) job.out[h] *= inv;
#endif
}

struct Solver::Deal {
  const GNode* node;
  const float* ro;
  const float* rp;
  float* sum;
};

bool Solver::checkdown_rivers(int p, std::span<const Deal> rivers, bool pair) const {
  auto terminal = [&](const Deal& d, int k) -> const GNode* {
    const GNode* n = &g_.nodes[d.node->first_child + uint32_t(k)];
    while (n->kind == ANodeKind::Decision && forced_action(*n)) n = &g_.nodes[n->first_child];
    return n->kind == ANodeKind::Showdown && n->board_len == 5 ? n : nullptr;
  };

  // Each chance node owns one output row. Only use a group if every
  // card leads through unedited checks to the same terminal action on
  // that line, with the same sequence of boards on all lines.
  const auto& ci = g_.chances[rivers.front().node->aux];
  const ShowdownBoard* boards[NUM_CARDS]{};
  std::vector<SdJob> jobs, other_jobs;
  jobs.reserve(rivers.size());
  if (pair) other_jobs.reserve(rivers.size());
  for (const auto& d : rivers) {
    const auto& other = g_.chances[d.node->aux];
    if (!d.node->num_children || other.cards != ci.cards || other.iso != ci.iso) return false;
    const auto* first = terminal(d, 0);
    if (!first) return false;
    for (int k = 0; k < d.node->num_children; ++k) {
      const auto* sd = k == 0 ? first : terminal(d, k);
      if (!sd || sd->anode != first->anode) return false;
      if (jobs.empty()) boards[k] = &g_.showdowns[sd->aux];
      else if (boards[k] != &g_.showdowns[sd->aux]) return false;
    }
    const auto& pay = g_.term_pay(*first);
    jobs.push_back({d.ro, pay.w[p], pay.l[p], pay.t[p], d.sum, nullptr, nullptr, 0});
    if (pair) {
      const int o = 1 - p;
      float* out = d.sum + 2 * g_.num_hands(p);
      other_jobs.push_back({d.rp, pay.w[o], pay.l[o], pay.t[o], out, nullptr, nullptr, 0});
    }
  }
  checkdown_sums(g_, p, ci, boards, jobs);
  if (pair) checkdown_sums(g_, 1 - p, ci, boards, other_jobs);
  return true;
}

// Each line has its own reaches, payoffs and strategy rows. Only the
// showdown board is shared. Validate the group before updating any row.
template <bool Report>
bool Solver::betting_rivers(int p, std::span<const Deal> lines, bool pair) {
  if (lines.size() < 2 || (Report ? tl_ew.busy : tl_rw.busy)) return false;
  const int Hp = g_.num_hands(p), Ho = g_.num_hands(1 - p);
  const auto& ci = g_.chances[lines.front().node->aux];
  for (const auto& d : lines) {
    const auto& other = g_.chances[d.node->aux];
    if (other.board_mask != ci.board_mask || other.cards != ci.cards || other.iso != ci.iso) return false;
    for (int k = 0; k < d.node->num_children; ++k)
      if (g_.nodes[d.node->first_child + uint32_t(k)].kind != ANodeKind::Decision) return false;
  }

  const int width = Report ? 2 * (pair ? Hp + Ho : Hp) : Hp;
  for (const auto& d : lines) std::fill_n(d.sum, width, 0.f);
  // Each river has its own strategy rows and worker scratch. Add its
  // results to the turn on the calling thread, in original card order.
  auto board = [&](size_t k, float* values) {
    ArenaScope sc;
    const int card = ci.cards[k];
    if constexpr (Report) {
      auto evaluate = [&](int player, int offset, RiverPolicies policies) {
        const int H = g_.num_hands(player), O = g_.num_hands(1 - player);
        tl_ew.begin();
        for (size_t j = 0; j < lines.size(); ++j) {
          const auto& d = lines[j];
          const uint32_t child = d.node->first_child + uint32_t(k);
          const float* ro = deal_reach(sc.a, g_, 1 - player, card, player == p ? d.ro : d.rp);
          float* out = values + j * width + offset;
          if (all_zero(ro, O)) std::fill_n(out, 2 * H, 0.f);
          else river_evbr_down(child, player, ro, out, out + H, policies);
        }
        river_evbr_up(player);
      };
      evaluate(p, 0, {});
      if (pair) evaluate(1 - p, 2 * Hp, tl_ew.policies());
    } else {
      tl_rw.begin();
      for (size_t j = 0; j < lines.size(); ++j) {
        const auto& d = lines[j];
        const uint32_t child = d.node->first_child + uint32_t(k);
        const float* ro = deal_reach(sc.a, g_, 1 - p, card, d.ro);
        const float* rp = deal_reach(sc.a, g_, p, card, d.rp);
        float* out = values + j * Hp;
        if (all_zero(ro, Ho)) {
          std::fill_n(out, Hp, 0.f);
          strategy_only(child, p, rp);
        } else {
          river_down(child, p, rp, ro, out);
        }
      }
      river_up(p);
    }
  };
  auto collect = [&](size_t k, float* values) {
    const int card = ci.cards[k];
    for (size_t j = 0; j < lines.size(); ++j) {
      auto add = [&](int player, int offset) {
        float* out = values + j * width + offset;
        for (uint16_t h : g_.hands_with_card[player][card]) out[h] = 0.f;
        add_card(g_, player, ci, k, out, lines[j].sum + offset);
      };
      add(p, 0);
      if constexpr (Report) {
        add(p, Hp);
        if (pair) {
          add(1 - p, 2 * Hp);
          add(1 - p, 2 * Hp + Ho);
        }
      }
    }
  };
  // Keep working locally while the pool is busy. If another thread
  // runs out of work, share the remaining cards within 512 KiB of
  // result space per batch. A single card always fits the serial path.
  constexpr size_t max_values = 512 * 1024 / sizeof(float);
  constexpr size_t grain = 4;
  const size_t stride = lines.size() * width;
  const size_t size = ci.cards.size();
  // The batch needs at least two tasks. Small groups cost less to do locally.
  const bool share = parallel && lines.size() * (Hp + Ho) >= 2048 && stride <= max_values / (grain + 1) &&
                     pool().threads() > 1;
  size_t k = 0;
  while (k < size) {
    ArenaScope sc;
    size_t batch = 1;
    if (share && k % grain == 0 && size - k > grain && pool().idle_threads() > 0)
      batch = std::min(size - k, max_values / stride);
    float* values = sc.a.alloc(batch * stride);
    if (batch > 1) {
      pool().parallel_for(static_cast<int>((batch + grain - 1) / grain), [&](int i) {
        const size_t first = i * grain;
        const size_t end = std::min(first + grain, batch);
        for (size_t j = first; j < end; ++j) board(k + j, values + stride * j);
      });
    } else {
      board(k, values);
    }
    for (size_t i = 0; i < batch; ++i) collect(k + i, values + stride * i);
    k += batch;
  }
  const float inv = 1.f / float(ci.num_possible);
  for (const auto& d : lines)
    for (int h = 0; h < width; ++h) d.sum[h] *= inv;
  return true;
}

// Group short river subtrees across betting histories on the same turn.
// A worker finishes the turn too when both reaches are available. A report
// uses the same deals but carries two values and never changes a strategy.
std::vector<const float*> Solver::prepare_deals(int p, bool average, const float* own,
                                               std::vector<const float*>* other, const float* opponent) {
  if (other) other->clear();
  if (!batch_river_lines || river_batch || subtrees || g_.lazy || g_.cfg.preflop ||
      g_.cfg.collapse_checkdowns || g_.root_board_len() != 3 || g_.chances.empty()) return {};
  const int o = 1 - p, Hp = g_.num_hands(p), Ho = g_.num_hands(o);
  // Bound the shared reach and value arrays to 16 MiB. The river worker
  // holds one board's action rows until the entire batch is backed up.
  constexpr size_t budget = size_t(1) << 22, max_actions = 128, min_checks = 3;
  const size_t count = g_.chances.size();
  int width = average ? 2 * Hp : Hp;
  if (!Hp || !Ho || count * (width + Ho) > budget) return {};
  size_t checks = 0, bets = 0, turn_deals = 0, actions = 0;
  std::vector<uint8_t> forced(g_.anodes.size());
  for (const auto* a : g_.anodes) {
    if (a->kind == ANodeKind::Decision && a->board_len == 5) actions += a->children.size();
    if (a->kind != ANodeKind::Chance || a->children.empty()) continue;
    if (a->board_len == 4) ++turn_deals;
    if (a->board_len != 5) continue;
    if (forced_showdown(*a)) {
      forced[a->id] = 1;
      ++checks;
    } else {
      ++bets;
    }
  }
  auto fits = [&](int row) {
    return count * (row + Hp + Ho) + turn_deals * (NUM_CARDS - 3) * row <= budget;
  };
  const bool group = own && (!average || g_.incentives.empty()) && (bets >= 2 || checks >= min_checks) &&
                     actions <= max_actions && fits(width);
  if (!group && checks < min_checks) return {};
  if (!opponent) opponent = g_.init_reach[o].data();
  if (group && all_zero(opponent, Ho)) return {};

  // Both players use the same average policies. An action with zero
  // probability for one player may still be in that player's best response.
  const bool pair = group && average && other && fits(2 * (Hp + Ho));
  if (pair) width += 2 * Ho;
  float* sums = arena().alloc(count * width);
  ArenaScope scratch;
  float* reaches = scratch.a.alloc(count * Ho);
  float* ours = group ? scratch.a.alloc(count * Hp) : nullptr;

  // Walk one street. A line skipped by walk_t must never be updated here.
  // Leave zero opponent actions to strategy_only in that walk.
  auto deals = [&](auto&& self, uint32_t ni, const float* ro, const float* rp, std::vector<Deal>& dst) -> void {
    const auto& n = g_.nodes[ni];
    if (n.kind == ANodeKind::Chance) {
      if (n.board_len == 4 && !group && !forced[n.anode]) return;
      float* copy = reaches + size_t(n.aux) * Ho;
      std::copy_n(ro, Ho, copy);
      float* mine = group ? ours + size_t(n.aux) * Hp : nullptr;
      if (group) std::copy_n(rp, Hp, mine);
      dst.push_back({&n, copy, mine, sums + size_t(n.aux) * width});
      return;
    }
    if (n.kind != ANodeKind::Decision) return;
    ArenaScope sc;
    const bool us = n.player == p;
    const int H = us ? Hp : Ho;
    const bool prune = group && !average && us && can_prune(n);
    float* sigma = nullptr;
    if (prune || ((group || !us) && n.num_children > 1)) {
      sigma = sc.a.alloc(size_t(n.num_children) * H);
      if (average) average_strategy(ni, sigma);
      else current_strategy(ni, sigma);
    }
    for (uint32_t a = 0; a < n.num_children; ++a) {
      const uint32_t child = n.first_child + a;
      const auto kind = g_.nodes[child].kind;
      if (kind != ANodeKind::Decision && kind != ANodeKind::Chance) continue;
      const float* opp = ro;
      const float* mine = rp;
      if (sigma) {
        float* row = sigma + size_t(a) * H;
        if (prune && prunable_row(ni, p, row)) continue;
        const float* src = us ? rp : ro;
        for (int h = 0; h < H; ++h) row[h] = src[h] * row[h];
        if (us) mine = row;
        else {
          if (group && !pair && all_zero(row, Ho)) continue;
          opp = row;
        }
      }
      self(self, child, opp, mine, dst);
    }
  };
  std::vector<Deal> turns;
  deals(deals, 0, opponent, own, turns);
  if (turns.empty()) return {};
  const auto& cards = g_.chances[turns.front().node->aux].cards;
  for (const auto& d : turns)
    if (g_.chances[d.node->aux].cards != cards) return {};

  std::vector<const float*> ready(count);
  if (pair) other->assign(count, nullptr);

  // Turn cards have disjoint subtrees. Finish each on the same worker
  // that just filled its river values, then reduce the cards in order.
  float* results = group ? scratch.a.alloc(turns.size() * cards.size() * width) : nullptr;
  auto turn = [&](int t) {
    ArenaScope sc;
    const int card = cards[t];
    std::vector<Deal> roots, rivers;
    if (group) roots.reserve(turns.size());
    rivers.reserve(checks + (group ? bets : 0));
    for (size_t j = 0; j < turns.size(); ++j) {
      const auto& d = turns[j];
      const uint32_t child = d.node->first_child + uint32_t(t);
      const float* ro = d.ro;
      const float* rp = nullptr;
      if (group) {
        ro = deal_reach(sc.a, g_, o, card, d.ro);
        rp = deal_reach(sc.a, g_, p, card, d.rp);
        float* out = results + (j * cards.size() + t) * width;
        if (!pair && all_zero(ro, Ho)) {
          std::fill_n(out, width, 0.f);
          if (!average) strategy_only(child, p, rp, true);
          continue;
        }
        roots.push_back({d.node, ro, rp, out});
      }
      deals(deals, child, ro, rp, rivers);
    }
    // A checkdown group of its own needs three lines to pay. With one
    // or two, include the checks in the same river walk as the bets.
    auto is_checkdown = [&](const Deal& d) { return forced[d.node->anode]; };
    const auto split = checks >= min_checks ? std::partition(rivers.begin(), rivers.end(), is_checkdown)
                                            : rivers.begin();
    const std::span<const Deal> checkdowns(rivers.begin(), split);
    // Finish the checkdowns first. Other workers can help finish the
    // larger betting group if this is one of the last turns left.
    if (checkdowns.size() >= min_checks && checkdown_rivers(p, checkdowns, pair))
      for (const auto& d : checkdowns) {
        if (average) std::copy_n(d.sum, Hp, d.sum + Hp);
        if (pair) std::copy_n(d.sum + 2 * Hp, Ho, d.sum + 2 * Hp + Ho);
        ready[d.node->aux] = d.sum;
      }
    const std::span<const Deal> decisions(split, rivers.end());
    if (average ? betting_rivers<true>(p, decisions, pair) : betting_rivers<false>(p, decisions, false))
      for (const auto& d : decisions) ready[d.node->aux] = d.sum;
    if (!group) return;
    if (pair)
      for (const auto& d : rivers)
        if (ready[d.node->aux]) (*other)[d.node->aux] = d.sum + 2 * Hp;
    auto finish = [&](int player, int offset, const float* const* rows) {
      const int H = g_.num_hands(player), O = g_.num_hands(1 - player);
      RiverReports report;
      report.prepared = rows;
      for (const auto& d : roots) {
        const uint32_t child = d.node->first_child + uint32_t(t);
        float* out = d.sum + offset;
        const float* rp = player == p ? d.rp : d.ro;
        const float* ro = player == p ? d.ro : d.rp;
        if (average) {
          if (pair && all_zero(ro, O)) std::fill_n(out, 2 * H, 0.f);
          else walk_evbr(child, player, rp, ro, out, out + H, &report);
        } else walk_t<Walk::CFR>(child, player, rp, ro, out, rows);
        for (uint16_t h : g_.hands_with_card[player][card]) {
          out[h] = 0.f;
          if (average) out[H + h] = 0.f;
        }
      }
    };
    finish(p, 0, ready.data());
    if (pair) finish(o, 2 * Hp, other->data());
    for (const auto& d : rivers) {
      ready[d.node->aux] = nullptr;
      if (pair) (*other)[d.node->aux] = nullptr;
    }
  };
  const int K = static_cast<int>(cards.size());
  if (parallel && K > 1) pool().parallel_for(K, turn);
  else
    for (int k = 0; k < K; ++k) turn(k);
  if (group) {
    for (size_t j = 0; j < turns.size(); ++j) {
      const auto& d = turns[j];
      const float* src = results + j * cards.size() * width;
      average_cards(g_, p, g_.chances[d.node->aux], src, d.sum, average ? d.sum + Hp : nullptr, width);
      if (pair) {
        float* out = d.sum + 2 * Hp;
        average_cards(g_, o, g_.chances[d.node->aux], src + 2 * Hp, out, out + Ho, width);
        (*other)[d.node->aux] = out;
      }
      ready[d.node->aux] = d.sum;
    }
  }
  return ready;
}

void Solver::iterate(int t, int first) {
  g_.round_seed = static_cast<uint32_t>(t) * 0x27D4EB2Fu + 0x165667B1u;  // stochastic rounding (game.hpp)
  double td = static_cast<double>(t);
  double pa = std::pow(td, params.alpha);
  double pb = std::pow(td, params.beta_at(t));
  pos_mult_ = static_cast<float>(pa / (pa + 1.0));
  neg_mult_ = static_cast<float>(pb / (pb + 1.0));
  // A whole-tree GPU solve's bfloat16 regrets, emulated on the CPU (where it takes over). A hybrid's CPU keeps
  // float32 rows: only its GPU share holds 16-bit words (#589).
  auto round_regrets = [&] {
    if (!uses_bfloat_regrets(t) || subtrees) return;
    for (float& x : g_.regrets) {
      x = expand_regret(bfloat_regret_word(std::bit_cast<uint32_t>(x)));
    }
  };
  if (t == 9) round_regrets();
  const auto average = strategy_average_step(t);
  strat_mult_ = average.discount;
  accumulate_ = average.weight != 0.f && (avg_reset || t > avg_delay);
  if (average.reset) reset_strategy_sums();
  // Every prune_period-th iteration is measured in full (the RBP revisiting schedule), and
  // pruning activates only after two full periods (see Solver::pruning): pruning from t=1
  // destroys convergence (flop_3bet to 0.2% pot: 50 -> 230 iterations at period 32).
  prune_this_iter_ = pruning && prune_period > 1 && t > 2 * prune_period && t % prune_period != 0;  // #380
  if (subtrees && cpu_roots_for_ != subtrees->serial) {
    cpu_roots_.clear();
    cpu_root_index_.clear();
    for (uint32_t i = 0; i < g_.nodes.size(); ++i) {
      const GNode& n = g_.nodes[i];
      if (n.kind != ANodeKind::Chance || n.board_len != 3 || g_.chances[n.aux].flop_deal) continue;
      for (int c = 0; c < n.num_children; ++c) {
        const uint32_t child = n.first_child + static_cast<uint32_t>(c);
        if (g_.nodes[child].kind != ANodeKind::Decision || subtrees->root(child) >= 0) continue;
        cpu_root_index_[child] = static_cast<int>(cpu_roots_.size());
        cpu_roots_.push_back({child, g_.chances[n.aux].cards[c]});
      }
    }
    cpu_root_stride_ = static_cast<size_t>(std::max(g_.num_hands(0), g_.num_hands(1)));
    for (auto& r : cpu_root_reach_) r.assign(cpu_roots_.size() * cpu_root_stride_, 0.0f);
    cpu_root_values_.assign(cpu_roots_.size() * cpu_root_stride_, 0.0f);
    cpu_roots_for_ = subtrees->serial;
  }
  for (int k = 0; k < 2; ++k) {
    int p = k == 0 ? first : 1 - first;
    ArenaScope sc;
    float* out = sc.a.alloc(g_.num_hands(p));
    const float* own = g_.init_reach[p].data();
    if (average.weight != 0.f && average.weight != 1.f) {
      float* scaled = sc.a.alloc(g_.num_hands(p));
      for (int h = 0; h < g_.num_hands(p); ++h) scaled[h] = own[h] * average.weight;
      own = scaled;
    }
    if (subtrees) {
      // Unscaled reaches: the device weights its own strategy sums (IterationParams::sample_weight). The
      // CPU's turn roots take the traverser's reach scaled as walk_t's would be.
      device_reach(0, g_.init_reach[0].data(), g_.init_reach[1].data());
      using clock = std::chrono::steady_clock;
      const auto t0 = clock::now();
      subtrees->launch(*this, t, k, p);
      const bool alone = hybrid_measure && !subtrees->times_passes();
      if (alone) {  // the device's pass alone, then the CPU's: how to share the turns out
        subtrees->finish();
        hybrid_device_seconds += std::chrono::duration<double>(clock::now() - t0).count();
      }
      const auto t1 = clock::now();
      if (own != g_.init_reach[p].data())
        for (size_t i = 0; i < cpu_roots_.size(); ++i)
          for (int h = 0; h < g_.num_hands(p); ++h) cpu_root_reach_[p][i * cpu_root_stride_ + h] *= average.weight;
      hybrid_turns(p);
      if (hybrid_measure) hybrid_cpu_seconds += std::chrono::duration<double>(clock::now() - t1).count();
      subtrees->finish();
      if (subtrees->times_passes()) {
        const double seconds = subtrees->pass_seconds();  // taken every pass: only the measured ones count
        if (hybrid_measure) hybrid_device_seconds += seconds;
      }
    }
    const auto prepared = prepare_deals(p, false, own);
    walk_t<Walk::CFR>(0, p, own, g_.init_reach[1 - p].data(), out, prepared.empty() ? nullptr : prepared.data());
    round_regrets();
    // every 4th iteration (before the other player's walk reads p's strategies): rounding asymmetry grows
    // about 3x per iteration where hands are near-indifferent, so it stays near 1e-5 between resets, at a
    // quarter of the cost (3.5% per iteration on threebet_mono's monotone flop when done every iteration)
    if (t % 4 == 0) symmetrize_root_street(p);
  }
  if (uses_fp16_sums(t) && (t == 9 || accumulate_) && !subtrees)
    for (float& x : g_.strat) x = fp16_sum_value(fp16_sum_word(x));
}

// #300. On a board with suit symmetries (both ranges symmetric too: GameTree::perm_all), suit-swapped
// hands are the same hand and must keep the same strategy. Float sums run in a hand-dependent order
// (chance children, opponent rows), so they drift apart by rounding; where hands are near-indifferent
// CFR blows that up into different strategies, the opponent's reach stops being symmetric, and the
// isomorphism shortcut at the next deal (which assumes it is) gives wrong values: EV OOP + EV IP then
// drifts off the pot (a flop all-in spot: 60.311 on a 60 pot; set_isomorphism 0 0 gives 60.000).
// Averaging each orbit's rows at the root street keeps it exact; those are the few nodes above the
// first deal, so it costs next to nothing.
void Solver::symmetrize_root_street(int p, float* regrets, float* strategy) {
  const auto& G = g_.perm_all;
  if (G.size() <= 1 || g_.cfg.preflop || g_.nodes.empty()) return;
  if (!sym_ready_) {
    sym_ready_ = true;
    const int bl = g_.nodes[0].board_len;
    for (int q = 0; q < 2; ++q) {
      for (uint32_t ni = 0; ni < g_.nodes.size(); ++ni) {
        const GNode& n = g_.nodes[ni];
        if (n.kind == ANodeKind::Decision && n.player == q && n.board_len == bl) sym_nodes_[q].push_back(ni);
      }
      const int H = g_.num_hands(q);
      std::vector<char> seen(H, 0);
      for (int h = 0; h < H; ++h) {
        if (seen[h]) continue;
        const size_t start = sym_orbits_[q].size();
        for (uint8_t pm : G) {
          const int x = g_.perm_hand[q][pm][h];
          if (!seen[x]) { seen[x] = 1; sym_orbits_[q].push_back(static_cast<uint16_t>(x)); }
        }
        if (sym_orbits_[q].size() - start < 2) sym_orbits_[q].resize(start);  // a hand that is its own image
        else sym_orbit_end_[q].push_back(static_cast<uint32_t>(sym_orbits_[q].size()));
      }
    }
  }
  if (sym_orbit_end_[p].empty() || sym_nodes_[p].empty()) return;
  const int H = g_.num_hands(p);
  const uint16_t* orb = sym_orbits_[p].data();
  const auto& ends = sym_orbit_end_[p];
  auto task = [&](int k) {
    const GNode& n = g_.nodes[sym_nodes_[p][static_cast<size_t>(k)]];
    if (GameTree::shares_row(n) || (n.flags & (GF_LOCKED | GF_COMBO_LOCKED))) return;
    const int A = n.num_children;
    ArenaScope sc;
    float* R = regrets ? regrets + n.storage : g_.regrets_rw(n, g_.compressed ? sc.a.alloc(static_cast<size_t>(A) * H) : nullptr);
    float* S = strategy ? strategy + n.storage : g_.strat_rw(n, g_.compressed ? sc.a.alloc(static_cast<size_t>(A) * H) : nullptr);
    float* C = !strategy && sum_carry() ? sum_carry_.data() + n.storage : nullptr;
    for (int a = 0; a < A; ++a) {
      float* r = R + static_cast<size_t>(a) * H;
      float* s = S + static_cast<size_t>(a) * H;
      float* c = C ? C + static_cast<size_t>(a) * H : nullptr;
      uint32_t b = 0;
      for (uint32_t e : ends) {
        double sr = 0, ss = 0;
        for (uint32_t i = b; i < e; ++i) { sr += r[orb[i]]; ss += s[orb[i]]; }
        const double inv = 1.0 / static_cast<double>(e - b);
        const float mr = static_cast<float>(sr * inv), ms = static_cast<float>(ss * inv);
        for (uint32_t i = b; i < e; ++i) { r[orb[i]] = mr; s[orb[i]] = ms; }
        if (C) {  // the remainders' mean, and what the mean of the sums lost (#517)
          double sc2 = 0;
          for (uint32_t i = b; i < e; ++i) sc2 += c[orb[i]];
          const float mc = static_cast<float>(ss * inv - ms + sc2 * inv);
          for (uint32_t i = b; i < e; ++i) c[orb[i]] = mc;
        }
        b = e;
      }
    }
    if (g_.compressed) {
      g_.regrets_commit(n, R);
      g_.strat_commit(n, S);
      // The sums round stochastically, each slot drawing its own uniform (strat_commit), so an orbit's equal values
      // could land on different words: every member takes the first one's word, as unbiased and exactly symmetric
      // (#721: Apple's CPU and GPU together solve 16-bit trees). The regrets round to nearest: equal values, equal words.
      if (!g_.keep_of(n)) {
        uint16_t* q = g_.strat_q.data() + g_.qo(n);
        for (int a = 0; a < A; ++a) {
          uint16_t* qa = q + static_cast<size_t>(a) * H;
          uint32_t b = 0;
          for (uint32_t e : ends) {
            for (uint32_t i = b + 1; i < e; ++i) qa[orb[i]] = qa[orb[b]];
            b = e;
          }
        }
      }
    }
  };
  const int K = static_cast<int>(sym_nodes_[p].size());
  if (parallel && K > 1) {
    std::function<void(int)> fn = task;
    pool().parallel_for(K, fn);
  } else {
    for (int k = 0; k < K; ++k) task(k);
  }
}

void Solver::reset_strategy_sums() {
  // Locked nodes keep their locked strategy in the strat array; combo-locked nodes keep it for the
  // locked combos. Everything else restarts from zero, exactly as if accumulation had been skipped.
  std::fill(sum_carry_.begin(), sum_carry_.end(), 0.0f);
  const int N = static_cast<int>(g_.nodes.size());
  auto task = [&](int chunk) {
    const int nchunks = std::min(N, 4 * pool().threads());
    const int lo = static_cast<int>(static_cast<int64_t>(N) * chunk / nchunks);
    const int hi = static_cast<int>(static_cast<int64_t>(N) * (chunk + 1) / nchunks);
    for (int ni = lo; ni < hi; ++ni) {
      const GNode& n = g_.nodes[ni];
      if (n.kind != ANodeKind::Decision || GameTree::shares_row(n) || (n.flags & GF_LOCKED)) continue;
      if (subtrees && subtrees->holds_rows(static_cast<uint32_t>(ni))) continue;  // the device restarts its own
      const int A = n.num_children, H = g_.num_hands(n.player);
      ArenaScope sc;
      float* S = g_.strat_rw(n, g_.compressed ? sc.a.alloc(static_cast<size_t>(A) * H) : nullptr);
      const uint8_t* lockmask = nullptr;
      if (n.flags & GF_COMBO_LOCKED) {
        auto it = g_.combo_lock.find(static_cast<uint32_t>(ni));
        if (it != g_.combo_lock.end()) lockmask = it->second.data();
      }
      if (!lockmask) {
        std::memset(S, 0, sizeof(float) * static_cast<size_t>(A) * H);
      } else {
        for (int a = 0; a < A; ++a)
          for (int h = 0; h < H; ++h)
            if (!lockmask[h]) S[static_cast<size_t>(a) * H + h] = 0.0f;
      }
      g_.strat_commit(n, S);
    }
  };
  const int nchunks = std::min(N, 4 * pool().threads());
  if (parallel && nchunks > 1) {
    std::function<void(int)> fn = task;
    pool().parallel_for(nchunks, fn);
  } else {
    for (int c = 0; c < nchunks; ++c) task(c);
  }
}

void Solver::iterate_subtree(uint32_t ni, int t, const float* r0, const float* r1) {
  cancel_flop_opening();
  g_.round_seed = (static_cast<uint32_t>(t) * 0x27D4EB2Fu + 0x165667B1u) ^ 0x5BD1E995u ^ ni;
  double td = static_cast<double>(t);
  double pa = std::pow(td, params.alpha);
  double pb = std::pow(td, params.beta_at(t));
  pos_mult_ = static_cast<float>(pa / (pa + 1.0));
  neg_mult_ = static_cast<float>(pb / (pb + 1.0));
  strat_mult_ = static_cast<float>(std::pow(td / (td + 1.0), params.gamma));
  // Partial re-solves (solve_partial, the on-demand street re-solves of truncated saves) are short
  // and often stop before the delay, so with avg_reset they accumulate from t = 1 and ignore the
  // delay: a global reset would wipe the rest of the tree, and skipping would leave the subtree's
  // average empty (#135 review). That is exactly their behaviour before the default became 32.
  accumulate_ = avg_reset ? true : t > avg_delay;
  prune_this_iter_ = pruning && prune_period > 1 && t > 2 * prune_period && t % prune_period != 0;  // #380
  const float* r[2] = {r0, r1};
  for (int k = 0; k < 2; ++k) {
    int p = k == 0 ? first_player : 1 - first_player;
    ArenaScope sc;
    float* out = sc.a.alloc(g_.num_hands(p));
    walk_t<Walk::CFR>(ni, p, r[p], r[1 - p], out);
  }
}

// Evaluate + BestResponse fused (#53 follow-up). Both walks give the opponent the same reach
// everywhere (its average strategy), so every terminal value - the expensive part - is the same in
// both; they only differ at p's own decisions (mix by the average strategy vs maximize). Carrying
// both vectors up one traversal halves the cost of an exploitability check. The arithmetic per
// vector is exactly that of walk_t<Evaluate> / walk_t<BestResponse>, in the same order.
// ---- two-phase river walk for the exploitability check ----------------------------------------
// walk_evbr's river subtrees the way river_cfr does CFR's: average strategies and opponent reaches
// top-down, every showdown of the subtree in one batched kernel call (a terminal's value is the same
// for the on-policy and the best-response halves), then on-policy values and best responses bottom-up.
// Same operations in the same order as walk_evbr, so bit-identical; test_solver checks it.
void Solver::river_evbr_down(uint32_t ni, int p, const float* ro, float* ev, float* br, RiverPolicies policies) {
  EvbrWork& w = tl_ew;
  Arena& ar = arena();
  const GNode& n = g_.nodes[ni];
  const int o = 1 - p;
  const int Hp = g_.num_hands(p), Ho = g_.num_hands(o);
  const int A = n.num_children;
  const int actor = n.player;
  if (forced_action(n) && !g_.lazy && g_.nodes[n.first_child].kind == ANodeKind::Decision) {
    river_evbr_down(n.first_child, p, ro, ev, br, policies);
    return;
  }
  const int Ha = g_.num_hands(actor);
  const auto cached = std::lower_bound(policies.begin(), policies.end(), ni,
                                       [](const auto& entry, uint32_t id) { return entry.first < id; });
  float* sigma = cached != policies.end() && cached->first == ni ? cached->second : nullptr;
  if (!sigma) {
    sigma = ar.alloc(static_cast<size_t>(A) * Ha);
    average_strategy(ni, sigma);
  }
  float* cev = ar.alloc(static_cast<size_t>(A) * Hp);
  float* cbr = br ? ar.alloc(static_cast<size_t>(A) * Hp) : nullptr;
  uint8_t* kind = reinterpret_cast<uint8_t*>(ar.alloc(static_cast<size_t>((A + 3) / 4)));
  w.nodes.push_back({ni, actor == p, sigma, cev, cbr, kind, ev, br});
  // dst and compat go to showdown_batch unzeroed: it zeroes what its kernel needs (zero_rows).
  auto showdown_job = [&](const GNode& sd, const float* reach, float* dst, float* compat, const float* xf, float pay) {
    const GameTree::TermPay& tp = g_.term_pay(sd);
    w.sb = &g_.showdowns[sd.aux];
    w.jobs.push_back({reach, tp.w[p], tp.l[p], tp.t[p], dst, compat, xf, pay});
  };
  int pf = -1, ps = -1;
  if (A >= 2) {
    for (int a = 0; a < A; ++a) {
      const ANodeKind k = g_.nodes[n.first_child + static_cast<uint32_t>(a)].kind;
      if (k == ANodeKind::Fold) pf = a;
      else if (k == ANodeKind::Showdown) ps = a;
    }
    if (pf < 0 || ps < 0) pf = ps = -1;
  }
  if (actor == p) {
    if (ps >= 0) {  // call_and_fold
      float* cs = cev + static_cast<size_t>(ps) * Hp;
      float* cf = cev + static_cast<size_t>(pf) * Hp;
      showdown_job(g_.nodes[n.first_child + static_cast<uint32_t>(ps)], ro, cs, cf, nullptr, 0.0f);
      w.scale.push_back({cf, g_.term_pay(g_.nodes[n.first_child + static_cast<uint32_t>(pf)]).w[p]});
      kind[ps] = kind[pf] = 1;
    }
    for (int a = 0; a < A; ++a) {
      if (a == pf || a == ps) continue;
      const uint32_t ci = n.first_child + static_cast<uint32_t>(a);
      float* ea = cev + static_cast<size_t>(a) * Hp;
      const GNode& child = g_.nodes[ci];
      if (child.kind == ANodeKind::Fold) {
        fold_value(child, p, ro, ea);
        kind[a] = 1;
      } else if (child.kind == ANodeKind::Showdown) {
        showdown_job(child, ro, ea, nullptr, nullptr, 0.0f);
        kind[a] = 1;
      } else {
        river_evbr_down(ci, p, ro, ea, cbr ? cbr + static_cast<size_t>(a) * Hp : nullptr, policies);
        kind[a] = 2;
      }
    }
    return;
  }
  float* ro2s = ar.alloc(static_cast<size_t>(A) * Ho);
  for (int a = 0; a < A; ++a) {
    kind[a] = 0;
    if (a == pf) continue;  // added by the call's kernel below (call_with_opp_fold)
    const float* sa = sigma + static_cast<size_t>(a) * Ho;
    const uint32_t ci = n.first_child + static_cast<uint32_t>(a);
    float* ea = cev + static_cast<size_t>(a) * Hp;
    const GNode& child = g_.nodes[ci];
    if (a == ps) {
      float* ro2 = ro2s + static_cast<size_t>(a) * Ho;
      for (int k = 0; k < Ho; ++k) ro2[k] = ro[k] * sa[k];
      float* xf = ro2s + static_cast<size_t>(pf) * Ho;
      const float* sf = sigma + static_cast<size_t>(pf) * Ho;
      for (int k = 0; k < Ho; ++k) xf[k] = ro[k] * sf[k];
      showdown_job(child, ro2, ea, nullptr, xf,
                   g_.term_pay(g_.nodes[n.first_child + static_cast<uint32_t>(pf)]).w[p]);
      kind[a] = 1;
      continue;
    }
    if (child.kind == ANodeKind::Fold) {
      const float pay = g_.term_pay(child).w[p];
      const uint8_t* oc1 = g_.hcard[o][0].data();
      const uint8_t* oc2 = g_.hcard[o][1].data();
      float cs[NUM_CARDS] = {0};
      float total = 0;
      for (int k = 0; k < Ho; ++k) {
        const float v = ro[k] * sa[k];
        total += v;
        cs[oc1[k]] += v;
        cs[oc2[k]] += v;
      }
      if (total == 0.0f) continue;
      const uint8_t* pc1 = g_.hcard[p][0].data();
      const uint8_t* pc2 = g_.hcard[p][1].data();
      const int32_t* same = g_.same_hand[p].data();
      for (int h = 0; h < Hp; ++h) {
        float m = total - cs[pc1[h]] - cs[pc2[h]];
        if (same[h] >= 0) m += ro[same[h]] * sa[same[h]];
        ea[h] = pay * m;
      }
      kind[a] = 1;
      continue;
    }
    float* ro2 = ro2s + static_cast<size_t>(a) * Ho;
    bool any = false;
    for (int k = 0; k < Ho; ++k) {
      float v = ro[k] * sa[k];
      ro2[k] = v;
      any |= v != 0.0f;
    }
    if (!any) continue;
    if (child.kind == ANodeKind::Showdown) {
      showdown_job(child, ro2, ea, nullptr, nullptr, 0.0f);
      kind[a] = 1;
    } else {
      river_evbr_down(ci, p, ro2, ea, cbr ? cbr + static_cast<size_t>(a) * Hp : nullptr, policies);
      kind[a] = 2;
    }
  }
}

void Solver::river_evbr(uint32_t root, int p, const float* ro, float* ev, float* br, RiverPolicies policies) {
  tl_ew.begin();
  river_evbr_down(root, p, ro, ev, br, policies);
  river_evbr_up(p);
}

void Solver::river_evbr_up(int p) {
  EvbrWork& w = tl_ew;
  if (!w.jobs.empty()) showdown_batch(*w.sb, p, static_cast<int>(w.jobs.size()), w.jobs.data(), g_.num_hands(1 - p));
  const int Hp = g_.num_hands(p);
  for (auto& [row, pay] : w.scale)
    for (int h = 0; h < Hp; ++h) row[h] *= pay;
  for (size_t i = w.nodes.size(); i-- > 0;) {
    const ENode& r = w.nodes[i];
    const GNode& n = g_.nodes[r.ni];
    const int A = n.num_children;
    auto response = [&](int a) {
      return (r.kind[a] == 1 ? r.cev : r.cbr) + static_cast<size_t>(a) * Hp;
    };
    if (r.own) {
      // the first row as 0 + x, not added to a zeroed row: the same floats (as in river_cfr)
      for (int a = 0; a < A; ++a) {
        const float* sa = r.sigma + static_cast<size_t>(a) * Hp;
        const float* c = r.cev + static_cast<size_t>(a) * Hp;
        if (a == 0) {
          for (int h = 0; h < Hp; ++h) r.ev[h] = 0.0f + sa[h] * c[h];
        } else {
          for (int h = 0; h < Hp; ++h) r.ev[h] += sa[h] * c[h];
        }
      }
      if (!r.br) continue;
      std::memcpy(r.br, response(0), sizeof(float) * Hp);
      for (int a = 1; a < A; ++a) {
        const float* c = response(a);
        for (int h = 0; h < Hp; ++h) r.br[h] = std::max(r.br[h], c[h]);
      }
      if (n.flags & (GF_LOCKED | GF_COMBO_LOCKED)) {
        const uint8_t* lockmask = nullptr;
        if (!(n.flags & GF_LOCKED)) {
          auto it = g_.combo_lock.find(r.ni);
          if (it != g_.combo_lock.end()) lockmask = it->second.data();
        }
        for (int h = 0; h < Hp; ++h) {
          if (lockmask && !lockmask[h]) continue;
          float v = 0.0f;
          for (int a = 0; a < A; ++a) v += r.sigma[static_cast<size_t>(a) * Hp + h] * response(a)[h];
          r.br[h] = v;
        }
      }
    } else {
      bool first = true;
      for (int a = 0; a < A; ++a) {
        if (!r.kind[a]) continue;
        const float* e = r.cev + static_cast<size_t>(a) * Hp;
        const float* b = r.br ? response(a) : nullptr;
        if (first) {
          for (int h = 0; h < Hp; ++h) r.ev[h] = 0.0f + e[h];
          if (b)
            for (int h = 0; h < Hp; ++h) r.br[h] = 0.0f + b[h];
          first = false;
        } else {
          for (int h = 0; h < Hp; ++h) r.ev[h] += e[h];
          if (b)
            for (int h = 0; h < Hp; ++h) r.br[h] += b[h];
        }
      }
      if (first) {
        std::memset(r.ev, 0, sizeof(float) * Hp);
        if (r.br) std::memset(r.br, 0, sizeof(float) * Hp);
      }
    }
  }
  w.busy = false;
}

void Solver::walk_evbr(uint32_t ni, int p, const float* rp, const float* ro, float* ev, float* br,
                       RiverReports* reports) {
  const GNode& n = g_.nodes[ni];
  const int o = 1 - p;
  const int Hp = g_.num_hands(p), Ho = g_.num_hands(o);
  switch (n.kind) {
    case ANodeKind::Fold:
      fold_value(n, p, ro, ev);
      std::memcpy(br, ev, sizeof(float) * Hp);
      return;
    case ANodeKind::Showdown:
      showdown_value(n, p, ro, ev);
      std::memcpy(br, ev, sizeof(float) * Hp);
      return;
    case ANodeKind::Chance: {
      const ChanceInfo& ci = g_.chances[n.aux];
      if (ci.flop_deal) {
        // A report can share each flop's reaches, terminal values and
        // compatible masses. A stored best response still uses walk_t.
        flop_deal(n, ci, Walk::Evaluate, p, rp, ro, ev, br);
        return;
      }
      if (reports && reports->prepared && reports->prepared[n.aux]) {
        const float* row = reports->prepared[n.aux];
        std::copy_n(row, Hp, ev);
        std::copy_n(row + Hp, Hp, br);
        return;
      }
      const bool river_deal = reports && !reports->ready.empty() && n.board_len == 4;
      float* ip_values = river_deal ? reports->values.data() + size_t(n.aux) * 2 * g_.num_hands(1) : nullptr;
      if (river_deal && p == 1 && reports->ready[n.aux]) {
        std::copy_n(ip_values, Hp, ev);
        std::copy_n(ip_values + Hp, Hp, br);
        return;
      }
      const bool evaluate_ip = river_deal && p == 0;
      const int K = n.num_children;
      ArenaScope sc;
      float* res = sc.a.alloc(static_cast<size_t>(K) * 2 * Hp);
      float* ip_children = evaluate_ip ? sc.a.alloc(size_t(K) * 2 * Ho) : nullptr;
      auto task = [&](int k) {
        ArenaScope tsc;
        int card = ci.cards[k];
        float* rk = res + static_cast<size_t>(k) * 2 * Hp;
        if (hybrid_check_ && n.board_len == 3) {  // a hybrid report's turn roots: measured already (#582)
          const uint32_t child = n.first_child + static_cast<uint32_t>(k);
          const float *ev = nullptr, *br = nullptr;
          if (const int j = subtrees->root(child); j >= 0) {
            ev = subtrees->check_values(p, false, j);
            br = subtrees->check_values(p, true, j);
          } else if (auto it = cpu_root_index_.find(child); it != cpu_root_index_.end()) {
            ev = cpu_ev_[p].data() + static_cast<size_t>(it->second) * cpu_root_stride_;
            br = cpu_br_[p].data() + static_cast<size_t>(it->second) * cpu_root_stride_;
          }
          if (ev) {
            std::memcpy(rk, ev, sizeof(float) * Hp);
            std::memcpy(rk + Hp, br, sizeof(float) * Hp);
            for (uint16_t h : g_.hands_with_card[p][card]) rk[h] = rk[Hp + h] = 0.0f;
            return;
          }
        }
        float* ro2 = tsc.a.alloc(Ho);
        std::memcpy(ro2, ro, sizeof(float) * Ho);
        for (uint16_t h : g_.hands_with_card[o][card]) ro2[h] = 0.0f;
        float* rp2 = tsc.a.alloc(Hp);
        std::memcpy(rp2, rp, sizeof(float) * Hp);
        for (uint16_t h : g_.hands_with_card[p][card]) rp2[h] = 0.0f;
        const auto child = n.first_child + static_cast<uint32_t>(k);
        const bool batched = river_batch && g_.incentives.empty() && n.board_len == 4 && !tl_ew.busy &&
                             g_.nodes[child].kind == ANodeKind::Decision;
        const bool live = !all_zero(ro2, Ho);
        if (!live) std::fill_n(rk, 2 * Hp, 0.0f);
        else if (batched) river_evbr(child, p, ro2, rk, rk + Hp);
        else walk_evbr(child, p, rp2, ro2, rk, rk + Hp, reports);
        for (uint16_t h : g_.hands_with_card[p][card]) rk[h] = rk[Hp + h] = 0.0f;
        if (evaluate_ip) {
          auto* dest = ip_children + size_t(k) * 2 * Ho;
          if (all_zero(rp2, Hp)) std::fill_n(dest, 2 * Ho, 0.0f);
          else if (batched) {
            river_evbr(child, o, rp2, dest, dest + Ho, tl_ew.policies(live));
          } else walk_evbr(child, o, ro2, rp2, dest, dest + Ho);
          for (uint16_t h : g_.hands_with_card[o][card]) dest[h] = dest[Ho + h] = 0.0f;
        }
      };
      if (parallel && K > 1) {
        std::function<void(int)> fn = task;
        pool().parallel_for(K, fn);
      } else {
        for (int k = 0; k < K; ++k) task(k);
      }
      average_cards(g_, p, ci, res, ev, br);
      if (evaluate_ip) {
        average_cards(g_, o, ci, ip_children, ip_values, ip_values + Ho);
        reports->ready[n.aux] = 1;
      }
      return;
    }
    case ANodeKind::Decision: break;
  }

  if (forced_action(n) && !g_.lazy && (n.player == p || !all_zero(ro, Ho))) {
    walk_evbr(n.first_child, p, rp, ro, ev, br, reports);
    return;
  }
  const int A = n.num_children;
  const int actor = n.player;
  const int Ha = g_.num_hands(actor);
  ArenaScope sc;
  float* sigma = sc.a.alloc(static_cast<size_t>(A) * Ha);
  average_strategy(ni, sigma);

  if (actor == p) {
    float* cev = sc.a.alloc(static_cast<size_t>(A) * Hp);
    float* cbr = sc.a.alloc(static_cast<size_t>(A) * Hp);
    float* rpa = sc.a.alloc(static_cast<size_t>(A) * Hp);
    int paired_f = -1, paired_s = -1;  // river fold + call from one kernel call, as in walk_t
    if (n.board_len == 5 && A >= 2) {
      for (int a = 0; a < A; ++a) {
        const ANodeKind k = g_.nodes[n.first_child + static_cast<uint32_t>(a)].kind;
        if (k == ANodeKind::Fold) paired_f = a;
        else if (k == ANodeKind::Showdown) paired_s = a;
      }
      if (paired_f >= 0 && paired_s >= 0 &&
          call_and_fold(g_.nodes[n.first_child + static_cast<uint32_t>(paired_s)],
                        g_.nodes[n.first_child + static_cast<uint32_t>(paired_f)], p, ro,
                        cev + static_cast<size_t>(paired_s) * Hp, cev + static_cast<size_t>(paired_f) * Hp)) {
        std::memcpy(cbr + static_cast<size_t>(paired_s) * Hp, cev + static_cast<size_t>(paired_s) * Hp, sizeof(float) * Hp);
        std::memcpy(cbr + static_cast<size_t>(paired_f) * Hp, cev + static_cast<size_t>(paired_f) * Hp, sizeof(float) * Hp);
      } else {
        paired_f = paired_s = -1;
      }
    }
    auto act = [&](int a) {
      if (a == paired_f || a == paired_s) return;  // filled by call_and_fold
      const uint32_t ci = n.first_child + static_cast<uint32_t>(a);
      float* ea = cev + static_cast<size_t>(a) * Hp;
      float* ba = cbr + static_cast<size_t>(a) * Hp;
      const GNode& child = g_.nodes[ci];
      if (child.kind == ANodeKind::Fold) {
        fold_value(child, p, ro, ea);
        std::memcpy(ba, ea, sizeof(float) * Hp);
        return;
      }
      const float* sa = sigma + static_cast<size_t>(a) * Hp;
      float* rp2 = rpa + static_cast<size_t>(a) * Hp;
      for (int h = 0; h < Hp; ++h) rp2[h] = rp[h] * sa[h];
      walk_evbr(ci, p, rp2, ro, ea, ba, reports);
    };
    run_actions(n, A, act, reports && reports->prepared);
    if (n.flags & GF_INCENTIVES) {
      add_incentives(ni, p, ro, cev);
      add_incentives(ni, p, ro, cbr);
    }
    // on-policy value (walk_t<Evaluate>)
    std::memset(ev, 0, sizeof(float) * Hp);
    for (int a = 0; a < A; ++a) {
      const float* sa = sigma + static_cast<size_t>(a) * Hp;
      const float* c = cev + static_cast<size_t>(a) * Hp;
      for (int h = 0; h < Hp; ++h) ev[h] += sa[h] * c[h];
    }
    // best response (walk_t<BestResponse>); no deviation where the strategy is locked
    std::memcpy(br, cbr, sizeof(float) * Hp);
    for (int a = 1; a < A; ++a) {
      const float* c = cbr + static_cast<size_t>(a) * Hp;
      for (int h = 0; h < Hp; ++h) br[h] = std::max(br[h], c[h]);
    }
    if (n.flags & (GF_LOCKED | GF_COMBO_LOCKED)) {
      const uint8_t* lockmask = nullptr;
      if (!(n.flags & GF_LOCKED)) {
        auto it = g_.combo_lock.find(ni);
        if (it != g_.combo_lock.end()) lockmask = it->second.data();
      }
      for (int h = 0; h < Hp; ++h) {
        if (lockmask && !lockmask[h]) continue;
        float v = 0.0f;
        for (int a = 0; a < A; ++a) v += sigma[static_cast<size_t>(a) * Hp + h] * cbr[static_cast<size_t>(a) * Hp + h];
        br[h] = v;
      }
    }
    return;
  }

  // Opponent node: identical contributions for ev and br except below p's later decisions.
  float* ro2s = sc.a.alloc(static_cast<size_t>(A) * Ho);
  float* cev = sc.a.alloc(static_cast<size_t>(A) * Hp);
  float* cbr = sc.a.alloc(static_cast<size_t>(A) * Hp);
  uint8_t* used = reinterpret_cast<uint8_t*>(sc.a.alloc(static_cast<size_t>((A + 3) / 4)));
  // River fold + call of the opponent: one kernel call for both (call_with_opp_fold).
  int opp_f = -1, opp_s = -1;
  if (n.board_len == 5 && A >= 2) {
    for (int a = 0; a < A; ++a) {
      const ANodeKind k = g_.nodes[n.first_child + static_cast<uint32_t>(a)].kind;
      if (k == ANodeKind::Fold) opp_f = a;
      else if (k == ANodeKind::Showdown) opp_s = a;
    }
    if (opp_f < 0 || opp_s < 0) opp_f = opp_s = -1;
  }
  auto act = [&](int a) {
    used[a] = 0;
    if (a == opp_f) return;  // added by the call's kernel below
    const float* sa = sigma + static_cast<size_t>(a) * Ho;
    const uint32_t ci = n.first_child + static_cast<uint32_t>(a);
    float* ea = cev + static_cast<size_t>(a) * Hp;
    float* ba = cbr + static_cast<size_t>(a) * Hp;
    if (a == opp_s) {
      float* ro2 = ro2s + static_cast<size_t>(a) * Ho;
      for (int k = 0; k < Ho; ++k) ro2[k] = ro[k] * sa[k];
      if (call_with_opp_fold(g_.nodes[ci], g_.nodes[n.first_child + static_cast<uint32_t>(opp_f)], p, ro2, ro,
                             sigma + static_cast<size_t>(opp_f) * Ho, ro2s + static_cast<size_t>(opp_f) * Ho, ea)) {
        std::memcpy(ba, ea, sizeof(float) * Hp);
        used[a] = 1;
      }
      return;
    }
    if (g_.nodes[ci].kind == ANodeKind::Fold) {
      const float pay = g_.term_pay(g_.nodes[ci]).w[p];
      const uint8_t* oc1 = g_.hcard[o][0].data();
      const uint8_t* oc2 = g_.hcard[o][1].data();
      float cs[NUM_CARDS] = {0};
      float total = 0;
      for (int k = 0; k < Ho; ++k) {
        const float v = ro[k] * sa[k];
        total += v;
        cs[oc1[k]] += v;
        cs[oc2[k]] += v;
      }
      if (total == 0.0f) return;
      const uint8_t* pc1 = g_.hcard[p][0].data();
      const uint8_t* pc2 = g_.hcard[p][1].data();
      const int32_t* same = g_.same_hand[p].data();
      for (int h = 0; h < Hp; ++h) {
        float m = total - cs[pc1[h]] - cs[pc2[h]];
        if (same[h] >= 0) m += ro[same[h]] * sa[same[h]];
        ea[h] = pay * m;
      }
      std::memcpy(ba, ea, sizeof(float) * Hp);
      used[a] = 1;
      return;
    }
    float* ro2 = ro2s + static_cast<size_t>(a) * Ho;
    bool any = false;
    for (int k = 0; k < Ho; ++k) {
      float v = ro[k] * sa[k];
      ro2[k] = v;
      any |= v != 0.0f;
    }
    if (!any) return;
    walk_evbr(ci, p, rp, ro2, ea, ba, reports);
    used[a] = 1;
  };
  run_actions(n, A, act, reports && reports->prepared);
  std::memset(ev, 0, sizeof(float) * Hp);
  std::memset(br, 0, sizeof(float) * Hp);
  for (int a = 0; a < A; ++a) {
    if (!used[a]) continue;
    const float* e = cev + static_cast<size_t>(a) * Hp;
    const float* b = cbr + static_cast<size_t>(a) * Hp;
    for (int h = 0; h < Hp; ++h) ev[h] += e[h];
    for (int h = 0; h < Hp; ++h) br[h] += b[h];
  }
}


RootStats Solver::root_stats_from_packed(const uint16_t* committed_regrets, const uint16_t* committed_sums) const {
  Solver reader = *this;
  reader.report_bfloat16_regrets_ = committed_regrets;
  reader.report_fp16_sums_ = committed_sums;
  return reader.root_stats();
}

RootStats Solver::root_stats() {
  RootStats st;
  double M = root_matchups();
  if (M <= 0) return st;
  // A hybrid solve's report (#582): the device measures its turn subtrees from its own rows while the CPU
  // measures the others; the flop walk below then takes both.
  if (subtrees && hybrid_reports && !write_best_response && cpu_roots_for_ == subtrees->serial) {
    device_reach(0, g_.init_reach[0].data(), g_.init_reach[1].data(), true);
    subtrees->launch_check();
    const auto rt0 = std::chrono::steady_clock::now();
    for (int p = 0; p < 2; ++p) {
      const int o = 1 - p, Ho = g_.num_hands(o);
      cpu_ev_[p].assign(cpu_roots_.size() * cpu_root_stride_, 0.0f);
      cpu_br_[p].assign(cpu_roots_.size() * cpu_root_stride_, 0.0f);
      std::function<void(int)> fn = [&](int i) {
        const HybridRoot& r = cpu_roots_[i];
        const float* rp = cpu_root_reach_[p].data() + static_cast<size_t>(i) * cpu_root_stride_;
        const float* ro = cpu_root_reach_[o].data() + static_cast<size_t>(i) * cpu_root_stride_;
        float* ev = cpu_ev_[p].data() + static_cast<size_t>(i) * cpu_root_stride_;
        float* br = cpu_br_[p].data() + static_cast<size_t>(i) * cpu_root_stride_;
        if (all_zero(ro, Ho)) return;
        walk_evbr(r.node, p, rp, ro, ev, br);
        for (uint16_t h : g_.hands_with_card[p][r.card]) ev[h] = br[h] = 0.0f;
      };
      if (parallel && cpu_roots_.size() > 1) pool().parallel_for(static_cast<int>(cpu_roots_.size()), fn);
      else
        for (int i = 0; i < static_cast<int>(cpu_roots_.size()); ++i) fn(i);
    }
    const auto rt1 = std::chrono::steady_clock::now();
    subtrees->finish();
    if (std::getenv("WSOLVER_HYBRID_DEBUG"))
      std::fprintf(stderr, "hybrid report: CPU %.3f s, then GPU wait %.3f s\n",
                   std::chrono::duration<double>(rt1 - rt0).count(),
                   std::chrono::duration<double>(std::chrono::steady_clock::now() - rt1).count());
    hybrid_check_ = true;
  }
  struct CheckOff {
    bool& flag;
    ~CheckOff() { flag = false; }
  } check_off{hybrid_check_};
  ArenaScope prepared_rows;
  std::vector<const float*> ip_rows;
  RiverReports rivers;
  const bool pair_reports = river_batch && !subtrees && !write_best_response && g_.incentives.empty() &&
                            g_.root_board_len() >= 3 && !g_.chances.empty();
  if (pair_reports) {
    rivers.ready.resize(g_.chances.size());
    rivers.values.resize(g_.chances.size() * 2 * g_.num_hands(1));
  }
  for (int p = 0; p < 2; ++p) {
    // Paired rows must outlive the first walk. Otherwise release them
    // before preparing the second player's report.
    if (p && ip_rows.empty()) prepared_rows.a.reset(prepared_rows.m);
    std::vector<const float*> prepared;
    if (!write_best_response) {
      if (!ip_rows.empty()) prepared.swap(ip_rows);
      else prepared = prepare_deals(p, true, g_.init_reach[p].data(), p ? nullptr : &ip_rows);
    }
    ArenaScope sc;
    int Hp = g_.num_hands(p);
    float* out = sc.a.alloc(Hp);
    float* br = sc.a.alloc(Hp);
    const float* rp = g_.init_reach[p].data();
    const float* ro = g_.init_reach[1 - p].data();
    if (write_best_response) {  // set_mes: the BR walk must store its strategy; keep it separate
      walk_t<Walk::Evaluate>(0, p, rp, ro, out);
      walk_t<Walk::BestResponse>(0, p, rp, ro, br);
    } else {
      rivers.prepared = prepared.empty() ? nullptr : prepared.data();
      walk_evbr(0, p, rp, ro, out, br, pair_reports || rivers.prepared ? &rivers : nullptr);
    }
    double s = 0;
    for (int h = 0; h < Hp; ++h) s += static_cast<double>(rp[h]) * out[h];
    st.ev[p] = s / M;
    s = 0;
    for (int h = 0; h < Hp; ++h) s += static_cast<double>(rp[h]) * br[h];
    st.mes[p] = s / M;
  }
  st.exploitability = ((st.mes[0] - st.ev[0]) + (st.mes[1] - st.ev[1])) / 2.0;
  return st;
}

}  // namespace pio
