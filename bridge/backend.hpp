// What each platform provides to the command line and the control window.
#pragma once
#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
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

    // What is wrong right now, for the control window; empty when all is well.
    void report(const std::string& text)
    {
        std::fprintf(stderr, "patchwyrm: %s\n", text.c_str());
        std::lock_guard lock(mutex_);
        problem_ = text;
    }
    void clear_problem() { std::lock_guard lock(mutex_); problem_.clear(); }
    std::string problem() { std::lock_guard lock(mutex_); return problem_; }

private:
    std::mutex mutex_;
    std::string problem_;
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
    // Call it again to change the input; the cable itself keeps running.
    virtual void start(const std::string& mic) = 0;
    virtual void levels_changed() {} // push Shared's gains to the driver
    virtual void refresh_meters() {} // pull peaks from the driver into Shared
    virtual bool has_app_meter() const { return true; }
    virtual bool alive() const { return true; } // false once the devices are gone for good
};

std::unique_ptr<Backend> make_backend(Shared& shared);
std::vector<InputDevice> list_inputs(); // never includes Patchwyrm itself
bool cable_exists(); // Linux: another process already provides the cable

// Driver installation; only Windows implements these.
int install_driver(const std::string& inf);
int uninstall_driver();

// Resolves the user's choice; throws std::runtime_error when nothing or more
// than one device matches.
InputDevice find_input(const std::string& wanted);
