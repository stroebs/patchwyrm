// Patchwyrm for macOS: an AudioServerPlugIn that publishes one device with an
// output and an input stream. Whatever apps play to the output comes back on
// the input. Runs inside coreaudiod's driver host, entirely in user space.
//
// Levels: each client's audio is scaled on its own before the HAL mixes it.
// The bridge process gets the "aux" gain, every other app the "app" gain.
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

#include "patchwyrm/protocol.h"

namespace {

constexpr AudioObjectID kPlugIn = kAudioObjectPlugInObject;
constexpr AudioObjectID kDevice = 2, kStreamIn = 3, kStreamOut = 4;
constexpr Float64 kRate = WYRM_SAMPLE_RATE;
constexpr UInt32 kPeriod = 16384; // frames between zero time stamps
constexpr SInt64 kRingFrames = 65536;
constexpr float kRampStep = 1.f / 240; // 0 -> unity in 5 ms
constexpr size_t kMaxClients = 128;

struct Client {
    std::atomic<UInt32> id{0}; // 0 = free slot
    std::atomic<pid_t> pid{0};
    float gain = -1; // IO thread only; < 0 = take the target at once
};

AudioServerPlugInHostRef g_host;
std::atomic<UInt32> g_refs{1};
std::mutex g_mutex; // configuration and start/stop, never taken by IO
UInt32 g_running;
std::atomic<UInt64> g_anchor{0};
std::atomic<UInt64> g_seed{1};
Float64 g_ticksPerFrame;

Client g_clients[kMaxClients];
std::atomic<float> g_appGain{1.f}, g_auxGain{1.f};
std::atomic<pid_t> g_bridge{0};

float g_ring[kRingFrames * WYRM_CHANNELS];
std::atomic<SInt64> g_written{0}; // sample time just past the newest frame

// ---- Properties -------------------------------------------------------------

AudioStreamBasicDescription Format()
{
    AudioStreamBasicDescription f{};
    f.mSampleRate = kRate;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagsNativeFloatPacked;
    f.mChannelsPerFrame = WYRM_CHANNELS;
    f.mBitsPerChannel = 32;
    f.mBytesPerFrame = f.mBytesPerPacket = WYRM_CHANNELS * sizeof(Float32);
    f.mFramesPerPacket = 1;
    return f;
}

bool SameFormat(const AudioStreamBasicDescription& a)
{
    const auto b = Format();
    return a.mSampleRate == b.mSampleRate && a.mFormatID == b.mFormatID && a.mFormatFlags == b.mFormatFlags &&
           a.mChannelsPerFrame == b.mChannelsPerFrame && a.mBitsPerChannel == b.mBitsPerChannel &&
           a.mBytesPerFrame == b.mBytesPerFrame;
}

CFDictionaryRef CopyLevels()
{
    const double app = g_appGain, aux = g_auxGain;
    const SInt32 bridge = g_bridge;
    const void* keys[] = {CFSTR(WYRM_MAC_KEY_APP), CFSTR(WYRM_MAC_KEY_AUX), CFSTR(WYRM_MAC_KEY_BRIDGE)};
    CFNumberRef values[] = {CFNumberCreate(nullptr, kCFNumberDoubleType, &app),
                            CFNumberCreate(nullptr, kCFNumberDoubleType, &aux),
                            CFNumberCreate(nullptr, kCFNumberSInt32Type, &bridge)};
    CFDictionaryRef d = CFDictionaryCreate(nullptr, keys, reinterpret_cast<const void**>(values), 3,
                                           &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    for (auto v : values) CFRelease(v);
    return d;
}

bool ReadNumber(CFDictionaryRef d, CFStringRef key, double* out)
{
    CFTypeRef v = CFDictionaryGetValue(d, key);
    return v && CFGetTypeID(v) == CFNumberGetTypeID() &&
           CFNumberGetValue(static_cast<CFNumberRef>(v), kCFNumberDoubleType, out) && std::isfinite(*out);
}

// Writes a property's value, or only measures it when `data` is null.
class Out {
public:
    Out(UInt32 capacity, void* data) : cap_(capacity), data_(static_cast<char*>(data)) {}

    template <class T> OSStatus one(const T& v) { return list(&v, 1, false); }
    // Arrays may be read partially, as the HAL allows.
    template <class T> OSStatus list(const T* v, UInt32 n, bool partial = true)
    {
        const UInt32 full = n * UInt32(sizeof(T));
        if (!data_) { size = full; return noErr; }
        if (!partial && cap_ < full) return kAudioHardwareBadPropertySizeError;
        size = std::min(n, cap_ / UInt32(sizeof(T))) * UInt32(sizeof(T));
        std::memcpy(data_, v, size);
        return noErr;
    }
    OSStatus string(CFStringRef s) { return object(CFRetain(s)); }
    // Takes ownership of `o`; the caller of the property releases it.
    OSStatus object(CFTypeRef o)
    {
        const OSStatus e = one(o);
        if (e || !data_) CFRelease(o);
        return e;
    }
    UInt32 size = 0;

private:
    UInt32 cap_;
    char* data_;
};

OSStatus GetPlugIn(const AudioObjectPropertyAddress& a, UInt32 qualSize, const void* qual, Out& out)
{
    switch (a.mSelector) {
    case kAudioObjectPropertyBaseClass: return out.one<AudioClassID>(kAudioObjectClassID);
    case kAudioObjectPropertyClass: return out.one<AudioClassID>(kAudioPlugInClassID);
    case kAudioObjectPropertyOwner: return out.one<AudioObjectID>(kAudioObjectUnknown);
    case kAudioObjectPropertyManufacturer: return out.string(CFSTR("Patchwyrm"));
    case kAudioObjectPropertyOwnedObjects:
    case kAudioPlugInPropertyDeviceList: return out.list(&kDevice, 1);
    case kAudioPlugInPropertyTranslateUIDToDevice: {
        AudioObjectID id = kAudioObjectUnknown;
        if (qual && qualSize == sizeof(CFStringRef)) {
            const CFStringRef uid = *static_cast<const CFStringRef*>(qual);
            if (uid && CFEqual(uid, CFSTR(WYRM_MAC_DEVICE_UID))) id = kDevice;
        }
        return out.one(id);
    }
    case kAudioPlugInPropertyResourceBundle: return out.string(CFSTR(""));
    default: return kAudioHardwareUnknownPropertyError;
    }
}

OSStatus GetDevice(const AudioObjectPropertyAddress& a, Out& out)
{
    static const AudioObjectID streams[] = {kStreamIn, kStreamOut};
    switch (a.mSelector) {
    case kAudioObjectPropertyBaseClass: return out.one<AudioClassID>(kAudioObjectClassID);
    case kAudioObjectPropertyClass: return out.one<AudioClassID>(kAudioDeviceClassID);
    case kAudioObjectPropertyOwner: return out.one<AudioObjectID>(kPlugIn);
    case kAudioObjectPropertyName: return out.string(CFSTR("Patchwyrm"));
    case kAudioObjectPropertyManufacturer: return out.string(CFSTR("Patchwyrm"));
    case kAudioDevicePropertyDeviceUID: return out.string(CFSTR(WYRM_MAC_DEVICE_UID));
    case kAudioDevicePropertyModelUID: return out.string(CFSTR("PatchwyrmModel_UID"));
    case kAudioObjectPropertyOwnedObjects:
    case kAudioDevicePropertyStreams:
        switch (a.mScope) {
        case kAudioObjectPropertyScopeGlobal: return out.list(streams, 2);
        case kAudioObjectPropertyScopeInput: return out.list(&streams[0], 1);
        case kAudioObjectPropertyScopeOutput: return out.list(&streams[1], 1);
        default: return out.list(streams, 0);
        }
    case kAudioObjectPropertyControlList: return out.list(streams, 0);
    case kAudioDevicePropertyTransportType: return out.one<UInt32>(kAudioDeviceTransportTypeVirtual);
    case kAudioDevicePropertyRelatedDevices: return out.list(&kDevice, 1);
    case kAudioDevicePropertyClockDomain: return out.one<UInt32>(0);
    case kAudioDevicePropertyDeviceIsAlive: return out.one<UInt32>(1);
    case kAudioDevicePropertyDeviceIsRunning: {
        std::lock_guard lock(g_mutex);
        return out.one<UInt32>(g_running > 0);
    }
    case kAudioDevicePropertyDeviceCanBeDefaultDevice:
    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: return out.one<UInt32>(1);
    case kAudioDevicePropertyLatency:
    case kAudioDevicePropertySafetyOffset:
    case kAudioDevicePropertyIsHidden: return out.one<UInt32>(0);
    case kAudioDevicePropertyNominalSampleRate: return out.one<Float64>(kRate);
    case kAudioDevicePropertyAvailableNominalSampleRates: {
        const AudioValueRange r{kRate, kRate};
        return out.list(&r, 1);
    }
    case kAudioDevicePropertyPreferredChannelsForStereo: {
        const UInt32 c[] = {1, 2};
        return out.list(c, 2, false);
    }
    case kAudioDevicePropertyPreferredChannelLayout: {
        AudioChannelLayout l{};
        l.mChannelLayoutTag = kAudioChannelLayoutTag_Stereo;
        return out.one(l);
    }
    case kAudioDevicePropertyZeroTimeStampPeriod: return out.one<UInt32>(kPeriod);
    case kAudioObjectPropertyCustomPropertyInfoList: {
        const AudioServerPlugInCustomPropertyInfo i{WYRM_MAC_LEVELS_SELECTOR,
                                                    kAudioServerPlugInCustomPropertyDataTypeCFPropertyList,
                                                    kAudioServerPlugInCustomPropertyDataTypeNone};
        return out.list(&i, 1);
    }
    case WYRM_MAC_LEVELS_SELECTOR: return out.object(CopyLevels());
    default: return kAudioHardwareUnknownPropertyError;
    }
}

OSStatus GetStream(AudioObjectID id, const AudioObjectPropertyAddress& a, Out& out)
{
    const bool input = id == kStreamIn;
    switch (a.mSelector) {
    case kAudioObjectPropertyBaseClass: return out.one<AudioClassID>(kAudioObjectClassID);
    case kAudioObjectPropertyClass: return out.one<AudioClassID>(kAudioStreamClassID);
    case kAudioObjectPropertyOwner: return out.one<AudioObjectID>(kDevice);
    case kAudioObjectPropertyOwnedObjects: return out.list(&id, 0);
    case kAudioObjectPropertyName: return out.string(input ? CFSTR("Patchwyrm Input") : CFSTR("Patchwyrm Output"));
    case kAudioStreamPropertyIsActive: return out.one<UInt32>(1);
    case kAudioStreamPropertyDirection: return out.one<UInt32>(input ? 1 : 0);
    case kAudioStreamPropertyTerminalType:
        return out.one<UInt32>(input ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeSpeaker);
    case kAudioStreamPropertyStartingChannel: return out.one<UInt32>(1);
    case kAudioStreamPropertyLatency: return out.one<UInt32>(0);
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat: return out.one(Format());
    case kAudioStreamPropertyAvailableVirtualFormats:
    case kAudioStreamPropertyAvailablePhysicalFormats: {
        AudioStreamRangedDescription r{};
        r.mFormat = Format();
        r.mSampleRateRange = {kRate, kRate};
        return out.list(&r, 1);
    }
    default: return kAudioHardwareUnknownPropertyError;
    }
}

OSStatus Get(AudioObjectID id, const AudioObjectPropertyAddress& a, UInt32 qualSize, const void* qual, Out& out)
{
    switch (id) {
    case kPlugIn: return GetPlugIn(a, qualSize, qual, out);
    case kDevice: return GetDevice(a, out);
    case kStreamIn:
    case kStreamOut: return GetStream(id, a, out);
    default: return kAudioHardwareBadObjectError;
    }
}

bool Settable(AudioObjectID id, AudioObjectPropertySelector s)
{
    if (id == kDevice) return s == kAudioDevicePropertyNominalSampleRate || s == WYRM_MAC_LEVELS_SELECTOR;
    return (id == kStreamIn || id == kStreamOut) &&
           (s == kAudioStreamPropertyIsActive || s == kAudioStreamPropertyVirtualFormat ||
            s == kAudioStreamPropertyPhysicalFormat);
}

OSStatus SetLevels(CFTypeRef value)
{
    if (!value || CFGetTypeID(value) != CFDictionaryGetTypeID()) return kAudioHardwareIllegalOperationError;
    const auto d = static_cast<CFDictionaryRef>(value);
    constexpr double kMax = double(WYRM_GAIN_MAX) / WYRM_GAIN_UNITY;
    double v;
    if (ReadNumber(d, CFSTR(WYRM_MAC_KEY_APP), &v)) g_appGain = float(std::clamp(v, 0.0, kMax));
    if (ReadNumber(d, CFSTR(WYRM_MAC_KEY_AUX), &v)) g_auxGain = float(std::clamp(v, 0.0, kMax));
    if (ReadNumber(d, CFSTR(WYRM_MAC_KEY_BRIDGE), &v)) g_bridge = pid_t(std::clamp(v, 0.0, 2147483647.0));
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
      const AudioObjectPropertyAddress changed{WYRM_MAC_LEVELS_SELECTOR, kAudioObjectPropertyScopeGlobal,
                                               kAudioObjectPropertyElementMain};
      g_host->PropertiesChanged(g_host, kDevice, 1, &changed);
    });
    return noErr;
}

// ---- Driver interface --------------------------------------------------------

HRESULT QueryInterface(void* driver, REFIID iid, LPVOID* out);
ULONG AddRef(void*) { return ++g_refs; }
ULONG Release(void*)
{
    UInt32 n = g_refs.load();
    while (n && !g_refs.compare_exchange_weak(n, n - 1)) {}
    return n ? n - 1 : 0;
}

OSStatus Initialize(AudioServerPlugInDriverRef, AudioServerPlugInHostRef host)
{
    g_host = host;
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    g_ticksPerFrame = 1e9 * tb.denom / tb.numer / kRate;
    return noErr;
}

OSStatus CreateDevice(AudioServerPlugInDriverRef, CFDictionaryRef, const AudioServerPlugInClientInfo*, AudioObjectID*)
{
    return kAudioHardwareUnsupportedOperationError;
}
OSStatus DestroyDevice(AudioServerPlugInDriverRef, AudioObjectID) { return kAudioHardwareUnsupportedOperationError; }

OSStatus AddDeviceClient(AudioServerPlugInDriverRef, AudioObjectID id, const AudioServerPlugInClientInfo* info)
{
    if (id != kDevice) return kAudioHardwareBadObjectError;
    std::lock_guard lock(g_mutex);
    for (auto& c : g_clients) {
        if (c.id.load() == 0) {
            c.gain = -1;
            c.pid = info->mProcessID;
            c.id.store(info->mClientID, std::memory_order_release);
            break;
        }
    }
    return noErr; // with every slot taken the client still plays, at app gain
}

OSStatus RemoveDeviceClient(AudioServerPlugInDriverRef, AudioObjectID id, const AudioServerPlugInClientInfo* info)
{
    if (id != kDevice) return kAudioHardwareBadObjectError;
    std::lock_guard lock(g_mutex);
    for (auto& c : g_clients)
        if (c.id.load() == info->mClientID) c.id = 0;
    return noErr;
}

OSStatus PerformChange(AudioServerPlugInDriverRef, AudioObjectID, UInt64, void*) { return noErr; }
OSStatus AbortChange(AudioServerPlugInDriverRef, AudioObjectID, UInt64, void*) { return noErr; }

Boolean HasProperty(AudioServerPlugInDriverRef, AudioObjectID id, pid_t, const AudioObjectPropertyAddress* a)
{
    Out out(0, nullptr);
    return Get(id, *a, 0, nullptr, out) == noErr;
}

OSStatus IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID id, pid_t pid,
                            const AudioObjectPropertyAddress* a, Boolean* out)
{
    if (!HasProperty(d, id, pid, a)) return kAudioHardwareUnknownPropertyError;
    *out = Settable(id, a->mSelector);
    return noErr;
}

OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef, AudioObjectID id, pid_t, const AudioObjectPropertyAddress* a,
                             UInt32 qualSize, const void* qual, UInt32* size)
{
    Out out(0, nullptr);
    const OSStatus e = Get(id, *a, qualSize, qual, out);
    *size = out.size;
    return e;
}

OSStatus GetPropertyData(AudioServerPlugInDriverRef, AudioObjectID id, pid_t, const AudioObjectPropertyAddress* a,
                         UInt32 qualSize, const void* qual, UInt32 capacity, UInt32* size, void* data)
{
    Out out(capacity, data);
    const OSStatus e = Get(id, *a, qualSize, qual, out);
    *size = out.size;
    return e;
}

OSStatus SetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID id, pid_t pid,
                         const AudioObjectPropertyAddress* a, UInt32, const void*, UInt32 size, const void* data)
{
    if (!HasProperty(d, id, pid, a)) return kAudioHardwareUnknownPropertyError;
    if (!Settable(id, a->mSelector)) return kAudioHardwareUnsupportedOperationError;
    switch (a->mSelector) {
    case WYRM_MAC_LEVELS_SELECTOR:
        if (size != sizeof(CFTypeRef)) return kAudioHardwareBadPropertySizeError;
        return SetLevels(*static_cast<const CFTypeRef*>(data));
    case kAudioDevicePropertyNominalSampleRate:
        if (size != sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
        return *static_cast<const Float64*>(data) == kRate ? noErr : kAudioHardwareIllegalOperationError;
    case kAudioStreamPropertyIsActive:
        return size == sizeof(UInt32) ? OSStatus(noErr) : OSStatus(kAudioHardwareBadPropertySizeError);
    default:
        if (size != sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
        return SameFormat(*static_cast<const AudioStreamBasicDescription*>(data)) ? noErr
                                                                                  : kAudioDeviceUnsupportedFormatError;
    }
}

OSStatus StartIO(AudioServerPlugInDriverRef, AudioObjectID id, UInt32)
{
    if (id != kDevice) return kAudioHardwareBadObjectError;
    std::lock_guard lock(g_mutex);
    if (g_running++ == 0) {
        std::memset(g_ring, 0, sizeof(g_ring));
        g_written = 0;
        g_anchor = mach_absolute_time();
        ++g_seed;
    }
    return noErr;
}

OSStatus StopIO(AudioServerPlugInDriverRef, AudioObjectID id, UInt32)
{
    if (id != kDevice) return kAudioHardwareBadObjectError;
    std::lock_guard lock(g_mutex);
    if (g_running) --g_running;
    return noErr;
}

OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef, AudioObjectID id, UInt32, Float64* sample, UInt64* host,
                          UInt64* seed)
{
    if (id != kDevice) return kAudioHardwareBadObjectError;
    // Always derived from the anchor, so rounding never accumulates.
    const UInt64 anchor = g_anchor;
    const Float64 ticks = g_ticksPerFrame * kPeriod;
    const Float64 n = std::floor(Float64(mach_absolute_time() - anchor) / ticks);
    *sample = n * kPeriod;
    *host = anchor + UInt64(n * ticks);
    *seed = g_seed;
    return noErr;
}

OSStatus WillDoIOOperation(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32 op, Boolean* will,
                           Boolean* inPlace)
{
    *will = op == kAudioServerPlugInIOOperationReadInput || op == kAudioServerPlugInIOOperationProcessOutput ||
            op == kAudioServerPlugInIOOperationWriteMix;
    *inPlace = true;
    return noErr;
}

OSStatus BeginIOOperation(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32,
                          const AudioServerPlugInIOCycleInfo*)
{
    return noErr;
}
OSStatus EndIOOperation(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32,
                        const AudioServerPlugInIOCycleInfo*)
{
    return noErr;
}

void ApplyClientGain(UInt32 clientID, float* data, UInt32 frames)
{
    Client* client = nullptr;
    for (auto& c : g_clients)
        if (c.id.load(std::memory_order_acquire) == clientID) { client = &c; break; }
    const pid_t bridge = g_bridge;
    const float target = client && bridge && client->pid == bridge ? g_auxGain : g_appGain;
    float gain = client && client->gain >= 0 ? client->gain : target;
    if (gain != 1.f || target != 1.f) {
        for (UInt32 i = 0; i < frames; ++i) {
            gain += std::clamp(target - gain, -kRampStep, kRampStep);
            data[i * 2] *= gain;
            data[i * 2 + 1] *= gain;
        }
    }
    if (client) client->gain = gain;
}

void ZeroRing(SInt64 from, SInt64 to)
{
    for (SInt64 t = std::max(from, to - kRingFrames); t < to; ++t)
        std::memset(&g_ring[(t % kRingFrames) * 2], 0, 2 * sizeof(float));
}

void WriteMix(SInt64 start, const float* in, UInt32 frames)
{
    if (start < 0) return;
    const SInt64 written = g_written.load(std::memory_order_relaxed);
    if (start > written) ZeroRing(written, start); // nobody played in between
    for (UInt32 i = 0; i < frames; ++i) {
        const SInt64 p = ((start + i) % kRingFrames) * 2;
        g_ring[p] = std::clamp(in[i * 2], -1.f, 1.f);
        g_ring[p + 1] = std::clamp(in[i * 2 + 1], -1.f, 1.f);
    }
    g_written.store(std::max(written, start + SInt64(frames)), std::memory_order_release);
}

void ReadInput(SInt64 start, float* out, UInt32 frames)
{
    const SInt64 written = g_written.load(std::memory_order_acquire);
    for (UInt32 i = 0; i < frames; ++i) {
        const SInt64 t = start + i;
        const bool valid = t >= 0 && t < written && t >= written - kRingFrames;
        const SInt64 p = valid ? (t % kRingFrames) * 2 : 0;
        out[i * 2] = valid ? g_ring[p] : 0.f;
        out[i * 2 + 1] = valid ? g_ring[p + 1] : 0.f;
    }
}

OSStatus DoIOOperation(AudioServerPlugInDriverRef, AudioObjectID id, AudioObjectID, UInt32 client, UInt32 op,
                       UInt32 frames, const AudioServerPlugInIOCycleInfo* cycle, void* buffer, void*)
{
    if (id != kDevice) return kAudioHardwareBadObjectError;
    auto* data = static_cast<float*>(buffer);
    switch (op) {
    case kAudioServerPlugInIOOperationReadInput:
        ReadInput(std::llround(cycle->mInputTime.mSampleTime), data, frames);
        break;
    case kAudioServerPlugInIOOperationProcessOutput: ApplyClientGain(client, data, frames); break;
    case kAudioServerPlugInIOOperationWriteMix:
        WriteMix(std::llround(cycle->mOutputTime.mSampleTime), data, frames);
        break;
    default: break;
    }
    return noErr;
}

AudioServerPlugInDriverInterface g_interface = {nullptr,
                                                QueryInterface,
                                                AddRef,
                                                Release,
                                                Initialize,
                                                CreateDevice,
                                                DestroyDevice,
                                                AddDeviceClient,
                                                RemoveDeviceClient,
                                                PerformChange,
                                                AbortChange,
                                                HasProperty,
                                                IsPropertySettable,
                                                GetPropertyDataSize,
                                                GetPropertyData,
                                                SetPropertyData,
                                                StartIO,
                                                StopIO,
                                                GetZeroTimeStamp,
                                                WillDoIOOperation,
                                                BeginIOOperation,
                                                DoIOOperation,
                                                EndIOOperation};
AudioServerPlugInDriverInterface* g_interfacePtr = &g_interface;

HRESULT QueryInterface(void*, REFIID iid, LPVOID* out)
{
    CFUUIDRef wanted = CFUUIDCreateFromUUIDBytes(nullptr, iid);
    const bool ok = CFEqual(wanted, IUnknownUUID) || CFEqual(wanted, kAudioServerPlugInDriverInterfaceUUID);
    CFRelease(wanted);
    if (!ok) {
        *out = nullptr;
        return E_NOINTERFACE;
    }
    AddRef(nullptr);
    *out = &g_interfacePtr;
    return S_OK;
}

} // namespace

// Named in Info.plist under CFPlugInFactories.
extern "C" __attribute__((visibility("default"))) void* Patchwyrm_Create(CFAllocatorRef, CFUUIDRef type)
{
    return CFEqual(type, kAudioServerPlugInTypeUUID) ? &g_interfacePtr : nullptr;
}
