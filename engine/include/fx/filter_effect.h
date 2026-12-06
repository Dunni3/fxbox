// FilterEffect: an Effect that can also say, exactly, which filter it is.
//
// Any linear filter can be written as sections in series, each one a ratio
// of two lists of numbers:
//
//   y[n] = b[0]·x[n] + b[1]·x[n−1] + ...  −  a[1]·y[n−1] − a[2]·y[n−2] − ...
//
// A biquad is a section with three b's and three a's (a[0] is always 1). A
// comb filter is a section whose lists are long and mostly zero. A FIR
// filter has only b's. From this description the gain and phase at any
// frequency follow directly, which is what `fxrender --response` prints and
// what the tests compare with the audio the effect really produces.
//
// describe() runs on the control thread and allocates; it is never called
// from process().
#pragma once

#include <cmath>
#include <complex>
#include <utility>
#include <vector>

#include "fx/biquad.h"
#include "fx/effect.h"

namespace fx {

struct FilterSection {
  std::vector<double> b{1.0};  // feedforward: weights of x[n], x[n−1], ...
  std::vector<double> a{1.0};  // feedback: a[0] = 1, then weights of y[n−1], ...
};

// Sections in series: the signal passes through each in turn.
struct FilterDescription {
  std::vector<FilterSection> sections;
};

inline FilterSection sectionOf(const BiquadCoeffs& c) {
  return {{c.b0, c.b1, c.b2}, {1.0, c.a1, c.a2}};
}

namespace detail {
// Σ p[k]·z^−k at z = e^{jw}, by Horner's rule.
inline std::complex<double> polyAt(const std::vector<double>& p, double w) {
  const std::complex<double> zInv = std::polar(1.0, -w);
  std::complex<double> acc = 0.0;
  for (size_t i = p.size(); i-- > 0;) acc = acc * zInv + p[i];
  return acc;
}
}  // namespace detail

// Complex gain of a section at angular frequency w (radians per sample).
inline std::complex<double> responseAt(const FilterSection& s, double w) {
  return detail::polyAt(s.b, w) / detail::polyAt(s.a, w);
}

// Complex gain of the whole description: the product of its sections.
inline std::complex<double> responseAt(const FilterDescription& d, double w) {
  std::complex<double> h = 1.0;
  for (const auto& s : d.sections) h *= responseAt(s, w);
  return h;
}

// Whether a section's feedback dies away. Exact for first- and second-order
// sections (the triangle). For longer feedback lists it uses a sufficient
// test, sum of |a[k]| < 1 for k ≥ 1, which is exact for a comb with one
// feedback tap and can only err by calling a stable section unstable.
inline bool isStable(const FilterSection& s) {
  const size_t n = s.a.size();
  if (n <= 1) return true;
  if (n <= 3) return biquadIsStable({1.0, 0.0, 0.0, s.a[1], n == 3 ? s.a[2] : 0.0});
  double sum = 0.0;
  for (size_t k = 1; k < n; ++k) sum += std::fabs(s.a[k]);
  return sum < 1.0;
}

inline bool isStable(const FilterDescription& d) {
  for (const auto& s : d.sections) {
    if (!isStable(s)) return false;
  }
  return true;
}

class FilterEffect : public Effect {
 public:
  // Control thread. The filter this effect is at its current parameter
  // values, once any glide towards them has finished, at `sampleRate`.
  // Works before prepare().
  virtual FilterDescription describe(double sampleRate) const = 0;

 protected:
  using Effect::Effect;
};

}  // namespace fx
