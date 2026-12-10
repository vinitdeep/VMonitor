// Click generation and template matching for end-to-end latency measurement.
//
// The test signal is a Hann-windowed linear chirp (300 Hz -> 8 kHz, 10 ms). A chirp has a
// single sharp autocorrelation peak, so the arrival time can be located to a fraction of a
// sample even after the phone's DAC/headphone amp filters or inverts it, whereas a tonal
// burst has several near-equal correlation peaks one cycle apart.
#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace vmon {

std::vector<float> makeChirp(double sampleRate, double durationMs = 10.0, double f0 = 300.0, double f1 = 8000.0,
                             double amplitude = 0.5);

struct MatchResult {
  bool ok = false;
  double lagFrames = 0;  // sub-sample position of the template inside the signal
  double ncc = 0;        // normalised correlation at the peak (-1..1); sign = polarity
};

// Finds the best match of `tpl` in `sig` (unnormalised correlation peak, parabolic
// refinement). The match is rejected when |ncc| < minNcc.
MatchResult findTemplate(const float* sig, size_t sigLen, const float* tpl, size_t tplLen, double minNcc = 0.5);

struct LatencyStats {
  size_t count = 0;
  double min = 0, median = 0, p95 = 0, p99 = 0, max = 0, mean = 0, stddev = 0;
};

// Exact order statistics (nearest-rank) of a list of latencies in ms.
LatencyStats computeStats(std::vector<double> values);

std::string formatStats(const LatencyStats& s);

}  // namespace vmon
