// FIR building block: a filter that is nothing but a list of weights (taps)
// applied to the most recent input samples.
//
//   y[n] = h[0]·x[n] + h[1]·x[n−1] + ... + h[N−1]·x[n−(N−1)]
//
// No feedback, so it cannot be unstable and its response to a single click
// IS the list of taps. FirLine keeps the recent samples and does the sum; the
// `fir` effect uses it with 32 taps, and a body-IR convolution (M4) is the
// same sum with a few thousand taps loaded from a measurement.
#pragma once

#include <algorithm>
#include <vector>

namespace fx {

class FirLine {
 public:
  // Control thread. Room for up to maxTaps samples of history.
  void prepare(int maxTaps) {
    size_ = std::max(4, (maxTaps + 3) / 4 * 4);  // a multiple of 4, for dot()
    hist_.assign(static_cast<size_t>(2 * size_), 0.0f);
    pos_ = 0;
  }
  void clear() noexcept {
    std::fill(hist_.begin(), hist_.end(), 0.0f);
    pos_ = 0;
  }
  int capacity() const noexcept { return size_; }

  // Audio thread: add the newest sample.
  // Each sample is stored twice, size_ apart, so the most recent size_
  // samples are always one unbroken run in memory starting at pos_ (newest
  // first) and the sum below never has to wrap around.
  void push(float x) noexcept {
    pos_ = pos_ == 0 ? size_ - 1 : pos_ - 1;
    hist_[static_cast<size_t>(pos_)] = x;
    hist_[static_cast<size_t>(pos_ + size_)] = x;
  }

  // Audio thread: Σ h[k]·x[n−k] over numTaps taps (rounded up to a multiple
  // of 4; `h` must be readable that far, padded with zeros). Four separate
  // running sums let the compiler use SIMD without reordering float maths
  // behind our back.
  float dot(const float* h, int numTaps) const noexcept {
    const float* x = hist_.data() + pos_;
    float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
    const int n = std::min((numTaps + 3) / 4 * 4, size_);
    for (int k = 0; k < n; k += 4) {
      s0 += h[k] * x[k];
      s1 += h[k + 1] * x[k + 1];
      s2 += h[k + 2] * x[k + 2];
      s3 += h[k + 3] * x[k + 3];
    }
    return (s0 + s1) + (s2 + s3);
  }

 private:
  std::vector<float> hist_;
  int size_ = 0;
  int pos_ = 0;
};

}  // namespace fx
