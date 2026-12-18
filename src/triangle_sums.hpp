#pragma once
// The centered counts in a compact all-in table form an antisymmetric matrix.
// One stored row contributes both a dot product to its own hand and a scaled
// column to the hands before it. Keep the column updates in increasing row order.
#include <bit>
#include <cstdint>

#include "reach_digits.hpp"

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

// n is the number of hands left by the board, at most NUM_COMBOS. The
// caller supplies n reaches and an equally long zero-initialized output.
template <class E>
void sum(const E* tri, const float* r, float* s, int n, bool digits) {
  if (n < 2) return;
  if constexpr (sizeof(E) == 1) {
    // Byte tables can use whole-number reaches for the lower triangle.
    if (ReachDigits q; digits && q.set(r, n)) {
      const E* row = tri;
      for (int i = 1; i < n; row += i, ++i) {
        s[i] += static_cast<float>(static_cast<double>(tri_dot_digits(q, row, i)) * q.unit);
        if (r[i] != 0.0f) tri_axpy(s, -r[i], row, i);
      }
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
