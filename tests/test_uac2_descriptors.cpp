#include "uac2_descriptors.hpp"
#include "winusb_uac2.hpp"

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <numeric>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

void check_impl(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(expr) check_impl(static_cast<bool>(expr), #expr, __LINE__)

void push_u16(std::vector<uint8_t>& buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
}

void push_u32(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 16u) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 24u) & 0xFFu));
}

void append_config_header(std::vector<uint8_t>& buf, uint8_t num_ifaces) {
    buf.push_back(9);    // bLength
    buf.push_back(0x02); // CONFIGURATION
    push_u16(buf, 0);    // wTotalLength (patched later)
    buf.push_back(num_ifaces);
    buf.push_back(1);    // bConfigurationValue
    buf.push_back(0);    // iConfiguration
    buf.push_back(0x80); // bmAttributes
    buf.push_back(50);   // bMaxPower (100mA)
}

void patch_total_length(std::vector<uint8_t>& buf) {
    const uint16_t total = static_cast<uint16_t>(buf.size());
    buf[2] = static_cast<uint8_t>(total & 0xFFu);
    buf[3] = static_cast<uint8_t>((total >> 8u) & 0xFFu);
}

void append_iad(std::vector<uint8_t>& buf, uint8_t first_iface, uint8_t iface_count) {
    buf.push_back(8);    // bLength
    buf.push_back(0x0B); // IAD
    buf.push_back(first_iface);
    buf.push_back(iface_count);
    buf.push_back(0x01); // Audio
    buf.push_back(0x00); // Undefined
    buf.push_back(0x20); // AF_VERSION_02_00
    buf.push_back(0);    // iFunction
}

void append_iface(
    std::vector<uint8_t>& buf,
    uint8_t iface_num,
    uint8_t alt,
    uint8_t num_eps,
    uint8_t cls,
    uint8_t subcls,
    uint8_t proto)
{
    buf.push_back(9);
    buf.push_back(0x04); // INTERFACE
    buf.push_back(iface_num);
    buf.push_back(alt);
    buf.push_back(num_eps);
    buf.push_back(cls);
    buf.push_back(subcls);
    buf.push_back(proto);
    buf.push_back(0);
}

void append_uac2_ac_header(std::vector<uint8_t>& buf, uint16_t cs_total_len) {
    buf.push_back(9);
    buf.push_back(0x24); // CS_INTERFACE
    buf.push_back(0x01); // HEADER
    push_u16(buf, 0x0200);
    buf.push_back(0x01); // Desktop speaker / headphone category
    push_u16(buf, cs_total_len);
    buf.push_back(0x00); // bmControls
}

void append_uac2_clock_source(std::vector<uint8_t>& buf, uint8_t clock_id) {
    buf.push_back(8);
    buf.push_back(0x24); // CS_INTERFACE
    buf.push_back(0x0A); // CLOCK_SOURCE
    buf.push_back(clock_id);
    buf.push_back(0x03); // Internal programmable clock
    buf.push_back(0x07); // bmControls (freq RW)
    buf.push_back(0x00); // bAssocTerminal
    buf.push_back(0x00); // iClockSource
}

void append_uac2_input_terminal(
    std::vector<uint8_t>& buf,
    uint8_t term_id,
    uint16_t term_type,
    uint8_t csource_id,
    uint8_t channels)
{
    buf.push_back(17);
    buf.push_back(0x24);
    buf.push_back(0x02); // INPUT_TERMINAL
    buf.push_back(term_id);
    push_u16(buf, term_type);
    buf.push_back(0); // bAssocTerminal
    buf.push_back(csource_id);
    buf.push_back(channels);
    push_u32(buf, 0x00000003u); // FL + FR
    buf.push_back(0); // iChannelNames
    push_u16(buf, 0); // bmControls
    buf.push_back(0); // iTerminal
}

void append_uac2_feature_unit(std::vector<uint8_t>& buf, uint8_t unit_id, uint8_t src_id) {
    // Minimal 2-channel UAC2 Feature Unit (6 + 4*(ch+1) = 18 bytes)
    buf.push_back(18);
    buf.push_back(0x24);
    buf.push_back(0x06); // FEATURE_UNIT
    buf.push_back(unit_id);
    buf.push_back(src_id);
    push_u32(buf, 0x0000000Fu); // master mute + vol
    push_u32(buf, 0x0000000Fu); // ch1
    push_u32(buf, 0x0000000Fu); // ch2
    buf.push_back(0);            // iFeature
}

void append_uac2_output_terminal(
    std::vector<uint8_t>& buf,
    uint8_t term_id,
    uint16_t term_type,
    uint8_t src_id,
    uint8_t csource_id)
{
    buf.push_back(12);
    buf.push_back(0x24);
    buf.push_back(0x03); // OUTPUT_TERMINAL
    buf.push_back(term_id);
    push_u16(buf, term_type);
    buf.push_back(0);
    buf.push_back(src_id);
    buf.push_back(csource_id);
    push_u16(buf, 0);
    buf.push_back(0);
}

void append_uac2_as_general(std::vector<uint8_t>& buf, uint8_t term_link, uint8_t channels) {
    buf.push_back(16);
    buf.push_back(0x24);
    buf.push_back(0x01); // AS_GENERAL
    buf.push_back(term_link);
    buf.push_back(0x00); // bmControls
    buf.push_back(0x01); // FORMAT_TYPE_I
    push_u32(buf, 0x00000001u); // PCM
    buf.push_back(channels);
    push_u32(buf, 0x00000003u); // FL + FR
    buf.push_back(0);
}

void append_uac2_format_type_i(std::vector<uint8_t>& buf, uint8_t subslot_size, uint8_t bit_res) {
    buf.push_back(6);
    buf.push_back(0x24);
    buf.push_back(0x02); // FORMAT_TYPE
    buf.push_back(0x01); // FORMAT_TYPE_I
    buf.push_back(subslot_size);
    buf.push_back(bit_res);
}

void append_endpoint(
    std::vector<uint8_t>& buf,
    uint8_t addr,
    uint8_t bm_attr,
    uint16_t max_pkt,
    uint8_t b_interval)
{
    buf.push_back(7);
    buf.push_back(0x05); // ENDPOINT
    buf.push_back(addr);
    buf.push_back(bm_attr);
    push_u16(buf, max_pkt);
    buf.push_back(b_interval);
}

void test_async_with_feedback_and_iad() {
    std::vector<uint8_t> cfg;
    append_config_header(cfg, 2);
    append_iad(cfg, 0, 2);
    append_iface(cfg, 0, 0, 0, 0x01, 0x01, 0x20);
    append_uac2_ac_header(cfg, 9 + 8 + 17 + 18 + 12);
    append_uac2_clock_source(cfg, 0x10);
    append_uac2_input_terminal(cfg, 0x01, 0x0101, 0x10, 2);
    append_uac2_feature_unit(cfg, 0x0A, 0x01);
    append_uac2_output_terminal(cfg, 0x03, 0x0302, 0x0A, 0x10);

    // Alt 0 (zero bandwidth)
    append_iface(cfg, 1, 0, 0, 0x01, 0x02, 0x20);

    // Alt 1 (24-in-32, Async + Feedback IN)
    append_iface(cfg, 1, 1, 2, 0x01, 0x02, 0x20);
    append_uac2_as_general(cfg, 0x01, 2);
    append_uac2_format_type_i(cfg, 4, 24);
    append_endpoint(cfg, 0x01, 0x05, 392, 4); // Iso OUT Async
    append_endpoint(cfg, 0x81, 0x11, 4, 4);   // Iso IN Feedback

    // Alt 2 (16-in-16, Async + Feedback IN)
    append_iface(cfg, 1, 2, 2, 0x01, 0x02, 0x20);
    append_uac2_as_general(cfg, 0x01, 2);
    append_uac2_format_type_i(cfg, 2, 16);
    append_endpoint(cfg, 0x01, 0x05, 196, 4);
    append_endpoint(cfg, 0x81, 0x11, 4, 4);

    patch_total_length(cfg);

    echoa::Uac2Topology topo;
    std::string err;
    const bool ok = echoa::parse_uac2_config_descriptor(cfg.data(), cfg.size(), topo, err);
    CHECK(ok);
    CHECK(err.empty());
    CHECK(topo.ac_interface_num == 0);
    CHECK(topo.clock_source_id == 0x10);
    CHECK(topo.feature_unit_id == 0x0A);
    CHECK(topo.audio_streaming_iface == 1);
    CHECK(topo.playback_alts.size() == 2);

    if (topo.playback_alts.size() == 2) {
        const auto& a1 = topo.playback_alts[0];
        CHECK(a1.interface_num == 1);
        CHECK(a1.alt_setting == 1);
        CHECK(a1.ep_out_addr == 0x01);
        CHECK(a1.max_packet_size == 392);
        CHECK(a1.b_interval == 4);
        CHECK(a1.sync_type == echoa::Uac2SyncType::Async);
        CHECK(a1.ep_fb_addr == 0x81);
        CHECK(a1.bit_resolution == 24);
        CHECK(a1.subslot_size == 4);
        CHECK(a1.channels == 2);

        const auto& a2 = topo.playback_alts[1];
        CHECK(a2.alt_setting == 2);
        CHECK(a2.bit_resolution == 16);
        CHECK(a2.subslot_size == 2);
        CHECK(a2.max_packet_size == 196);
    }

    const std::string sum = topo.summary();
    CHECK(sum.find("ClockSource=16") != std::string::npos);
    CHECK(sum.find("FeatureUnit=10") != std::string::npos);
    CHECK(sum.find("Async") != std::string::npos);
    CHECK(topo.audio_iad_first_iface == 0);
    CHECK(!topo.is_composite);
}

void test_adaptive_without_feedback_and_offset_iad() {
    std::vector<uint8_t> cfg;
    append_config_header(cfg, 4);

    // Non-audio HID interface 0 before audio IAD
    append_iface(cfg, 0, 0, 1, 0x03, 0x00, 0x00);
    append_endpoint(cfg, 0x84, 0x03, 64, 1); // Interrupt IN

    // Audio IAD starting at interface 1
    append_iad(cfg, 1, 3);
    append_iface(cfg, 1, 0, 0, 0x01, 0x01, 0x20);
    append_uac2_ac_header(cfg, 9 + 8 + 17 + 18 + 12);
    append_uac2_clock_source(cfg, 0x20);
    append_uac2_input_terminal(cfg, 0x02, 0x0101, 0x20, 2);
    append_uac2_feature_unit(cfg, 0x21, 0x02);
    append_uac2_output_terminal(cfg, 0x04, 0x0301, 0x21, 0x20);

    // Playback AS interface 2
    append_iface(cfg, 2, 0, 0, 0x01, 0x02, 0x20);
    append_iface(cfg, 2, 1, 1, 0x01, 0x02, 0x20);
    append_uac2_as_general(cfg, 0x02, 2);
    append_uac2_format_type_i(cfg, 4, 32);
    append_endpoint(cfg, 0x02, 0x09, 512, 1); // Iso OUT Adaptive (0x02 << 2 | 0x01 = 0x09)

    // Capture AS interface 3 (must NOT appear in playback_alts)
    append_iface(cfg, 3, 0, 0, 0x01, 0x02, 0x20);
    append_iface(cfg, 3, 1, 1, 0x01, 0x02, 0x20);
    append_uac2_as_general(cfg, 0x05, 2);
    append_uac2_format_type_i(cfg, 4, 24);
    append_endpoint(cfg, 0x83, 0x05, 256, 1); // Iso IN only

    patch_total_length(cfg);

    echoa::Uac2Topology topo;
    std::string err;
    const bool ok = echoa::parse_uac2_config_descriptor(cfg.data(), cfg.size(), topo, err);
    CHECK(ok);
    CHECK(topo.ac_interface_num == 1);
    CHECK(topo.clock_source_id == 0x20);
    CHECK(topo.feature_unit_id == 0x21);
    CHECK(topo.audio_streaming_iface == 2);
    CHECK(topo.playback_alts.size() == 1);
    if (!topo.playback_alts.empty()) {
        const auto& a = topo.playback_alts[0];
        CHECK(a.interface_num == 2);
        CHECK(a.alt_setting == 1);
        CHECK(a.ep_out_addr == 0x02);
        CHECK(a.ep_fb_addr == 0);
        CHECK(a.sync_type == echoa::Uac2SyncType::Adaptive);
        CHECK(a.bit_resolution == 32);
        CHECK(a.subslot_size == 4);
        CHECK(a.channels == 2);
    }
    CHECK(topo.audio_iad_first_iface == 1);
    CHECK(topo.is_composite);
}

void test_malformed_and_truncated_descriptors() {
    echoa::Uac2Topology topo;
    std::string err;

    // 1. Null / too short
    CHECK(!echoa::parse_uac2_config_descriptor(nullptr, 0, topo, err));
    CHECK(!err.empty());
    uint8_t tiny[4] = {9, 0x02, 9, 0};
    CHECK(!echoa::parse_uac2_config_descriptor(tiny, sizeof(tiny), topo, err));

    // 2. Wrong descriptor type
    uint8_t wrong_type[9] = {9, 0x01, 9, 0, 1, 1, 0, 0x80, 50};
    CHECK(!echoa::parse_uac2_config_descriptor(wrong_type, sizeof(wrong_type), topo, err));

    // 3. wTotalLength > buffer len
    uint8_t trunc_total[12] = {9, 0x02, 64, 0, 1, 1, 0, 0x80, 50, 8, 0x0B, 0};
    CHECK(!echoa::parse_uac2_config_descriptor(trunc_total, sizeof(trunc_total), topo, err));

    // 4. Zero bLength sub-descriptor (infinite loop protection)
    uint8_t zero_blen[14] = {9, 0x02, 14, 0, 1, 1, 0, 0x80, 50, 0, 0x04, 0, 0, 0};
    CHECK(!echoa::parse_uac2_config_descriptor(zero_blen, sizeof(zero_blen), topo, err));

    // 5. Sub-descriptor overrunning wTotalLength
    uint8_t overrun_sub[14] = {9, 0x02, 14, 0, 1, 1, 0, 0x80, 50, 9, 0x04, 0, 0, 0};
    CHECK(!echoa::parse_uac2_config_descriptor(overrun_sub, sizeof(overrun_sub), topo, err));

    // 6. Malformed short Interface descriptor (bLength < 9)
    uint8_t short_iface[14] = {9, 0x02, 14, 0, 1, 1, 0, 0x80, 50, 5, 0x04, 0, 0, 0};
    CHECK(!echoa::parse_uac2_config_descriptor(short_iface, sizeof(short_iface), topo, err));

    // 7. Valid config with only HID (no UAC2 playback alt settings)
    std::vector<uint8_t> hid_only;
    append_config_header(hid_only, 1);
    append_iface(hid_only, 0, 0, 1, 0x03, 0x00, 0x00);
    append_endpoint(hid_only, 0x81, 0x03, 64, 1);
    patch_total_length(hid_only);
    CHECK(!echoa::parse_uac2_config_descriptor(hid_only.data(), hid_only.size(), topo, err));
}

void test_iso_buffer_alignment_math() {
    // High-Speed bInterval=1 (8 uframes/ms), 48 kHz, 2ch, 32-bit, max_pkt=56
    const auto hs1 = echoa::compute_iso_buffer_layout(48000, 16, 2, 2, 4, 56, 1, true);
    CHECK(hs1.bytes_per_frame == 8);
    CHECK(hs1.nominal_frames_per_urb == 96);
    CHECK(hs1.nominal_bytes_per_urb == 768);
    CHECK(hs1.intervals_per_ms == 8);
    CHECK(hs1.frame_quantum_bytes == 448);
    CHECK(hs1.aligned_buffer_bytes >= hs1.max_audio_bytes_per_urb);
    CHECK((hs1.aligned_buffer_bytes % 56u) == 0u);
    CHECK((hs1.aligned_buffer_bytes % hs1.frame_quantum_bytes) == 0u);
    CHECK(hs1.num_urbs == 8);

    // High-Speed bInterval=4 (1 ms/interval), 96 kHz, 2ch, 32-bit, buffer_ms=6 -> min 4 URBs
    const auto hs4 = echoa::compute_iso_buffer_layout(96000, 6, 2, 2, 4, 776, 4, true);
    CHECK(hs4.bytes_per_frame == 8);
    CHECK(hs4.nominal_frames_per_urb == 192);
    CHECK(hs4.nominal_bytes_per_urb == 1536);
    CHECK(hs4.intervals_per_ms == 1);
    CHECK(hs4.frame_quantum_bytes == 776);
    CHECK(hs4.aligned_buffer_bytes >= hs4.max_audio_bytes_per_urb);
    CHECK((hs4.aligned_buffer_bytes % 776u) == 0u);
    CHECK(hs4.num_urbs == 4);

    // Full-Speed bInterval=1 (1 ms/frame), 48 kHz, 2ch, 16-bit, max_pkt=196
    const auto fs = echoa::compute_iso_buffer_layout(48000, 12, 3, 2, 2, 196, 1, false);
    CHECK(fs.bytes_per_frame == 4);
    CHECK(fs.nominal_frames_per_urb == 144);
    CHECK(fs.nominal_bytes_per_urb == 576);
    CHECK(fs.intervals_per_ms == 1);
    CHECK(fs.frame_quantum_bytes == 196);
    CHECK(fs.aligned_buffer_bytes >= fs.max_audio_bytes_per_urb);
    CHECK((fs.aligned_buffer_bytes % 196u) == 0u);
    CHECK(fs.num_urbs == 4);
}

void test_kiso_abi_layout() {
    CHECK(sizeof(echoa::KISO_PACKET) == 8);
    CHECK(offsetof(echoa::KISO_PACKET, Offset) == 0);
    CHECK(offsetof(echoa::KISO_PACKET, Length) == 4);
    CHECK(offsetof(echoa::KISO_PACKET, Status) == 6);

    CHECK(offsetof(echoa::KISO_CONTEXT, Flags) == 0);
    CHECK(offsetof(echoa::KISO_CONTEXT, StartFrame) == 4);
    CHECK(offsetof(echoa::KISO_CONTEXT, ErrorCount) == 8);
    CHECK(offsetof(echoa::KISO_CONTEXT, NumberOfPackets) == 10);
    CHECK(offsetof(echoa::KISO_CONTEXT, UrbHdrStatus) == 12);
    CHECK(offsetof(echoa::KISO_CONTEXT, IsoPackets) == 16);
}

void test_build_iso_packet_schedule() {
    // 1. 48 kHz, HS bInterval=1, urb_ms=2, Alt 3 (32-bit/4B, 8 B/frame) -> 16 x 48 B = 768 B (96 frames)
    {
        double accum = 0.0;
        std::vector<uint16_t> pkts;
        const size_t frames = echoa::build_iso_packet_schedule(48000, 2, 1, true, 8, accum, pkts);
        CHECK(frames == 96);
        CHECK(pkts.size() == 16);
        size_t total_bytes = 0;
        for (uint16_t len : pkts) {
            CHECK(len == 48);
            total_bytes += len;
        }
        CHECK(total_bytes == 768);
    }

    // 2. 48 kHz, HS bInterval=1, urb_ms=2, Alt 2 (24-bit/3B, 6 B/frame) -> 16 x 36 B = 576 B (96 frames)
    {
        double accum = 0.0;
        std::vector<uint16_t> pkts;
        const size_t frames = echoa::build_iso_packet_schedule(48000, 2, 1, true, 6, accum, pkts);
        CHECK(frames == 96);
        CHECK(pkts.size() == 16);
        size_t total_bytes = 0;
        for (uint16_t len : pkts) {
            CHECK(len == 36);
            total_bytes += len;
        }
        CHECK(total_bytes == 576);
    }

    // 3. 44.1 kHz across 8000 microframes (500 x 2ms URBs) == exactly 44100 frames
    {
        double accum = 0.0;
        std::vector<uint16_t> pkts;
        size_t total_frames = 0;
        size_t total_packets = 0;
        size_t total_bytes = 0;
        for (int u = 0; u < 500; ++u) {
            total_frames += echoa::build_iso_packet_schedule(44100, 2, 1, true, 8, accum, pkts);
            CHECK(pkts.size() == 16);
            total_packets += pkts.size();
            for (uint16_t len : pkts) {
                CHECK(len == 40 || len == 48); // 5 or 6 frames * 8 B/frame
                total_bytes += len;
            }
        }
        CHECK(total_packets == 8000);
        CHECK(total_frames == 44100);
        CHECK(total_bytes == 44100u * 8u);
    }
}

void test_streamer_lifecycle_state() {
    echoa::IsoStats default_st{};
    CHECK(default_st.pipe_resyncs == 0);

    echoa::WinUsbUac2Streamer streamer;
    CHECK(!streamer.is_running());
    CHECK(!streamer.has_fatal_error());
    CHECK(streamer.backend_name() == "none");
    CHECK(streamer.stats().pipe_resyncs == 0);

    std::string err;
    CHECK(!streamer.start([](float*, size_t, double) {}, err));
    CHECK(!err.empty());
    CHECK(!streamer.is_running());

    // Repeated stop/close cycles on unopened/failed-open streamer stay clean
    streamer.stop();
    streamer.close();

    echoa::IsoStreamConfig invalid_cfg;
    invalid_cfg.sample_rate = 0;
    CHECK(!streamer.open(invalid_cfg, err));
    CHECK(!streamer.is_running());
    CHECK(!streamer.has_fatal_error());
    CHECK(streamer.backend_name() == "none");
    streamer.close();
}

} // namespace

void test_device_record_and_discovery_smoke() {
    echoa::Uac2DeviceRecord rec;
    rec.vid = 0x3302;
    rec.pid = 0x12C5;
    rec.mi = 0;
    rec.manufacturer = "Moondrop";
    rec.product = "Echo-A";
    rec.current_service = "libusbK";
    CHECK(rec.vid_pid_hex() == "3302:12C5");
    CHECK(rec.interface_label() == "MI_00");
    CHECK(rec.display_name() == "Moondrop Echo-A");
    CHECK(rec.is_bound_ready());

    rec.mi = -1;
    rec.current_service = "usbaudio2";
    CHECK(rec.interface_label() == "Single");
    CHECK(!rec.is_bound_ready());

    std::string err;
    auto devs = echoa::discover_uac2_devices(err);
    (void)devs;
}

int main() {
    test_async_with_feedback_and_iad();
    test_adaptive_without_feedback_and_offset_iad();
    test_malformed_and_truncated_descriptors();
    test_iso_buffer_alignment_math();
    test_kiso_abi_layout();
    test_build_iso_packet_schedule();
    test_streamer_lifecycle_state();
    test_device_record_and_discovery_smoke();

    if (g_failures == 0) {
        std::cout << "[PASS] All test_uac2_descriptors checks passed.\n";
        return 0;
    }
    std::cerr << "[FAIL] " << g_failures << " check(s) failed.\n";
    return 1;
}
