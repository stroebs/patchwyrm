// Plays a tone to the installed Patchwyrm driver through WASAPI, feeds another
// through the control device, and checks what the Patchwyrm input records.
// Needs the driver, so it is not a CTest test. Run it by hand on a test machine.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winioctl.h>
#include <initguid.h>
#include <audioclient.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h> // after mmdeviceapi.h
#include <setupapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "patchwyrm/protocol.h"

using Microsoft::WRL::ComPtr;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kRate = WYRM_SAMPLE_RATE;
constexpr double kAppHz = 1000, kAuxHz = 1700, kAmp = 0.25;

int g_failures = 0;
void expect(bool ok, const char* what)
{
    std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    std::fflush(stdout);
    if (!ok) ++g_failures;
}

void check(HRESULT hr, const char* what)
{
    if (SUCCEEDED(hr)) return;
    char b[160];
    std::snprintf(b, sizeof b, "%s failed (0x%08lX)", what, static_cast<unsigned long>(hr));
    throw std::runtime_error(b);
}

struct Com {
    Com() { check(CoInitializeEx(nullptr, COINIT_MULTITHREADED), "CoInitializeEx"); }
    ~Com() { CoUninitialize(); }
};

HANDLE open_control()
{
    return CreateFileW(WYRM_WIN32_DEVICE_PATH, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       nullptr, OPEN_EXISTING, 0, nullptr);
}

ComPtr<IMMDevice> find_endpoint(EDataFlow flow)
{
    ComPtr<IMMDeviceEnumerator> e;
    check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, DWORD(CLSCTX_ALL), IID_PPV_ARGS(&e)), "MMDeviceEnumerator");
    ComPtr<IMMDeviceCollection> all;
    check(e->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &all), "EnumAudioEndpoints");
    UINT n = 0;
    all->GetCount(&n);
    for (UINT i = 0; i < n; ++i) {
        ComPtr<IMMDevice> d;
        ComPtr<IPropertyStore> store;
        if (FAILED(all->Item(i, &d)) || FAILED(d->OpenPropertyStore(STGM_READ, &store))) continue;
        PROPVARIANT v;
        PropVariantInit(&v);
        const bool match = SUCCEEDED(store->GetValue(PKEY_DeviceInterface_FriendlyName, &v)) && v.vt == VT_LPWSTR &&
                           !std::wcscmp(v.pwszVal, L"Patchwyrm");
        PropVariantClear(&v);
        if (match) return d;
    }
    return nullptr;
}

ComPtr<IMMDevice> wait_endpoint(EDataFlow flow)
{
    for (int i = 0; i < 20; ++i, Sleep(500))
        if (auto d = find_endpoint(flow)) return d;
    return nullptr;
}

struct Stream {
    ComPtr<IAudioClient> client;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT32 frames = 0;

    explicit Stream(IMMDevice* d)
    {
        check(d->Activate(__uuidof(IAudioClient), DWORD(CLSCTX_ALL), nullptr, &client), "Activate");
        WAVEFORMATEX f{WAVE_FORMAT_IEEE_FLOAT, 2, kRate, kRate * 8, 8, 32, 0};
        check(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                 AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                     AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                 1000000 /* 100 ms */, 0, &f, nullptr),
              "Initialize");
        check(client->SetEventHandle(event), "SetEventHandle");
        check(client->GetBufferSize(&frames), "GetBufferSize");
    }
    ~Stream()
    {
        client->Stop();
        CloseHandle(event);
    }
};

// Plays a continuous sine until destroyed.
class Player {
public:
    explicit Player(IMMDevice* d) : device_(d), thread_([this] { run(); }) {}
    ~Player()
    {
        stop_ = true;
        thread_.join();
    }

private:
    void run()
    {
        try {
            Com com;
            Stream s(device_.Get());
            ComPtr<IAudioRenderClient> out;
            check(s.client->GetService(IID_PPV_ARGS(&out)), "IAudioRenderClient");
            unsigned long long at = 0;
            const auto fill = [&] {
                UINT32 pad = 0;
                check(s.client->GetCurrentPadding(&pad), "GetCurrentPadding");
                const UINT32 n = s.frames - pad;
                if (!n) return;
                BYTE* p = nullptr;
                check(out->GetBuffer(n, &p), "render GetBuffer");
                auto* f = reinterpret_cast<float*>(p);
                for (UINT32 i = 0; i < n; ++i, ++at)
                    f[i * 2] = f[i * 2 + 1] = float(kAmp * std::sin(2 * kPi * kAppHz * double(at % kRate) / kRate));
                check(out->ReleaseBuffer(n, 0), "render ReleaseBuffer");
            };
            fill();
            check(s.client->Start(), "render Start");
            while (!stop_) {
                WaitForSingleObject(s.event, 200);
                fill();
            }
        } catch (const std::exception& e) {
            std::printf("render: %s\n", e.what());
            expect(false, "playback");
        }
    }
    ComPtr<IMMDevice> device_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

// Plays the part of the bridge: keeps 50 ms of another sine queued in the driver.
class Pusher {
public:
    Pusher() : thread_([this] { run(); }) {}
    ~Pusher()
    {
        stop_ = true;
        thread_.join();
    }

private:
    void run()
    {
        const HANDLE h = open_control();
        unsigned long long at = 0;
        std::vector<INT32> b(480 * 2);
        while (!stop_) {
            wyrm_push_result r{};
            do {
                for (size_t i = 0; i < 480; ++i)
                    b[i * 2] = b[i * 2 + 1] =
                        INT32(kAmp * 2147483647.0 * std::sin(2 * kPi * kAuxHz * double((at + i) % kRate) / kRate));
                DWORD got = 0;
                if (!DeviceIoControl(h, WYRM_IOCTL_PUSH_AUX, b.data(), DWORD(b.size() * 4), &r, sizeof r, &got, nullptr)) {
                    expect(false, "pushing audio to the driver");
                    CloseHandle(h);
                    return;
                }
                at += r.accepted;
            } while (r.capture_active && r.accepted && r.fill < 2400);
            Sleep(2);
        }
        CloseHandle(h);
    }
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

std::vector<float> record(IMMDevice* d, size_t want)
{
    Stream s(d);
    ComPtr<IAudioCaptureClient> in;
    check(s.client->GetService(IID_PPV_ARGS(&in)), "IAudioCaptureClient");
    check(s.client->Start(), "capture Start");
    std::vector<float> x;
    const ULONGLONG limit = GetTickCount64() + want * 1000 / kRate + 5000;
    while (x.size() < want && GetTickCount64() < limit) {
        WaitForSingleObject(s.event, 200);
        UINT32 packet = 0;
        check(in->GetNextPacketSize(&packet), "GetNextPacketSize");
        while (packet) {
            BYTE* p = nullptr;
            UINT32 n = 0;
            DWORD flags = 0;
            check(in->GetBuffer(&p, &n, &flags, nullptr, nullptr), "capture GetBuffer");
            for (UINT32 i = 0; i < n; ++i)
                x.push_back(flags & AUDCLNT_BUFFERFLAGS_SILENT ? 0.f : reinterpret_cast<const float*>(p)[i * 2]);
            check(in->ReleaseBuffer(n), "capture ReleaseBuffer");
            check(in->GetNextPacketSize(&packet), "GetNextPacketSize");
        }
    }
    return x;
}

double level(const float* x, size_t n, double hz)
{
    double s = 0, c = 0;
    for (size_t i = 0; i < n; ++i) {
        s += x[i] * std::sin(2 * kPi * hz * double(i) / kRate);
        c += x[i] * std::cos(2 * kPi * hz * double(i) / kRate);
    }
    return 2 * std::hypot(s, c) / double(n);
}

bool set_levels(HANDLE h, double app, double aux)
{
    wyrm_levels_msg m{int(std::lround(app * WYRM_GAIN_UNITY)), int(std::lround(aux * WYRM_GAIN_UNITY))};
    DWORD got = 0;
    return DeviceIoControl(h, WYRM_IOCTL_SET_LEVELS, &m, sizeof m, nullptr, 0, &got, nullptr) != 0;
}

// Judges the median 100 ms window, so one scheduling hiccup of a busy virtual
// machine is reported as a glitch and not as a wrong level.
void measure(HANDLE h, IMMDevice* in, double app, double aux, int seconds)
{
    expect(set_levels(h, app, aux), "set levels");
    Sleep(100);
    const auto x = record(in, size_t(kRate) * (seconds + 1));
    char what[160];
    if (x.size() < size_t(kRate) * (seconds + 1)) {
        std::snprintf(what, sizeof what, "recording: only %zu frames arrived", x.size());
        expect(false, what);
        return;
    }
    constexpr size_t w = kRate / 10; // whole cycles of both tones
    std::vector<double> a, b;
    int glitched = 0;
    for (size_t at = kRate; at + w <= x.size(); at += w) {
        a.push_back(level(&x[at], w, kAppHz));
        b.push_back(level(&x[at], w, kAuxHz));
        double power = 0;
        for (size_t i = 0; i < w; ++i) power += double(x[at + i]) * x[at + i];
        const double rest = power / double(w) - (a.back() * a.back() + b.back() * b.back()) / 2;
        if (rest > 1e-6) ++glitched; // residual above -60 dBFS
    }
    std::nth_element(a.begin(), a.begin() + a.size() / 2, a.end());
    std::nth_element(b.begin(), b.begin() + b.size() / 2, b.end());
    const double ga = a[a.size() / 2], gb = b[b.size() / 2];
    std::snprintf(what, sizeof what, "app x%.2f: %.4f (want %.4f), aux x%.2f: %.4f (want %.4f)", app, ga, app * kAmp, aux,
                  gb, aux * kAmp);
    expect(std::abs(ga - app * kAmp) < 0.005 && std::abs(gb - aux * kAmp) < 0.005, what);
    std::snprintf(what, sizeof what, "%d of %zu windows glitched", glitched, a.size());
    expect(glitched * 10 <= int(a.size()), what);
}

void bad_requests(HANDLE h)
{
    DWORD got = 0;
    char b[64] = {};
    wyrm_push_result r{};
    expect(!DeviceIoControl(h, WYRM_IOCTL_GET_STATUS, nullptr, 0, b, 4, &got, nullptr), "short status buffer is refused");
    expect(!DeviceIoControl(h, WYRM_IOCTL_SET_LEVELS, b, 3, nullptr, 0, &got, nullptr), "short level request is refused");
    expect(!DeviceIoControl(h, WYRM_IOCTL_PUSH_AUX, b, 7, &r, sizeof r, &got, nullptr), "partial frame is refused");
    std::vector<char> big((WYRM_MAX_PUSH_FRAMES + 1) * 8);
    expect(!DeviceIoControl(h, WYRM_IOCTL_PUSH_AUX, big.data(), DWORD(big.size()), &r, sizeof r, &got, nullptr),
           "oversized push is refused");
    expect(!DeviceIoControl(h, CTL_CODE(0x8000u, 0x8ff, METHOD_BUFFERED, FILE_ANY_ACCESS), nullptr, 0, nullptr, 0, &got,
                            nullptr),
           "unknown request is refused");
    const HANDLE first = open_control();
    const bool one = DeviceIoControl(first, WYRM_IOCTL_PUSH_AUX, b, 8, &r, sizeof r, &got, nullptr) != 0;
    const bool two = DeviceIoControl(h, WYRM_IOCTL_PUSH_AUX, b, 8, &r, sizeof r, &got, nullptr) != 0;
    expect(one && !two && GetLastError() == ERROR_BUSY, "only one process can feed audio");
    CloseHandle(first);
}

void exclusive(IMMDevice* d, WORD bits)
{
    char what[120];
    HRESULT hr = S_OK;
    WAVEFORMATEXTENSIBLE f{};
    f.Format = {WAVE_FORMAT_EXTENSIBLE, 2, kRate, DWORD(kRate) * bits / 4, WORD(bits / 4), bits, 22};
    f.Samples.wValidBitsPerSample = bits;
    f.dwChannelMask = KSAUDIO_SPEAKER_STEREO;
    f.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    REFERENCE_TIME period = 100000;
    ComPtr<IAudioClient> c;
    const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    int wakes = 0;
    bool reported = false;
    for (int attempt = 0; attempt < 2; ++attempt) {
        c.Reset();
        hr = d->Activate(__uuidof(IAudioClient), DWORD(CLSCTX_ALL), nullptr, &c);
        reported = SUCCEEDED(hr) && c->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &f.Format, nullptr) == S_OK;
        if (SUCCEEDED(hr))
            hr = c->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, period, &f.Format, nullptr);
        if (hr != AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) break;
        UINT32 n = 0;
        c->GetBufferSize(&n);
        period = REFERENCE_TIME(10000000.0 * n / kRate + 0.5);
    }
    if (SUCCEEDED(hr)) hr = c->SetEventHandle(event);
    if (SUCCEEDED(hr)) hr = c->Start();
    if (SUCCEEDED(hr)) {
        for (int i = 0; i < 20; ++i) wakes += WaitForSingleObject(event, 100) == WAIT_OBJECT_0;
        c->Stop();
    }
    std::snprintf(what, sizeof what, "exclusive mode, %d bit: reported %s, 0x%08lX, %d of 20 wake-ups", bits,
                  reported ? "yes" : "no", static_cast<unsigned long>(hr), wakes);
    expect(reported && SUCCEEDED(hr) && wakes >= 18, what);
    CloseHandle(event);
}

std::string property_text(IPropertyStore* store, const PROPERTYKEY& key)
{
    PROPVARIANT v;
    PropVariantInit(&v);
    char b[200] = "?";
    if (SUCCEEDED(store->GetValue(key, &v)) && v.vt == VT_LPWSTR) std::snprintf(b, sizeof b, "%ls", v.pwszVal);
    PropVariantClear(&v);
    return b;
}

std::string guid_text(const GUID& g)
{
    wchar_t w[40] = {};
    StringFromGUID2(g, w, 40);
    char b[40];
    std::snprintf(b, sizeof b, "%ls", w);
    return b;
}

// Reads one KS pin property. Returns the byte count, or -1 with the error set.
int pin_property(HANDLE h, ULONG id, ULONG pin, void* out, DWORD size)
{
    KSP_PIN p{};
    p.Property.Set = KSPROPSETID_Pin;
    p.Property.Id = id;
    p.Property.Flags = KSPROPERTY_TYPE_GET;
    p.PinId = pin;
    OVERLAPPED o{};
    o.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    DWORD got = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_KS_PROPERTY, &p, sizeof p, out, size, &got, &o);
    if (!ok && GetLastError() == ERROR_IO_PENDING) ok = GetOverlappedResult(h, &o, &got, TRUE);
    const DWORD e = GetLastError();
    CloseHandle(o.hEvent);
    SetLastError(e);
    return ok ? int(got) : -1;
}

void dump_filters()
{
    const HDEVINFO set = SetupDiGetClassDevsW(&KSCATEGORY_AUDIO, nullptr, nullptr, DIGCF_DEVICEINTERFACE);
    SP_DEVICE_INTERFACE_DATA d{sizeof d};
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(set, nullptr, &KSCATEGORY_AUDIO, i, &d); ++i) {
        alignas(8) BYTE raw[2048] = {};
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(raw);
        detail->cbSize = sizeof *detail;
        if (!SetupDiGetDeviceInterfaceDetailW(set, &d, detail, sizeof raw, nullptr, nullptr)) continue;
        std::printf("filter %ls flags 0x%lX\n", detail->DevicePath, d.Flags);
        const HANDLE h = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                     nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            std::printf("  open failed: %lu\n", GetLastError());
            continue;
        }
        ULONG pins = 0;
        if (pin_property(h, KSPROPERTY_PIN_CTYPES, 0, &pins, sizeof pins) < 0)
            std::printf("  pin count failed: %lu\n", GetLastError());
        for (ULONG p = 0; p < pins; ++p) {
            ULONG flow = 0, comm = 0;
            GUID category{};
            pin_property(h, KSPROPERTY_PIN_DATAFLOW, p, &flow, sizeof flow);
            pin_property(h, KSPROPERTY_PIN_COMMUNICATION, p, &comm, sizeof comm);
            pin_property(h, KSPROPERTY_PIN_CATEGORY, p, &category, sizeof category);
            alignas(8) BYTE ranges[1024] = {};
            const int bytes = pin_property(h, KSPROPERTY_PIN_DATARANGES, p, ranges, sizeof ranges);
            std::printf("  pin %lu flow %lu comm %lu category %s ranges %d bytes, count %lu\n", p, flow, comm,
                        guid_text(category).c_str(), bytes, reinterpret_cast<KSMULTIPLE_ITEM*>(ranges)->Count);
            alignas(8) BYTE link[2048] = {};
            if (pin_property(h, KSPROPERTY_PIN_PHYSICALCONNECTION, p, link, sizeof link) >= 0) {
                const auto* c = reinterpret_cast<const KSPIN_PHYSICALCONNECTION*>(link);
                std::printf("    connects to pin %lu of %ls\n", c->Pin, c->SymbolicLinkName);
            } else {
                std::printf("    no physical connection (%lu)\n", GetLastError());
            }
        }
        CloseHandle(h);
    }
    std::printf("end of filters (%lu)\n", GetLastError());
    SetupDiDestroyDeviceInfoList(set);
}

// Everything Windows knows about audio devices, for working out why ours are missing.
int dump()
{
    std::printf("remote session: %d\n", GetSystemMetrics(SM_REMOTESESSION));
    Com com;
    ComPtr<IMMDeviceEnumerator> e;
    check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, DWORD(CLSCTX_ALL), IID_PPV_ARGS(&e)), "MMDeviceEnumerator");
    ComPtr<IMMDeviceCollection> all;
    check(e->EnumAudioEndpoints(eAll, DEVICE_STATEMASK_ALL, &all), "EnumAudioEndpoints");
    UINT n = 0;
    all->GetCount(&n);
    std::printf("%u endpoints in any state\n", n);
    for (UINT i = 0; i < n; ++i) {
        ComPtr<IMMDevice> d;
        ComPtr<IPropertyStore> store;
        DWORD state = 0;
        if (FAILED(all->Item(i, &d)) || FAILED(d->OpenPropertyStore(STGM_READ, &store))) continue;
        d->GetState(&state);
        std::printf("endpoint state %lu, name '%s', interface '%s'\n", state,
                    property_text(store.Get(), PKEY_Device_FriendlyName).c_str(),
                    property_text(store.Get(), PKEY_DeviceInterface_FriendlyName).c_str());
    }
    dump_filters();
    return 0;
}

int run(bool quick)
{
    if (GetSystemMetrics(SM_REMOTESESSION))
        std::puts("note: this is a remote (or Hyper-V enhanced) session, which hides local audio devices");
    Com com;
    const auto out = wait_endpoint(eRender), in = wait_endpoint(eCapture);
    expect(out != nullptr, "the Patchwyrm output exists");
    expect(in != nullptr, "the Patchwyrm input exists");
    const HANDLE h = open_control();
    expect(h != INVALID_HANDLE_VALUE, "the control device opens");
    if (!out || !in || h == INVALID_HANDLE_VALUE) return 1;
    wyrm_status st{};
    DWORD got = 0;
    expect(DeviceIoControl(h, WYRM_IOCTL_GET_STATUS, nullptr, 0, &st, sizeof st, &got, nullptr) &&
               st.version == WYRM_PROTOCOL_VERSION,
           "the driver version matches");
    {
        Player player(out.Get());
        Pusher pusher;
        measure(h, in.Get(), 1, 0, 1);
        measure(h, in.Get(), 0.5, 1, quick ? 1 : 10);
        if (!quick) {
            measure(h, in.Get(), 0, 0.5, 1);
            measure(h, in.Get(), 0, 0, 1);
        }
    }
    set_levels(h, 1, 1);
    if (!quick) {
        bad_requests(h);
        for (WORD bits : {WORD(16), WORD(32)}) {
            exclusive(out.Get(), bits);
            exclusive(in.Get(), bits);
        }
        // Streams starting and stopping in every order.
        for (int i = 0; i < 40; ++i) {
            auto p = std::make_unique<Player>(out.Get());
            if (i & 1) Sleep(DWORD(i));
            std::thread other([&] {
                Com c;
                try {
                    record(in.Get(), size_t(100 + i * 60));
                } catch (const std::exception& e) {
                    std::printf("record: %s\n", e.what());
                    expect(false, "recording while streams start and stop");
                }
            });
            if (i & 2) p.reset();
            other.join();
        }
        expect(true, "survived 40 overlapping starts and stops");
    }
    CloseHandle(h);
    return g_failures ? 1 : 0;
}

} // namespace

int main(int argc, char** argv)
{
    int rc = 1;
    try {
        if (argc > 1 && !std::strcmp(argv[1], "dump")) return dump();
        rc = run(argc > 1 && !std::strcmp(argv[1], "quick"));
    } catch (const std::exception& e) {
        std::printf("FAIL  %s\n", e.what());
    }
    std::puts(rc ? "FAILED" : "passed");
    return rc;
}
