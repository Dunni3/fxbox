#include "fx/response.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <vector>

#include <nlohmann/json.hpp>

#include "fx/denormals.h"
#include "fx/filter_effect.h"

namespace fx {

using nlohmann::json;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr size_t kSparseAbove = 40;  // 32 FIR taps stay a plain list

void putPoly(json& section, const char* key, const std::vector<double>& p) {
  if (p.size() <= kSparseAbove) {
    section[key] = p;
    return;
  }
  json sparse = json::array();
  for (size_t i = 0; i < p.size(); ++i) {
    if (p[i] != 0.0) sparse.push_back({i, p[i]});
  }
  section[std::string(key) + "_length"] = p.size();
  section[std::string(key) + "_sparse"] = sparse;
}

double toDb(double linear) { return 20.0 * std::log10(std::max(linear, 1e-15)); }

}  // namespace

json responseJson(const Preset& preset, const ResponseOptions& o) {
  if (o.points < 1 || !(o.fMinHz > 0.0) || !(o.fMaxHz >= o.fMinHz) || !(o.sampleRate > 0.0)) {
    throw PresetError("response: bad frequency range or point count");
  }
  Chain chain = buildChain(preset);

  std::vector<double> freqs(static_cast<size_t>(o.points));
  for (int i = 0; i < o.points; ++i) {
    const double t = o.points == 1 ? 0.0 : static_cast<double>(i) / (o.points - 1);
    freqs[static_cast<size_t>(i)] = o.fMinHz * std::pow(o.fMaxHz / o.fMinHz, t);
  }

  // --- Described: what each effect says it is ---
  json chainJson = json::array();
  FilterDescription whole;
  bool allDescribed = true;
  for (int i = 0; i < chain.size(); ++i) {
    const Effect& e = chain.at(i);
    json params = json::object();
    for (int p = 0; p < e.numParams(); ++p) {
      params[e.info().params[static_cast<size_t>(p)].id] = e.getParam(p);
    }
    json item = {{"effect", e.info().id}, {"params", params}};
    if (const auto* f = dynamic_cast<const FilterEffect*>(&e)) {
      const FilterDescription d = f->describe(o.sampleRate);
      json sections = json::array();
      for (const auto& s : d.sections) {
        json sj = json::object();
        putPoly(sj, "b", s.b);
        putPoly(sj, "a", s.a);
        sections.push_back(std::move(sj));
        whole.sections.push_back(s);
      }
      item["described"] = true;
      item["stable"] = isStable(d);
      item["sections"] = std::move(sections);
    } else {
      item["described"] = false;
      allDescribed = false;
    }
    chainJson.push_back(std::move(item));
  }

  json out = {{"sample_rate", o.sampleRate},
              {"chain", std::move(chainJson)},
              {"freq_hz", freqs},
              {"described", allDescribed},
              {"gain_db", nullptr},
              {"phase_rad", nullptr}};
  if (allDescribed) {
    std::vector<double> gain, phase;
    for (double f : freqs) {
      const std::complex<double> h = responseAt(whole, 2.0 * kPi * f / o.sampleRate);
      gain.push_back(toDb(std::abs(h)));
      phase.push_back(std::arg(h));
    }
    out["gain_db"] = gain;
    out["phase_rad"] = phase;
  }

  // --- Measured: a click through the real code ---
  if (o.measure) {
    const int block = 128;
    const int chunk = std::max(block, static_cast<int>(o.sampleRate) / block * block);  // about 1 s
    const auto maxFrames = static_cast<size_t>(std::max(1.0, o.maxSeconds) * o.sampleRate);
    chain.prepare(o.sampleRate, block, 1);
    const ScopedFlushDenormals ftz;
    std::vector<float> h;
    double peak = 0.0, tailPeak = 0.0;
    bool complete = false;
    while (!complete && h.size() < maxFrames) {
      const size_t start = h.size();
      h.resize(start + static_cast<size_t>(chunk), 0.0f);
      if (start == 0) h[0] = 1.0f;
      for (size_t pos = start; pos < h.size(); pos += block) {
        float* p = h.data() + pos;
        chain.process(&p, 1, block);
      }
      tailPeak = 0.0;
      for (size_t i = start; i < h.size(); ++i) {
        tailPeak = std::max(tailPeak, static_cast<double>(std::fabs(h[i])));
      }
      peak = std::max(peak, tailPeak);
      // Done once a whole chunk after the first is 140 dB below the loudest sample.
      complete = start > 0 && tailPeak <= 1e-7 * peak;
    }
    std::vector<double> gain, phase;
    for (double f : freqs) {
      const std::complex<double> rot = std::polar(1.0, -2.0 * kPi * f / o.sampleRate);
      std::complex<double> acc = 0.0, phasor = 1.0;
      for (size_t n = 0; n < h.size(); ++n) {
        acc += static_cast<double>(h[n]) * phasor;
        phasor *= rot;
        if ((n & 1023) == 1023) phasor /= std::abs(phasor);
      }
      gain.push_back(toDb(std::abs(acc)));
      phase.push_back(std::arg(acc));
    }
    out["measured"] = {{"gain_db", gain},
                       {"phase_rad", phase},
                       {"impulse_frames", h.size()},
                       {"tail_db", peak > 0.0 ? toDb(tailPeak / peak) : -300.0},
                       {"complete", complete}};
  }
  return out;
}

}  // namespace fx
