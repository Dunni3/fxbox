// Frequency response of a preset's chain, two ways:
//
//   described   from the transfer function each effect reports about itself
//               (fx/filter_effect.h): exact, instant, available when every
//               effect in the chain is a FilterEffect;
//   measured    by sending a single click through the real process() code
//               and reading the gain at each frequency off what comes out:
//               works for any effect that behaves like a filter.
//
// The two agreeing is the evidence that the maths and the audio match.
// Used by `fxrender --response` and by the tests. Control thread only.
#pragma once

#include <nlohmann/json_fwd.hpp>

#include "fx/preset.h"

namespace fx {

struct ResponseOptions {
  double sampleRate = 48000.0;
  int points = 256;        // frequencies, evenly spaced in octaves
  double fMinHz = 20.0;
  double fMaxHz = 20000.0;
  bool measure = true;
  double maxSeconds = 30.0;  // longest click response to render when measuring
};

// {
//   "sample_rate": 48000,
//   "chain": [{"effect": "peak", "params": {...every parameter...},
//              "described": true, "stable": true,
//              "sections": [{"b": [b0, b1, b2], "a": [1, a1, a2]}]}],
//   "freq_hz": [...],
//   "described": true,                      // false: gain_db/phase_rad are null
//   "gain_db": [...], "phase_rad": [...],
//   "measured": {"gain_db": [...], "phase_rad": [...],
//                "impulse_frames": 48000, "tail_db": -160.0, "complete": true}
// }
// A section list longer than 40 numbers (a comb filter) is written sparsely:
// "b_length": 49, "b_sparse": [[0, 1.0], [48, 0.5]].
// "complete" is false when the click response had not died away within
// maxSeconds (tail_db says how far it got), so the measurement is cut short.
nlohmann::json responseJson(const Preset& preset, const ResponseOptions& options = {});

}  // namespace fx
