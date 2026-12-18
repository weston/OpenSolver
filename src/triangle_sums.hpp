#pragma once
// The centered counts in a compact all-in table form an antisymmetric matrix.
// One stored row contributes both a dot product to its own hand and a scaled
// column to the hands before it. Keep the column updates in increasing row order.
#include <bit>
#include <cstdint>

#include "reach_digits.hpp"

#if defined(__APPLE__) && defined(__aarch64__) && defined(__clang__) && defined(__ARM_FEATURE_FP16_VECTOR_ARITHMETIC)
#include <arm_neon.h>
#endif

namespace pio::triangle {

// Index only full groups of 16. The last group of a row, if partial,
// is still summed in hand order. A group of positive zeros contributes
// nothing to any of the 16 independent sums, even when a count is negative.
struct ReachBlocks {
  int start[NUM_COMBOS / 16 + 1];
  ReachBlocks(const float* r, int n) {
    int count = 0;
    for (int j = 0; j + 16 <= n; j += 16) {
      uint32_t used = 0;
      for (int k = 0; k < 16; ++k) used |= std::bit_cast<uint32_t>(r[j + k]);
      if (used) start[count++] = j;
    }
    start[count] = n;  // past every full group in any row
  }
};

// Keep these separate. In the loop over rows the compiler otherwise
// left the sixteen independent sums scalar.
template <class E>
[[gnu::noinline]] float tri_dot(const float* r, const E* row, int n) {
  float part[16] = {};
  int j = 0;
  for (; j + 16 <= n; j += 16)
    for (int l = 0; l < 16; ++l) part[l] += r[j + l] * static_cast<float>(row[j + l]);
  float d = 0.0f;
  for (; j < n; ++j) d += r[j] * static_cast<float>(row[j]);
  for (int l = 0; l < 16; ++l) d += part[l];
  return d;
}
template <class E>
[[gnu::noinline]] void tri_axpy(float* s, float a, const E* row, int n) {
  for (int j = 0; j < n; ++j) s[j] += a * static_cast<float>(row[j]);
}

// Apple Clang contracts these products and sums the same way in
// both loops. GCC can round the products differently for two rows.
#if defined(__APPLE__) && defined(__aarch64__) && defined(__clang__)
// Both columns update the same prefix of earlier hands. Apply
// their contributions in row order before moving to the next hand.
template <class E>
[[gnu::noinline]] void paired_columns(float* __restrict s, const E* row, int i, float a, float b) {
  const E* next = row + i;
  for (int j = 0; j < i; ++j) {
    const float h = s[j] + a * static_cast<float>(row[j]);
    s[j] = h + b * static_cast<float>(next[j]);
  }
  s[i] += b * static_cast<float>(next[i]);
}

#if defined(__ARM_FEATURE_FP16_VECTOR_ARITHMETIC)
// A turn count is in [-44, 44]. Converting eight signed bytes through
// binary16 is exact and keeps the reaches and products in float32.
// Apply the earlier column first, just as in the scalar tail.
template <bool pair>
[[gnu::noinline]] inline void byte_columns(float* s, const int8_t* row, int n, float a, float b) {
  const int8_t* next = row + n;
  auto add = [](float32x4_t& lo, float32x4_t& hi, const int8_t* counts, float scale) {
    const auto c = vcvtq_f16_s16(vmovl_s8(vld1_s8(counts)));
    lo += scale * vcvt_f32_f16(vget_low_f16(c));
    hi += scale * vcvt_high_f32_f16(c);
  };
  int j = 0;
  for (; j + 8 <= n; j += 8) {
    auto lo = vld1q_f32(s + j), hi = vld1q_f32(s + j + 4);
    add(lo, hi, row + j, a);
    if constexpr (pair) add(lo, hi, next + j, b);
    vst1q_f32(s + j, lo);
    vst1q_f32(s + j + 4, hi);
  }
  for (; j < n; ++j) {
    s[j] += a * row[j];
    if constexpr (pair) s[j] += b * next[j];
  }
  if constexpr (pair) s[n] += b * next[n];
}

inline void tri_axpy(float* s, float a, const int8_t* row, int n) {
  byte_columns<false>(s, row, n, a, 0.0f);
}
inline void paired_columns(float* s, const int8_t* row, int n, float a, float b) {
  byte_columns<true>(s, row, n, a, b);
}
#endif

template <class E>
void add_columns(float* s, const float* r, const E* row, int i) {
  if (r[i] != 0.0f && r[i + 1] != 0.0f)
    paired_columns(s, row, i, -r[i], -r[i + 1]);
  else if (r[i] != 0.0f)
    tri_axpy(s, -r[i], row, i);
  else if (r[i + 1] != 0.0f)
    tri_axpy(s, -r[i + 1], row + i, i + 1);
}

// The full groups are the same for adjacent rows starting at an even
// index. Each has its own 16 partial sums. Keep each tail first in the
// reduction, followed by its partial sums from left to right.
template <class E>
[[gnu::noinline]] void paired_rows(const E* row, const float* r, float* s, int i, const int* start, int count) {
  float part[2][16] = {};
  for (int b = 0; b < count; ++b) {
    const int j = start[b];
    for (int a = 0; a < 2; ++a) {
      const E* e = row + a * i;  // the second row starts after i counts
      for (int l = 0; l < 16; ++l) part[a][l] += r[j + l] * static_cast<float>(e[j + l]);
    }
  }
  for (int a = 0; a < 2; ++a, row += i, ++i) {
    float d = 0.0f;
    for (int j = i - i % 16; j < i; ++j) d += r[j] * static_cast<float>(row[j]);
    for (int l = 0; l < 16; ++l) d += part[a][l];
    s[i] += d;
  }
}
#endif

#if PIO_ALLIN_DIGITS
// The digit sums are exact. With at most 1,326 terms, even 128 * 128
// in every position fits in a signed 32-bit sum.
struct DigitSums {
  int32x4_t low{}, mid{}, high{};
  void add(int8x16_t a, int8x16_t b, int8x16_t c, int8x16_t counts) {
    low = vdotq_s32(low, a, counts);
    mid = vdotq_s32(mid, b, counts);
    high = vdotq_s32(high, c, counts);
  }
  int64_t value() const {
    return int64_t(vaddvq_s32(low)) + 256 * int64_t(vaddvq_s32(mid)) + 65536 * int64_t(vaddvq_s32(high));
  }
};

constexpr int kDigitRows = 4;
static_assert(16 % kDigitRows == 0);

// These rows have the same full groups of hands. Load their three
// reach digits once and use them for every row in the batch.
[[gnu::noinline]] inline void digit_rows(const ReachDigits& q, const int8_t* row, float* s, int i,
                                         const int* start, int count, bool include_tail) {
  DigitSums sums[kDigitRows];
  for (int k = 0; k < count; ++k) {
    const int j = start[k];
    const auto lo = vld1q_s8(q.d[0] + j), mid = vld1q_s8(q.d[1] + j), hi = vld1q_s8(q.d[2] + j);
    for (int a = 0; a < kDigitRows; ++a) {
      const int offset = a * i + a * (a - 1) / 2;
      sums[a].add(lo, mid, hi, vld1q_s8(row + offset + j));
    }
  }
  const uint8x16_t lane = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
  for (int a = 0; a < kDigitRows; ++a, row += i, ++i) {
    const int tail = i % 16;
    if (include_tail && tail) {
      // Read the last 16 bytes entirely within this row. Zero the
      // positions that the last full group already counted.
      const int j = i - 16;
      const auto keep = vreinterpretq_s8_u8(vcgeq_u8(lane, vdupq_n_u8(16 - tail)));
      sums[a].add(vld1q_s8(q.d[0] + j), vld1q_s8(q.d[1] + j), vld1q_s8(q.d[2] + j),
                  vandq_s8(vld1q_s8(row + j), keep));
    }
    s[i] += static_cast<float>(static_cast<double>(sums[a].value()) * q.unit);
  }
}

inline void tri_words(const ReachDigits& q, const int8_t* row, const float* r, float* s, int n,
                      const ReachBlocks& blocks) {
  int i = 1;
  auto single = [&] {
    s[i] += static_cast<float>(static_cast<double>(tri_dot_digits(q, row, i)) * q.unit);
    if (r[i] != 0.0f) tri_axpy(s, -r[i], row, i);
  };
  for (; i < n && i < 16; row += i, ++i) single();
  int count = 0;
  // Start at row 16. Advancing by a divisor of 16 means at most
  // one more full group per batch, shared by every row in it.
  while (i + kDigitRows <= n) {
    if (blocks.start[count] + 16 <= i) ++count;
    // When the next full group exists and is all zero, so is
    // the part of it that each of these rows would use.
    const int final = i - i % 16;
    digit_rows(q, row, s, i, blocks.start, count, blocks.start[count] == final || final + 16 > n);
    // A column touches only earlier hands. Compute the row sums
    // first, then add the columns to each hand in the original order.
#if defined(__APPLE__) && defined(__aarch64__) && defined(__clang__)
    static_assert(kDigitRows % 2 == 0);
    for (int a = 0; a < kDigitRows; a += 2, row += 2 * i + 1, i += 2)
      add_columns(s, r, row, i);
#else
    for (int a = 0; a < kDigitRows; ++a, row += i, ++i)
      if (r[i] != 0.0f) tri_axpy(s, -r[i], row, i);
#endif
  }
  for (; i < n; row += i, ++i) single();
}
#endif

// n is the number of hands left by the board, at most NUM_COMBOS. The
// caller supplies n reaches and an equally long zero-initialized output.
template <class E>
void sum(const E* tri, const float* r, float* s, int n, bool digits) {
  if (n < 2) return;
  if constexpr (sizeof(E) == 1) {
    // Byte tables can use whole-number reaches for the lower triangle.
    if (ReachDigits q; digits && q.set(r, n)) {
#if PIO_ALLIN_DIGITS
      tri_words(q, tri, r, s, n, ReachBlocks(r, n));
#else
      const E* row = tri;
      for (int i = 1; i < n; row += i, ++i) {
        s[i] += static_cast<float>(static_cast<double>(tri_dot_digits(q, row, i)) * q.unit);
        if (r[i] != 0.0f) tri_axpy(s, -r[i], row, i);
      }
#endif
      return;
    }
  }
  const E* row = tri;
  int i = 1;
#if defined(__APPLE__) && defined(__aarch64__) && defined(__clang__)
  const ReachBlocks blocks(r, n);
  int count = 0;
  // Start with the empty first row to keep pairs on even boundaries.
  // Each pair can add at most one full group.
  for (i = 0; i + 2 <= n; row += 2 * i + 1, i += 2) {
    if (blocks.start[count] + 16 <= i) ++count;
    // A column changes earlier hands only. Complete each row's dot
    // product before adding the contributions from subsequent rows.
    paired_rows(row, r, s, i, blocks.start, count);
    add_columns(s, r, row, i);
  }
#endif
  for (; i < n; row += i, ++i) {
    s[i] += tri_dot(r, row, i);
    if (r[i] != 0.0f) tri_axpy(s, -r[i], row, i);
  }
}

}  // namespace pio::triangle
