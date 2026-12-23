// User-mode DSP shared by the bridge and the macOS plug-in: stereo float ring,
// windowed-sinc resampler and a clock-drift controller. Real-time safe after
// construction (no locks, no allocation).
#pragma once
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace wyrm {

inline float db_to_gain(float db) { return db <= -90.f ? 0.f : std::pow(10.f, db / 20.f); }
inline float gain_to_db(float g) { return g <= 1e-5f ? -100.f : 20.f * std::log10(g); }

// Single-producer single-consumer ring of interleaved stereo frames.
class Ring {
public:
    explicit Ring(size_t frames_pow2) : mask_(frames_pow2 - 1), data_(frames_pow2 * 2) {}

    size_t fill() const {
        return size_t(w_.load(std::memory_order_acquire) - r_.load(std::memory_order_acquire));
    }
    size_t push(const float* in, size_t n) {
        const uint64_t w = w_.load(std::memory_order_relaxed);
        n = std::min(n, mask_ + 1 - size_t(w - r_.load(std::memory_order_acquire)));
        for (size_t i = 0; i < n; ++i) {
            const size_t p = size_t(w + i) & mask_;
            data_[p * 2] = in[i * 2];
            data_[p * 2 + 1] = in[i * 2 + 1];
        }
        w_.store(w + n, std::memory_order_release);
        return n;
    }
    size_t pop(float* out, size_t n) {
        const uint64_t r = r_.load(std::memory_order_relaxed);
        n = std::min(n, size_t(w_.load(std::memory_order_acquire) - r));
        for (size_t i = 0; i < n; ++i) {
            const size_t p = size_t(r + i) & mask_;
            out[i * 2] = data_[p * 2];
            out[i * 2 + 1] = data_[p * 2 + 1];
        }
        r_.store(r + n, std::memory_order_release);
        return n;
    }
    // Consumer side only.
    void discard(size_t n) { r_.fetch_add(std::min(n, fill()), std::memory_order_acq_rel); }

private:
    size_t mask_;
    std::vector<float> data_;
    std::atomic<uint64_t> w_{0}, r_{0};
};

// Reads a Ring, but stays silent until `prime` frames are queued. After running
// dry it re-primes, so one late packet costs one gap and not a string of clicks.
class PrimedReader {
public:
    explicit PrimedReader(Ring& ring) : ring_(ring) {}
    // Always fills `out` with n frames. Returns true when they are real audio.
    bool read(float* out, size_t n, size_t prime, size_t max_fill) {
        size_t fill = ring_.fill();
        if (!primed_ && fill >= std::max(prime, n)) primed_ = true;
        size_t got = 0;
        if (primed_) {
            if (fill > max_fill) ring_.discard(fill - std::max(prime, n));
            got = ring_.pop(out, n);
            if (got < n) { primed_ = false; ++underruns_; }
        }
        std::memset(out + got * 2, 0, (n - got) * 2 * sizeof(float));
        return got == n;
    }
    unsigned underruns() const { return underruns_; }

private:
    Ring& ring_;
    bool primed_ = false;
    unsigned underruns_ = 0;
};

// Push-mode arbitrary-ratio stereo resampler (Kaiser-windowed sinc, linearly
// interpolated polyphase table).
class Resampler {
public:
    static constexpr size_t kChunk = 256;

    Resampler(double in_rate, double out_rate) : nominal_(in_rate / out_rate), step_(nominal_) {
        const double cutoff = 0.93 * std::min(1.0, out_rate / in_rate);
        taps_ = std::min<size_t>(512, size_t(std::ceil(48.0 * std::max(1.0, nominal_) / 2)) * 2);
        table_.resize((kPhases + 1) * taps_);
        const double half = double(taps_) / 2, beta = 9.0, pi = 3.14159265358979323846;
        for (size_t p = 0; p <= kPhases; ++p) {
            double sum = 0;
            for (size_t t = 0; t < taps_; ++t) {
                const double x = double(t) - (half - 1) - double(p) / kPhases;
                const double s = x == 0 ? cutoff : std::sin(pi * cutoff * x) / (pi * x);
                const double u = x / half;
                const double w = std::abs(u) >= 1 ? 0 : bessel(beta * std::sqrt(1 - u * u)) / bessel(beta);
                table_[p * taps_ + t] = float(s * w);
                sum += s * w;
            }
            for (size_t t = 0; t < taps_; ++t) table_[p * taps_ + t] /= float(sum);
        }
        hist_.assign((taps_ + kChunk) * 2, 0.f);
        have_ = taps_ - 1;
        out_.resize((size_t(kChunk / (nominal_ * 0.9)) + 4) * 2);
    }

    // correction > 0 consumes input faster, i.e. produces fewer output frames.
    void set_correction(double c) { step_ = nominal_ * (1.0 + c); }

    // Calls emit(const float* frames, size_t count) one or more times.
    template <class Emit> void push(const float* in, size_t n, Emit&& emit) {
        while (n) {
            const size_t c = std::min(n, kChunk);
            std::memcpy(&hist_[have_ * 2], in, c * 2 * sizeof(float));
            have_ += c;
            in += c * 2;
            n -= c;
            size_t made = 0;
            while (size_t(pos_) + taps_ <= have_) {
                sample(&out_[made * 2]);
                ++made;
                pos_ += step_;
            }
            const size_t drop = std::min(size_t(pos_), have_);
            std::memmove(hist_.data(), &hist_[drop * 2], (have_ - drop) * 2 * sizeof(float));
            have_ -= drop;
            pos_ -= double(drop);
            if (made) emit(static_cast<const float*>(out_.data()), made);
        }
    }

private:
    static constexpr size_t kPhases = 512;
    static double bessel(double x) {
        double sum = 1, term = 1;
        for (int k = 1; k < 40; ++k) { term *= (x / (2 * k)) * (x / (2 * k)); sum += term; }
        return sum;
    }
    void sample(float* out) const {
        const size_t i = size_t(pos_);
        const double f = (pos_ - double(i)) * kPhases;
        const size_t p = std::min(size_t(f), kPhases - 1);
        const float a = float(f - double(p));
        const float *h0 = &table_[p * taps_], *h1 = h0 + taps_, *x = &hist_[i * 2];
        float l = 0, r = 0;
        for (size_t t = 0; t < taps_; ++t) {
            const float h = h0[t] + a * (h1[t] - h0[t]);
            l += h * x[t * 2];
            r += h * x[t * 2 + 1];
        }
        out[0] = l;
        out[1] = r;
    }

    double nominal_, step_, pos_ = 0;
    size_t taps_ = 0, have_ = 0;
    std::vector<float> table_, hist_, out_;
};

// Two devices never run at exactly the same rate. This PI loop turns "how full
// is the buffer" into a tiny resampling correction that holds it at a target.
class DriftController {
public:
    DriftController(double rate, double target_frames) : rate_(rate), target_(target_frames) {}

    double update(double fill, double elapsed_frames) {
        const double dt = elapsed_frames / rate_;
        if (!started_) { avg_ = fill; started_ = true; }
        avg_ += (fill - avg_) * std::min(1.0, dt / 0.5);
        const double err = (avg_ - target_) / rate_; // seconds of excess buffer
        integral_ = std::clamp(integral_ + err * dt * kI, -kLimit, kLimit);
        return std::clamp(err * kP + integral_, -kLimit, kLimit);
    }
    void restart() { started_ = false; } // keeps the learned rate offset

private:
    static constexpr double kP = 0.2, kI = 0.01, kLimit = 0.005;
    double rate_, target_, avg_ = 0, integral_ = 0;
    bool started_ = false;
};

} // namespace wyrm
