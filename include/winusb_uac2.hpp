#pragma once

#include "uac2_descriptors.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace echoa {

struct IsoStreamConfig {
    uint16_t vid = 0x3302;
    uint16_t pid = 0x12C5;
    int16_t mi = -1; // -1 = auto-detect any bound MI_xx or non-composite interface; >= 0 = strict MI_XX
    uint32_t sample_rate = 48000;
    uint32_t buffer_ms = 16;
    uint32_t urb_ms = 2;
    float volume_db = 0.0f;
};

struct IsoStats {
    uint64_t urbs_submitted = 0;
    uint64_t urbs_completed = 0;
    uint64_t iso_errors = 0;
    uint64_t underruns = 0;
    uint64_t pipe_resyncs = 0;
    double max_completion_ms = 0.0;
    double feedback_hz = 0.0;
    uint32_t last_urb_status = 0;
    uint16_t last_pkt_status = 0;
    uint32_t last_win32_err = 0;
};

struct IsoBufferLayout {
    uint32_t bytes_per_frame = 0;
    uint32_t nominal_frames_per_urb = 0;
    uint32_t nominal_bytes_per_urb = 0;
    uint32_t max_audio_bytes_per_urb = 0;
    uint32_t intervals_per_ms = 1;
    uint32_t frame_quantum_bytes = 0;
    uint32_t aligned_buffer_bytes = 0;
    size_t num_urbs = 4;
};

// x64 ABI structs matching libusbK.h (KISO_PACKET / KISO_CONTEXT)
struct KISO_PACKET {
    uint32_t Offset;
    uint16_t Length;
    uint16_t Status;
};
static_assert(sizeof(KISO_PACKET) == 8, "KISO_PACKET ABI size must be 8 bytes");

struct KISO_CONTEXT {
    uint32_t Flags;
    uint32_t StartFrame;
    int16_t ErrorCount;
    int16_t NumberOfPackets;
    uint32_t UrbHdrStatus;
    KISO_PACKET IsoPackets[1];
};
static_assert(offsetof(KISO_CONTEXT, IsoPackets) == 16, "KISO_CONTEXT IsoPackets ABI offset must be 16 bytes");

IsoBufferLayout compute_iso_buffer_layout(
    uint32_t sample_rate,
    uint32_t buffer_ms,
    uint32_t urb_ms,
    uint8_t channels,
    uint8_t subslot_size,
    uint32_t max_bytes_per_interval,
    uint8_t b_interval,
    bool is_high_speed);

// Builds per-service-interval byte lengths for one URB of duration urb_ms.
// Returns total audio frames across all packets; populates packet_lengths with per-packet byte counts.
size_t build_iso_packet_schedule(
    uint32_t sample_rate,
    uint32_t urb_ms,
    uint8_t b_interval,
    bool is_high_speed,
    uint32_t bytes_per_frame,
    double& frame_accum,
    std::vector<uint16_t>& packet_lengths);

using AudioFillCallback = std::function<void(float* stereo_out, size_t frames, double feedback_ratio)>;

class WinUsbUac2Streamer {
public:
    WinUsbUac2Streamer();
    ~WinUsbUac2Streamer();

    WinUsbUac2Streamer(const WinUsbUac2Streamer&) = delete;
    WinUsbUac2Streamer& operator=(const WinUsbUac2Streamer&) = delete;

    bool open(const IsoStreamConfig& cfg, std::string& err);
    bool start(AudioFillCallback cb, std::string& err);
    void stop();
    void close();

    IsoStats stats() const;
    const Uac2Topology& topology() const;
    std::string backend_name() const;
    std::string backend_warning() const;
    bool is_running() const;
    bool has_fatal_error() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace echoa
