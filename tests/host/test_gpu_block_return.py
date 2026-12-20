# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the gpu-host allocator with delayed and out-of-order control replies."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

SOURCE = (Path(__file__).resolve().parents[2] / 'gpu/host/gpu-host.cpp').read_text()


def methods(first, after):
    start = SOURCE.index(first)
    return SOURCE[start:SOURCE.index(after, start)]


HARNESS = r'''
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

struct Client { unsigned calls = 0; bool closed = false; unsigned context = 1; };
struct RgfxBlockRelease { uint64_t offset, size; };
constexpr int RGFX_EVT_COMPLETE = 1, RGFX_STATUS_OK = 0;
struct Host {
  struct Waiter { bool done = false; };
  std::map<uint64_t, Waiter> waiters_;
  std::map<uint64_t, uint64_t> free_;
  std::mutex lock_, blocks_lock_, post_lock_;
  std::condition_variable blocks_changed_, returns_changed_;
  std::atomic<size_t> returns_count_{0};
  unsigned reclaiming_ = 0;
  uint64_t posted = 0, answered = 0, cleared = 0;
  bool surfaces_in_place_ = true;
  int bytes_of(RgfxBlockRelease) { return 0; }
  uint64_t submit_control(int, int) {
    waiters_[++posted] = {};
    return posted;
  }
  template <typename Gone>
  void await_control(uint64_t seqno, std::vector<uint8_t>*, std::nullptr_t, Gone) {
    std::this_thread::sleep_for(std::chrono::milliseconds(275));
    answered = seqno;
  }
  bool present_none(const char*, uint64_t) { return false; }
  void say(const char*, ...) { assert(false); }
  int status_of(const std::vector<uint8_t>&) { return RGFX_STATUS_OK; }
  void zero_block(uint64_t offset, uint64_t) {
    assert(answered == posted);
    cleared = offset;
  }
''' + methods('  struct BlockReturn {', '  void release_loop()') + r'''
  std::array<BlockReturn, 8> returns_{};
''' + methods('  using BlockDeadline', '  // Reclaim detached pages') + methods(
    '  void reclaim_block(', '  static bool in_blocks(') + r'''
};

int main() {
  constexpr uint64_t block = 4 << 20;
  Host h;
  Client c;
  h.free_[block] = block;
  uint64_t offset = 0;
  assert(h.take_block(block, block, &offset) && offset == block && h.free_.empty());

  // Full region. The only reusable range takes longer than the 200 ms
  // allowance for unrelated replies. An immediate same-size Alloc must work.
  h.return_block(c, {offset, block}, false);
  assert(!c.calls && h.answered == 1 && h.cleared == block);
  assert(h.take_block(block, block, &offset) && offset == block);

  // With ample spare space Free may return without a reply. An answer to
  // the second release makes that one reclaimable before the first.
  h.free_[16 * block] = 32 * block;
  uint64_t second = 0;
  assert(h.take_block(block, block, &second));
  h.return_block(c, {offset, block}, false);
  h.return_block(c, {second, block}, false);
  assert(c.calls == 2 && h.answered == 1 && h.ready_return() == 2);
  h.waiters_.at(3).done = true;
  assert(h.ready_return() == 1 && h.returns_[1].offset == second);
}
'''


class BlockReturnTest(unittest.TestCase):
    def test_pressure_and_out_of_order(self):
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / 'block-return'
            subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-pthread',
                            '-Wall', '-Wextra', '-Werror', '-x', 'c++', '-', '-o', output],
                           input=HARNESS, text=True, check=True)
            subprocess.run([output], timeout=5, check=True)


if __name__ == '__main__':
    unittest.main()
