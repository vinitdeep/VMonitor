// WASAPI capture: exclusive-mode, event-driven, MMCSS "Pro Audio" thread.
// Falls back to shared mode (IAudioClient3 low-latency engine period when the mix format
// already runs at the requested rate) if exclusive mode is unavailable.
#pragma once

#include "win_util.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <vector>

struct IMMDevice;
struct IAudioClient;
struct IAudioCaptureClient;
struct IAudioRenderClient;

namespace vmon {

struct AudioDeviceInfo {
  std::wstring id;
  std::wstring name;
  bool isDefault = false;
  int nativeChannels = 0;      // device (exclusive-mode) format
  uint32_t nativeRate = 0;
  int nativeBits = 0;
};

// flowRender = false lists capture endpoints, true lists render endpoints (for loopback).
std::vector<AudioDeviceInfo> listAudioDevices(bool flowRender);

enum class SampleKind { Int16, Int32, Float32, Int24Packed };  // Int32 also covers 24-in-32

struct CaptureFormat {
  uint32_t sampleRate = 0;
  uint16_t channels = 0;
  SampleKind kind = SampleKind::Int16;
  uint16_t bytesPerSample = 2;
  uint16_t bytesPerFrame = 0;
  uint16_t validBits = 16;
};

const char* sampleKindName(SampleKind k);

inline float sampleToFloat(const uint8_t* p, SampleKind k) {
  switch (k) {
    case SampleKind::Int16: {
      int16_t v;
      memcpy(&v, p, 2);
      return v / 32768.0f;
    }
    case SampleKind::Int32: {
      int32_t v;
      memcpy(&v, p, 4);
      return static_cast<float>(v / 2147483648.0);
    }
    case SampleKind::Float32: {
      float v;
      memcpy(&v, p, 4);
      return v;
    }
    case SampleKind::Int24Packed: {
      const int32_t v = (int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24);
      return static_cast<float>(v / 2147483648.0);
    }
  }
  return 0.0f;
}

inline int16_t sampleToInt16(const uint8_t* p, SampleKind k) {
  int32_t v32;
  switch (k) {
    case SampleKind::Int16: {
      int16_t v;
      memcpy(&v, p, 2);
      return v;
    }
    case SampleKind::Int32:
      memcpy(&v32, p, 4);
      break;
    case SampleKind::Int24Packed:
      v32 = (int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24);
      break;
    case SampleKind::Float32: {
      float f;
      memcpy(&f, p, 4);
      float s = f * 32768.0f;
      if (s > 32767.0f) s = 32767.0f;
      if (s < -32768.0f) s = -32768.0f;
      return static_cast<int16_t>(lrintf(s));
    }
    default:
      return 0;
  }
  // Round 32-bit to 16-bit with saturation.
  const int64_t r = ((int64_t)v32 + 0x8000) >> 16;
  return static_cast<int16_t>(r > 32767 ? 32767 : (r < -32768 ? -32768 : r));
}

struct CaptureOptions {
  std::wstring deviceId;        // empty = default endpoint
  bool loopback = false;        // capture what a render endpoint is playing (shared mode only)
  bool exclusive = true;
  bool allowSharedFallback = true;
  uint32_t sampleRate = 48000;
  uint32_t periodFrames = 64;   // requested device period (rounded up to the device minimum)
  uint16_t minChannels = 1;     // highest channel index needed + 1
};

struct CaptureChunk {
  const uint8_t* data = nullptr;  // interleaved device frames (nullptr when silent)
  uint32_t frames = 0;
  bool silent = false;
  bool discontinuity = false;
  uint64_t devicePosition = 0;     // frames
  uint64_t qpcPosition100ns = 0;   // capture time of the first frame (0 = unknown)
};

class WasapiCapture {
 public:
  using Callback = std::function<void(const CaptureChunk&)>;

  WasapiCapture();
  ~WasapiCapture();

  bool open(const CaptureOptions& opts, std::string& err);
  bool start(Callback cb, std::string& err);
  void stop();
  void close();

  const CaptureFormat& format() const { return fmt_; }
  bool exclusive() const { return exclusive_; }
  uint32_t periodFrames() const { return periodFrames_; }
  uint32_t bufferFrames() const { return bufferFrames_; }
  double streamLatencyMs() const { return streamLatencyMs_; }
  double minPeriodMs() const { return minPeriodMs_; }
  double defaultPeriodMs() const { return defaultPeriodMs_; }
  const std::wstring& deviceName() const { return deviceName_; }
  const std::string& modeDescription() const { return mode_; }
  const std::string& warning() const { return warning_; }

  bool failed() const { return failed_.load(); }
  std::string failure() const { return failure_; }
  uint64_t chunks() const { return chunks_.load(std::memory_order_relaxed); }

 private:
  bool activate(std::string& err);
  bool openExclusive(std::string& err);
  bool openShared(std::string& err);
  bool startSilenceRender();
  void threadMain();

  CaptureOptions opts_;
  IMMDevice* device_ = nullptr;
  IAudioClient* client_ = nullptr;
  IAudioCaptureClient* capture_ = nullptr;
  IAudioClient* renderClient_ = nullptr;  // loopback keep-alive (plays silence)
  IAudioRenderClient* render_ = nullptr;
  HANDLE event_ = nullptr;
  bool useEvent_ = true;

  CaptureFormat fmt_;
  bool exclusive_ = false;
  uint32_t periodFrames_ = 0;
  uint32_t bufferFrames_ = 0;
  double streamLatencyMs_ = 0;
  double minPeriodMs_ = 0;
  double defaultPeriodMs_ = 0;
  std::wstring deviceName_;
  std::string mode_;
  std::string warning_;
  void* deviceFormat_ = nullptr;  // WAVEFORMATEX* from PKEY_AudioEngine_DeviceFormat (CoTaskMem)

  Callback cb_;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::atomic<bool> failed_{false};
  std::string failure_;
  std::atomic<uint64_t> chunks_{0};
};

}  // namespace vmon
