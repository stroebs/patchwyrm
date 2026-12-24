// macOS: captures an input and plays it to the Patchwyrm device, where the
// HAL mixes it with the other apps. Levels are applied inside the plug-in.
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <unistd.h>

#include <cstdio>

#include "backend.hpp"
#include "patchwyrm/dsp.hpp"
#include "patchwyrm/protocol.h"

namespace {

void check(OSStatus e, const char* what)
{
    if (e) throw std::runtime_error(std::string(what) + " failed (" + std::to_string(e) + ")");
}

constexpr AudioObjectPropertyAddress address(AudioObjectPropertySelector s,
                                             AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal)
{
    return {s, scope, kAudioObjectPropertyElementMain};
}

std::string text(AudioObjectID id, AudioObjectPropertySelector selector)
{
    const auto a = address(selector);
    CFStringRef s = nullptr;
    UInt32 size = sizeof s;
    if (AudioObjectGetPropertyData(id, &a, 0, nullptr, &size, &s) || !s) return {};
    char b[512] = {};
    CFStringGetCString(s, b, sizeof b, kCFStringEncodingUTF8);
    CFRelease(s);
    return b;
}

std::vector<AudioObjectID> all_devices()
{
    const auto a = address(kAudioHardwarePropertyDevices);
    UInt32 size = 0;
    check(AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0, nullptr, &size), "listing devices");
    std::vector<AudioObjectID> ids(size / sizeof(AudioObjectID));
    check(AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, nullptr, &size, ids.data()), "listing devices");
    ids.resize(size / sizeof(AudioObjectID));
    return ids;
}

AudioObjectID by_uid(const std::string& uid)
{
    for (auto id : all_devices())
        if (text(id, kAudioDevicePropertyDeviceUID) == uid) return id;
    return kAudioObjectUnknown;
}

class MacBackend final : public Backend {
public:
    explicit MacBackend(Shared& s) : shared_(s), cable_(by_uid(WYRM_MAC_DEVICE_UID))
    {
        if (cable_ == kAudioObjectUnknown)
            throw std::runtime_error("the Patchwyrm device is missing; is the plug-in installed?");
    }
    ~MacBackend() override
    {
        stop_input();
    }

    void start(const std::string& mic) override
    {
        stop_input();
        if (mic.empty()) return;
        mic_ = by_uid(find_input(mic).id);
        if (mic_ == kAudioObjectUnknown) throw std::runtime_error("the input went away");
        Float64 rate = 0;
        UInt32 size = sizeof rate;
        const auto a = address(kAudioDevicePropertyNominalSampleRate);
        check(AudioObjectGetPropertyData(mic_, &a, 0, nullptr, &size, &rate), "reading the input's sample rate");
        resampler_ = std::make_unique<wyrm::Resampler>(rate, WYRM_SAMPLE_RATE);
        scratch_.resize(kScratch * 2);

        check(AudioDeviceCreateIOProcID(cable_, on_output, this, &cable_proc_), "opening Patchwyrm");
        check(AudioDeviceCreateIOProcID(mic_, on_input, this, &mic_proc_), "opening the input");
        check(AudioDeviceStart(cable_, cable_proc_), "starting Patchwyrm");
        check(AudioDeviceStart(mic_, mic_proc_), "starting the input");
    }

    void levels_changed() override
    {
        const double app = shared_.app_gain, aux = shared_.mic_gain;
        const SInt32 pid = getpid();
        const void* keys[] = {CFSTR(WYRM_MAC_KEY_APP), CFSTR(WYRM_MAC_KEY_AUX), CFSTR(WYRM_MAC_KEY_BRIDGE)};
        CFNumberRef v[] = {CFNumberCreate(nullptr, kCFNumberDoubleType, &app),
                           CFNumberCreate(nullptr, kCFNumberDoubleType, &aux),
                           CFNumberCreate(nullptr, kCFNumberSInt32Type, &pid)};
        CFDictionaryRef d = CFDictionaryCreate(nullptr, keys, reinterpret_cast<const void**>(v), 3,
                                               &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const auto a = address(WYRM_MAC_LEVELS_SELECTOR);
        const OSStatus e = AudioObjectSetPropertyData(cable_, &a, 0, nullptr, sizeof d, &d);
        CFRelease(d);
        for (auto n : v) CFRelease(n);
        if (e) shared_.report("setting levels failed (" + std::to_string(e) + ")");
    }
    // The plug-in does not meter apps; the input's peak is measured here.
    bool has_app_meter() const override { return false; }

private:
    static constexpr UInt32 kScratch = 8192;

    void stop_input()
    {
        stop(mic_, mic_proc_);
        stop(cable_, cable_proc_);
        mic_proc_ = cable_proc_ = nullptr;
        ring_.discard(ring_.fill());
        drift_.restart();
    }

    static void stop(AudioObjectID id, AudioDeviceIOProcID proc)
    {
        if (!proc) return;
        AudioDeviceStop(id, proc);
        AudioDeviceDestroyIOProcID(id, proc);
    }

    static OSStatus on_input(AudioObjectID, const AudioTimeStamp*, const AudioBufferList* in, const AudioTimeStamp*,
                             AudioBufferList*, const AudioTimeStamp*, void* self)
    {
        static_cast<MacBackend*>(self)->input(in);
        return noErr;
    }
    static OSStatus on_output(AudioObjectID, const AudioTimeStamp*, const AudioBufferList*, const AudioTimeStamp*,
                              AudioBufferList* out, const AudioTimeStamp*, void* self)
    {
        static_cast<MacBackend*>(self)->output(out);
        return noErr;
    }

    void input(const AudioBufferList* list)
    {
        // First two channels, whether interleaved or one buffer per channel.
        const float *l = nullptr, *r = nullptr;
        UInt32 stride_l = 0, stride_r = 0, frames = 0;
        for (UInt32 b = 0; b < list->mNumberBuffers && !r; ++b) {
            const AudioBuffer& buf = list->mBuffers[b];
            if (!buf.mData || !buf.mNumberChannels) continue;
            const auto* data = static_cast<const float*>(buf.mData);
            const UInt32 n = buf.mDataByteSize / (buf.mNumberChannels * UInt32(sizeof(float)));
            if (!l) {
                l = data;
                stride_l = buf.mNumberChannels;
                frames = n;
                if (buf.mNumberChannels > 1) { r = data + 1; stride_r = stride_l; }
            } else if (n == frames) {
                r = data;
                stride_r = buf.mNumberChannels;
            }
        }
        if (!l) return;
        if (!r) { r = l; stride_r = stride_l; }

        float peak = 0;
        size_t made = 0;
        for (UInt32 at = 0; at < frames;) {
            const UInt32 n = std::min(frames - at, kScratch);
            for (UInt32 i = 0; i < n; ++i) {
                scratch_[i * 2] = l[(at + i) * stride_l];
                scratch_[i * 2 + 1] = r[(at + i) * stride_r];
                peak = std::max({peak, std::abs(scratch_[i * 2]), std::abs(scratch_[i * 2 + 1])});
            }
            resampler_->push(scratch_.data(), n, [&](const float* f, size_t c) { ring_.push(f, c); made += c; });
            at += n;
        }
        raise_peak(shared_.peak_mic, peak * shared_.mic_gain);
        if (made) resampler_->set_correction(drift_.update(double(ring_.fill()), double(made)));
    }

    void output(AudioBufferList* list)
    {
        for (UInt32 b = 0; b < list->mNumberBuffers; ++b) {
            AudioBuffer& buf = list->mBuffers[b];
            if (!buf.mData) continue;
            if (b == 0 && buf.mNumberChannels == 2)
                reader_.read(static_cast<float*>(buf.mData), buf.mDataByteSize / (2 * sizeof(float)), kTarget, kTarget * 4);
            else
                std::memset(buf.mData, 0, buf.mDataByteSize);
        }
    }

    // Both sides may run 512-frame cycles, so hold a little more than one each.
    static constexpr size_t kTarget = 1536;

    Shared& shared_;
    AudioObjectID cable_, mic_ = kAudioObjectUnknown;
    AudioDeviceIOProcID cable_proc_ = nullptr, mic_proc_ = nullptr;
    std::unique_ptr<wyrm::Resampler> resampler_;
    wyrm::DriftController drift_{WYRM_SAMPLE_RATE, double(kTarget)};
    wyrm::Ring ring_{16384};
    wyrm::PrimedReader reader_{ring_};
    std::vector<float> scratch_;
};

} // namespace

std::unique_ptr<Backend> make_backend(Shared& s) { return std::make_unique<MacBackend>(s); }

bool cable_exists() { return false; } // the plug-in is shared; nothing to collide with

std::vector<InputDevice> list_inputs()
{
    AudioObjectID def = kAudioObjectUnknown;
    UInt32 size = sizeof def;
    const auto d = address(kAudioHardwarePropertyDefaultInputDevice);
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &d, 0, nullptr, &size, &def);
    std::vector<InputDevice> list;
    for (auto id : all_devices()) {
        const auto s = address(kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput);
        UInt32 streams = 0;
        if (AudioObjectGetPropertyDataSize(id, &s, 0, nullptr, &streams) || !streams) continue;
        const std::string uid = text(id, kAudioDevicePropertyDeviceUID);
        if (uid == WYRM_MAC_DEVICE_UID) continue;
        list.push_back({uid, text(id, kAudioObjectPropertyName), id == def});
    }
    return list;
}
