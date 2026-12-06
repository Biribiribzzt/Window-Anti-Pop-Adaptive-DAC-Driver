#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace echoa {

enum class Uac2SyncType {
    None,
    Async,
    Adaptive,
    Sync
};

struct Uac2AltSetting {
    uint8_t interface_num = 0;
    uint8_t alt_setting = 0;
    uint8_t ep_out_addr = 0;
    uint16_t max_packet_size = 0;
    uint8_t b_interval = 0;
    Uac2SyncType sync_type = Uac2SyncType::None;
    uint8_t ep_fb_addr = 0;
    uint8_t bit_resolution = 0;
    uint8_t subslot_size = 0;
    uint8_t channels = 0;
};

struct Uac2Topology {
    uint8_t ac_interface_num = 0;
    uint8_t clock_source_id = 0;
    uint8_t feature_unit_id = 0;
    uint8_t audio_streaming_iface = 0;
    int16_t audio_iad_first_iface = -1;
    bool is_composite = false;
    std::vector<Uac2AltSetting> playback_alts;

    std::string summary() const;
};

struct Uac2DeviceRecord {
    uint16_t vid = 0;
    uint16_t pid = 0;
    int16_t mi = -1; // -1 = non-composite, >= 0 = composite MI_xx
    std::string manufacturer;
    std::string product;
    std::string serial;
    std::string friendly_name;
    std::string instance_id;
    std::string current_service;
    std::string driver_inf;
    bool is_high_speed = true;
    Uac2Topology topology;

    std::string display_name() const;
    std::string vid_pid_hex() const;
    std::string interface_label() const;
    bool is_bound_ready() const;
};

bool parse_uac2_config_descriptor(const uint8_t* data, size_t len, Uac2Topology& out, std::string& err);

bool inspect_usb_device_descriptors(uint16_t vid, uint16_t pid, std::vector<uint8_t>& raw_cfg, Uac2Topology& out, std::string& err);

std::vector<Uac2DeviceRecord> discover_uac2_devices(std::string& err);

} // namespace echoa
