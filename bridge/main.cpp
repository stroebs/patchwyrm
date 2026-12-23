#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>

#include "backend.hpp"
#include "patchwyrm/dsp.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace {

std::atomic<bool> g_stop{false};
extern "C" void on_signal(int) { g_stop = true; }

const char* kUsage =
    "patchwyrm: virtual audio cable with an optional mixed-in input\n\n"
    "  patchwyrm run [options]        run the bridge until Ctrl-C\n"
    "    --mic <default|name|id>      mix this input into the cable\n"
    "    --app-level <dB>             level of audio played by apps  (default 0)\n"
    "    --mic-level <dB>             level of the mixed-in input    (default 0)\n"
    "  patchwyrm devices              list inputs that can be mixed in\n"
#ifdef _WIN32
    "  patchwyrm install <inf>        install the driver   (administrator)\n"
    "  patchwyrm uninstall            remove the driver    (administrator)\n"
#endif
    "\nWhile running, type:  app -6 | mic +3 | mute app|mic | unmute app|mic | levels | quit\n"
    "Levels run from -90 (silent) to +12 dB.\n";

struct Channel {
    float db = 0;
    bool muted = false;
    float gain() const { return muted ? 0.f : wyrm::db_to_gain(db); }
};

bool parse_db(const std::string& s, float& out)
{
    char* end = nullptr;
    const float v = std::strtof(s.c_str(), &end);
    if (s.empty() || *end || !std::isfinite(v)) return false;
    out = std::clamp(v, -90.f, 12.f);
    return true;
}

int run(int argc, char** argv)
{
    std::string mic;
    Channel app, in;
    for (int i = 2; i < argc; ++i) {
        const std::string opt = argv[i];
        const char* value = i + 1 < argc ? argv[++i] : nullptr;
        bool ok = value != nullptr;
        if (ok && opt == "--mic") mic = std::string(value) == "none" ? "" : value;
        else if (ok && opt == "--app-level") ok = parse_db(value, app.db);
        else if (ok && opt == "--mic-level") ok = parse_db(value, in.db);
        else ok = false;
        if (!ok) {
            std::fprintf(stderr, "bad option: %s\n\n%s", opt.c_str(), kUsage);
            return 2;
        }
    }

    // Outlive the detached input thread, which may sit in getline at exit.
    static Shared shared;
    static std::mutex mutex;
    static std::vector<std::string> lines;

    auto apply = [&](Backend& b) {
        shared.app_gain = app.gain();
        shared.mic_gain = in.gain();
        b.levels_changed();
    };
    auto backend = make_backend(shared);
    shared.app_gain = app.gain();
    shared.mic_gain = in.gain();
    backend->start(mic);
    apply(*backend);
    std::printf("Patchwyrm is running. Play to \"Patchwyrm\", record from \"Patchwyrm\". Ctrl-C to stop.\n");
    std::fflush(stdout);

    std::thread([] {
        std::string line;
        while (std::getline(std::cin, line)) {
            std::lock_guard lock(mutex);
            lines.push_back(line);
        }
        // End of input (e.g. running as a service) is not a request to stop.
    }).detach();

    while (!g_stop) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (!backend->alive()) {
            // A failure, so that a service manager starts the bridge again.
            std::fprintf(stderr, "patchwyrm: the audio system stopped, and the Patchwyrm devices with it\n");
            return 1;
        }
        std::vector<std::string> batch;
        {
            std::lock_guard lock(mutex);
            batch.swap(lines);
        }
        for (const auto& line : batch) {
            std::istringstream ss(line);
            std::string verb, arg;
            ss >> verb >> arg;
            if (verb.empty()) continue;
            const auto channel = [&](const std::string& n) { return n == "app" ? &app : n == "mic" ? &in : nullptr; };
            if (verb == "quit" || verb == "exit") {
                g_stop = true;
            } else if (Channel* c = channel(verb); c && parse_db(arg, c->db)) {
                apply(*backend);
            } else if (Channel* m = channel(arg); m && (verb == "mute" || verb == "unmute")) {
                m->muted = verb == "mute";
                apply(*backend);
            } else if (verb == "levels") {
                backend->refresh_meters();
                const auto db = [](std::atomic<float>& p) { return wyrm::gain_to_db(p.exchange(0.f)); };
                std::printf("app %+.1f dB%s", app.db, app.muted ? " (muted)" : "");
                if (backend->has_app_meter()) std::printf(", peak %.1f", db(shared.peak_app));
                std::printf(" | mic %+.1f dB%s, peak %.1f", in.db, in.muted ? " (muted)" : "", db(shared.peak_mic));
                if (backend->has_app_meter()) std::printf(" | out peak %.1f", db(shared.peak_out));
                std::printf("\n");
            } else {
                std::printf("commands: app <dB> | mic <dB> | mute app|mic | unmute app|mic | levels | quit\n");
            }
            std::fflush(stdout);
        }
    }
    return 0;
}

} // namespace

InputDevice find_input(const std::string& wanted)
{
    const auto lower = [](std::string s) {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        return s;
    };
    const auto all = list_inputs();
    std::vector<InputDevice> hits;
    for (const auto& d : all) {
        if (wanted == "default" ? d.is_default : d.id == wanted || d.name == wanted) return d;
        if (wanted != "default" && lower(d.name).find(lower(wanted)) != std::string::npos) hits.push_back(d);
    }
    if (hits.size() == 1) return hits[0];
    if (wanted == "default")
        throw std::runtime_error("there is no default input other than Patchwyrm; pick one from 'patchwyrm devices'");
    throw std::runtime_error(hits.empty() ? "no input matches \"" + wanted + "\"; see 'patchwyrm devices'"
                                          : "\"" + wanted + "\" matches several inputs; use the full name or id");
}

int main(int argc, char** argv)
{
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
#endif
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    const std::string cmd = argc > 1 ? argv[1] : "";
    try {
        if (cmd == "run") {
            const int rc = run(argc, argv);
            std::fflush(stdout);
            // Audio is shut down by now. A normal exit would wait for the input
            // thread, which holds stdin's lock while it blocks in getline.
            std::_Exit(rc);
        }
        if (cmd == "devices") {
            for (const auto& d : list_inputs())
                std::printf("%c %s\n      id: %s\n", d.is_default ? '*' : ' ', d.name.c_str(), d.id.c_str());
            return 0;
        }
#ifdef _WIN32
        if (cmd == "install" && argc == 3) return install_driver(argv[2]);
        if (cmd == "uninstall") return uninstall_driver();
#endif
    } catch (const std::exception& e) {
        std::fprintf(stderr, "patchwyrm: %s\n", e.what());
        return 1;
    }
    std::fputs(kUsage, stderr);
    return cmd == "--help" || cmd == "help" ? 0 : 2;
}
