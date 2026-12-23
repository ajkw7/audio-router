#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

// Sample processing for the audio threads: no allocation, locks or I/O.
namespace audio {

    // Bounds a sample to full scale and leaves it unchanged up to 0.90.
    inline float SoftLimit(float x) {
        if (!std::isfinite(x)) return 0.0f;
        float ax = std::fabs(x);
        if (ax <= 0.90f) return x;
        return std::copysign(0.90f + 0.10f * std::tanh((ax - 0.90f) / 0.10f), x);
    }

    // Turns boosted audio down while its peaks would exceed full scale. The gain always moves
    // gradually, so a sudden peak can still pass for a moment: bound the result afterwards.
    class PeakLimiter {
    public:
        bool Active() const { return gain_ != 1.0f; }
        float Gain() const { return gain_; }
        void Reset() { gain_ = 1.0f; }

        // `boosted` is whether any gain before this point is above 100%. If not, the limiter only
        // returns to unity, and once there it does not touch the samples.
        void Process(float* samples, uint32_t frames, uint32_t channels, bool boosted) {
            if (!boosted && !Active()) return;
            for (uint32_t f = 0; f < frames; ++f) {
                float* frame = samples + (size_t)f * channels;
                float peak = 0.0f;
                for (uint32_t c = 0; c < channels; ++c) {
                    if (std::isfinite(frame[c])) peak = std::max(peak, std::fabs(frame[c]));
                }
                const float target = boosted && peak > kCeiling ? kCeiling / peak : 1.0f;
                gain_ += (target - gain_) * (target < gain_ ? kAttack : kRelease);
                if (target == 1.0f && gain_ > 0.999f) gain_ = 1.0f;
                for (uint32_t c = 0; c < channels; ++c) frame[c] *= gain_;
            }
        }

    private:
        // Just below full scale, because the gain only gets close to its target between two peaks
        static constexpr float kCeiling = 0.98f;
        // Per frame at 48 kHz: 1 - exp(-1 / (seconds * 48000))
        static constexpr float kAttack = 0.0408f;     // 0.5 ms
        static constexpr float kRelease = 0.0001042f; // 200 ms
        float gain_ = 1.0f;
    };

    // Applies an output's volume, ramped over the block from `gain` to `target`. Returns the peak.
    inline float ApplyOutputGain(float* samples, uint32_t frames, uint32_t channels, float& gain,
        float target, PeakLimiter& limiter) {
        const bool boosted = gain > 1.0f || target > 1.0f;
        const bool limit = boosted || limiter.Active();
        float g = gain;
        const float step = (target - g) / static_cast<float>(frames);
        for (uint32_t f = 0; f < frames; ++f) {
            g += step;
            for (uint32_t c = 0; c < channels; ++c) samples[(size_t)f * channels + c] *= g;
        }
        gain = target;
        limiter.Process(samples, frames, channels, boosted);

        float peak = 0.0f;
        const size_t total = (size_t)frames * channels;
        for (size_t i = 0; i < total; ++i) {
            if (limit) samples[i] = std::clamp(samples[i], -1.0f, 1.0f);
            peak = std::max(peak, std::fabs(samples[i]));
        }
        return peak;
    }

}
