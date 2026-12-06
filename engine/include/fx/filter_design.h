// Filter recipes: musical settings in, filter numbers out.
//
// Every function here is pure arithmetic (no state, no allocation), so the
// same code designs a filter on the audio thread when a slider moves, in the
// tests, and in `fxrender --response`.
//
// The second-order recipes are the "Audio EQ Cookbook" by Robert
// Bristow-Johnson, as published in the W3C Note of 8 June 2021
// (https://www.w3.org/TR/audio-eq-cookbook/). The cookbook's names are kept
// (w0, alpha, A) so each function can be checked against it line by line.
// It gives six numbers b0 b1 b2 a0 a1 a2; we divide by a0, which leaves the
// five in fx::BiquadCoeffs.
#pragma once

#include <algorithm>
#include <cmath>

#include "fx/biquad.h"

namespace fx::design {

constexpr double kPi = 3.14159265358979323846;

// Butterworth filters here go up to order 8 (48 dB per octave): four biquads.
constexpr int kMaxButterworthOrder = 8;
constexpr int kMaxButterworthSections = 4;

// --- Input guards ------------------------------------------------------------
// Parameters arrive already clamped to their ParamSpec range. These guards
// are for other callers and other sample rates: a recipe must never return
// NaN or an unstable filter, whatever it is given. The comparisons are
// written so that NaN falls back to the lower bound.

inline double guard(double v, double lo, double hi) noexcept {
  if (!(v >= lo)) return lo;
  return v > hi ? hi : v;
}
// Cutoffs must stay below half the sample rate (Nyquist); right at it the
// recipes degenerate.
inline double guardFreq(double sampleRate, double freqHz) noexcept {
  return guard(freqHz, 1e-5 * sampleRate, 0.49 * sampleRate);
}
inline double guardQ(double q) noexcept { return guard(q, 0.01, 1000.0); }
inline double guardGainDb(double db) noexcept { return guard(db, -60.0, 60.0); }

// --- Cookbook intermediates --------------------------------------------------

struct Rbj {
  double cosw0, alpha;
};
// w0 = 2·pi·f0/Fs;  alpha = sin(w0)/(2·Q)   (the cookbook's "case: Q")
inline Rbj rbj(double sampleRate, double f0, double q) noexcept {
  const double w0 = 2.0 * kPi * guardFreq(sampleRate, f0) / sampleRate;
  return {std::cos(w0), std::sin(w0) / (2.0 * guardQ(q))};
}
// A = 10^(dBgain/40)   (peaking and shelving only)
inline double rbjA(double gainDb) noexcept { return std::pow(10.0, guardGainDb(gainDb) / 40.0); }

inline BiquadCoeffs normalized(double b0, double b1, double b2, double a0, double a1,
                               double a2) noexcept {
  return {b0 / a0, b1 / a0, b2 / a0, a1 / a0, a2 / a0};
}

// --- The cookbook's second-order filters -------------------------------------

// LPF: keeps everything below f0, falls 12 dB per octave above it. Q = 0.707
// is the flattest (Butterworth); higher Q adds a bump at f0.
inline BiquadCoeffs lowpass(double sampleRate, double f0, double q) noexcept {
  const Rbj r = rbj(sampleRate, f0, q);
  return normalized((1.0 - r.cosw0) / 2.0, 1.0 - r.cosw0, (1.0 - r.cosw0) / 2.0,
                    1.0 + r.alpha, -2.0 * r.cosw0, 1.0 - r.alpha);
}

// HPF: the mirror image. Keeps everything above f0.
inline BiquadCoeffs highpass(double sampleRate, double f0, double q) noexcept {
  const Rbj r = rbj(sampleRate, f0, q);
  return normalized((1.0 + r.cosw0) / 2.0, -(1.0 + r.cosw0), (1.0 + r.cosw0) / 2.0,
                    1.0 + r.alpha, -2.0 * r.cosw0, 1.0 - r.alpha);
}

// BPF (constant 0 dB peak gain): keeps a band around f0, at unchanged level
// in the middle. Higher Q = narrower band.
inline BiquadCoeffs bandpass(double sampleRate, double f0, double q) noexcept {
  const Rbj r = rbj(sampleRate, f0, q);
  return normalized(r.alpha, 0.0, -r.alpha, 1.0 + r.alpha, -2.0 * r.cosw0, 1.0 - r.alpha);
}

// Notch: removes f0 completely and leaves the rest. Higher Q = narrower cut.
inline BiquadCoeffs notch(double sampleRate, double f0, double q) noexcept {
  const Rbj r = rbj(sampleRate, f0, q);
  return normalized(1.0, -2.0 * r.cosw0, 1.0, 1.0 + r.alpha, -2.0 * r.cosw0, 1.0 - r.alpha);
}

// APF: every frequency keeps its level; only the timing (phase) around f0
// changes. Inaudible alone, audible when mixed with the untouched signal.
inline BiquadCoeffs allpass(double sampleRate, double f0, double q) noexcept {
  const Rbj r = rbj(sampleRate, f0, q);
  return normalized(1.0 - r.alpha, -2.0 * r.cosw0, 1.0 + r.alpha, 1.0 + r.alpha,
                    -2.0 * r.cosw0, 1.0 - r.alpha);
}

// peakingEQ: a bell. Boosts or cuts by gainDb around f0, leaves the rest.
inline BiquadCoeffs peak(double sampleRate, double f0, double q, double gainDb) noexcept {
  const Rbj r = rbj(sampleRate, f0, q);
  const double A = rbjA(gainDb);
  return normalized(1.0 + r.alpha * A, -2.0 * r.cosw0, 1.0 - r.alpha * A, 1.0 + r.alpha / A,
                    -2.0 * r.cosw0, 1.0 - r.alpha / A);
}

// lowShelf: everything below f0 moves by gainDb, everything above stays. At
// f0 itself the change is half of gainDb. Q = 0.707 is the cookbook's shelf
// slope S = 1: as steep as a shelf gets without a bump.
inline BiquadCoeffs lowShelf(double sampleRate, double f0, double q, double gainDb) noexcept {
  const Rbj r = rbj(sampleRate, f0, q);
  const double A = rbjA(gainDb);
  const double c = r.cosw0, k = 2.0 * std::sqrt(A) * r.alpha;
  return normalized(A * ((A + 1.0) - (A - 1.0) * c + k), 2.0 * A * ((A - 1.0) - (A + 1.0) * c),
                    A * ((A + 1.0) - (A - 1.0) * c - k), (A + 1.0) + (A - 1.0) * c + k,
                    -2.0 * ((A - 1.0) + (A + 1.0) * c), (A + 1.0) + (A - 1.0) * c - k);
}

// highShelf: everything above f0 moves by gainDb.
inline BiquadCoeffs highShelf(double sampleRate, double f0, double q, double gainDb) noexcept {
  const Rbj r = rbj(sampleRate, f0, q);
  const double A = rbjA(gainDb);
  const double c = r.cosw0, k = 2.0 * std::sqrt(A) * r.alpha;
  return normalized(A * ((A + 1.0) + (A - 1.0) * c + k), -2.0 * A * ((A - 1.0) + (A + 1.0) * c),
                    A * ((A + 1.0) + (A - 1.0) * c - k), (A + 1.0) - (A - 1.0) * c + k,
                    2.0 * ((A - 1.0) - (A + 1.0) * c), (A + 1.0) - (A - 1.0) * c - k);
}

// --- First order: one previous input, one previous output --------------------
//
//   y[n] = b0·x[n] + b1·x[n−1] − a1·y[n−1]
//
// The gentlest filter there is: 6 dB per octave. These are not in the
// cookbook. They come from the same method it uses (the bilinear transform
// of the analog filter 1/(s+1), with the cutoff pre-warped by g =
// tan(pi·f0/Fs) so that the −3 dB point lands exactly on f0). Returned as a
// biquad with b2 = a2 = 0 so the same code runs them.

inline BiquadCoeffs onePoleLowpass(double sampleRate, double f0) noexcept {
  const double g = std::tan(kPi * guardFreq(sampleRate, f0) / sampleRate);
  return {g / (1.0 + g), g / (1.0 + g), 0.0, (g - 1.0) / (1.0 + g), 0.0};
}

inline BiquadCoeffs onePoleHighpass(double sampleRate, double f0) noexcept {
  const double g = std::tan(kPi * guardFreq(sampleRate, f0) / sampleRate);
  return {1.0 / (1.0 + g), -1.0 / (1.0 + g), 0.0, (g - 1.0) / (1.0 + g), 0.0};
}

// --- Butterworth: steeper slopes from biquads in series ----------------------
//
// An order-N Butterworth filter falls 6·N dB per octave and is as flat as
// possible before the cutoff, where it is exactly −3 dB for every N. It is
// N/2 second-order sections with the same cutoff and different Qs, plus one
// first-order section when N is odd. The Qs come from where the analog
// filter's poles sit on a circle:  Q_k = 1 / (2·sin((2k+1)·pi / (2N))).
// For N = 2 that is the familiar 0.707; for N = 4 it is 0.541 and 1.307.

inline double butterworthQ(int order, int k) noexcept {
  return 1.0 / (2.0 * std::sin((2.0 * k + 1.0) * kPi / (2.0 * order)));
}

// Fills all kMaxButterworthSections of `out`: the sections in use, then
// pass-through sections. Returns how many are in use. Sections are ordered
// first-order first, then from the lowest Q to the highest, so the resonant
// section comes last, after the others have removed most of what it would
// exaggerate.
inline int butterworth(double sampleRate, double f0, int order, bool high,
                       BiquadCoeffs out[kMaxButterworthSections]) noexcept {
  order = std::clamp(order, 1, kMaxButterworthOrder);
  int n = 0;
  if (order % 2 == 1) {
    out[n++] = high ? onePoleHighpass(sampleRate, f0) : onePoleLowpass(sampleRate, f0);
  }
  for (int k = order / 2 - 1; k >= 0; --k) {
    const double q = butterworthQ(order, k);
    out[n++] = high ? highpass(sampleRate, f0, q) : lowpass(sampleRate, f0, q);
  }
  for (int i = n; i < kMaxButterworthSections; ++i) out[i] = BiquadCoeffs{};
  return n;
}

// --- State-variable filter ---------------------------------------------------
//
// One structure, three outputs at once: low, band and high. Its two numbers
// are g = tan(pi·f0/Fs) and k = 1/Q. Mixing the outputs with levels (low,
// band, high) gives the transfer function below, which is what the SVF
// effect is tested against. With (1, 0, 0) it is identical to lowpass()
// above, (0, 1, 0) to bandpass(), (0, 0, 1) to highpass(), and (1, 0, 1) to
// notch(). "band" is the band output scaled by k, so its peak is 0 dB.

struct SvfCoeffs {
  double g, k;
};
inline SvfCoeffs svf(double sampleRate, double f0, double q) noexcept {
  return {std::tan(kPi * guardFreq(sampleRate, f0) / sampleRate), 1.0 / guardQ(q)};
}

inline BiquadCoeffs svfAsBiquad(const SvfCoeffs& c, double low, double band,
                                double high) noexcept {
  const double g2 = c.g * c.g, kg = c.k * c.g;
  return normalized(low * g2 + band * kg + high, 2.0 * low * g2 - 2.0 * high,
                    low * g2 - band * kg + high, 1.0 + kg + g2, 2.0 * g2 - 2.0, 1.0 - kg + g2);
}

}  // namespace fx::design
