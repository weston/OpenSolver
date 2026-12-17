#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace pio {

using RankedHand = std::pair<uint32_t, uint16_t>;  // evaluate() result, hand index

// Input is in ascending hand index order. Keep it within ties so that summing
// the sorted hands has exactly the same rounding as sorting the pairs.
// Strengths fit in 24 bits (eval.hpp). Small ranges cost less to sort directly.
inline void sort_strengths(std::vector<RankedHand>& hands) {
  if (hands.size() < 80) {
    std::sort(hands.begin(), hands.end());
    return;
  }
  thread_local std::vector<RankedHand> temp;
  temp.resize(hands.size());
  for (int shift : {0, 8, 16}) {
    size_t count[256] = {};
    for (auto hand : hands) ++count[(hand.first >> shift) & 255u];
    size_t n = 0;
    for (auto& c : count) {
      const size_t next = n + c;
      c = n;
      n = next;
    }
    for (auto hand : hands) temp[count[(hand.first >> shift) & 255u]++] = hand;
    hands.swap(temp);
  }
}

}  // namespace pio
