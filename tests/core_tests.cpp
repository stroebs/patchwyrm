#include <cstdio>
#include <memory>
#include <string>
#include <vector>
#include "patchwyrm/cable_engine.h"
#include "patchwyrm/dsp.hpp"

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)
static constexpr wyrm_s64 kFreq = 10000000; // typical QPC frequency

struct Rig {
    std::unique_ptr<wyrm_cable> c = std::make_unique<wyrm_cable>();
    std::vector<wyrm_s32> render, capture;
    explicit Rig(unsigned frames = 480) : render(frames * 2), capture(frames * 2) {
        wyrm_cable_init(c.get(), kFreq);
        c->render = {render.data(), frames, 32, 0, frames / 2, 0};
        c->capture = {capture.data(), frames, 32, 0, frames / 2, 0};
    }
    void run(wyrm_s64 at) { wyrm_cable_advance(c.get(), at); c->render.running = c->capture.running = 1; }
};
static wyrm_s64 ticks(double frames) { return wyrm_s64(std::ceil(frames * kFreq / 48000.0)); }

static void unity_is_bit_exact() {
    Rig r;
    for (size_t i = 0; i < r.render.size(); ++i) r.render[i] = wyrm_s32(i * 2654435761u);
    r.run(1000);
    wyrm_cable_advance(r.c.get(), 1000 + ticks(480));
    CHECK(r.render == r.capture);
    CHECK(r.c->render.position == 0);

    std::vector<wyrm_s16> a(960), b(960);
    for (int i = 0; i < 960; ++i) a[i] = wyrm_s16(i * 40503u);
    a[0] = 32767; a[1] = -32768;
    Rig s;
    s.c->render.buffer = a.data(); s.c->render.bits = 16;
    s.c->capture.buffer = b.data(); s.c->capture.bits = 16;
    s.run(0);
    wyrm_cable_advance(s.c.get(), ticks(480));
    CHECK(a == b);
}

static void clock_is_exact_over_time() {
    Rig r;
    r.run(7);
    wyrm_s64 now = 7;
    unsigned long long total = 0;
    unsigned last = 0, notes = 0;
    for (int i = 0; i < 200000; ++i) { // jittery polling, ~230 s
        now += 9000 + (i * 7919) % 5000;
        if (wyrm_cable_advance(r.c.get(), now) & WYRM_NOTIFY_CAPTURE) ++notes;
        total += (r.c->capture.position + 480 - last) % 480;
        last = r.c->capture.position;
    }
    CHECK(total == (unsigned long long)((now - 7) * 48000 / kFreq));
    CHECK(notes == total / 240);
}

static void mix_levels_and_saturation() {
    Rig r;
    for (auto& v : r.render) v = 1 << 28;
    std::vector<wyrm_s32> aux(4000 * 2, 1 << 28);
    r.c->app_gain.target = WYRM_GAIN_UNITY / 2;
    r.c->aux_gain.target = WYRM_GAIN_UNITY * 2;
    r.run(0);
    CHECK(wyrm_cable_aux_push(r.c.get(), aux.data(), 4000) == 4000);
    wyrm_cable_advance(r.c.get(), ticks(960));
    CHECK(r.capture[0] == (1 << 27) + (1 << 29));
    wyrm_s32 biggest = 0; // gain changes ramp instead of jumping
    for (size_t i = 0; i < r.capture.size(); ++i) biggest = std::max(biggest, r.capture[i]);
    CHECK(biggest == (1 << 27) + (1 << 29));

    for (auto& v : r.render) v = 2147483647;
    r.c->app_gain.target = WYRM_GAIN_MAX;
    wyrm_cable_advance(r.c.get(), ticks(960 + 1920));
    CHECK(r.capture[0] == 2147483647);
}

static void gain_ramps() {
    Rig r;
    for (auto& v : r.render) v = 1 << 30;
    r.c->app_gain.current = 0;
    r.run(0);
    wyrm_cable_advance(r.c.get(), ticks(480));
    wyrm_s32 jump = 0;
    for (int i = 1; i < 480; ++i) jump = std::max(jump, r.capture[i * 2] - r.capture[i * 2 - 2]);
    CHECK(jump < (1 << 30) / 200);
    CHECK(r.capture[479 * 2] == 1 << 30);
}

static void aux_priming_overflow_and_silence() {
    Rig r;
    for (auto& v : r.render) v = 0;
    std::vector<wyrm_s32> aux(20000 * 2, 1000);
    r.run(0);
    wyrm_cable_aux_push(r.c.get(), aux.data(), WYRM_AUX_TARGET - 1);
    wyrm_cable_advance(r.c.get(), ticks(100));
    CHECK(r.capture[0] == 0);
    CHECK(wyrm_cable_aux_fill(r.c.get()) == WYRM_AUX_TARGET - 1);
    wyrm_cable_aux_push(r.c.get(), aux.data(), 1);
    wyrm_cable_advance(r.c.get(), ticks(100 + 2000));
    CHECK(r.c->aux_underruns == 1);
    CHECK(wyrm_cable_aux_push(r.c.get(), aux.data(), 20000) == WYRM_AUX_CAPACITY);

    Rig s; // capture alone records silence over stale memory
    for (auto& v : s.capture) v = 77;
    wyrm_cable_advance(s.c.get(), 0);
    s.c->capture.running = 1;
    wyrm_cable_advance(s.c.get(), ticks(480));
    CHECK(s.capture[0] == 0 && s.capture[959] == 0);
}

static void survives_long_stall() {
    Rig r;
    r.run(0);
    wyrm_cable_advance(r.c.get(), kFreq * 3600 * 24);
    const unsigned p = r.c->capture.position;
    wyrm_cable_advance(r.c.get(), kFreq * 3600 * 24 + ticks(48));
    const unsigned moved = (r.c->capture.position + 480 - p) % 480;
    CHECK(moved >= 47 && moved <= 49);
}

// Residual after removing the best-fit sine, in dB relative to the tone.
static double residual_db(const std::vector<float>& x, double w) {
    const size_t a = 2000, n = x.size() / 2 - 4000;
    double ss = 0, cc = 0, sc = 0, xs = 0, xc = 0;
    for (size_t i = 0; i < n; ++i) {
        const double s = std::sin(w * double(i)), c = std::cos(w * double(i)), v = x[(a + i) * 2];
        ss += s * s; cc += c * c; sc += s * c; xs += v * s; xc += v * c;
    }
    const double det = ss * cc - sc * sc, A = (xs * cc - xc * sc) / det, B = (xc * ss - xs * sc) / det;
    double e = 0, p = 0;
    for (size_t i = 0; i < n; ++i) {
        const double fit = A * std::sin(w * double(i)) + B * std::cos(w * double(i));
        e += std::pow(x[(a + i) * 2] - fit, 2); p += fit * fit;
    }
    return 10 * std::log10(e / p);
}

static std::vector<float> resample_tone(double rate, double hz) {
    std::vector<float> in(size_t(rate) * 2), out;
    for (size_t i = 0; i < in.size() / 2; ++i)
        in[i * 2] = in[i * 2 + 1] = float(0.5 * std::sin(2 * 3.14159265358979 * hz * double(i) / rate));
    wyrm::Resampler rs(rate, 48000);
    for (size_t i = 0; i < in.size() / 2; i += 441)
        rs.push(&in[i * 2], std::min<size_t>(441, in.size() / 2 - i),
                [&](const float* f, size_t n) { out.insert(out.end(), f, f + n * 2); });
    return out;
}

static void resampler_quality() {
    for (double rate : {8000.0, 16000.0, 44100.0, 48000.0, 96000.0, 192000.0}) {
        auto out = resample_tone(rate, 1000);
        const double db = residual_db(out, 2 * 3.14159265358979 * 1000 / 48000);
        std::printf("  %6.0f -> 48000 Hz: residual %.1f dB\n", rate, db);
        CHECK(db < -80);
        CHECK(std::abs(double(out.size()) / 2 - 48000) < 100);
    }
    auto alias = resample_tone(96000, 30000); // above Nyquist at 48 kHz: must vanish
    float peak = 0;
    for (size_t i = 2000; i < alias.size() - 2000; ++i) peak = std::max(peak, std::abs(alias[i]));
    std::printf("  30 kHz alias rejection: %.1f dB\n", 20 * std::log10(peak / 0.5));
    CHECK(peak < 0.5f * 0.0005f);
}

// A microphone whose crystal is off by `ppm`, pushing 10 ms packets.
static void drift(double ppm) {
    auto cable = std::make_unique<wyrm_cable>();
    wyrm_cable_init(cable.get(), kFreq);
    std::vector<wyrm_s32> cap(960 * 2);
    cable->capture = {cap.data(), 960, 32, 0, 0, 0};
    wyrm_cable_advance(cable.get(), 0);
    cable->capture.running = 1;
    wyrm::Resampler rs(48000, 48000);
    wyrm::DriftController dc(48000, WYRM_AUX_TARGET);
    std::vector<float> pkt(480 * 2, 0.1f);
    std::vector<wyrm_s32> q;
    std::vector<wyrm_s32> prefill(WYRM_AUX_TARGET * 2);
    wyrm_cable_aux_push(cable.get(), prefill.data(), WYRM_AUX_TARGET);
    double t = 0;
    unsigned lo = ~0u, hi = 0;
    for (int i = 0; i < 60000; ++i) { // ten minutes
        t += 0.01 / (1 + ppm * 1e-6);
        const double jitter = 0.002 * ((i * 7919) % 100) / 100.0;
        wyrm_cable_advance(cable.get(), wyrm_s64((t + jitter) * kFreq));
        q.clear();
        rs.push(pkt.data(), 480, [&](const float* f, size_t n) {
            for (size_t k = 0; k < n * 2; ++k) q.push_back(wyrm_s32(f[k] * 2147483000.f));
        });
        wyrm_cable_aux_push(cable.get(), q.data(), unsigned(q.size() / 2));
        const unsigned fill = wyrm_cable_aux_fill(cable.get());
        rs.set_correction(dc.update(fill, 480));
        if (i > 6000) { lo = std::min(lo, fill); hi = std::max(hi, fill); }
    }
    std::printf("  %+5.0f ppm: buffer %u..%u frames, %u underruns\n", ppm, lo, hi, cable->aux_underruns);
    CHECK(cable->aux_underruns == 0);
    CHECK(lo > WYRM_AUX_TARGET / 2 && hi < WYRM_AUX_TARGET * 3 / 2);
}

static void ring_and_reader() {
    wyrm::Ring r(1024);
    wyrm::PrimedReader rd(r);
    std::vector<float> a(2048, 1.f), b(2048);
    CHECK(r.push(a.data(), 300) == 300);
    CHECK(!rd.read(b.data(), 256, 512, 1024) && b[0] == 0);
    CHECK(r.push(a.data(), 900) == 724);
    CHECK(rd.read(b.data(), 256, 512, 1024) && b[511] == 1.f);
    CHECK(r.fill() == 768);
    CHECK(rd.read(b.data(), 256, 512, 600) && r.fill() == 256); // backlog trimmed
    CHECK(rd.read(b.data(), 256, 512, 600));
    CHECK(!rd.read(b.data(), 256, 512, 600) && rd.underruns() == 1);
}

int main(int argc, char** argv) {
    // Optional group name so CTest can run the groups in parallel.
    const std::string only = argc > 1 ? argv[1] : "";
#define RUN(group, t) do { if (only.empty() || only == group) { std::printf("%s\n", #t); t; } } while (0)
    RUN("engine", unity_is_bit_exact());
    RUN("engine", clock_is_exact_over_time());
    RUN("engine", mix_levels_and_saturation());
    RUN("engine", gain_ramps());
    RUN("engine", aux_priming_overflow_and_silence());
    RUN("engine", survives_long_stall());
    RUN("dsp", ring_and_reader());
    RUN("dsp", resampler_quality());
    RUN("drift_slow", drift(-250));
    RUN("drift_none", drift(0));
    RUN("drift_fast", drift(250));
    if (failures) std::printf("%d FAILED\n", failures); else std::printf("all passed\n");
    return failures != 0;
}
