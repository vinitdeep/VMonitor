// V Monitor wire protocol (shared by the Windows transmitter and the Android receiver).
//
// Transport: UDP unicast only. All multi-byte fields are little-endian (x86/x64 and
// ARM64 Android are both little-endian, so structs are copied with memcpy).
// Never cast a receive buffer to these structs directly: copy into an aligned local.
//
//   Receiver --Hello (every 200 ms, carries receiver stats)--> Transmitter :47800
//   Transmitter --HelloAck (clock-sync echo)--> Receiver
//   Transmitter --Audio (one packet per block, e.g. 64 frames = 1.33 ms)--> Receiver :47801
//   Either side --Bye--> other side
//   Receiver --Discover (broadcast)--> :47800, every transmitter --Announce (unicast)--> Receiver
//
// A receiver that stops sending Hello is dropped by the transmitter after 3 s.
// See docs/PROTOCOL.md for the full description.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace vmon {

constexpr uint32_t kMagic = 0x4E4F4D56u;  // bytes "VMON"
constexpr uint8_t kProtocolVersion = 1;
constexpr uint16_t kDefaultServerPort = 47800;
constexpr uint16_t kDefaultClientPort = 47801;
constexpr size_t kMaxPacketBytes = 1400;   // stay below a typical 1500-byte MTU
constexpr int kMaxChannels = 2;
constexpr int kHelloIntervalMs = 200;
constexpr int kClientTimeoutMs = 3000;

enum class PacketType : uint8_t { Audio = 1, Hello = 2, HelloAck = 3, Bye = 4, Discover = 5, Announce = 6 };
enum class SampleFormat : uint8_t { PcmS16LE = 1 };

enum AudioFlags : uint16_t {
  kFlagDiscontinuity = 1u << 0,  // transmitter saw a capture glitch just before this block
  kFlagTestSignal = 1u << 1,     // payload is a generated tone/click, not the live input
};

enum class OutputRoute : uint8_t { Unknown = 0, Wired = 1, Bluetooth = 2, Speaker = 3, Usb = 4 };

#pragma pack(push, 1)
struct CommonHeader {
  uint32_t magic;
  uint8_t version;
  uint8_t type;     // PacketType
  uint16_t length;  // total packet length in bytes, header included
};

// Audio packet: AudioHeader followed by frameCount * channels int16 samples (interleaved).
// The payload is a contiguous span of frames [firstFrame, firstFrame + frameCount).
// With redundancy R > 0 the span also repeats the previous R blocks, so a single lost
// packet is recovered from the next one without any added latency on the sender.
struct AudioHeader {
  CommonHeader h;
  uint32_t seq;            // +1 per packet
  uint32_t streamId;       // random per transmitter session; receivers resync when it changes
  uint64_t firstFrame;     // sample counter of the first frame in the payload
  uint64_t captureTimeUs;  // transmitter clock: capture time of the first NEW frame
  uint64_t sendTimeUs;     // transmitter clock: when the packet was handed to the socket
  uint32_t sampleRate;
  uint16_t frameCount;     // frames in payload, redundant history included
  uint16_t newFrames;      // newest frames (tail of the payload) first sent in this packet
  uint8_t channels;        // 1 or 2
  uint8_t format;          // SampleFormat
  uint16_t flags;          // AudioFlags
};

// Receiver -> transmitter keep-alive. Also registers the receiver as a client and
// reports its statistics so the transmitter console can show every musician.
struct HelloPacket {
  CommonHeader h;
  uint32_t clientId;
  uint64_t clientTimeUs;  // receiver clock when sent (echoed back for clock sync)
  char name[32];          // NUL-terminated UTF-8
  uint32_t packetsReceived;
  uint32_t packetsLost;
  uint32_t packetsLate;
  uint32_t underruns;        // jitter buffer ran dry
  uint32_t xruns;            // audio device underruns reported by Oboe/AAudio
  uint32_t concealedFrames;  // frames replaced by concealment (lost data)
  float jitterBufferMs;      // average buffered audio ahead of the playhead
  float outputLatencyMs;     // Oboe/AAudio output path estimate (-1 = unknown)
  float networkJitterMs;     // RFC 3550 interarrival jitter
  float driftPpm;            // clock drift correction currently applied
  float rttMs;               // Hello/HelloAck round trip
  float transitMedianMs;     // one-way network transit (clock-sync estimate)
  uint32_t outputSampleRate;
  uint8_t outputRoute;  // OutputRoute
  uint8_t muted;
  uint8_t state;        // receiver state (see Android Engine::State)
  uint8_t reserved;
};

struct HelloAckPacket {
  CommonHeader h;
  uint32_t clientId;
  uint64_t echoClientTimeUs;  // HelloPacket::clientTimeUs
  uint64_t serverRecvTimeUs;  // transmitter clock when the Hello arrived
  uint64_t serverSendTimeUs;  // transmitter clock when this ack was sent
  uint32_t streamId;
  uint32_t sampleRate;
  uint8_t channels;
  uint8_t reserved[3];
  char serverName[32];
};

struct ByePacket {
  CommonHeader h;
  uint32_t clientId;
};

// Receiver -> broadcast address :47800. Asks every transmitter on the network to announce itself.
struct DiscoverPacket {
  CommonHeader h;
  uint32_t nonce;  // echoed in the Announce, so a receiver can match replies to its query
  uint32_t reserved;
};

// Transmitter -> the Discover's source address (unicast). Never sent unasked.
struct AnnouncePacket {
  CommonHeader h;
  uint32_t nonce;      // DiscoverPacket::nonce
  uint32_t streamId;   // same as in Audio packets; tells two transmitters on one PC apart
  uint32_t sampleRate;
  uint16_t serverPort;  // port to send Hello to (normally the Announce's source port)
  uint16_t framesPerPacket;
  uint8_t channels;
  uint8_t redundancy;
  uint8_t clientCount;  // receivers currently registered
  uint8_t flags;        // bit 0: sending a test signal, bit 1: latency measurement running
  char serverName[32];  // NUL-terminated UTF-8
};
#pragma pack(pop)

static_assert(sizeof(CommonHeader) == 8, "CommonHeader layout");
static_assert(sizeof(AudioHeader) == 52, "AudioHeader layout");
static_assert(sizeof(HelloPacket) == 108, "HelloPacket layout");
static_assert(sizeof(HelloAckPacket) == 80, "HelloAckPacket layout");
static_assert(sizeof(DiscoverPacket) == 16, "DiscoverPacket layout");
static_assert(sizeof(AnnouncePacket) == 60, "AnnouncePacket layout");

inline CommonHeader makeHeader(PacketType t, size_t length) {
  CommonHeader h;
  h.magic = kMagic;
  h.version = kProtocolVersion;
  h.type = static_cast<uint8_t>(t);
  h.length = static_cast<uint16_t>(length);
  return h;
}

// Validates magic/version/length and returns the packet type, or 0 if invalid.
inline uint8_t peekType(const void* data, size_t len) {
  if (len < sizeof(CommonHeader)) return 0;
  CommonHeader h;
  std::memcpy(&h, data, sizeof h);
  if (h.magic != kMagic || h.version != kProtocolVersion || h.length != len) return 0;
  return h.type;
}

inline void copyName(char (&dst)[32], const char* src) {
  std::memset(dst, 0, sizeof dst);
  if (src) std::strncpy(dst, src, sizeof dst - 1);
}

}  // namespace vmon
