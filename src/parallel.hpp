// Thread pool with nested parallel_for (callers help run their own job; idle workers take the
// most recently pushed job first, which keeps execution depth-first) and a per-thread bump arena.
#pragma once
#include <atomic>
#include <exception>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace pio {

class ThreadPool {
 public:
  explicit ThreadPool(int threads = 0);
  ~ThreadPool();
  void set_threads(int threads);  // total threads including the caller; <=0 -> hardware
  int threads() const { return nthreads_; }
  // Scheduling hint only. A worker may have taken a job since this read.
  int idle_threads() const { return idle_.load(std::memory_order_relaxed); }

  // Runs f(i) for i in [0, n). Safe to call recursively from inside f.
  // widen=false: the tasks do not count toward the exposed parallel width, so loops nested
  // inside them still publish their own work (used for a few coarse, unbalanced tasks such
  // as sibling actions, whose inner chance fan-outs are the real parallelism).
  void parallel_for(int n, const std::function<void(int)>& f, bool widen = true);

 private:
  struct Job {
    const std::function<void(int)>* fn;
    int n;
    int width;  // parallel work already exposed by this job and its ancestors
    std::atomic<int> next{0};
    std::atomic<int> done{0};
    std::atomic<int> active{0};
    // the first exception a task threw (any thread), rethrown by parallel_for on its caller (#364)
    std::atomic<bool> failed{false};
    std::exception_ptr error;
  };
  void start(int workers);
  void stop_all();
  void worker_loop();
  bool run_some(Job* j);
  Job* pick_job(size_t min_index);

  std::vector<std::thread> workers_;
  std::mutex m_;
  std::condition_variable cv_;
  std::vector<Job*> jobs_;
  bool quit_ = false;
  int nthreads_ = 1;
  std::atomic<int> idle_{0};  // threads with nothing to run (blocked workers, or callers waiting on a join)
};

ThreadPool& pool();

// ---- Arena -------------------------------------------------------------------------------
class Arena {
 public:
  struct Mark {
    size_t block, off;
  };
  float* alloc(size_t n);  // 64-byte aligned, uninitialized
  float* alloc_zero(size_t n);
  Mark mark() const { return {cur_, off_}; }
  void reset(Mark m) {
    cur_ = m.block;
    off_ = m.off;
  }

 private:
  static constexpr size_t kBlockFloats = size_t(1) << 22;  // 16 MB blocks
  struct Block {
    std::unique_ptr<float[]> mem;  // owns the storage, over-allocated by kAlignFloats
    float* base;                   // mem.get() rounded up to a 64-byte boundary
    size_t size;
  };
  static constexpr size_t kAlignFloats = 16;  // 64 bytes
  std::vector<Block> blocks_;
  size_t cur_ = 0, off_ = 0;
};

Arena& arena();  // thread-local

struct ArenaScope {
  Arena& a;
  Arena::Mark m;
  ArenaScope() : a(arena()), m(a.mark()) {}
  ~ArenaScope() { a.reset(m); }
};

}  // namespace pio
