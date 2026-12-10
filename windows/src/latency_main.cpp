// vmon-latency: offline end-to-end latency analysis and analyzer self-test.
//
//   vmon-latency analyze rec.wav [--ref 1] [--ret 2] [--max-ms 400] [--csv out.csv]
//       rec.wav is a 2-channel recording made by ANY recorder: one channel = the source
//       signal (e.g. a splitter from the mixer feed into the PC), the other = the phone's
//       headphone output. Every click in the reference is located in the return channel.
//   vmon-latency make-clicks clicks.wav [--seconds 60] [--interval 0.5]
//       writes a chirp click track to play into the transmitter's input.
//   vmon-latency selftest
//       verifies the analyzer against synthetic recordings with a known delay.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

#include "latency_analyzer.h"
#include "wav_io.h"

using namespace vmon;

namespace {

struct AnalyzeResult {
  std::vector<double> latMs;
  std::vector<double> ncc;
  size_t onsets = 0, misses = 0;
};

// Reference onsets: first sample above 25% of the reference peak, at least 150 ms after the
// previous onset. Each onset's 11 ms reference window is then matched in the return channel.
AnalyzeResult analyzeChannels(const std::vector<float>& ref, const std::vector<float>& ret, double sr, double maxMs) {
  AnalyzeResult r;
  float peak = 0;
  for (float v : ref) peak = std::max(peak, std::fabs(v));
  if (peak <= 0) return r;
  const float thr = peak * 0.25f;
  const size_t refractory = static_cast<size_t>(0.15 * sr);
  const size_t pre = static_cast<size_t>(0.001 * sr), tplLen = static_cast<size_t>(0.011 * sr);
  const size_t search = static_cast<size_t>(maxMs / 1000.0 * sr);
  size_t last = 0;
  bool haveLast = false;
  for (size_t i = 0; i < ref.size(); ++i) {
    if (std::fabs(ref[i]) < thr) continue;
    if (haveLast && i - last < refractory) continue;
    last = i;
    haveLast = true;
    if (i < pre || i - pre + tplLen + search > ret.size() || i - pre + tplLen > ref.size()) continue;
    ++r.onsets;
    const size_t start = i - pre;
    const MatchResult m = findTemplate(ret.data() + start, search + tplLen, ref.data() + start, tplLen, 0.4);
    if (m.ok) {
      r.latMs.push_back(m.lagFrames * 1000.0 / sr);
      r.ncc.push_back(m.ncc);
    } else {
      ++r.misses;
    }
  }
  return r;
}

int cmdAnalyze(int argc, char** argv) {
  if (argc < 3) {
    fprintf(stderr, "usage: vmon-latency analyze rec.wav [--ref 1] [--ret 2] [--max-ms 400] [--csv out.csv]\n");
    return 2;
  }
  std::string path = argv[2], csv;
  int refCh = 1, retCh = 2;
  double maxMs = 400;
  for (int i = 3; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : "0"; };
    if (a == "--ref") refCh = atoi(next());
    else if (a == "--ret") retCh = atoi(next());
    else if (a == "--max-ms") maxMs = atof(next());
    else if (a == "--csv") csv = next();
  }
  WavData w;
  std::string err;
  if (!readWav(path, w, err)) {
    fprintf(stderr, "Error: %s\n", err.c_str());
    return 1;
  }
  if (refCh < 1 || retCh < 1 || refCh > (int)w.channels.size() || retCh > (int)w.channels.size()) {
    fprintf(stderr, "Error: file has %zu channel(s)\n", w.channels.size());
    return 1;
  }
  const AnalyzeResult r = analyzeChannels(w.channels[refCh - 1], w.channels[retCh - 1], w.sampleRate, maxMs);
  printf("%s: %u Hz, %.1f s, ref ch%d, return ch%d\n", path.c_str(), w.sampleRate,
         w.channels[0].size() / static_cast<double>(w.sampleRate), refCh, retCh);
  printf("clicks found %zu, matched %zu, misses %zu\n", r.onsets, r.latMs.size(), r.misses);
  if (!r.latMs.empty()) printf("END-TO-END LATENCY: %s\n", formatStats(computeStats(r.latMs)).c_str());
  if (!csv.empty()) {
    FILE* f = fopen(csv.c_str(), "w");
    if (f) {
      fprintf(f, "index,latency_ms,ncc\n");
      for (size_t i = 0; i < r.latMs.size(); ++i) fprintf(f, "%zu,%.4f,%.3f\n", i, r.latMs[i], r.ncc[i]);
      fclose(f);
      printf("wrote %s\n", csv.c_str());
    }
  }
  return r.latMs.empty() ? 1 : 0;
}

int cmdMakeClicks(int argc, char** argv) {
  if (argc < 3) {
    fprintf(stderr, "usage: vmon-latency make-clicks out.wav [--seconds 60] [--interval 0.5]\n");
    return 2;
  }
  double seconds = 60, interval = 0.5;
  for (int i = 3; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--seconds" && i + 1 < argc) seconds = atof(argv[++i]);
    else if (a == "--interval" && i + 1 < argc) interval = atof(argv[++i]);
  }
  const double sr = 48000;
  const std::vector<float> chirp = makeChirp(sr, 10.0, 300.0, 8000.0, 0.7);
  std::vector<std::vector<float>> ch(1, std::vector<float>(static_cast<size_t>(seconds * sr), 0.0f));
  for (double t = 0.5; t + 0.02 < seconds; t += interval) {
    const size_t s = static_cast<size_t>(t * sr);
    for (size_t k = 0; k < chirp.size(); ++k) ch[0][s + k] = chirp[k];
  }
  if (!writeWavFloat(argv[2], static_cast<uint32_t>(sr), ch)) {
    fprintf(stderr, "cannot write %s\n", argv[2]);
    return 1;
  }
  printf("wrote %s (%.0f s, chirp every %.2f s)\n", argv[2], seconds, interval);
  return 0;
}

// Simulates the phone path: delay (fractional), polarity flip, gain, one-pole low-pass and
// high-pass (DAC/headphone/coupling caps), and noise.
std::vector<float> simulatePath(const std::vector<float>& in, double sr, double delayMs, float gain, bool invert,
                                double noiseDb, unsigned seed) {
  std::vector<float> out(in.size(), 0.0f);
  const double d = delayMs / 1000.0 * sr;
  const size_t di = static_cast<size_t>(d);
  const double fr = d - di;
  for (size_t i = di + 1; i < in.size(); ++i)
    out[i] = static_cast<float>((1 - fr) * in[i - di] + fr * in[i - di - 1]);
  const double lp = std::exp(-2 * 3.14159265 * 16000 / sr), hp = std::exp(-2 * 3.14159265 * 40 / sr);
  double y = 0, x1 = 0, h = 0;
  std::mt19937 rng(seed);
  std::normal_distribution<double> noise(0.0, std::pow(10.0, noiseDb / 20.0));
  for (float& v : out) {
    y = (1 - lp) * v + lp * y;
    h = hp * (h + y - x1);
    x1 = y;
    v = static_cast<float>((invert ? -h : h) * gain + noise(rng));
  }
  return out;
}

int cmdSelftest() {
  const double sr = 48000;
  int failures = 0;
  // 1) Transmitter mode: the chirp position is known exactly, only the return is searched.
  {
    const std::vector<float> chirp = makeChirp(sr);
    const double delays[] = {3.217, 7.5, 9.731, 14.02, 48.666};
    for (double dly : delays) {
      std::vector<float> src(static_cast<size_t>(sr), 0.0f);
      const size_t at = 1000;
      for (size_t k = 0; k < chirp.size(); ++k) src[at + k] = chirp[k];
      const std::vector<float> ret = simulatePath(src, sr, dly, 0.3f, dly > 9, -60, 7);
      const size_t search = static_cast<size_t>(0.45 * sr);
      const MatchResult m = findTemplate(ret.data() + at, search + chirp.size(), chirp.data(), chirp.size(), 0.4);
      const double got = m.lagFrames * 1000.0 / sr;
      const bool ok = m.ok && std::fabs(got - dly) < 0.05;
      failures += !ok;
      printf("  tx-mode  delay %7.3f ms -> measured %7.3f ms (err %+.3f, ncc %+.2f) %s\n", dly, got, got - dly, m.ncc,
             ok ? "PASS" : "FAIL");
    }
  }
  // 2) WAV mode: analog reference + return recorded together, with per-click jitter.
  {
    const std::vector<float> chirp = makeChirp(sr, 10.0, 300.0, 8000.0, 0.7);
    std::vector<float> ref(static_cast<size_t>(20 * sr), 0.0f), ret(ref.size(), 0.0f);
    std::mt19937 rng(3);
    std::uniform_real_distribution<double> jit(-0.4, 0.4);
    std::vector<double> truth;
    for (double t = 0.5; t + 0.6 < 20; t += 0.5) {
      const size_t s = static_cast<size_t>(t * sr);
      for (size_t k = 0; k < chirp.size(); ++k) ref[s + k] = chirp[k];
      const double dly = 8.0 + jit(rng);
      truth.push_back(dly);
      std::vector<float> one(static_cast<size_t>(0.1 * sr), 0.0f);
      for (size_t k = 0; k < chirp.size(); ++k) one[k] = chirp[k];
      const std::vector<float> out = simulatePath(one, sr, dly, 0.5f, false, -200, 1);
      for (size_t k = 0; k < out.size(); ++k) ret[s + k] += out[k];
    }
    std::mt19937 rng2(9);
    std::normal_distribution<double> n(0.0, 0.001);
    for (float& v : ret) v += static_cast<float>(n(rng2));
    const AnalyzeResult r = analyzeChannels(ref, ret, sr, 400);
    double maxErr = 0;
    const size_t cnt = std::min(r.latMs.size(), truth.size());
    for (size_t i = 0; i < cnt; ++i) maxErr = std::max(maxErr, std::fabs(r.latMs[i] - truth[i]));
    const bool ok = r.latMs.size() == truth.size() && maxErr < 0.05;
    failures += !ok;
    printf("  wav-mode %zu clicks, matched %zu, max error %.4f ms -> %s\n", truth.size(), r.latMs.size(), maxErr,
           ok ? "PASS" : "FAIL");
    printf("           measured: %s\n", formatStats(computeStats(r.latMs)).c_str());
    printf("           truth   : %s\n", formatStats(computeStats(truth)).c_str());
  }
  printf(failures ? "SELFTEST FAILED (%d)\n" : "SELFTEST PASSED\n", failures);
  return failures ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
  const std::string cmd = argc > 1 ? argv[1] : "";
  if (cmd == "analyze") return cmdAnalyze(argc, argv);
  if (cmd == "make-clicks") return cmdMakeClicks(argc, argv);
  if (cmd == "selftest") return cmdSelftest();
  printf(
      "vmon-latency - end-to-end latency analysis\n"
      "  vmon-latency analyze rec.wav [--ref 1] [--ret 2] [--max-ms 400] [--csv out.csv]\n"
      "  vmon-latency make-clicks clicks.wav [--seconds 60] [--interval 0.5]\n"
      "  vmon-latency selftest\n"
      "For live measurement use: vmon-tx --measure --return-channel <n>\n");
  return cmd.empty() ? 0 : 2;
}
