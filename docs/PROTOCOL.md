# VMON wire protocol, version 1

Source of truth: [`common/vmon_protocol.h`](../common/vmon_protocol.h) (compile-time size checks included).

## Transport

- UDP unicast over IPv4 only. No TCP, no HTTP, no multicast (multicast is unreliable and slow on Wi-Fi).
  The one exception is discovery: a receiver may send a 16-byte Discover to a broadcast address.
- Transmitter listens on **47800**. Receivers bind **47801** (any port works: the transmitter replies to
  the Hello's source address).
- All fields little-endian. Packed structs are copied with `memcpy`, never cast from the receive buffer.
- Max packet 1400 bytes (no IP fragmentation on a 1500-byte MTU).

## Packet types

Every packet starts with an 8-byte common header:

| Offset | Type | Field |
|---|---|---|
| 0 | u32 | magic `0x4E4F4D56` ("VMON") |
| 4 | u8 | version = 1 |
| 5 | u8 | type: 1 Audio, 2 Hello, 3 HelloAck, 4 Bye, 5 Discover, 6 Announce |
| 6 | u16 | total packet length in bytes |

Packets with a wrong magic, version or length are dropped.

### Audio (transmitter → receiver), 52-byte header + PCM

| Field | Meaning |
|---|---|
| `u32 seq` | +1 per packet (loss/reorder detection) |
| `u32 streamId` | random per transmitter session; a new id makes receivers resynchronise |
| `u64 firstFrame` | sample counter of the first frame in the payload |
| `u64 captureTimeUs` | transmitter clock: capture time of the first *new* frame (from the WASAPI device timestamp) |
| `u64 sendTimeUs` | transmitter clock: time the packet was handed to the socket |
| `u32 sampleRate` | 48000 normally |
| `u16 frameCount` | frames in the payload, redundant history included |
| `u16 newFrames` | frames at the tail of the payload sent for the first time |
| `u8 channels` | 1 or 2 |
| `u8 format` | 1 = signed 16-bit PCM, interleaved |
| `u16 flags` | bit 0: capture discontinuity before this block; bit 1: generated test signal |

Payload: `frameCount × channels` int16 samples. With redundancy *R*, the payload holds the previous *R*
blocks followed by the new block. A receiver writes every frame at index `firstFrame + i` into its
sample-indexed jitter buffer, so a lost packet's audio is recovered from the next packet, and
duplicates are harmless.

### Hello (receiver → transmitter), 108 bytes, every 200 ms

Registers the receiver and carries its statistics: `clientId`, `clientTimeUs` (for clock sync), name,
packets received/lost/late, buffer underruns, device xruns, concealed frames, jitter-buffer ms,
output-latency ms, network jitter ms, drift ppm, RTT ms, transit median ms, output sample rate, output
route (0 unknown, 1 wired, 2 Bluetooth, 3 speaker, 4 USB), muted, state.

A receiver that sends no Hello for **3 s** is dropped. Receivers given with `--client` are never dropped.

### HelloAck (transmitter → receiver), 80 bytes

Echoes `clientTimeUs`, plus the transmitter's receive and send times (`t1`, `t2`) for NTP-style clock
sync, stream id, sample rate, channels and transmitter name.

The receiver computes the offset from the round trip with the smallest RTT among the last 32
(`offset = ((t1 − t0) + (t2 − t3)) / 2`). That gives one-way transit and capture→arrival estimates. It's only
a diagnostic; playout timing never depends on it.

### Bye, 16 bytes

Either side, on clean shutdown. The transmitter forgets the client immediately.

### Discover (receiver → broadcast :47800), 16 bytes

`u32 nonce`, `u32 reserved`. Sent to 255.255.255.255 and to the subnet broadcast address of every local
IPv4 interface (and optionally straight to a known IP, for access points that drop broadcasts), three
times 350 ms apart, because Wi-Fi sends broadcasts without retries. On Android, Wi-Fi/Ethernet networks
each get a socket bound to that network; one unbound socket covers USB tethering.

### Announce (transmitter → the Discover's source, unicast), 60 bytes

| Field | Meaning |
|---|---|
| `u32 nonce` | copied from the Discover |
| `u32 streamId` | same id as in Audio packets (tells transmitters apart; one PC answers once per address it was reached on) |
| `u32 sampleRate` | stream sample rate |
| `u16 serverPort` | port to send Hello to |
| `u16 framesPerPacket` | new frames per packet |
| `u8 channels`, `u8 redundancy` | stream format |
| `u8 clientCount` | receivers currently registered |
| `u8 flags` | bit 0: test signal, bit 1: latency measurement running |
| `char serverName[32]` | `--name`, NUL-terminated UTF-8 |

A transmitter never announces unasked, so discovery costs no airtime while nobody is looking. Old
transmitters ignore type 5, so the protocol version stays 1.

## Timing and sizes at 48 kHz, 64 frames/packet, mono, redundancy 1

- 750 packets/s, 52 + 256 = 308 bytes per packet ≈ 1.85 Mbit/s per receiver (stereo ≈ 3.4 Mbit/s).
- Packetisation delay 1.33 ms.
