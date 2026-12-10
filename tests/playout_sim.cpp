// Offline simulation of the Android receiver's playout (the real JitterBuffer + Playout code,
// compiled for the PC). A transmitter with a drifting sample clock sends 64-frame packets of a
// 1 kHz sine through a simulated network (base delay, exponential jitter, FIFO queueing,
// random loss, periodic Wi-Fi stalls, connection drops) to an output device that pulls fixed
// bursts. Reports buffer latency percentiles, underruns, concealment, audible glitches and the
// drift estimate against the known truth.
//
// This validates the algorithm. It does not replace measuring a real phone on real Wi-Fi.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <random>
#include <vector>

#include "jitter_buffer.h"
#include "playout.h"

using namespace vmon;

struct Scenario {
  const char* name;
  double driftPpm;      // transmitter clock error (true)
  double baseMs;        // fixed network delay
  double jitterMs;      // mean of exponential extra delay
  double lossPct;       // random packet loss
  double spikeEverySec; // Wi-Fi stall period (0 = none)
  double spikeMs;       // stall length: packets queue until it ends
  int redundancy;
  int mode;
  int burst;            // output callback size (frames)
  int outRate;
  double dropAtSec = 0, dropSec = 0;  // connection outage
  double seconds = 60;
};

struct Result {
  double p50 = 0, p95 = 0, p99 = 0, max = 0;
  uint64_t underruns = 0, concealed = 0, skips = 0, losses = 0, late = 0, lost = 0;
  int glitches = 0;
  double drift = 0;
  bool finite = true;
};

static double pct(std::vector<double>& v, double p) {
  if (v.empty()) return 0;
  size_t i = static_cast<size_t>(std::ceil(p * v.size()));
  i = std::clamp<size_t>(i, 1, v.size());
  return v[i - 1];
}

Result run(const Scenario& sc, unsigned seed) {
  const double txNominal = 48000, txTrue = txNominal * (1 + sc.driftPpm * 1e-6);
  const int fpp = 64, R = sc.redundancy;
  std::mt19937 rng(seed);
  std::exponential_distribution<double> jit(1.0 / std::max(sc.jitterMs, 1e-6));
  std::uniform_real_distribution<double> uni(0, 1);

  auto pcmAt = [&](int64_t f) {
    return static_cast<int16_t>(std::lrint(16384.0 * std::sin(2 * 3.14159265358979 * 1000.0 * f / txNominal)));
  };

  // Packet arrivals (FIFO, like a Wi-Fi queue).
  struct Pkt { double arrival; int64_t first; int frames; int64_t newStart; };
  std::vector<Pkt> pkts;
  const int64_t total = static_cast<int64_t>(sc.seconds * txTrue / fpp);
  double prevArr = 0;
  uint64_t lostPk = 0;
  for (int64_t k = 0; k < total; ++k) {
    const double tCap = (k + 1) * fpp / txTrue;  // last frame of the block captured
    if (sc.dropSec > 0 && tCap >= sc.dropAtSec && tCap < sc.dropAtSec + sc.dropSec) continue;
    if (uni(rng) * 100 < sc.lossPct) { ++lostPk; continue; }
    double arr = tCap + (sc.baseMs + (sc.jitterMs > 0 ? jit(rng) : 0)) / 1000.0;
    if (sc.spikeEverySec > 0) {
      const double phase = std::fmod(tCap, sc.spikeEverySec);
      const double start = sc.spikeEverySec - sc.spikeMs / 1000.0;
      if (phase >= start) arr = std::max(arr, tCap - phase + sc.spikeEverySec + sc.baseMs / 1000.0);
    }
    arr = std::max(arr, prevArr);
    prevArr = arr;
    const int64_t newStart = k * fpp;
    const int hist = static_cast<int>(std::min<int64_t>(R, k));
    pkts.push_back({arr, newStart - hist * fpp, (hist + 1) * fpp, newStart});
  }

  JitterBuffer jb;
  Playout po;
  po.setOutputRate(sc.outRate);
  po.resetStream(txNominal);
  std::vector<int16_t> payload(4 * fpp * 2);
  std::vector<float> out(sc.burst * 2);
  std::vector<double> lat;
  Result res;
  res.lost = lostPk;
  size_t next = 0;
  double lastArrival = -1;
  const int64_t callbacks = static_cast<int64_t>(sc.seconds * sc.outRate / sc.burst);
  float p2 = 0, p1 = 0;
  int clean = 0;
  for (int64_t j = 0; j < callbacks; ++j) {
    const double now = static_cast<double>(j) * sc.burst / sc.outRate;
    while (next < pkts.size() && pkts[next].arrival <= now) {
      const Pkt& p = pkts[next++];
      for (int f = 0; f < p.frames; ++f) payload[f] = pcmAt(p.first + f);
      int64_t floor = po.readFloor();
      if (floor < 0) floor = std::max<int64_t>(0, jb.newestEnd() - JitterBuffer::kCapacity / 2);
      auto wr = jb.write(p.first, payload.data(), p.frames, 1, floor, p.newStart);
      if (p.newStart + fpp <= floor) ++res.late;
      (void)wr;
      lastArrival = p.arrival;
    }
    const bool flowing = lastArrival >= 0 && now - lastArrival < 0.2;
    po.render(jb, flowing, sc.mode, 0.5f, out.data(), sc.burst, 2);
    for (int i = 0; i < sc.burst; ++i) {
      const float x = out[2 * i];
      if (!std::isfinite(x)) res.finite = false;
      const float d2 = std::fabs(x - 2 * p1 + p2);
      if (now > 1.0) {
        if (d2 > 0.012f) {
          if (clean > 480) ++res.glitches;  // a new audible event after >= 10 ms clean
          clean = 0;
        } else {
          ++clean;
        }
      }
      p2 = p1;
      p1 = x;
    }
    // Buffer latency: how long ago the frame now being played was captured.
    if (po.playing() && !po.starving() && now > 5.0) lat.push_back((now - po.readPosition() / txTrue) * 1000.0);
  }
  std::sort(lat.begin(), lat.end());
  res.p50 = pct(lat, 0.5);
  res.p95 = pct(lat, 0.95);
  res.p99 = pct(lat, 0.99);
  res.max = lat.empty() ? 0 : lat.back();
  res.underruns = po.underruns.load();
  res.concealed = po.concealed.load();
  res.skips = po.skips.load();
  res.losses = po.signalLosses.load();
  res.drift = po.driftPpm.load();
  return res;
}

int main() {
  const Scenario scenarios[] = {
      // name                         drift  base jit  loss spkEv spkMs R mode burst rate
      {"Wired-like LAN, ultra-low", +50, 0.5, 0.1, 0.0, 0, 0, 1, kUltraLow, 96, 48000},
      {"Wired-like LAN, balanced", +50, 0.5, 0.1, 0.0, 0, 0, 1, kBalanced, 96, 48000},
      {"Good 5 GHz Wi-Fi, ultra-low", -80, 1.5, 0.6, 0.1, 10, 12, 1, kUltraLow, 192, 48000},
      {"Good 5 GHz Wi-Fi, balanced", -80, 1.5, 0.6, 0.1, 10, 12, 1, kBalanced, 192, 48000},
      {"Good 5 GHz Wi-Fi, stable", -80, 1.5, 0.6, 0.1, 10, 12, 1, kStable, 192, 48000},
      {"Busy Wi-Fi, balanced", +120, 2.0, 2.0, 1.0, 3, 35, 1, kBalanced, 192, 48000},
      {"Busy Wi-Fi, stable", +120, 2.0, 2.0, 1.0, 3, 35, 1, kStable, 192, 48000},
      {"1% loss, no redundancy", +30, 1.0, 0.3, 1.0, 0, 0, 0, kBalanced, 192, 48000},
      {"1% loss, redundancy 1", +30, 1.0, 0.3, 1.0, 0, 0, 1, kBalanced, 192, 48000},
      {"44.1 kHz phone (SRC path)", +40, 1.0, 0.3, 0.0, 0, 0, 1, kBalanced, 192, 44100},
      {"2 s outage at 20 s", +40, 1.0, 0.3, 0.0, 0, 0, 1, kBalanced, 192, 48000, 20.0, 2.0},
  };
  printf("Playout simulation (real JitterBuffer + Playout code), 60 s each, latency = buffer only (excludes\n"
         "Windows capture and Android output path). Latency percentiles exclude the first 5 s.\n\n");
  printf("%-30s %6s %6s %6s %6s | %5s %6s %5s %4s %4s %5s | %8s %8s\n", "scenario", "p50", "p95", "p99", "max",
         "under", "concl", "glit", "skip", "lost", "late", "drift", "truth");
  int fail = 0;
  for (const Scenario& sc : scenarios) {
    const Result r = run(sc, 12345);
    const bool driftOk = sc.dropSec > 0 || std::fabs(r.drift - sc.driftPpm) < 15.0;
    if (!r.finite || !driftOk) ++fail;
    printf("%-30s %6.2f %6.2f %6.2f %6.2f | %5llu %6llu %5d %4llu %4llu %5llu | %+8.1f %+8.1f %s%s\n", sc.name, r.p50,
           r.p95, r.p99, r.max, (unsigned long long)r.underruns, (unsigned long long)r.concealed, r.glitches,
           (unsigned long long)r.skips, (unsigned long long)r.losses, (unsigned long long)r.late, r.drift, sc.driftPpm,
           r.finite ? "" : " NaN!", driftOk ? "" : " DRIFT?");
  }
  printf("\nColumns: under = buffer underrun events, concl = concealed frames (lost data), glit = audible\n"
         "discontinuities, skip = forward jumps, lost = signal-loss events, late = packets arriving after playback.\n");
  printf(fail ? "\nSIMULATION CHECKS FAILED (%d)\n" : "\nSIMULATION CHECKS PASSED (output finite, drift tracked within 15 ppm)\n",
         fail);
  return fail ? 1 : 0;
}
