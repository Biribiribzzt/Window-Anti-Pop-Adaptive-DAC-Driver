#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "wasapi_capture.hpp"

#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <endpointvolume.h>
#include <ks.h>
#include <ksmedia.h>
#include <propsys.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <cwctype>
#include <future>
#include <iomanip>
#include <memory>
#include <sstream>
#include <utility>

namespace echoa {

namespace {

// Local GUIDs / PROPERTYKEY to avoid MinGW libuuid.a missing-symbol issues.
constexpr PROPERTYKEY kPkeyDeviceFriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}},
    14
};

constexpr GUID kClsidMmDeviceEnumerator = {
    0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}
};

constexpr GUID kIidImmDeviceEnumerator = {
    0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}
};

constexpr GUID kSubtypePcm = {
    0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};

constexpr GUID kSubtypeIeeeFloat = {
    0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};

constexpr GUID kIidIAudioEndpointVolume = {
    0x5cdf2c82, 0x841e, 0x4546, {0x97, 0x22, 0x0c, 0xf7, 0x40, 0x78, 0x22, 0x9a}
};

class ComInitGuard {
public:
    explicit ComInitGuard(DWORD coinit = COINIT_MULTITHREADED) {
        hr_ = CoInitializeEx(nullptr, coinit);
        should_uninit_ = (hr_ == S_OK || hr_ == S_FALSE);
    }

    ~ComInitGuard() {
        if (should_uninit_) {
            CoUninitialize();
        }
    }

    ComInitGuard(const ComInitGuard&) = delete;
    ComInitGuard& operator=(const ComInitGuard&) = delete;

    bool ok() const {
        return SUCCEEDED(hr_) || hr_ == RPC_E_CHANGED_MODE;
    }

    HRESULT hr() const { return hr_; }

private:
    HRESULT hr_{E_FAIL};
    bool should_uninit_{false};
};

template <typename T>
class ComPtr {
public:
    ComPtr() = default;
    ~ComPtr() { reset(); }

    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;

    ComPtr(ComPtr&& other) noexcept : ptr_(other.ptr_) {
        other.ptr_ = nullptr;
    }

    ComPtr& operator=(ComPtr&& other) noexcept {
        if (this != &other) {
            reset();
            ptr_ = other.ptr_;
            other.ptr_ = nullptr;
        }
        return *this;
    }

    void reset(T* p = nullptr) {
        if (ptr_) {
            ptr_->Release();
        }
        ptr_ = p;
    }

    T* get() const { return ptr_; }
    T* operator->() const { return ptr_; }
    T** put() {
        reset();
        return &ptr_;
    }
    explicit operator bool() const { return ptr_ != nullptr; }

private:
    T* ptr_{nullptr};
};

struct CoTaskMemFreeDeleter {
    void operator()(void* p) const {
        if (p) {
            CoTaskMemFree(p);
        }
    }
};

struct HandleGuard {
    HANDLE h{nullptr};
    ~HandleGuard() {
        if (h) {
            CloseHandle(h);
        }
    }
    HandleGuard() = default;
    explicit HandleGuard(HANDLE handle) : h(handle) {}
    HandleGuard(const HandleGuard&) = delete;
    HandleGuard& operator=(const HandleGuard&) = delete;
};

struct AvrtGuard {
    HANDLE h{nullptr};
    ~AvrtGuard() {
        if (h) {
            AvRevertMmThreadCharacteristics(h);
        }
    }
    AvrtGuard() = default;
    explicit AvrtGuard(HANDLE handle) : h(handle) {}
    AvrtGuard(const AvrtGuard&) = delete;
    AvrtGuard& operator=(const AvrtGuard&) = delete;
};

struct PropVariantGuard {
    PROPVARIANT pv{};
    PropVariantGuard() { PropVariantInit(&pv); }
    ~PropVariantGuard() { PropVariantClear(&pv); }
    PropVariantGuard(const PropVariantGuard&) = delete;
    PropVariantGuard& operator=(const PropVariantGuard&) = delete;
};

std::string hr_hex(HRESULT hr) {
    std::ostringstream oss;
    oss << "0x" << std::uppercase << std::hex << std::setw(8) << std::setfill('0')
        << static_cast<uint32_t>(hr);
    return oss.str();
}

std::wstring to_lower_w(const std::wstring& s) {
    std::wstring out = s;
    for (wchar_t& ch : out) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return out;
}

std::string wide_to_utf8_local(const std::wstring& w) {
    if (w.empty()) {
        return {};
    }
    int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                  nullptr, 0, nullptr, nullptr);
    if (len <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                        out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring read_device_friendly_name(IMMDevice* dev) {
    if (!dev) {
        return L"(unknown)";
    }
    ComPtr<IPropertyStore> store;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, store.put())) || !store) {
        return L"(unknown)";
    }
    PropVariantGuard var;
    if (SUCCEEDED(store->GetValue(kPkeyDeviceFriendlyName, &var.pv)) &&
        var.pv.vt == VT_LPWSTR && var.pv.pwszVal != nullptr) {
        return std::wstring(var.pv.pwszVal);
    }
    return L"(unnamed)";
}

std::wstring read_device_id(IMMDevice* dev) {
    if (!dev) {
        return {};
    }
    LPWSTR raw_id = nullptr;
    if (SUCCEEDED(dev->GetId(&raw_id)) && raw_id != nullptr) {
        std::wstring id(raw_id);
        CoTaskMemFree(raw_id);
        return id;
    }
    return {};
}

void collect_flow_devices(IMMDeviceEnumerator* enumerator,
                          EDataFlow flow,
                          bool is_capture,
                          std::vector<AudioDeviceInfo>& out) {
    ComPtr<IMMDeviceCollection> collection;
    if (FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, collection.put())) ||
        !collection) {
        return;
    }

    UINT count = 0;
    if (FAILED(collection->GetCount(&count))) {
        return;
    }

    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> dev;
        if (SUCCEEDED(collection->Item(i, dev.put())) && dev) {
            AudioDeviceInfo info;
            info.id = read_device_id(dev.get());
            info.name = read_device_friendly_name(dev.get());
            info.is_capture = is_capture;
            out.push_back(std::move(info));
        }
    }
}

bool find_matching_device(IMMDeviceEnumerator* enumerator,
                          EDataFlow flow,
                          const std::wstring& needle_lower,
                          ComPtr<IMMDevice>& out_dev,
                          std::wstring& out_name) {
    ComPtr<IMMDeviceCollection> collection;
    if (FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, collection.put())) ||
        !collection) {
        return false;
    }

    UINT count = 0;
    if (FAILED(collection->GetCount(&count))) {
        return false;
    }

    const bool needle_wants_hifi = (needle_lower.find(L"hi-fi") != std::wstring::npos);
    const bool exact_normal_cable =
        !needle_wants_hifi &&
        (needle_lower == L"cable output" || needle_lower == L"cable input");

    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> dev;
        if (SUCCEEDED(collection->Item(i, dev.put())) && dev) {
            std::wstring name = read_device_friendly_name(dev.get());
            const std::wstring name_lower = to_lower_w(name);
            if (name_lower.find(needle_lower) != std::wstring::npos) {
                if (exact_normal_cable && name_lower.find(L"hi-fi") != std::wstring::npos) {
                    continue;
                }
                out_dev = std::move(dev);
                out_name = std::move(name);
                return true;
            }
        }
    }
    return false;
}

enum class SampleFormatKind {
    Unsupported,
    Float32,
    Pcm16,
    Pcm24,
    Pcm32
};

SampleFormatKind classify_wave_format(const WAVEFORMATEX* fmt) {
    if (!fmt) {
        return SampleFormatKind::Unsupported;
    }

    if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && fmt->wBitsPerSample == 32) {
        return SampleFormatKind::Float32;
    }
    if (fmt->wFormatTag == WAVE_FORMAT_PCM) {
        if (fmt->wBitsPerSample == 16) return SampleFormatKind::Pcm16;
        if (fmt->wBitsPerSample == 24) return SampleFormatKind::Pcm24;
        if (fmt->wBitsPerSample == 32) return SampleFormatKind::Pcm32;
        return SampleFormatKind::Unsupported;
    }
    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
        fmt->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
        if (IsEqualGUID(ext->SubFormat, kSubtypeIeeeFloat) &&
            fmt->wBitsPerSample == 32) {
            return SampleFormatKind::Float32;
        }
        if (IsEqualGUID(ext->SubFormat, kSubtypePcm)) {
            if (fmt->wBitsPerSample == 16) return SampleFormatKind::Pcm16;
            if (fmt->wBitsPerSample == 24) return SampleFormatKind::Pcm24;
            if (fmt->wBitsPerSample == 32) return SampleFormatKind::Pcm32;
        }
    }
    return SampleFormatKind::Unsupported;
}

inline float decode_sample(const uint8_t* ptr, SampleFormatKind kind) {
    switch (kind) {
        case SampleFormatKind::Float32: {
            float v = 0.0f;
            std::memcpy(&v, ptr, 4);
            return v;
        }
        case SampleFormatKind::Pcm16: {
            int16_t v = 0;
            std::memcpy(&v, ptr, 2);
            return static_cast<float>(v) * (1.0f / 32768.0f);
        }
        case SampleFormatKind::Pcm24: {
            const uint32_t u = (static_cast<uint32_t>(ptr[0]) << 8) |
                               (static_cast<uint32_t>(ptr[1]) << 16) |
                               (static_cast<uint32_t>(ptr[2]) << 24);
            const int32_t s = static_cast<int32_t>(u);
            return static_cast<float>(static_cast<double>(s) / 2147483648.0);
        }
        case SampleFormatKind::Pcm32: {
            int32_t v = 0;
            std::memcpy(&v, ptr, 4);
            return static_cast<float>(static_cast<double>(v) / 2147483648.0);
        }
        default:
            return 0.0f;
    }
}

void convert_to_stereo_float(const uint8_t* src,
                             UINT32 num_frames,
                             uint16_t channels,
                             uint16_t block_align,
                             SampleFormatKind kind,
                             float* dst_stereo) {
    const size_t bytes_per_sample = (channels > 0) ? (block_align / channels) : 0;
    for (UINT32 f = 0; f < num_frames; ++f) {
        const uint8_t* frame_ptr = src + static_cast<size_t>(f) * block_align;
        float left = 0.0f;
        float right = 0.0f;
        if (channels == 1) {
            left = decode_sample(frame_ptr, kind);
            right = left;
        } else if (channels >= 2 && bytes_per_sample > 0) {
            left = decode_sample(frame_ptr, kind);
            right = decode_sample(frame_ptr + bytes_per_sample, kind);
        }
        dst_stereo[static_cast<size_t>(f) * 2 + 0] = left;
        dst_stereo[static_cast<size_t>(f) * 2 + 1] = right;
    }
}

struct StartupOutcome {
    bool ok = false;
    std::string err;
};

}  // namespace

WasapiCapture::~WasapiCapture() {
    stop();
}

std::vector<AudioDeviceInfo> WasapiCapture::list_devices() {
    std::vector<AudioDeviceInfo> result;
    ComInitGuard com_guard(COINIT_MULTITHREADED);
    if (!com_guard.ok()) {
        return result;
    }

    ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(kClsidMmDeviceEnumerator, nullptr, CLSCTX_ALL,
                                  kIidImmDeviceEnumerator,
                                  reinterpret_cast<void**>(enumerator.put()));
    if (FAILED(hr) || !enumerator) {
        return result;
    }

    collect_flow_devices(enumerator.get(), eCapture, true, result);
    collect_flow_devices(enumerator.get(), eRender, false, result);
    return result;
}

uint32_t WasapiCapture::query_device_sample_rate(const std::wstring& device_substr) {
    ComInitGuard com_guard(COINIT_MULTITHREADED);
    if (!com_guard.ok()) {
        return 0;
    }

    ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(kClsidMmDeviceEnumerator, nullptr, CLSCTX_ALL,
                                  kIidImmDeviceEnumerator,
                                  reinterpret_cast<void**>(enumerator.put()));
    if (FAILED(hr) || !enumerator) {
        return 0;
    }

    ComPtr<IMMDevice> device;
    std::wstring dev_name;
    if (device_substr.empty()) {
        hr = enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, device.put());
        if (FAILED(hr) || !device) {
            hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.put());
        }
    } else {
        const std::wstring needle = to_lower_w(device_substr);
        if (!find_matching_device(enumerator.get(), eCapture, needle, device, dev_name)) {
            find_matching_device(enumerator.get(), eRender, needle, device, dev_name);
        }
    }

    if (!device) {
        return 0;
    }

    ComPtr<IAudioClient> audio_client;
    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                          reinterpret_cast<void**>(audio_client.put()));
    if (FAILED(hr) || !audio_client) {
        return 0;
    }

    WAVEFORMATEX* raw_fmt = nullptr;
    hr = audio_client->GetMixFormat(&raw_fmt);
    if (FAILED(hr) || raw_fmt == nullptr) {
        return 0;
    }
    std::unique_ptr<WAVEFORMATEX, CoTaskMemFreeDeleter> fmt_guard(raw_fmt);
    return fmt_guard->nSamplesPerSec;
}

bool WasapiCapture::start(const std::wstring& device_substr,
                          uint32_t target_rate,
                          SpscRing<float>& ring_samples,
                          std::string& err) {
    stop();

    if (target_rate == 0) {
        err = "Target sample rate must be non-zero.";
        return false;
    }

    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (ev == nullptr) {
        err = "Failed to create WASAPI stop event.";
        return false;
    }
    stop_event_ = ev;
    stop_requested_.store(false, std::memory_order_release);
    frames_captured_.store(0, std::memory_order_relaxed);
    glitches_.store(0, std::memory_order_relaxed);

    {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        sample_rate_ = 0;
        channels_ = 0;
        active_device_name_.clear();
    }

    std::promise<StartupOutcome> startup_promise;
    std::future<StartupOutcome> startup_future = startup_promise.get_future();

    thread_ = std::thread(&WasapiCapture::capture_thread_main,
                          this,
                          device_substr,
                          target_rate,
                          &ring_samples,
                          &startup_promise);

    StartupOutcome outcome = startup_future.get();
    if (!outcome.ok) {
        err = std::move(outcome.err);
        stop();
        return false;
    }

    running_.store(true, std::memory_order_release);
    return true;
}

void WasapiCapture::stop() {
    stop_requested_.store(true, std::memory_order_release);
    if (stop_event_ != nullptr) {
        SetEvent(static_cast<HANDLE>(stop_event_));
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    if (stop_event_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(stop_event_));
        stop_event_ = nullptr;
    }
    running_.store(false, std::memory_order_release);
}

WasapiStats WasapiCapture::stats() const {
    WasapiStats st;
    st.frames_captured = frames_captured_.load(std::memory_order_relaxed);
    st.glitches = glitches_.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(stats_mutex_);
    st.sample_rate = sample_rate_;
    st.channels = channels_;
    st.active_device_name = active_device_name_;
    return st;
}

void WasapiCapture::capture_thread_main(std::wstring device_substr,
                                        uint32_t target_rate,
                                        SpscRing<float>* ring_samples,
                                        void* startup_promise_ptr) {
    auto* startup_promise = static_cast<std::promise<StartupOutcome>*>(startup_promise_ptr);
    bool promised = false;
    auto fail_startup = [&](const std::string& msg) {
        if (!promised) {
            promised = true;
            startup_promise->set_value(StartupOutcome{false, msg});
        }
    };

    ComInitGuard com_guard(COINIT_MULTITHREADED);
    if (!com_guard.ok()) {
        fail_startup("CoInitializeEx failed: " + hr_hex(com_guard.hr()));
        return;
    }

    ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(kClsidMmDeviceEnumerator, nullptr, CLSCTX_ALL,
                                  kIidImmDeviceEnumerator,
                                  reinterpret_cast<void**>(enumerator.put()));
    if (FAILED(hr) || !enumerator) {
        fail_startup("CoCreateInstance(MMDeviceEnumerator) failed: " + hr_hex(hr));
        return;
    }

    ComPtr<IMMDevice> device;
    std::wstring device_name;
    bool is_loopback = false;

    if (device_substr.empty()) {
        hr = enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, device.put());
        if (SUCCEEDED(hr) && device) {
            device_name = read_device_friendly_name(device.get());
            is_loopback = false;
        } else {
            hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.put());
            if (SUCCEEDED(hr) && device) {
                device_name = read_device_friendly_name(device.get());
                is_loopback = true;
            }
        }
        if (!device) {
            fail_startup("No default WASAPI capture or render endpoint found.");
            return;
        }
    } else {
        const std::wstring needle = to_lower_w(device_substr);
        if (find_matching_device(enumerator.get(), eCapture, needle, device, device_name)) {
            is_loopback = false;
        } else if (find_matching_device(enumerator.get(), eRender, needle, device, device_name)) {
            is_loopback = true;
        } else {
            fail_startup("No matching active WASAPI capture or render endpoint for \"" +
                         wide_to_utf8_local(device_substr) + "\".");
            return;
        }
    }

    ComPtr<IAudioClient> audio_client;
    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                          reinterpret_cast<void**>(audio_client.put()));
    if (FAILED(hr) || !audio_client) {
        fail_startup("IMMDevice::Activate(IAudioClient) failed: " + hr_hex(hr));
        return;
    }

    WAVEFORMATEX* raw_mix_fmt = nullptr;
    hr = audio_client->GetMixFormat(&raw_mix_fmt);
    if (FAILED(hr) || raw_mix_fmt == nullptr) {
        fail_startup("IAudioClient::GetMixFormat failed: " + hr_hex(hr));
        return;
    }
    std::unique_ptr<WAVEFORMATEX, CoTaskMemFreeDeleter> mix_fmt(raw_mix_fmt);

    // Copy mix format into a modifiable byte buffer (may be WAVEFORMATEXTENSIBLE).
    const size_t fmt_bytes = sizeof(WAVEFORMATEX) + mix_fmt->cbSize;
    std::vector<uint8_t> active_fmt_buf(fmt_bytes);
    std::memcpy(active_fmt_buf.data(), mix_fmt.get(), fmt_bytes);
    auto* active_fmt = reinterpret_cast<WAVEFORMATEX*>(active_fmt_buf.data());

    DWORD base_flags = is_loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
    const REFERENCE_TIME buffer_duration_100ns = 500000;  // 50 ms capture cushion (zero latency under event-driven mode)

    bool initialized = false;
    if (active_fmt->nSamplesPerSec != target_rate) {
        active_fmt->nSamplesPerSec = target_rate;
        active_fmt->nAvgBytesPerSec = target_rate * active_fmt->nBlockAlign;
        const DWORD convert_flags = base_flags |
                                    AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                    AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        hr = audio_client->Initialize(AUDCLNT_SHAREMODE_SHARED, convert_flags,
                                      buffer_duration_100ns, 0, active_fmt, nullptr);
        if (SUCCEEDED(hr)) {
            initialized = true;
        } else {
            // Fall back to native mix format.
            std::memcpy(active_fmt_buf.data(), mix_fmt.get(), fmt_bytes);
        }
    }

    if (!initialized) {
        hr = audio_client->Initialize(AUDCLNT_SHAREMODE_SHARED, base_flags,
                                      buffer_duration_100ns, 0, active_fmt, nullptr);
        if (FAILED(hr) && is_loopback) {
            // Some render endpoints may behave better with default periodicity.
            hr = audio_client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                                          0, 0, active_fmt, nullptr);
        }
        if (FAILED(hr)) {
            fail_startup("IAudioClient::Initialize failed: " + hr_hex(hr));
            return;
        }
    }

    const SampleFormatKind fmt_kind = classify_wave_format(active_fmt);
    if (fmt_kind == SampleFormatKind::Unsupported) {
        fail_startup("Unsupported WASAPI mix format (tag=" + std::to_string(active_fmt->wFormatTag) +
                     ", bits=" + std::to_string(active_fmt->wBitsPerSample) + ").");
        return;
    }

    HandleGuard packet_event;
    if (!is_loopback) {
        packet_event.h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (packet_event.h == nullptr) {
            fail_startup("Failed to create WASAPI packet event.");
            return;
        }
        hr = audio_client->SetEventHandle(packet_event.h);
        if (FAILED(hr)) {
            fail_startup("IAudioClient::SetEventHandle failed: " + hr_hex(hr));
            return;
        }
    }

    ComPtr<IAudioCaptureClient> capture_client;
    hr = audio_client->GetService(__uuidof(IAudioCaptureClient),
                                  reinterpret_cast<void**>(capture_client.put()));
    if (FAILED(hr) || !capture_client) {
        fail_startup("IAudioClient::GetService(IAudioCaptureClient) failed: " + hr_hex(hr));
        return;
    }

    DWORD avrt_task_index = 0;
    AvrtGuard avrt_guard(AvSetMmThreadCharacteristicsW(L"Pro Audio", &avrt_task_index));
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        sample_rate_ = active_fmt->nSamplesPerSec;
        channels_ = active_fmt->nChannels;
        active_device_name_ = device_name;
    }

    hr = audio_client->Start();
    if (FAILED(hr)) {
        fail_startup("IAudioClient::Start failed: " + hr_hex(hr));
        return;
    }

    promised = true;
    startup_promise->set_value(StartupOutcome{true, {}});

    std::vector<float> stereo_scratch(4096 * 2, 0.0f);
    const HANDLE stop_h = static_cast<HANDLE>(stop_event_);
    const uint16_t channels = active_fmt->nChannels;
    const uint16_t block_align = active_fmt->nBlockAlign;

    while (!stop_requested_.load(std::memory_order_acquire)) {
        if (!is_loopback && packet_event.h != nullptr) {
            HANDLE wait_handles[2] = {stop_h, packet_event.h};
            DWORD w = WaitForMultipleObjects(2, wait_handles, FALSE, 20);
            if (w == WAIT_OBJECT_0) {
                break;
            }
        } else {
            DWORD w = WaitForSingleObject(stop_h, 2);
            if (w == WAIT_OBJECT_0) {
                break;
            }
        }

        UINT32 packet_frames = 0;
        hr = capture_client->GetNextPacketSize(&packet_frames);
        while (SUCCEEDED(hr) && packet_frames > 0 &&
               !stop_requested_.load(std::memory_order_acquire)) {
            BYTE* data = nullptr;
            UINT32 num_frames = 0;
            DWORD flags = 0;

            hr = capture_client->GetBuffer(&data, &num_frames, &flags, nullptr, nullptr);
            if (FAILED(hr)) {
                break;
            }

            if ((flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0) {
                glitches_.fetch_add(1, std::memory_order_relaxed);
            }

            if (num_frames > 0) {
                const size_t needed = static_cast<size_t>(num_frames) * 2;
                if (stereo_scratch.size() < needed) {
                    stereo_scratch.resize(needed);
                }

                if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || data == nullptr) {
                    std::fill_n(stereo_scratch.data(), needed, 0.0f);
                } else {
                    convert_to_stereo_float(data, num_frames, channels, block_align,
                                            fmt_kind, stereo_scratch.data());
                }

                ring_samples->push(stereo_scratch.data(), needed);
                frames_captured_.fetch_add(num_frames, std::memory_order_relaxed);
            }

            capture_client->ReleaseBuffer(num_frames);
            hr = capture_client->GetNextPacketSize(&packet_frames);
        }
    }

    audio_client->Stop();
}

struct WindowsVolumeMonitor::Impl {
    std::thread thread;
    std::mutex cv_mutex;
    std::condition_variable cv;
    bool stop_requested{false};

    std::atomic<float> linear_gain{1.0f};
    std::atomic<float> scalar{1.0f};
    std::atomic<float> level_db{0.0f};
    std::atomic<bool> muted{false};
    std::atomic<bool> active{false};
};

namespace {

bool resolve_render_endpoint_volume(IMMDeviceEnumerator* enumerator,
                                    const std::wstring& device_hint,
                                    ComPtr<IAudioEndpointVolume>& out_vol,
                                    float& out_min_db,
                                    std::string& err) {
    out_vol.reset();
    if (!enumerator) {
        err = "Null IMMDeviceEnumerator.";
        return false;
    }

    const std::wstring hint_lower = to_lower_w(device_hint);
    ComPtr<IMMDevice> device;
    std::wstring dev_name;

    if (hint_lower.find(L"hi-fi") != std::wstring::npos) {
        if (!find_matching_device(enumerator, eRender, L"hi-fi cable input", device, dev_name)) {
            find_matching_device(enumerator, eRender, L"hi-fi", device, dev_name);
        }
    } else if (hint_lower.find(L"cable output") != std::wstring::npos) {
        find_matching_device(enumerator, eRender, L"cable input", device, dev_name);
    } else if (!hint_lower.empty()) {
        find_matching_device(enumerator, eRender, hint_lower, device, dev_name);
    }

    if (!device) {
        HRESULT hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.put());
        if (FAILED(hr) || !device) {
            err = "No active WASAPI render endpoint found for volume monitor: " + hr_hex(hr);
            return false;
        }
    }

    HRESULT hr = device->Activate(kIidIAudioEndpointVolume, CLSCTX_ALL, nullptr,
                                  reinterpret_cast<void**>(out_vol.put()));
    if (FAILED(hr) || !out_vol) {
        err = "IMMDevice::Activate(IAudioEndpointVolume) failed: " + hr_hex(hr);
        out_vol.reset();
        return false;
    }

    float min_db = -60.0f;
    float max_db = 0.0f;
    float inc_db = 0.5f;
    hr = out_vol->GetVolumeRange(&min_db, &max_db, &inc_db);
    if (FAILED(hr)) {
        err = "IAudioEndpointVolume::GetVolumeRange failed: " + hr_hex(hr);
        out_vol.reset();
        return false;
    }

    out_min_db = min_db;
    return true;
}

bool poll_endpoint_volume(IAudioEndpointVolume* vol,
                          float min_db,
                          std::atomic<float>& linear_gain_out,
                          std::atomic<float>& scalar_out,
                          std::atomic<float>& level_db_out,
                          std::atomic<bool>& muted_out,
                          std::atomic<bool>& active_out) {
    if (!vol) {
        return false;
    }

    BOOL mute_raw = FALSE;
    float scalar = 1.0f;
    float level_db = 0.0f;

    if (FAILED(vol->GetMute(&mute_raw)) ||
        FAILED(vol->GetMasterVolumeLevelScalar(&scalar)) ||
        FAILED(vol->GetMasterVolumeLevel(&level_db))) {
        return false;
    }

    const bool is_muted = (mute_raw != FALSE);
    const float clamped_scalar = std::clamp(scalar, 0.0f, 1.0f);
    float gain = 1.0f;
    if (is_muted || clamped_scalar <= 0.0001f) {
        gain = 0.0f;
    } else if (min_db <= -30.0f) {
        gain = std::pow(10.0f, std::clamp(level_db, -100.0f, 0.0f) / 20.0f);
    } else {
        gain = std::pow(clamped_scalar, 2.2f);
    }

    linear_gain_out.store(gain, std::memory_order_relaxed);
    scalar_out.store(clamped_scalar, std::memory_order_relaxed);
    level_db_out.store(level_db, std::memory_order_relaxed);
    muted_out.store(is_muted, std::memory_order_relaxed);
    active_out.store(true, std::memory_order_release);
    return true;
}

}  // namespace

WindowsVolumeMonitor::WindowsVolumeMonitor() : impl_(std::make_unique<Impl>()) {}

WindowsVolumeMonitor::~WindowsVolumeMonitor() {
    stop();
}

bool WindowsVolumeMonitor::start(const std::wstring& device_hint, std::string& err) {
    stop();

    {
        std::lock_guard<std::mutex> lock(impl_->cv_mutex);
        impl_->stop_requested = false;
    }
    impl_->active.store(false, std::memory_order_relaxed);

    std::promise<StartupOutcome> startup_promise;
    std::future<StartupOutcome> startup_future = startup_promise.get_future();

    impl_->thread = std::thread([this, device_hint, prom = &startup_promise]() {
        bool promised = false;
        auto fail_startup = [&](const std::string& msg) {
            if (!promised) {
                promised = true;
                prom->set_value(StartupOutcome{false, msg});
            }
        };

        ComInitGuard com_guard(COINIT_MULTITHREADED);
        if (!com_guard.ok()) {
            fail_startup("CoInitializeEx failed: " + hr_hex(com_guard.hr()));
            return;
        }

        ComPtr<IMMDeviceEnumerator> enumerator;
        HRESULT hr = CoCreateInstance(kClsidMmDeviceEnumerator, nullptr, CLSCTX_ALL,
                                      kIidImmDeviceEnumerator,
                                      reinterpret_cast<void**>(enumerator.put()));
        if (FAILED(hr) || !enumerator) {
            fail_startup("CoCreateInstance(MMDeviceEnumerator) failed: " + hr_hex(hr));
            return;
        }

        ComPtr<IAudioEndpointVolume> endpoint_vol;
        float min_db = -60.0f;
        std::string local_err;
        if (!resolve_render_endpoint_volume(enumerator.get(), device_hint,
                                            endpoint_vol, min_db, local_err)) {
            fail_startup(local_err);
            return;
        }

        if (!poll_endpoint_volume(endpoint_vol.get(), min_db,
                                  impl_->linear_gain, impl_->scalar,
                                  impl_->level_db, impl_->muted, impl_->active)) {
            fail_startup("Initial IAudioEndpointVolume poll failed.");
            return;
        }

        promised = true;
        prom->set_value(StartupOutcome{true, {}});

        while (true) {
            {
                std::unique_lock<std::mutex> lock(impl_->cv_mutex);
                impl_->cv.wait_for(lock, std::chrono::milliseconds(25), [this]() {
                    return impl_->stop_requested;
                });
                if (impl_->stop_requested) {
                    break;
                }
            }

            if (!endpoint_vol) {
                if (!resolve_render_endpoint_volume(enumerator.get(), device_hint,
                                                    endpoint_vol, min_db, local_err)) {
                    impl_->active.store(false, std::memory_order_relaxed);
                    continue;
                }
            }

            if (!poll_endpoint_volume(endpoint_vol.get(), min_db,
                                      impl_->linear_gain, impl_->scalar,
                                      impl_->level_db, impl_->muted, impl_->active)) {
                endpoint_vol.reset();
                impl_->active.store(false, std::memory_order_relaxed);
            }
        }
    });

    StartupOutcome outcome = startup_future.get();
    if (!outcome.ok) {
        err = std::move(outcome.err);
        stop();
        return false;
    }
    return true;
}

void WindowsVolumeMonitor::stop() {
    if (!impl_) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->cv_mutex);
        impl_->stop_requested = true;
    }
    impl_->cv.notify_all();
    if (impl_->thread.joinable()) {
        impl_->thread.join();
    }
    impl_->active.store(false, std::memory_order_relaxed);
}

VolumeState WindowsVolumeMonitor::state() const {
    VolumeState st;
    if (!impl_) {
        return st;
    }
    st.linear_gain = impl_->linear_gain.load(std::memory_order_relaxed);
    st.scalar = impl_->scalar.load(std::memory_order_relaxed);
    st.level_db = impl_->level_db.load(std::memory_order_relaxed);
    st.muted = impl_->muted.load(std::memory_order_relaxed);
    st.active = impl_->active.load(std::memory_order_acquire);
    return st;
}

float WindowsVolumeMonitor::linear_gain() const {
    if (!impl_) {
        return 1.0f;
    }
    return impl_->linear_gain.load(std::memory_order_relaxed);
}

}  // namespace echoa
