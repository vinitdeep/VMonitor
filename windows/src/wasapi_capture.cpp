#include "win_util.h"
// initguid must precede the headers whose GUIDs/PROPERTYKEYs this file defines.
#include <initguid.h>

#include "wasapi_capture.h"

#include <audioclient.h>
#include <avrt.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace vmon {

namespace {

template <typename T>
void safeRelease(T*& p) {
  if (p) {
    p->Release();
    p = nullptr;
  }
}

const char* audclntError(HRESULT hr) {
  switch (hr) {
    case AUDCLNT_E_DEVICE_IN_USE: return "device is in use by another exclusive-mode application";
    case AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED:
      return "exclusive mode is disabled for this device (Sound settings > device Properties > Advanced)";
    case AUDCLNT_E_UNSUPPORTED_FORMAT: return "format not supported";
    case AUDCLNT_E_BUFFER_SIZE_ERROR: return "buffer size not supported";
    case AUDCLNT_E_INVALID_DEVICE_PERIOD: return "invalid device period";
    case AUDCLNT_E_DEVICE_INVALIDATED: return "device was removed or disabled";
    case AUDCLNT_E_ENDPOINT_CREATE_FAILED: return "endpoint creation failed";
    case AUDCLNT_E_SERVICE_NOT_RUNNING: return "Windows Audio service is not running";
    case E_INVALIDARG: return "invalid argument";
    case E_ACCESSDENIED: return "access denied (check microphone privacy settings)";
    default: return "error";
  }
}

std::string hrMsg(const char* what, HRESULT hr) {
  return std::string(what) + " failed: " + audclntError(hr) + " (" + hrToString(hr) + ")";
}

IMMDeviceEnumerator* createEnumerator() {
  IMMDeviceEnumerator* en = nullptr;
  CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
  return en;
}

std::wstring friendlyName(IPropertyStore* ps) {
  PROPVARIANT v;
  PropVariantInit(&v);
  std::wstring name;
  if (SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR) name = v.pwszVal;
  PropVariantClear(&v);
  return name;
}

// Returns a CoTaskMem copy of the device's exclusive-mode format, or nullptr.
WAVEFORMATEX* deviceFormat(IPropertyStore* ps) {
  PROPVARIANT v;
  PropVariantInit(&v);
  WAVEFORMATEX* out = nullptr;
  if (SUCCEEDED(ps->GetValue(PKEY_AudioEngine_DeviceFormat, &v)) && v.vt == VT_BLOB &&
      v.blob.cbSize >= sizeof(WAVEFORMATEX)) {
    out = static_cast<WAVEFORMATEX*>(CoTaskMemAlloc(v.blob.cbSize));
    memcpy(out, v.blob.pBlobData, v.blob.cbSize);
  }
  PropVariantClear(&v);
  return out;
}

bool isFloatFormat(const WAVEFORMATEX* wf) {
  if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return true;
  if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
    auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
    return IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != 0;
  }
  return false;
}

bool toCaptureFormat(const WAVEFORMATEX* wf, CaptureFormat& out) {
  out.sampleRate = wf->nSamplesPerSec;
  out.channels = wf->nChannels;
  out.bytesPerFrame = wf->nBlockAlign;
  out.bytesPerSample = static_cast<uint16_t>(wf->wBitsPerSample / 8);
  out.validBits = wf->wBitsPerSample;
  if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE)
    out.validBits = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf)->Samples.wValidBitsPerSample;
  if (isFloatFormat(wf)) {
    if (wf->wBitsPerSample != 32) return false;
    out.kind = SampleKind::Float32;
    return true;
  }
  switch (wf->wBitsPerSample) {
    case 16: out.kind = SampleKind::Int16; return true;
    case 24: out.kind = SampleKind::Int24Packed; return true;
    case 32: out.kind = SampleKind::Int32; return true;
    default: return false;
  }
}

WAVEFORMATEXTENSIBLE makeFormat(uint32_t rate, uint16_t channels, DWORD mask, SampleKind kind, WORD validBits) {
  WAVEFORMATEXTENSIBLE f{};
  WORD bits = 16;
  switch (kind) {
    case SampleKind::Int16: bits = 16; break;
    case SampleKind::Int24Packed: bits = 24; break;
    case SampleKind::Int32:
    case SampleKind::Float32: bits = 32; break;
  }
  f.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
  f.Format.nChannels = channels;
  f.Format.nSamplesPerSec = rate;
  f.Format.wBitsPerSample = bits;
  f.Format.nBlockAlign = static_cast<WORD>(channels * bits / 8);
  f.Format.nAvgBytesPerSec = rate * f.Format.nBlockAlign;
  f.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
  f.Samples.wValidBitsPerSample = validBits ? validBits : bits;
  f.dwChannelMask = mask;
  f.SubFormat = kind == SampleKind::Float32 ? KSDATAFORMAT_SUBTYPE_IEEE_FLOAT : KSDATAFORMAT_SUBTYPE_PCM;
  return f;
}

DWORD defaultMask(uint16_t ch) {
  switch (ch) {
    case 1: return SPEAKER_FRONT_CENTER;
    case 2: return SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    default: return 0;
  }
}

}  // namespace

const char* sampleKindName(SampleKind k) {
  switch (k) {
    case SampleKind::Int16: return "int16";
    case SampleKind::Int32: return "int32";
    case SampleKind::Float32: return "float32";
    case SampleKind::Int24Packed: return "int24";
  }
  return "?";
}

std::vector<AudioDeviceInfo> listAudioDevices(bool flowRender) {
  std::vector<AudioDeviceInfo> out;
  IMMDeviceEnumerator* en = createEnumerator();
  if (!en) return out;
  const EDataFlow flow = flowRender ? eRender : eCapture;
  std::wstring defId;
  IMMDevice* def = nullptr;
  if (SUCCEEDED(en->GetDefaultAudioEndpoint(flow, eConsole, &def))) {
    LPWSTR id = nullptr;
    if (SUCCEEDED(def->GetId(&id))) {
      defId = id;
      CoTaskMemFree(id);
    }
    def->Release();
  }
  IMMDeviceCollection* col = nullptr;
  if (SUCCEEDED(en->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &col))) {
    UINT n = 0;
    col->GetCount(&n);
    for (UINT i = 0; i < n; ++i) {
      IMMDevice* d = nullptr;
      if (FAILED(col->Item(i, &d))) continue;
      AudioDeviceInfo info;
      LPWSTR id = nullptr;
      if (SUCCEEDED(d->GetId(&id))) {
        info.id = id;
        CoTaskMemFree(id);
      }
      IPropertyStore* ps = nullptr;
      if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps))) {
        info.name = friendlyName(ps);
        if (WAVEFORMATEX* wf = deviceFormat(ps)) {
          info.nativeChannels = wf->nChannels;
          info.nativeRate = wf->nSamplesPerSec;
          info.nativeBits = wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE
                                ? reinterpret_cast<WAVEFORMATEXTENSIBLE*>(wf)->Samples.wValidBitsPerSample
                                : wf->wBitsPerSample;
          CoTaskMemFree(wf);
        }
        ps->Release();
      }
      info.isDefault = info.id == defId;
      out.push_back(info);
      d->Release();
    }
    col->Release();
  }
  en->Release();
  return out;
}

WasapiCapture::WasapiCapture() = default;

WasapiCapture::~WasapiCapture() { close(); }

bool WasapiCapture::activate(std::string& err) {
  safeRelease(client_);
  HRESULT hr = device_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client_));
  if (FAILED(hr)) {
    err = hrMsg("IMMDevice::Activate", hr);
    return false;
  }
  return true;
}

bool WasapiCapture::open(const CaptureOptions& opts, std::string& err) {
  close();
  opts_ = opts;
  IMMDeviceEnumerator* en = createEnumerator();
  if (!en) {
    err = "cannot create MMDeviceEnumerator (is COM initialised?)";
    return false;
  }
  HRESULT hr;
  if (opts.deviceId.empty())
    hr = en->GetDefaultAudioEndpoint(opts.loopback ? eRender : eCapture, eConsole, &device_);
  else
    hr = en->GetDevice(opts.deviceId.c_str(), &device_);
  en->Release();
  if (FAILED(hr)) {
    err = hrMsg("get audio endpoint", hr);
    return false;
  }
  IPropertyStore* ps = nullptr;
  if (SUCCEEDED(device_->OpenPropertyStore(STGM_READ, &ps))) {
    deviceName_ = friendlyName(ps);
    deviceFormat_ = deviceFormat(ps);
    ps->Release();
  }
  if (!activate(err)) return false;

  REFERENCE_TIME defPeriod = 0, minPeriod = 0;
  client_->GetDevicePeriod(&defPeriod, &minPeriod);
  defaultPeriodMs_ = defPeriod / 10000.0;
  minPeriodMs_ = minPeriod / 10000.0;

  bool ok = false;
  if (opts.exclusive && !opts.loopback) {
    std::string exErr;
    ok = openExclusive(exErr);
    if (!ok) {
      if (!opts.allowSharedFallback) {
        err = exErr;
        return false;
      }
      warning_ = "Exclusive mode unavailable (" + exErr + "); using shared mode.";
      if (!activate(err)) return false;
    }
  }
  if (!ok && !openShared(err)) return false;

  HRESULT hr2 = client_->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(&capture_));
  if (FAILED(hr2)) {
    err = hrMsg("GetService(IAudioCaptureClient)", hr2);
    return false;
  }
  if (useEvent_) {
    event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    hr2 = client_->SetEventHandle(event_);
    if (FAILED(hr2)) {
      err = hrMsg("SetEventHandle", hr2);
      return false;
    }
  }
  REFERENCE_TIME lat = 0;
  if (SUCCEEDED(client_->GetStreamLatency(&lat))) streamLatencyMs_ = lat / 10000.0;
  UINT32 bf = 0;
  client_->GetBufferSize(&bf);
  bufferFrames_ = bf;
  return true;
}

bool WasapiCapture::openExclusive(std::string& err) {
  struct Layout {
    uint16_t ch;
    DWORD mask;
  };
  std::vector<Layout> layouts;
  auto* devFmt = static_cast<WAVEFORMATEX*>(deviceFormat_);
  if (devFmt) {
    DWORD mask = defaultMask(devFmt->nChannels);
    if (devFmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE)
      mask = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(devFmt)->dwChannelMask;
    layouts.push_back({devFmt->nChannels, mask});
  }
  for (uint16_t ch : {uint16_t(2), uint16_t(1), uint16_t(4), uint16_t(8)}) layouts.push_back({ch, defaultMask(ch)});
  layouts.push_back({2, 0});
  layouts.push_back({1, SPEAKER_FRONT_LEFT});

  struct Kind {
    SampleKind k;
    WORD valid;
  };
  const Kind kinds[] = {{SampleKind::Int16, 16}, {SampleKind::Int32, 24}, {SampleKind::Int32, 32},
                        {SampleKind::Float32, 32}, {SampleKind::Int24Packed, 24}};

  WAVEFORMATEXTENSIBLE chosen{};
  bool found = false;
  for (const Layout& l : layouts) {
    if (l.ch < opts_.minChannels) continue;
    for (const Kind& k : kinds) {
      WAVEFORMATEXTENSIBLE f = makeFormat(opts_.sampleRate, l.ch, l.mask, k.k, k.valid);
      if (client_->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &f.Format, nullptr) == S_OK) {
        chosen = f;
        found = true;
        break;
      }
    }
    if (found) break;
  }
  if (!found) {
    char buf[160];
    snprintf(buf, sizeof buf, "no exclusive-mode format at %u Hz with >= %u channels (device native: %u Hz, %u ch)",
             opts_.sampleRate, opts_.minChannels, devFmt ? (unsigned)devFmt->nSamplesPerSec : 0u,
             devFmt ? (unsigned)devFmt->nChannels : 0u);
    err = buf;
    return false;
  }

  REFERENCE_TIME defPeriod = 0, minPeriod = 0;
  client_->GetDevicePeriod(&defPeriod, &minPeriod);
  REFERENCE_TIME period =
      static_cast<REFERENCE_TIME>(std::llround(1e7 * opts_.periodFrames / static_cast<double>(opts_.sampleRate)));
  if (period < minPeriod) period = minPeriod;

  HRESULT hr = client_->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, period,
                                   &chosen.Format, nullptr);
  if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
    UINT32 frames = 0;
    client_->GetBufferSize(&frames);
    period = static_cast<REFERENCE_TIME>(std::llround(1e7 * frames / static_cast<double>(opts_.sampleRate)));
    if (!activate(err)) return false;
    hr = client_->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, period,
                             &chosen.Format, nullptr);
  }
  if (FAILED(hr)) {
    err = hrMsg("IAudioClient::Initialize(exclusive)", hr);
    return false;
  }
  toCaptureFormat(&chosen.Format, fmt_);
  UINT32 frames = 0;
  client_->GetBufferSize(&frames);
  periodFrames_ = frames;  // exclusive event mode: buffer == one period
  exclusive_ = true;
  useEvent_ = true;
  char buf[96];
  snprintf(buf, sizeof buf, "EXCLUSIVE event-driven, period %u frames (%.2f ms)", periodFrames_,
           1000.0 * periodFrames_ / fmt_.sampleRate);
  mode_ = buf;
  return true;
}

bool WasapiCapture::openShared(std::string& err) {
  WAVEFORMATEX* mix = nullptr;
  HRESULT hr = client_->GetMixFormat(&mix);
  if (FAILED(hr)) {
    err = hrMsg("GetMixFormat", hr);
    return false;
  }
  if (mix->nChannels < opts_.minChannels) {
    err = "device has only " + std::to_string(mix->nChannels) + " channel(s)";
    CoTaskMemFree(mix);
    return false;
  }
  exclusive_ = false;
  char buf[160];

  // Low-latency shared mode (Windows 10+): smaller engine period, only with the mix format.
  if (!opts_.loopback && mix->nSamplesPerSec == opts_.sampleRate) {
    IAudioClient3* c3 = nullptr;
    if (SUCCEEDED(client_->QueryInterface(__uuidof(IAudioClient3), reinterpret_cast<void**>(&c3)))) {
      UINT32 def = 0, fund = 0, mn = 0, mx = 0;
      if (SUCCEEDED(c3->GetSharedModeEnginePeriod(mix, &def, &fund, &mn, &mx)) && fund > 0) {
        UINT32 want = opts_.periodFrames;
        if (want < mn) want = mn;
        if (want > mx) want = mx;
        want = ((want + fund - 1) / fund) * fund;
        if (want > mx) want = mx;
        hr = c3->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, want, mix, nullptr);
        if (SUCCEEDED(hr)) {
          toCaptureFormat(mix, fmt_);
          periodFrames_ = want;
          useEvent_ = true;
          snprintf(buf, sizeof buf, "SHARED low-latency (IAudioClient3), engine period %u frames (%.2f ms)", want,
                   1000.0 * want / fmt_.sampleRate);
          mode_ = buf;
          c3->Release();
          CoTaskMemFree(mix);
          return true;
        }
      }
      c3->Release();
      std::string e2;
      if (!activate(e2)) {
        err = e2;
        CoTaskMemFree(mix);
        return false;
      }
    }
  }

  // Standard shared mode. Ask the engine to convert to the requested rate if needed.
  WAVEFORMATEXTENSIBLE conv{};
  const WAVEFORMATEX* use = mix;
  DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
  if (opts_.loopback) flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
  if (mix->nSamplesPerSec != opts_.sampleRate) {
    conv = makeFormat(opts_.sampleRate, mix->nChannels, defaultMask(mix->nChannels), SampleKind::Float32, 32);
    use = &conv.Format;
    flags |= AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    warning_ += (warning_.empty() ? "" : " ") + std::string("Windows mixer runs at ") +
                std::to_string(mix->nSamplesPerSec) +
                " Hz: Windows resamples to 48000 Hz. Set the device to 48000 Hz for lower latency.";
  }
  const REFERENCE_TIME bufferDur = 100000;  // 10 ms request; the engine may enlarge it
  hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, bufferDur, 0, use, nullptr);
  if (FAILED(hr) && opts_.loopback) {
    // Older Windows builds reject event callbacks on loopback streams: poll instead.
    std::string e2;
    if (!activate(e2)) {
      err = e2;
      CoTaskMemFree(mix);
      return false;
    }
    flags &= ~AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
    hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, bufferDur, 0, use, nullptr);
    useEvent_ = false;
  }
  if (FAILED(hr)) {
    err = hrMsg("IAudioClient::Initialize(shared)", hr);
    CoTaskMemFree(mix);
    return false;
  }
  toCaptureFormat(use, fmt_);
  REFERENCE_TIME defPeriod = 0, minPeriod = 0;
  client_->GetDevicePeriod(&defPeriod, &minPeriod);
  periodFrames_ = static_cast<uint32_t>(std::llround(defPeriod * fmt_.sampleRate / 1e7));
  snprintf(buf, sizeof buf, "SHARED%s, engine period ~%u frames (%.2f ms)", opts_.loopback ? " LOOPBACK" : "",
           periodFrames_, defPeriod / 10000.0);
  mode_ = buf;
  CoTaskMemFree(mix);
  return true;
}

bool WasapiCapture::startSilenceRender() {
  // A loopback stream delivers nothing while the endpoint is idle; playing silence keeps
  // the engine running so the transmitter always has a continuous clock.
  if (FAILED(device_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&renderClient_))))
    return false;
  WAVEFORMATEX* mix = nullptr;
  if (FAILED(renderClient_->GetMixFormat(&mix))) return false;
  HRESULT hr = renderClient_->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, mix, nullptr);
  CoTaskMemFree(mix);
  if (FAILED(hr)) return false;
  if (FAILED(renderClient_->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&render_)))) return false;
  return SUCCEEDED(renderClient_->Start());
}

bool WasapiCapture::start(Callback cb, std::string& err) {
  if (!client_ || !capture_) {
    err = "capture not open";
    return false;
  }
  cb_ = std::move(cb);
  stop_ = false;
  failed_ = false;
  if (opts_.loopback && !startSilenceRender()) warning_ += " (could not start silence keep-alive for loopback)";
  HRESULT hr = client_->Start();
  if (FAILED(hr)) {
    err = hrMsg("IAudioClient::Start", hr);
    return false;
  }
  thread_ = std::thread(&WasapiCapture::threadMain, this);
  return true;
}

void WasapiCapture::threadMain() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  DWORD taskIndex = 0;
  HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
  if (mmcss) AvSetMmThreadPriority(mmcss, AVRT_PRIORITY_CRITICAL);

  const DWORD waitMs = static_cast<DWORD>(
      std::max(2.0, 2.0 * 1000.0 * (periodFrames_ ? periodFrames_ : 480) / (double)fmt_.sampleRate));
  while (!stop_.load(std::memory_order_relaxed)) {
    if (useEvent_)
      WaitForSingleObject(event_, waitMs);
    else
      Sleep(1);

    UINT32 packet = 0;
    HRESULT hr = capture_->GetNextPacketSize(&packet);
    while (SUCCEEDED(hr) && packet > 0) {
      BYTE* data = nullptr;
      UINT32 frames = 0;
      DWORD flags = 0;
      UINT64 devPos = 0, qpcPos = 0;
      hr = capture_->GetBuffer(&data, &frames, &flags, &devPos, &qpcPos);
      if (hr == AUDCLNT_S_BUFFER_EMPTY) break;
      if (FAILED(hr)) break;
      CaptureChunk c;
      c.silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
      c.data = c.silent ? nullptr : data;
      c.frames = frames;
      c.discontinuity = (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0;
      c.devicePosition = devPos;
      c.qpcPosition100ns = (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) ? 0 : qpcPos;
      if (frames) cb_(c);
      capture_->ReleaseBuffer(frames);
      chunks_.fetch_add(1, std::memory_order_relaxed);
      hr = capture_->GetNextPacketSize(&packet);
    }
    if (FAILED(hr)) {
      failure_ = hrMsg("capture", hr);
      failed_ = true;
      break;
    }
    if (render_) {
      UINT32 total = 0, pad = 0;
      if (SUCCEEDED(renderClient_->GetBufferSize(&total)) && SUCCEEDED(renderClient_->GetCurrentPadding(&pad)) &&
          total > pad) {
        BYTE* d = nullptr;
        if (SUCCEEDED(render_->GetBuffer(total - pad, &d))) render_->ReleaseBuffer(total - pad, AUDCLNT_BUFFERFLAGS_SILENT);
      }
    }
  }
  if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
  CoUninitialize();
}

void WasapiCapture::stop() {
  stop_ = true;
  if (thread_.joinable()) thread_.join();
  if (client_) client_->Stop();
  if (renderClient_) renderClient_->Stop();
}

void WasapiCapture::close() {
  stop();
  safeRelease(render_);
  safeRelease(renderClient_);
  safeRelease(capture_);
  safeRelease(client_);
  safeRelease(device_);
  if (event_) {
    CloseHandle(event_);
    event_ = nullptr;
  }
  if (deviceFormat_) {
    CoTaskMemFree(deviceFormat_);
    deviceFormat_ = nullptr;
  }
  warning_.clear();
  mode_.clear();
}

}  // namespace vmon
