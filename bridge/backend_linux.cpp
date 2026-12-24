// Linux: PipeWire needs no kernel driver. This process publishes the sink and
// the source itself, so the devices exist for as long as it runs.
#include <pipewire/extensions/metadata.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <set>

#include "backend.hpp"
#include "patchwyrm/dsp.hpp"
#include "patchwyrm/protocol.h"

namespace {

constexpr const char* kSinkName = "patchwyrm_sink";
constexpr const char* kSourceName = "patchwyrm_source";
constexpr uint32_t kFrameBytes = WYRM_CHANNELS * sizeof(float);

void init_pipewire()
{
    static const bool done = (pw_init(nullptr, nullptr), true);
    (void)done;
}

class LinuxBackend final : public Backend {
public:
    explicit LinuxBackend(Shared& s) : shared_(s) { init_pipewire(); }
    ~LinuxBackend() override
    {
        if (!loop_) return;
        pw_thread_loop_stop(loop_);
        if (registry_) pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry_));
        for (auto* s : {mic_, source_, sink_})
            if (s) pw_stream_destroy(s);
        pw_thread_loop_destroy(loop_);
    }

    void start(const std::string& mic) override
    {
        const std::string target = mic.empty() || mic == "default" ? "" : find_input(mic).id;
        if (loop_) {
            pw_thread_loop_lock(loop_);
            close_mic();
            target_ = target;
            try {
                if (!mic.empty()) open_mic();
            } catch (...) {
                close_mic();
                pw_thread_loop_unlock(loop_);
                throw;
            }
            pw_thread_loop_unlock(loop_);
            return;
        }
        target_ = target;
        loop_ = pw_thread_loop_new("patchwyrm", nullptr);
        if (!loop_) throw std::runtime_error("cannot create the PipeWire loop");

        sink_ = stream("Patchwyrm sink", &kSinkEvents,
                       pw_properties_new(PW_KEY_MEDIA_CLASS, "Audio/Sink", PW_KEY_NODE_NAME, kSinkName,
                                         PW_KEY_NODE_DESCRIPTION, "Patchwyrm", nullptr));
        source_ = stream("Patchwyrm source", &kSourceEvents,
                         pw_properties_new(PW_KEY_MEDIA_CLASS, "Audio/Source", PW_KEY_NODE_NAME, kSourceName,
                                           PW_KEY_NODE_DESCRIPTION, "Patchwyrm", nullptr));
        connect(sink_, PW_DIRECTION_INPUT);
        connect(source_, PW_DIRECTION_OUTPUT);
        if (!mic.empty()) open_mic();
        if (pw_thread_loop_start(loop_) < 0) throw std::runtime_error("cannot start the PipeWire loop");

        // Wait until the devices are really there, or report why not.
        pw_thread_loop_lock(loop_);
        timespec deadline{};
        pw_thread_loop_get_time(loop_, &deadline, 5 * SPA_NSEC_PER_SEC);
        while (error_.empty() && !(ready(sink_) && ready(source_)))
            if (pw_thread_loop_timed_wait_full(loop_, &deadline) < 0) error_ = "timed out talking to PipeWire";
        const std::string e = error_;
        started_ = true;
        pw_thread_loop_unlock(loop_);
        if (!e.empty()) throw std::runtime_error("PipeWire: " + e);
    }

    bool alive() const override { return !lost_; }

private:
    static bool ready(pw_stream* s) { return pw_stream_get_state(s, nullptr) >= PW_STREAM_STATE_PAUSED; }

    pw_stream* stream(const char* name, const pw_stream_events* events, pw_properties* p)
    {
        // One group: scheduled together on one clock. One link group: the
        // session manager never links our input to our own source.
        pw_properties_set(p, PW_KEY_NODE_GROUP, "patchwyrm");
        pw_properties_set(p, PW_KEY_NODE_LINK_GROUP, "patchwyrm");
        pw_properties_set(p, PW_KEY_NODE_VIRTUAL, "true");
        pw_properties_set(p, PW_KEY_NODE_LATENCY, "256/48000");
        pw_properties_set(p, PW_KEY_APP_NAME, "Patchwyrm");
        pw_stream* s = pw_stream_new_simple(pw_thread_loop_get_loop(loop_), name, p, events, this);
        if (!s) throw std::runtime_error("cannot create a PipeWire stream; is PipeWire running?");
        return s;
    }

    static void connect(pw_stream* s, pw_direction direction)
    {
        uint8_t buffer[1024];
        spa_pod_builder b;
        spa_pod_builder_init(&b, buffer, sizeof buffer);
        spa_audio_info_raw info{};
        info.format = SPA_AUDIO_FORMAT_F32;
        info.rate = WYRM_SAMPLE_RATE;
        info.channels = WYRM_CHANNELS;
        info.position[0] = SPA_AUDIO_CHANNEL_FL;
        info.position[1] = SPA_AUDIO_CHANNEL_FR;
        const spa_pod* params[] = {spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info)};
        const auto flags = pw_stream_flags(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
                                           PW_STREAM_FLAG_RT_PROCESS);
        if (pw_stream_connect(s, direction, PW_ID_ANY, flags, params, 1) < 0)
            throw std::runtime_error("cannot connect to PipeWire; is it running?");
    }

    static LinuxBackend& self(void* p) { return *static_cast<LinuxBackend*>(p); }

    static void on_state(void* p, pw_stream_state, pw_stream_state state, const char* error)
    {
        auto& b = self(p);
        // The cable's own streams never disconnect while PipeWire is up.
        if (b.started_ && (gone(b.sink_) || gone(b.source_))) b.lost_ = true;
        if (state == PW_STREAM_STATE_ERROR) {
            b.shared_.report(std::string("PipeWire: ") + (error ? error : "unknown error"));
            b.error_ = error ? error : "unknown error";
        }
        pw_thread_loop_signal(b.loop_, false);
    }

    void open_mic()
    {
        auto* p = pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_NODE_NAME,
                                    "patchwyrm_mic", PW_KEY_NODE_DESCRIPTION, "Patchwyrm mixed-in input", nullptr);
        if (!target_.empty()) pw_properties_set(p, PW_KEY_TARGET_OBJECT, target_.c_str());
        mic_ = stream("Patchwyrm input", &kMicEvents, p);
        connect(mic_, PW_DIRECTION_INPUT);
        watch_mic();
    }
    void close_mic()
    {
        if (registry_) {
            spa_hook_remove(&registry_hook_);
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry_));
        }
        if (mic_) pw_stream_destroy(mic_);
        registry_ = nullptr;
        registry_hook_ = {};
        mic_ = nullptr;
        wanted_.clear();
        substitute_ = false;
        shared_.clear_problem();
    }

    static bool gone(pw_stream* s) { return pw_stream_get_state(s, nullptr) <= PW_STREAM_STATE_UNCONNECTED; }

    // When the wanted input is unplugged, the session manager links us to
    // something else, even to a monitor of the speakers. Nobody asked to share
    // that, so stay silent until the input returns. A link made while the
    // wanted input exists is the user's own choice (e.g. in pavucontrol).
    void watch_mic()
    {
        registry_ = pw_core_get_registry(pw_stream_get_core(mic_), PW_VERSION_REGISTRY, 0);
        if (!registry_) throw std::runtime_error("cannot watch the PipeWire devices");
        static const pw_registry_events ev = [] {
            pw_registry_events e{};
            e.version = PW_VERSION_REGISTRY_EVENTS;
            e.global = on_global;
            e.global_remove = [](void* p, uint32_t id) { self(p).wanted_.erase(id); };
            return e;
        }();
        pw_registry_add_listener(registry_, &registry_hook_, &ev, this);
    }
    static void on_global(void* p, uint32_t id, uint32_t, const char* type, uint32_t, const spa_dict* props)
    {
        auto& b = self(p);
        if (!props) return;
        const auto get = [&](const char* k) { const char* v = spa_dict_lookup(props, k); return std::string(v ? v : ""); };
        if (!std::strcmp(type, PW_TYPE_INTERFACE_Node)) {
            const std::string name = get(PW_KEY_NODE_NAME);
            if (get(PW_KEY_MEDIA_CLASS).rfind("Audio/Source", 0) == 0 && name != kSourceName &&
                (b.target_.empty() || name == b.target_))
                b.wanted_.insert(id);
        } else if (!std::strcmp(type, PW_TYPE_INTERFACE_Link) &&
                   get(PW_KEY_LINK_INPUT_NODE) == std::to_string(pw_stream_get_node_id(b.mic_))) {
            const bool substitute = b.wanted_.empty();
            if (b.substitute_.exchange(substitute) != substitute) {
                if (substitute) {
                    b.shared_.report("the mixed-in input is missing; silent until it appears");
                } else {
                    std::fprintf(stderr, "patchwyrm: the mixed-in input is there again\n");
                    b.shared_.clear_problem();
                }
            }
        }
    }

    // The process callbacks below all run on PipeWire's one data thread.
    static void receive(pw_stream* s, wyrm::Ring& ring)
    {
        pw_buffer* b = pw_stream_dequeue_buffer(s);
        if (!b) return;
        const spa_data& d = b->buffer->datas[0];
        if (d.data) {
            const uint32_t offset = std::min(d.chunk->offset, d.maxsize);
            const uint32_t size = std::min(d.chunk->size, d.maxsize - offset);
            // Nobody records: keep only fresh audio for when somebody does.
            if (ring.fill() > 8192) ring.discard(ring.fill());
            ring.push(SPA_PTROFF(d.data, offset, const float), size / kFrameBytes);
        }
        pw_stream_queue_buffer(s, b);
    }
    static void on_sink(void* p) { receive(self(p).sink_, self(p).app_ring_); }
    static void on_mic(void* p) { receive(self(p).mic_, self(p).mic_ring_); }
    static void on_source(void* p) { self(p).produce(); }

    void produce()
    {
        pw_buffer* b = pw_stream_dequeue_buffer(source_);
        if (!b) return;
        spa_data& d = b->buffer->datas[0];
        if (d.data) {
            uint32_t n = d.maxsize / kFrameBytes;
            if (b->requested) n = std::min(n, uint32_t(b->requested));
            mix(static_cast<float*>(d.data), n);
            d.chunk->offset = 0;
            d.chunk->stride = kFrameBytes;
            d.chunk->size = n * kFrameBytes;
        }
        pw_stream_queue_buffer(source_, b);
    }

    void mix(float* out, uint32_t frames)
    {
        // Within a cycle the source may run before or after the inputs, and
        // the order can change. Two cycles of buffer cover both.
        const size_t prime = size_t(frames) * 2, limit = size_t(frames) * 4;
        const float app_target = shared_.app_gain, mic_target = substitute_ ? 0.f : shared_.mic_gain.load();
        float peak_app = 0, peak_mic = 0, peak_out = 0;
        while (frames) {
            const uint32_t n = std::min<uint32_t>(frames, kBlock);
            app_reader_.read(app_block_, n, prime, limit);
            mic_reader_.read(mic_block_, n, prime, limit);
            for (uint32_t i = 0; i < n; ++i) {
                app_gain_ += std::clamp(app_target - app_gain_, -kRamp, kRamp);
                mic_gain_ += std::clamp(mic_target - mic_gain_, -kRamp, kRamp);
                for (uint32_t c = 0; c < 2; ++c) {
                    const float a = app_block_[i * 2 + c] * app_gain_, m = mic_block_[i * 2 + c] * mic_gain_;
                    const float o = std::clamp(a + m, -1.f, 1.f);
                    peak_app = std::max(peak_app, std::abs(a));
                    peak_mic = std::max(peak_mic, std::abs(m));
                    peak_out = std::max(peak_out, std::abs(o));
                    *out++ = o;
                }
            }
            frames -= n;
        }
        raise_peak(shared_.peak_app, peak_app);
        raise_peak(shared_.peak_mic, peak_mic);
        raise_peak(shared_.peak_out, peak_out);
    }

    static pw_stream_events events(void (*process)(void*))
    {
        pw_stream_events e{};
        e.version = PW_VERSION_STREAM_EVENTS;
        e.state_changed = on_state;
        e.process = process;
        return e;
    }
    static const pw_stream_events kSinkEvents, kSourceEvents, kMicEvents;
    static constexpr uint32_t kBlock = 1024;
    static constexpr float kRamp = 1.f / 240; // 0 -> unity in 5 ms

    Shared& shared_;
    pw_thread_loop* loop_ = nullptr;
    pw_stream *sink_ = nullptr, *source_ = nullptr, *mic_ = nullptr;
    std::string error_, target_; // target_: the wanted input's node name, empty for the default
    pw_registry* registry_ = nullptr;
    spa_hook registry_hook_{};
    std::set<uint32_t> wanted_; // ids of the inputs that --mic asked for
    bool started_ = false;
    std::atomic<bool> substitute_{false}, lost_{false};
    wyrm::Ring app_ring_{32768}, mic_ring_{32768};
    wyrm::PrimedReader app_reader_{app_ring_}, mic_reader_{mic_ring_};
    float app_gain_ = 0, mic_gain_ = 0;
    float app_block_[kBlock * 2], mic_block_[kBlock * 2];
};

const pw_stream_events LinuxBackend::kSinkEvents = LinuxBackend::events(LinuxBackend::on_sink);
const pw_stream_events LinuxBackend::kSourceEvents = LinuxBackend::events(LinuxBackend::on_source);
const pw_stream_events LinuxBackend::kMicEvents = LinuxBackend::events(LinuxBackend::on_mic);

// Lists sources with a pair of registry round trips on a private main loop.
struct Lister {
    pw_main_loop* loop = nullptr;
    pw_core* core = nullptr;
    pw_registry* registry = nullptr;
    pw_metadata* metadata = nullptr;
    spa_hook core_hook{}, registry_hook{}, metadata_hook{};
    int pending = 0;
    bool failed = false, cable = false;
    std::string default_name;
    std::vector<InputDevice> found;

    static void on_global(void* p, uint32_t id, uint32_t, const char* type, uint32_t, const spa_dict* props)
    {
        auto& l = *static_cast<Lister*>(p);
        if (!props) return;
        const auto get = [&](const char* k) { const char* v = spa_dict_lookup(props, k); return std::string(v ? v : ""); };
        if (!std::strcmp(type, PW_TYPE_INTERFACE_Node)) {
            const std::string name = get(PW_KEY_NODE_NAME), description = get(PW_KEY_NODE_DESCRIPTION);
            if (name == kSinkName) l.cable = true;
            if (get(PW_KEY_MEDIA_CLASS).rfind("Audio/Source", 0) == 0 && name != kSourceName)
                l.found.push_back({name, description.empty() ? name : description, false});
        } else if (!std::strcmp(type, PW_TYPE_INTERFACE_Metadata) && get(PW_KEY_METADATA_NAME) == "default" && !l.metadata) {
            l.metadata = static_cast<pw_metadata*>(pw_registry_bind(l.registry, id, type, PW_VERSION_METADATA, 0));
            static const pw_metadata_events ev = [] {
                pw_metadata_events e{};
                e.version = PW_VERSION_METADATA_EVENTS;
                e.property = on_property;
                return e;
            }();
            if (l.metadata) pw_metadata_add_listener(l.metadata, &l.metadata_hook, &ev, p);
        }
    }
    static int on_property(void* p, uint32_t, const char* key, const char*, const char* value)
    {
        // value looks like {"name":"alsa_input.xyz"}
        if (key && value && !std::strcmp(key, "default.audio.source")) {
            const std::string v = value;
            const size_t colon = v.find(':'), a = v.find('"', colon), b = v.find('"', a + 1);
            if (colon != v.npos && a != v.npos && b != v.npos)
                static_cast<Lister*>(p)->default_name = v.substr(a + 1, b - a - 1);
        }
        return 0;
    }
    static void on_done(void* p, uint32_t id, int seq)
    {
        auto& l = *static_cast<Lister*>(p);
        if (id == PW_ID_CORE && seq == l.pending) pw_main_loop_quit(l.loop);
    }
    static void on_error(void* p, uint32_t id, int, int, const char*)
    {
        auto& l = *static_cast<Lister*>(p);
        if (id == PW_ID_CORE) { l.failed = true; pw_main_loop_quit(l.loop); }
    }
};

void look_around(Lister& l)
{
    init_pipewire();
    l.loop = pw_main_loop_new(nullptr);
    pw_context* context = pw_context_new(pw_main_loop_get_loop(l.loop), nullptr, 0);
    l.core = context ? pw_context_connect(context, nullptr, 0) : nullptr;
    if (!l.core) throw std::runtime_error("cannot connect to PipeWire; is it running?");
    pw_core_events ce{};
    ce.version = PW_VERSION_CORE_EVENTS;
    ce.done = Lister::on_done;
    ce.error = Lister::on_error;
    pw_core_add_listener(l.core, &l.core_hook, &ce, &l);
    l.registry = pw_core_get_registry(l.core, PW_VERSION_REGISTRY, 0);
    pw_registry_events re{};
    re.version = PW_VERSION_REGISTRY_EVENTS;
    re.global = Lister::on_global;
    pw_registry_add_listener(l.registry, &l.registry_hook, &re, &l);
    for (int trip = 0; trip < 2 && !l.failed; ++trip) { // globals, then metadata values
        l.pending = pw_core_sync(l.core, PW_ID_CORE, 0);
        pw_main_loop_run(l.loop);
    }
    if (l.metadata) pw_proxy_destroy(reinterpret_cast<pw_proxy*>(l.metadata));
    pw_proxy_destroy(reinterpret_cast<pw_proxy*>(l.registry));
    pw_core_disconnect(l.core);
    pw_context_destroy(context);
    pw_main_loop_destroy(l.loop);
    if (l.failed) throw std::runtime_error("lost the connection to PipeWire");
    for (auto& d : l.found) d.is_default = d.id == l.default_name;
}

} // namespace

std::unique_ptr<Backend> make_backend(Shared& s) { return std::make_unique<LinuxBackend>(s); }

std::vector<InputDevice> list_inputs()
{
    Lister l;
    look_around(l);
    return l.found;
}

bool cable_exists()
{
    Lister l;
    look_around(l);
    return l.cable;
}
