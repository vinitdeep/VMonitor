#include "latency_analyzer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace vmon {

namespace {
constexpr double kPi = 3.14159265358979323846;
}

std::vector<float> makeChirp(double sampleRate, double durationMs, double f0, double f1, double amplitude) {
  const size_t n = static_cast<size_t>(sampleRate * durationMs / 1000.0);
  const double T = n / sampleRate;
  std::vector<float> out(n);
  for (size_t i = 0; i < n; ++i) {
    const double t = i / sampleRate;
    const double phase = 2.0 * kPi * (f0 * t + (f1 - f0) * t * t / (2.0 * T));
    const double w = 0.5 - 0.5 * std::cos(2.0 * kPi * i / (n - 1));
    out[i] = static_cast<float>(amplitude * w * std::sin(phase));
  }
  return out;
}

MatchResult findTemplate(const float* sig, size_t sigLen, const float* tpl, size_t tplLen, double minNcc) {
  MatchResult r;
  if (tplLen == 0 || sigLen < tplLen + 2) return r;
  double tplEnergy = 0;
  for (size_t k = 0; k < tplLen; ++k) tplEnergy += (double)tpl[k] * tpl[k];
  if (tplEnergy <= 0) return r;

  const size_t lags = sigLen - tplLen + 1;
  std::vector<double> corr(lags);
  size_t best = 0;
  double bestAbs = -1;
  for (size_t lag = 0; lag < lags; ++lag) {
    const float* s = sig + lag;
    double acc = 0;
    for (size_t k = 0; k < tplLen; ++k) acc += (double)s[k] * tpl[k];
    corr[lag] = acc;
    if (std::fabs(acc) > bestAbs) {
      bestAbs = std::fabs(acc);
      best = lag;
    }
  }
  double winEnergy = 0;
  for (size_t k = 0; k < tplLen; ++k) winEnergy += (double)sig[best + k] * sig[best + k];
  if (winEnergy <= 0) return r;
  r.ncc = corr[best] / std::sqrt(tplEnergy * winEnergy);

  // Parabolic interpolation of |corr| around the peak.
  double frac = 0;
  if (best > 0 && best + 1 < lags) {
    const double a = std::fabs(corr[best - 1]), b = std::fabs(corr[best]), c = std::fabs(corr[best + 1]);
    const double den = a - 2 * b + c;
    if (den < 0) frac = 0.5 * (a - c) / den;
    if (frac > 0.5) frac = 0.5;
    if (frac < -0.5) frac = -0.5;
  }
  r.lagFrames = best + frac;
  r.ok = std::fabs(r.ncc) >= minNcc;
  return r;
}

LatencyStats computeStats(std::vector<double> v) {
  LatencyStats s;
  if (v.empty()) return s;
  std::sort(v.begin(), v.end());
  s.count = v.size();
  auto rank = [&](double p) {
    size_t idx = static_cast<size_t>(std::ceil(p * v.size()));
    if (idx < 1) idx = 1;
    if (idx > v.size()) idx = v.size();
    return v[idx - 1];
  };
  s.min = v.front();
  s.max = v.back();
  s.median = rank(0.5);
  s.p95 = rank(0.95);
  s.p99 = rank(0.99);
  double sum = 0;
  for (double x : v) sum += x;
  s.mean = sum / v.size();
  double var = 0;
  for (double x : v) var += (x - s.mean) * (x - s.mean);
  s.stddev = v.size() > 1 ? std::sqrt(var / (v.size() - 1)) : 0;
  return s;
}

std::string formatStats(const LatencyStats& s) {
  char buf[256];
  snprintf(buf, sizeof buf, "n=%zu  median %.2f ms  p95 %.2f  p99 %.2f  min %.2f  max %.2f  mean %.2f  sd %.2f",
           s.count, s.median, s.p95, s.p99, s.min, s.max, s.mean, s.stddev);
  return buf;
}

}  // namespace vmon
