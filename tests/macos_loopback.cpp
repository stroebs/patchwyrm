// Loopback test against the installed macOS plug-in. This process plays one
// tone as an ordinary app and records the device; a child plays another tone
// under the bridge's pid. Each must come back scaled by its own level.
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "patchwyrm/protocol.h"

extern char** environ;

static constexpr double kPi = 3.14159265358979323846;

struct Player {
    double hz = 0, amp = 0;
    unsigned long long frame = 0;
    std::vector<float> recorded;
    std::atomic<size_t> count{0};
};

static OSStatus io(AudioObjectID, const AudioTimeStamp*, const AudioBufferList* in, const AudioTimeStamp*,
                   AudioBufferList* out, const AudioTimeStamp*, void* ctx)
{
    auto& p = *static_cast<Player*>(ctx);
    if (out && out->mNumberBuffers && out->mBuffers[0].mData) {
        auto* d = static_cast<float*>(out->mBuffers[0].mData);
        const UInt32 n = out->mBuffers[0].mDataByteSize / 8;
        for (UInt32 i = 0; i < n; ++i, ++p.frame)
            d[i * 2] = d[i * 2 + 1] = float(p.amp * std::sin(2 * kPi * p.hz * double(p.frame % 48000) / 48000));
    }
    if (in && in->mNumberBuffers && in->mBuffers[0].mData) {
        const auto* d = static_cast<const float*>(in->mBuffers[0].mData);
        const UInt32 n = in->mBuffers[0].mDataByteSize / 8;
        size_t c = p.count.load();
        for (UInt32 i = 0; i < n && c < p.recorded.size(); ++i) p.recorded[c++] = d[i * 2];
        p.count = c;
    }
    return noErr;
}

static AudioObjectID find_device()
{
    CFStringRef uid = CFSTR(WYRM_MAC_DEVICE_UID);
    AudioObjectPropertyAddress a{kAudioHardwarePropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal,
                                 kAudioObjectPropertyElementMain};
    AudioObjectID id = 0;
    UInt32 size = sizeof id;
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, sizeof uid, &uid, &size, &id);
    return id;
}

static OSStatus set_levels(AudioObjectID device, double app, double aux, SInt32 pid)
{
    const void* keys[] = {CFSTR(WYRM_MAC_KEY_APP), CFSTR(WYRM_MAC_KEY_AUX), CFSTR(WYRM_MAC_KEY_BRIDGE)};
    const void* values[] = {CFNumberCreate(nullptr, kCFNumberDoubleType, &app),
                            CFNumberCreate(nullptr, kCFNumberDoubleType, &aux),
                            CFNumberCreate(nullptr, kCFNumberSInt32Type, &pid)};
    CFDictionaryRef d = CFDictionaryCreate(nullptr, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
                                           &kCFTypeDictionaryValueCallBacks);
    AudioObjectPropertyAddress a{WYRM_MAC_LEVELS_SELECTOR, kAudioObjectPropertyScopeGlobal,
                                 kAudioObjectPropertyElementMain};
    return AudioObjectSetPropertyData(device, &a, 0, nullptr, sizeof d, &d);
}

static double level(const float* x, size_t n, double hz)
{
    double s = 0, c = 0;
    for (size_t i = 0; i < n; ++i) {
        s += x[i] * std::sin(2 * kPi * hz * double(i) / 48000);
        c += x[i] * std::cos(2 * kPi * hz * double(i) / 48000);
    }
    return 2 * std::hypot(s, c) / double(n);
}

int main(int argc, char** argv)
{
    const AudioObjectID device = find_device();
    if (!device) {
        std::puts("FAIL: the Patchwyrm device is missing");
        return 1;
    }
    const bool child = argc > 1 && !std::strcmp(argv[1], "tone");
    Player p;
    p.hz = child ? 1000 : 440;
    p.amp = 0.5;
    if (!child) p.recorded.resize(48000 * 4);

    pid_t pid = 0;
    if (!child) {
        char tone[] = "tone";
        char* args[] = {argv[0], tone, nullptr};
        if (posix_spawn(&pid, argv[0], nullptr, nullptr, args, environ)) return 1;
        const OSStatus e = set_levels(device, 0.5, 0.25, pid);
        std::printf("set levels: %d\n", int(e));
    }
    AudioDeviceIOProcID proc = nullptr;
    OSStatus e = AudioDeviceCreateIOProcID(device, io, &p, &proc);
    if (!e) e = AudioDeviceStart(device, proc);
    if (e) std::printf("%s: starting IO failed: %d\n", child ? "child" : "parent", int(e));
    if (child) {
        sleep(20);
        return 0;
    }
    for (int i = 0; i < 100 && p.count < p.recorded.size(); ++i) usleep(100000);
    AudioDeviceStop(device, proc);
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
    set_levels(device, 1, 1, 0);

    const size_t n = p.count;
    std::printf("recorded %zu frames\n", n);
    if (n < p.recorded.size()) {
        std::puts("FAIL: no input from the device");
        return 1;
    }
    const float* x = &p.recorded[n - 48000];
    const double app = level(x, 48000, 440), aux = level(x, 48000, 1000);
    std::printf("app %.4f (want 0.2500), bridge %.4f (want 0.1250)\n", app, aux);
    const bool ok = std::abs(app - 0.25) < 0.005 && std::abs(aux - 0.125) < 0.005;
    std::puts(ok ? "passed" : "FAIL");
    return ok ? 0 : 1;
}
