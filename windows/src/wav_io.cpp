#include "wav_io.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace vmon {

namespace {
uint32_t rd32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
uint16_t rd16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | p[1] << 8); }
void wr32(FILE* f, uint32_t v) { fwrite(&v, 4, 1, f); }
void wr16(FILE* f, uint16_t v) { fwrite(&v, 2, 1, f); }
}  // namespace

bool readWav(const std::string& path, WavData& out, std::string& err) {
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) {
    err = "cannot open " + path;
    return false;
  }
  std::vector<uint8_t> d;
  fseek(f, 0, SEEK_END);
  const long size = ftell(f);
  fseek(f, 0, SEEK_SET);
  d.resize(size > 0 ? static_cast<size_t>(size) : 0);
  if (!d.empty() && fread(d.data(), 1, d.size(), f) != d.size()) {
    fclose(f);
    err = "read error";
    return false;
  }
  fclose(f);
  if (d.size() < 12 || memcmp(d.data(), "RIFF", 4) || memcmp(d.data() + 8, "WAVE", 4)) {
    err = "not a RIFF/WAVE file";
    return false;
  }
  uint16_t fmtTag = 0, ch = 0, bits = 0;
  uint32_t rate = 0;
  const uint8_t* data = nullptr;
  size_t dataLen = 0;
  size_t pos = 12;
  while (pos + 8 <= d.size()) {
    const uint8_t* c = d.data() + pos;
    const uint32_t len = rd32(c + 4);
    const size_t body = pos + 8;
    if (!memcmp(c, "fmt ", 4) && len >= 16 && body + 16 <= d.size()) {
      fmtTag = rd16(d.data() + body);
      ch = rd16(d.data() + body + 2);
      rate = rd32(d.data() + body + 4);
      bits = rd16(d.data() + body + 14);
      if (fmtTag == 0xFFFE && len >= 40) fmtTag = rd16(d.data() + body + 24);  // SubFormat GUID first word
    } else if (!memcmp(c, "data", 4)) {
      data = d.data() + body;
      dataLen = std::min<size_t>(len, d.size() - body);
    }
    pos = body + len + (len & 1);
  }
  if (!data || !ch || !rate) {
    err = "missing fmt or data chunk";
    return false;
  }
  if (!((fmtTag == 1 && (bits == 16 || bits == 24 || bits == 32)) || (fmtTag == 3 && bits == 32))) {
    err = "unsupported WAV format (tag " + std::to_string(fmtTag) + ", " + std::to_string(bits) + " bits)";
    return false;
  }
  const size_t bps = bits / 8;
  const size_t frames = dataLen / (bps * ch);
  out.sampleRate = rate;
  out.channels.assign(ch, std::vector<float>(frames));
  for (size_t i = 0; i < frames; ++i)
    for (size_t c = 0; c < ch; ++c) {
      const uint8_t* p = data + (i * ch + c) * bps;
      float v = 0;
      if (fmtTag == 3) {
        memcpy(&v, p, 4);
      } else if (bits == 16) {
        v = static_cast<int16_t>(rd16(p)) / 32768.0f;
      } else if (bits == 24) {
        const int32_t s = (int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24);
        v = static_cast<float>(s / 2147483648.0);
      } else {
        v = static_cast<float>(static_cast<int32_t>(rd32(p)) / 2147483648.0);
      }
      out.channels[c][i] = v;
    }
  return true;
}

bool writeWav16(const std::string& path, uint32_t sampleRate, int channels, const std::vector<int16_t>& s) {
  FILE* f = fopen(path.c_str(), "wb");
  if (!f) return false;
  const uint32_t dataBytes = static_cast<uint32_t>(s.size() * 2);
  fwrite("RIFF", 1, 4, f);
  wr32(f, 36 + dataBytes);
  fwrite("WAVEfmt ", 1, 8, f);
  wr32(f, 16);
  wr16(f, 1);
  wr16(f, static_cast<uint16_t>(channels));
  wr32(f, sampleRate);
  wr32(f, sampleRate * channels * 2);
  wr16(f, static_cast<uint16_t>(channels * 2));
  wr16(f, 16);
  fwrite("data", 1, 4, f);
  wr32(f, dataBytes);
  fwrite(s.data(), 2, s.size(), f);
  fclose(f);
  return true;
}

bool writeWavFloat(const std::string& path, uint32_t sampleRate, const std::vector<std::vector<float>>& ch) {
  if (ch.empty()) return false;
  const size_t frames = ch[0].size();
  std::vector<int16_t> s(frames * ch.size());
  for (size_t i = 0; i < frames; ++i)
    for (size_t c = 0; c < ch.size(); ++c) {
      float v = ch[c][i] * 32767.0f;
      if (v > 32767) v = 32767;
      if (v < -32768) v = -32768;
      s[i * ch.size() + c] = static_cast<int16_t>(std::lrint(v));
    }
  return writeWav16(path, sampleRate, static_cast<int>(ch.size()), s);
}

}  // namespace vmon
