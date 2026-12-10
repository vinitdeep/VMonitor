#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace vmon {

struct WavData {
  uint32_t sampleRate = 0;
  std::vector<std::vector<float>> channels;  // de-interleaved, -1..1
};

// Reads PCM 16/24/32-bit, IEEE float 32-bit, plain or WAVE_FORMAT_EXTENSIBLE.
bool readWav(const std::string& path, WavData& out, std::string& err);

// Writes 16-bit PCM from interleaved samples.
bool writeWav16(const std::string& path, uint32_t sampleRate, int channels, const std::vector<int16_t>& interleaved);

// Writes float data as 16-bit PCM (clamped).
bool writeWavFloat(const std::string& path, uint32_t sampleRate, const std::vector<std::vector<float>>& channels);

}  // namespace vmon
