// What each platform provides to the command-line front end.
#pragma once
#include <atomic>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

struct InputDevice {
    std::string id, name;
    bool is_default = false;
};

// Linear gains with mute applied, plus peak meters (reset when read).
struct Shared {
    std::atomic<float> app_gain{1.f}, mic_gain{1.f};
    std::atomic<float> peak_app{0.f}, peak_mic{0.f}, peak_out{0.f};
};

inline void raise_peak(std::atomic<float>& peak, float v)
{
    float old = peak.load(std::memory_order_relaxed);
    while (v > old && !peak.compare_exchange_weak(old, v, std::memory_order_relaxed)) {}
}

class Backend {
public:
    virtual ~Backend() = default; // stops audio
    // `mic` is empty for none, "default", or part of a device's name or its id.
    virtual void start(const std::string& mic) = 0;
    virtual void levels_changed() {} // push Shared's gains to the driver
    virtual void refresh_meters() {} // pull peaks from the driver into Shared
    virtual bool has_app_meter() const { return true; }
    virtual bool alive() const { return true; } // false once the devices are gone for good
};

std::unique_ptr<Backend> make_backend(Shared& shared);
std::vector<InputDevice> list_inputs(); // never includes Patchwyrm itself

// Driver installation; only Windows implements these.
int install_driver(const std::string& inf);
int uninstall_driver();

// Resolves the user's choice; throws std::runtime_error when nothing or more
// than one device matches.
InputDevice find_input(const std::string& wanted);
