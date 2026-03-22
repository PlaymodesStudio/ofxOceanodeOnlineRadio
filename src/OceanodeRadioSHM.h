#pragma once

// Shared memory layout for OceanodeRadio <-> SuperCollider audio bridge.
// This header is included by both the openFrameworks addon (writer)
// and the SuperCollider UGen plugin (reader). Keep both copies in sync.

#include <stdint.h>
#include <stddef.h>

// POSIX SHM base name. Each instance appends its integer ID:
//   instance 0 → "/OceanodeRadio_0"
//   instance 1 → "/OceanodeRadio_1"  …
#define OCEANODE_RADIO_SHM_BASE    "/OceanodeRadio"
#define OCEANODE_RADIO_SHM_NAME_MAX 32   // buffer size for the full name

// Header validation
#define OCEANODE_RADIO_SHM_MAGIC   0x4F524144u  // "ORAD"
#define OCEANODE_RADIO_SHM_VERSION 1u

// Ring buffer capacity: 2^18 = 262144 frames at 44100 Hz ≈ 5.9 seconds.
// Power-of-2 allows fast modulo via bitmask.
static constexpr uint32_t ORAD_RING_FRAMES  = 262144u;
static constexpr uint32_t ORAD_RING_MASK    = ORAD_RING_FRAMES - 1u;
static constexpr uint32_t ORAD_CHANNELS     = 2u;               // stereo, always
static constexpr size_t   ORAD_HEADER_BYTES = 64u;              // one cache line
static constexpr size_t   ORAD_RING_BYTES   = (size_t)ORAD_RING_FRAMES * ORAD_CHANNELS * sizeof(float);
static constexpr size_t   ORAD_TOTAL_BYTES  = ORAD_HEADER_BYTES + ORAD_RING_BYTES;

// SHM header — fixed 64-byte layout. Do NOT reorder fields without bumping version.
// Byte offsets:
//   0  magic        uint32
//   4  version      uint32
//   8  sampleRate   uint32   (44100, always — set by VLC transcode)
//  12  channels     uint32   (2, always)
//  16  bufferFrames uint32   (ORAD_RING_FRAMES)
//  20  active       uint32   (1 = streaming, 0 = stopped)
//  24  generation   uint32   (incremented on each startStream; reader uses this to detect restart)
//  28  _pad         uint32
//  32  writePos     uint64   (monotonically increasing frame counter — use __atomic ops)
//  40  _pad2        uint8[24]
//  64  ring buffer  float32[ORAD_RING_FRAMES * ORAD_CHANNELS]  (interleaved stereo)
struct OceanodeRadioSHMHeader {
    uint32_t magic;        //  0
    uint32_t version;      //  4
    uint32_t sampleRate;   //  8
    uint32_t channels;     // 12
    uint32_t bufferFrames; // 16
    uint32_t active;       // 20
    uint32_t generation;   // 24
    uint32_t scNodeID;     // 28 — SC synth nodeID written by OF after /s_new
    uint64_t writePos;     // 32  — access via __atomic_load_n / __atomic_store_n
    uint8_t  _pad2[24];    // 40
};                         // 64 bytes total

static_assert(sizeof(OceanodeRadioSHMHeader) == ORAD_HEADER_BYTES,
              "OceanodeRadioSHMHeader must be exactly 64 bytes");

// Returns a pointer to the ring buffer region (immediately after the header).
inline float* oradRingBuffer(void* shmBase) {
    return reinterpret_cast<float*>(static_cast<uint8_t*>(shmBase) + ORAD_HEADER_BYTES);
}
inline const float* oradRingBuffer(const void* shmBase) {
    return reinterpret_cast<const float*>(static_cast<const uint8_t*>(shmBase) + ORAD_HEADER_BYTES);
}
