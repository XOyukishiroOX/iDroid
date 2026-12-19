// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "hostlink.h"

namespace idroid::hostlink {

// The panel may report hundreds of absolute positions per refresh. A Mac
// hover wakes WindowServer and often two applications. Keep the newest
// position until the next refresh interval. Each connection owns its own
// pacer. A trackpad's acceleration depends on each individual delta: deliver
// fast samples together to share a queue wake, preserving their order and
// timestamps. Flush before any transition, scroll, other input or disconnect.
class PointerPacer {
 public:
  explicit PointerPacer(unsigned hz) : period_(hz ? 1'000'000 / hz : 0) {}

  uint64_t deadline() const { return count_ ? next_ : 0; }

  template <class Emit>
  void flush(Emit emit) {
    if (count_) {
      deliver(emit);
      next_ += period_;
    }
  }

  template <class Emit>
  void submit(const Input& in, uint64_t now, Emit emit) {
    const bool pointer = in.kind == Input::kPointer;
    const bool hover = pointer && in.b == 1 && !in.a && !pressed_;
    if (pointer) pressed_ = in.a != 0;
    const bool pad = in.kind == Input::kTrackpad && in.a == 0 && in.b == 1 && !second_;
    if (in.kind == Input::kTrackpad && in.a == 1) second_ = in.b < 2;
    if (!period_ || !(hover || pad)) {
      flush(emit);
      next_ = 0;
      emit(in);
      return;
    }
    if (pad != pad_) {
      flush(emit);
      next_ = 0;
      pad_ = pad;
    }
    // A small margin absorbs wakeup jitter at the panel's own rate. Anchor
    // to the previous deadline so it doesn't shorten successive intervals.
    if (now + period_ / 8 < next_) {
      if (hover) count_ = 0;
      Input& saved = samples_[count_++];
      saved = in;
      if (pad && !saved.time_ns) saved.time_ns = now * 1000;
      if (count_ == kCapacity) deliver(emit);
      return;
    }
    if (hover) count_ = 0;
    else deliver(emit);
    if (now >= next_ + period_) next_ = now;
    next_ += period_;
    emit(in);
  }

 private:
  template <class Emit>
  void deliver(Emit emit) {
    for (unsigned i = 0; i < count_; ++i) emit(samples_[i]);
    count_ = 0;
  }

  static constexpr unsigned kCapacity = 8;
  uint64_t period_, next_ = 0;
  bool pressed_ = false, second_ = false, pad_ = false;
  unsigned count_ = 0;
  Input samples_[kCapacity]{};
};

}  // namespace idroid::hostlink
