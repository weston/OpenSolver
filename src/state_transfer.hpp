#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <vector>
#include "parallel.hpp"
#ifdef __APPLE__
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace pio {
template <class F>
void parallel_state_blocks(size_t count, F&& work, size_t min_block_size = 0) {
  const size_t block_size = std::max<size_t>(1u << 18, min_block_size);
  if (count <= block_size || pool().threads() == 1) {
    work(0, count);
    return;
  }
  pool().parallel_for(static_cast<int>((count + block_size - 1) / block_size), [&](int block) {
    const size_t begin = block * block_size;
    work(begin, std::min(count, begin + block_size));
  });
}

template <class Src, class Dst, class Convert>
void transfer_state(const Src* src, Dst* dst, size_t count, Convert convert) {
  parallel_state_blocks(count, [&](size_t begin, size_t end) {
    for (size_t i = begin; i < end; ++i) dst[i] = convert(src[i]);
  });
}

// Which pages of [p, p + bytes) may hold data, one flag a page from p's page: those resident or paged out (compressed).
// A page never touched holds zeros, and reading it would make it resident (macOS gives a page on a read too). Empty
// where the system cannot say (not macOS, or mincore failed): every page may.
inline std::vector<char> pages_with_data(const void* p, size_t bytes, size_t& page) {
  page = 0;
#ifdef __APPLE__
  if (!p || !bytes) return {};
  page = size_t(getpagesize());
  const uintptr_t lo = uintptr_t(p) / page * page, hi = (uintptr_t(p) + bytes + page - 1) / page * page;
  std::vector<char> flags((hi - lo) / page);
  if (mincore(reinterpret_cast<caddr_t>(lo), hi - lo, flags.data()) != 0) return {};
  for (char& f : flags) f = (f & (MINCORE_INCORE | MINCORE_PAGED_OUT)) != 0;
  return flags;
#else
  (void)p;
  (void)bytes;
  return {};
#endif
}

// Whether every sum fits fp16 storage. Pages never touched are zeros, which fit: not read, so a fresh tree's sums do not
// become resident at a solve's start (HUNL SRP Medium on a 16 GB M4: its 5.5 GB of float32 sums, just before the solve
// made the tree 16-bit; and the GPU's fit checks then counted them as memory taken).
inline bool fp16_sums_fit(const float* sums, size_t count) {
  size_t page = 0;
  const std::vector<char> data = pages_with_data(sums, count * sizeof(float), page);
  const uintptr_t first = page ? uintptr_t(sums) / page * page : 0;
  std::atomic<bool> fits{true};
  parallel_state_blocks(count, [&](size_t begin, size_t end) {
    if (!fits.load(std::memory_order_relaxed)) return;
    bool valid = true;
    for (size_t i = begin; i < end;) {
      size_t stop = end;
      if (!data.empty()) {  // to the end of i's page, skipped where it was never touched
        const size_t k = (uintptr_t(sums + i) - first) / page;
        stop = std::min(end, size_t((first + (k + 1) * page - uintptr_t(sums)) / sizeof(float)));
        if (!data[k]) {
          i = stop;
          continue;
        }
      }
      for (; i < stop; ++i) valid &= sums[i] >= 0.f && sums[i] <= 1024.f;
    }
    if (!valid) fits.store(false, std::memory_order_relaxed);
  }, count / (4 * pool().threads()));
  return fits.load(std::memory_order_relaxed);
}
}  // namespace pio
