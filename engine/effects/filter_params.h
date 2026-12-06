// Parameter specs shared by the filter effects, so "frequency" and "Q" mean
// the same thing, with the same range, in every one of them.
#pragma once

#include "fx/effect.h"

namespace fx {

// 20 Hz to 20 kHz is the range of hearing; the guitar's lowest note is 82 Hz.
inline ParamSpec freqParam(float def, const char* name = "Frequency") {
  return {"freq_hz", name, 20.0f, 20000.0f, def, "Hz", "log", 0.0f};
}

// Q: how sharp. 0.707 is "as flat as possible"; high values ring.
inline ParamSpec qParam(float def = 0.707f, float min = 0.1f, float max = 30.0f) {
  return {"q", "Q (sharpness)", min, max, def, "", "log", 0.0f};
}

inline ParamSpec gainDbParam() {
  return {"gain_db", "Gain", -24.0f, 24.0f, 0.0f, "dB", "linear", 0.0f};
}

}  // namespace fx
