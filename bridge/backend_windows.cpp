// Windows: captures an input with WASAPI and feeds it to the Patchwyrm driver.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winioctl.h>
#include <initguid.h>
#include <audioclient.h>
#include <avrt.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h> // after mmdeviceapi.h
#include <newdev.h>
#include <setupapi.h>
#include <devguid.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>

#include "backend.hpp"
#include "patchwyrm/dsp.hpp"
#include "patchwyrm/protocol.h"

using Microsoft::WRL::ComPtr;

namespace {

std::string utf8(const wchar_t* w)
{
    if (!w) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}
std::wstring wide(const std::string& s, UINT cp = CP_UTF8)
{
    const int n = MultiByteToWideChar(cp, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(cp, 0, s.c_str(), -1, w.data(), n);
    return w;
}

struct HrError : std::runtime_error {
    HrError(const char* what, HRESULT hr) : std::runtime_error(format(what, hr)) {}
    static std::string format(const char* what, HRESULT hr)
    {
        char b[160];
        std::snprintf(b, sizeof b, "%s failed (0x%08lX)", what, static_cast<unsigned long>(hr));
        return b;
    }
};
void check(HRESULT hr, const char* what)
{
    if (FAILED(hr)) throw HrError(what, hr);
}

struct ComInit {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~ComInit() { if (SUCCEEDED(hr)) CoUninitialize(); }
};

struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    explicit Handle(HANDLE v = INVALID_HANDLE_VALUE) : h(v) {}
    ~Handle() { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};

HANDLE open_driver()
{
    return CreateFileW(WYRM_WIN32_DEVICE_PATH, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       nullptr, OPEN_EXISTING, 0, nullptr);
}

std::string endpoint_id(IMMDevice* d)
{
    LPWSTR id = nullptr;
    if (FAILED(d->GetId(&id))) return {};
    std::string s = utf8(id);
    CoTaskMemFree(id);
    return s;
}

std::string endpoint_string(IMMDevice* d, const PROPERTYKEY& key)
{
    ComPtr<IPropertyStore> store;
    if (FAILED(d->OpenPropertyStore(STGM_READ, &store))) return {};
    PROPVARIANT v;
    PropVariantInit(&v);
    std::string s;
    if (SUCCEEDED(store->GetValue(key, &v)) && v.vt == VT_LPWSTR) s = utf8(v.pwszVal);
    PropVariantClear(&v);
    return s;
}

ComPtr<IMMDeviceEnumerator> enumerator()
{
    ComPtr<IMMDeviceEnumerator> e;
    check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, DWORD(CLSCTX_ALL), IID_PPV_ARGS(&e)), "MMDeviceEnumerator");
    return e;
}

// Any mix format WASAPI hands out, converted to interleaved stereo float.
class Converter {
public:
    explicit Converter(const WAVEFORMATEX& f) : channels_(f.nChannels), bytes_(f.wBitsPerSample / 8), stride_(f.nBlockAlign)
    {
        bool is_float = f.wFormatTag == WAVE_FORMAT_IEEE_FLOAT, is_pcm = f.wFormatTag == WAVE_FORMAT_PCM;
        if (f.wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
            const auto& x = reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(f);
            is_float = x.SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
            is_pcm = x.SubFormat == KSDATAFORMAT_SUBTYPE_PCM;
        }
        float_ = is_float;
        if (!channels_ || !((is_float && bytes_ == 4) || (is_pcm && bytes_ >= 2 && bytes_ <= 4)))
            throw std::runtime_error("the input uses an unsupported sample format");
    }
    void convert(const BYTE* in, UINT32 frames, std::vector<float>& out) const
    {
        out.resize(size_t(frames) * 2);
        for (UINT32 i = 0; i < frames; ++i, in += stride_) {
            out[i * 2] = sample(in);
            out[i * 2 + 1] = channels_ > 1 ? sample(in + bytes_) : out[i * 2];
        }
    }

private:
    float sample(const BYTE* p) const
    {
        if (float_) { float f; std::memcpy(&f, p, 4); return f; }
        INT32 v = 0; // left-justify 16, 24 or 32 bits
        std::memcpy(reinterpret_cast<BYTE*>(&v) + 4 - bytes_, p, bytes_);
        return float(v / 2147483648.0);
    }
    unsigned channels_, bytes_, stride_;
    bool float_ = false;
};

class WindowsBackend final : public Backend {
public:
    explicit WindowsBackend(Shared& s) : shared_(s), control_(open_driver())
    {
        if (control_.h == INVALID_HANDLE_VALUE)
            throw std::runtime_error("cannot open the Patchwyrm driver; is it installed? (error " +
                                     std::to_string(GetLastError()) + ")");
        wyrm_status st{};
        if (!status(st) || st.version != WYRM_PROTOCOL_VERSION)
            throw std::runtime_error("the installed driver does not match this version of patchwyrm");
    }
    ~WindowsBackend() override
    {
        stop_input();
    }

    void start(const std::string& mic) override
    {
        stop_input();
        if (mic.empty()) return;
        id_.clear();
        if (mic != "default") id_ = wide(find_input(mic).id);
        else find_input(mic); // refuse up front when Patchwyrm is the default
        thread_ = std::thread([this] { capture_thread(); });
    }

    void levels_changed() override
    {
        const auto q16 = [](float g) { return int(std::lround(double(g) * WYRM_GAIN_UNITY)); };
        const wyrm_levels_msg m{q16(shared_.app_gain), q16(shared_.mic_gain)};
        DWORD got = 0;
        if (!DeviceIoControl(control_.h, WYRM_IOCTL_SET_LEVELS, const_cast<wyrm_levels_msg*>(&m), sizeof m, nullptr, 0,
                             &got, nullptr))
            shared_.report("setting levels failed (error " + std::to_string(GetLastError()) + ")");
    }

    void refresh_meters() override
    {
        wyrm_status st{};
        if (!status(st)) return;
        shared_.peak_app = float(st.peak_app / 2147483648.0);
        shared_.peak_mic = float(st.peak_aux / 2147483648.0);
        shared_.peak_out = float(st.peak_out / 2147483648.0);
    }

    // The driver can be removed or restarted under a running program.
    bool alive() const override
    {
        wyrm_status st{};
        return status(st);
    }

private:
    void stop_input()
    {
        stop_ = true;
        if (thread_.joinable()) thread_.join();
        stop_ = false;
        shared_.clear_problem();
    }

    bool status(wyrm_status& st) const
    {
        DWORD got = 0;
        return DeviceIoControl(control_.h, WYRM_IOCTL_GET_STATUS, nullptr, 0, &st, sizeof st, &got, nullptr) &&
               got == sizeof st;
    }

    void capture_thread()
    {
        ComInit com;
        DWORD task = 0;
        HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
        std::string last;
        while (!stop_) {
            // Unplugged, format changed, default switched: report once, retry.
            try {
                capture();
                last.clear();
            } catch (const std::exception& e) {
                if (last != e.what()) shared_.report("input: " + (last = e.what()) + "; retrying");
                for (int i = 0; i < 10 && !stop_; ++i) Sleep(100);
            }
        }
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    }

    void capture()
    {
        auto devices = enumerator();
        ComPtr<IMMDevice> device;
        if (id_.empty()) check(devices->GetDefaultAudioEndpoint(eCapture, eConsole, &device), "opening the default input");
        else check(devices->GetDevice(id_.c_str(), &device), "opening the input");
        if (endpoint_string(device.Get(), PKEY_DeviceInterface_FriendlyName) == "Patchwyrm")
            throw std::runtime_error("Patchwyrm itself is the default input, which would feed back");
        const std::string current = endpoint_id(device.Get());

        ComPtr<IAudioClient> client;
        check(device->Activate(__uuidof(IAudioClient), DWORD(CLSCTX_ALL), nullptr, &client), "activating the input");
        WAVEFORMATEX* raw = nullptr;
        check(client->GetMixFormat(&raw), "GetMixFormat");
        std::unique_ptr<WAVEFORMATEX, decltype(&CoTaskMemFree)> format(raw, CoTaskMemFree);
        const Converter converter(*format);
        check(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, 0, format.get(), nullptr),
              "starting the input (is microphone access allowed in Windows privacy settings?)");
        Handle event(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        check(client->SetEventHandle(event.h), "SetEventHandle");
        ComPtr<IAudioCaptureClient> capture;
        check(client->GetService(IID_PPV_ARGS(&capture)), "IAudioCaptureClient");

        // A handle of its own: closing it makes the driver drop queued audio.
        Handle driver(open_driver());
        if (driver.h == INVALID_HANDLE_VALUE) throw std::runtime_error("the driver went away");

        wyrm::Resampler resampler(format->nSamplesPerSec, WYRM_SAMPLE_RATE);
        wyrm::DriftController drift(WYRM_SAMPLE_RATE, WYRM_AUX_TARGET);
        std::vector<float> in;
        std::vector<INT32> out;
        ULONGLONG checked = GetTickCount64();
        check(client->Start(), "starting the input");
        shared_.clear_problem();

        while (!stop_) {
            WaitForSingleObject(event.h, 200);
            UINT32 packet = 0;
            check(capture->GetNextPacketSize(&packet), "reading the input");
            while (packet) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                check(capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr), "reading the input");
                if (flags & AUDCLNT_BUFFERFLAGS_SILENT) in.assign(size_t(frames) * 2, 0.f);
                else converter.convert(data, frames, in);
                check(capture->ReleaseBuffer(frames), "reading the input");

                out.clear();
                resampler.push(in.data(), frames, [&](const float* f, size_t n) {
                    for (size_t i = 0; i < n * 2; ++i)
                        out.push_back(INT32(std::clamp(double(f[i]) * 2147483648.0, -2147483648.0, 2147483647.0)));
                });
                push(driver.h, out, resampler, drift);
                check(capture->GetNextPacketSize(&packet), "reading the input");
            }
            if (id_.empty() && GetTickCount64() - checked > 1000) { // follow the default input
                checked = GetTickCount64();
                ComPtr<IMMDevice> now;
                if (SUCCEEDED(devices->GetDefaultAudioEndpoint(eCapture, eConsole, &now)) &&
                    endpoint_id(now.Get()) != current)
                    break;
            }
        }
        client->Stop();
    }

    static void push(HANDLE driver, const std::vector<INT32>& audio, wyrm::Resampler& rs, wyrm::DriftController& drift)
    {
        const size_t total = audio.size() / 2;
        wyrm_push_result r{};
        for (size_t at = 0; at < total;) {
            const DWORD n = DWORD(std::min<size_t>(total - at, WYRM_MAX_PUSH_FRAMES));
            DWORD got = 0;
            if (!DeviceIoControl(driver, WYRM_IOCTL_PUSH_AUX, const_cast<INT32*>(&audio[at * 2]), n * 2 * sizeof(INT32),
                                 &r, sizeof r, &got, nullptr))
                throw std::runtime_error(GetLastError() == ERROR_BUSY ? "another patchwyrm is already feeding the driver"
                                                                       : "the driver rejected audio (error " +
                                                                             std::to_string(GetLastError()) + ")");
            at += n;
        }
        if (!total) return;
        if (r.capture_active) rs.set_correction(drift.update(r.fill, double(total)));
        else drift.restart();
    }

    Shared& shared_;
    ComInit com_;
    Handle control_;
    std::wstring id_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
};

struct DevInfo {
    HDEVINFO h;
    explicit DevInfo(HDEVINFO v) : h(v) {}
    ~DevInfo() { if (h != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(h); }
};

constexpr wchar_t kHardwareId[] = L"ROOT\\Patchwyrm";

int fail(const char* what)
{
    const DWORD e = GetLastError();
    std::fprintf(stderr, "patchwyrm: %s failed (error 0x%08lX)%s\n", what, e,
                 e == ERROR_ACCESS_DENIED ? "; run this from an administrator terminal" : "");
    return 1;
}

// Calls fn for every existing Patchwyrm device node.
template <class Fn> int for_each_node(Fn&& fn)
{
    DevInfo set(SetupDiGetClassDevsW(&GUID_DEVCLASS_MEDIA, L"ROOT", nullptr, 0));
    if (set.h == INVALID_HANDLE_VALUE) return 0;
    SP_DEVINFO_DATA d{sizeof d};
    int found = 0;
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set.h, i, &d); ++i) {
        wchar_t id[256] = {};
        if (SetupDiGetDeviceRegistryPropertyW(set.h, &d, SPDRP_HARDWAREID, nullptr, reinterpret_cast<BYTE*>(id),
                                              sizeof id - 2 * sizeof(wchar_t), nullptr) &&
            _wcsicmp(id, kHardwareId) == 0) {
            ++found;
            fn(set.h, d);
        }
    }
    return found;
}

} // namespace

std::unique_ptr<Backend> make_backend(Shared& s) { return std::make_unique<WindowsBackend>(s); }

bool cable_exists() { return false; } // the driver is shared; nothing to collide with

std::vector<InputDevice> list_inputs()
{
    ComInit com;
    std::vector<InputDevice> list;
    auto e = enumerator();
    ComPtr<IMMDevice> def;
    const std::string def_id = SUCCEEDED(e->GetDefaultAudioEndpoint(eCapture, eConsole, &def)) ? endpoint_id(def.Get()) : "";
    ComPtr<IMMDeviceCollection> all;
    check(e->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &all), "EnumAudioEndpoints");
    UINT n = 0;
    all->GetCount(&n);
    for (UINT i = 0; i < n; ++i) {
        ComPtr<IMMDevice> d;
        if (FAILED(all->Item(i, &d))) continue;
        if (endpoint_string(d.Get(), PKEY_DeviceInterface_FriendlyName) == "Patchwyrm") continue;
        const std::string id = endpoint_id(d.Get());
        list.push_back({id, endpoint_string(d.Get(), PKEY_Device_FriendlyName), id == def_id});
    }
    return list;
}

int install_driver(const std::string& inf)
{
    wchar_t path[MAX_PATH];
    if (!GetFullPathNameW(wide(inf, CP_ACP).c_str(), MAX_PATH, path, nullptr) ||
        GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES)
        return fail("finding the INF file");

    const bool existed = for_each_node([](HDEVINFO, SP_DEVINFO_DATA&) {}) > 0;
    DevInfo set(SetupDiCreateDeviceInfoList(&GUID_DEVCLASS_MEDIA, nullptr));
    SP_DEVINFO_DATA d{sizeof d};
    if (!existed) {
        wchar_t ids[ARRAYSIZE(kHardwareId) + 1] = {}; // REG_MULTI_SZ
        std::memcpy(ids, kHardwareId, sizeof kHardwareId);
        if (set.h == INVALID_HANDLE_VALUE ||
            !SetupDiCreateDeviceInfoW(set.h, L"MEDIA", &GUID_DEVCLASS_MEDIA, nullptr, nullptr, DICD_GENERATE_ID, &d) ||
            !SetupDiSetDeviceRegistryPropertyW(set.h, &d, SPDRP_HARDWAREID, reinterpret_cast<BYTE*>(ids), sizeof ids) ||
            !SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set.h, &d))
            return fail("creating the device");
    }
    BOOL reboot = FALSE;
    if (!UpdateDriverForPlugAndPlayDevicesW(nullptr, kHardwareId, path, INSTALLFLAG_FORCE, &reboot)) {
        const int rc = fail("installing the driver (is it signed, or test signing on?)");
        if (!existed) SetupDiCallClassInstaller(DIF_REMOVE, set.h, &d);
        return rc;
    }
    std::printf("Installed.%s\n", reboot ? " Restart Windows to finish." : "");
    return 0;
}

int uninstall_driver()
{
    bool ok = true;
    const int n = for_each_node([&](HDEVINFO set, SP_DEVINFO_DATA& d) {
        BOOL reboot = FALSE;
        if (!DiUninstallDevice(nullptr, set, &d, 0, &reboot)) {
            fail("removing the device");
            ok = false;
        } else if (reboot) {
            std::printf("Restart Windows to finish.\n");
        }
    });
    if (!n) std::printf("Patchwyrm is not installed.\n");
    else if (ok) std::printf("Removed. The driver package stays in the driver store; delete it with pnputil if you like.\n");
    return ok ? 0 : 1;
}
