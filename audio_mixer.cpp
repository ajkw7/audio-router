#include "audio_internal.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iostream>
#include <unordered_map>
#include <unordered_set>

#ifdef _WIN32
#include <windows.h>
#include <timeapi.h>
#endif

namespace audio {

    namespace {
        void DiscardRingFrames(ma_pcm_rb* rb, ma_uint32 count) {
            while (count > 0) {
                ma_uint32 chunk = count;
                void* ptr = nullptr;
                if (ma_pcm_rb_acquire_read(rb, &chunk, &ptr) != MA_SUCCESS || chunk == 0) {
                    break;
                }
                ma_pcm_rb_commit_read(rb, chunk);
                count -= chunk;
            }
        }

        void ReadRingFrames(ma_pcm_rb* rb, float* dst, uint32_t frames, uint32_t channels, uint32_t* out_read) {
            ma_uint32 remaining = frames;
            ma_uint32 total_read = 0;
            ma_uint32 bytes_per_frame = channels * sizeof(float);
            while (remaining > 0) {
                ma_uint32 chunk = remaining;
                void* ptr = nullptr;
                if (ma_pcm_rb_acquire_read(rb, &chunk, &ptr) != MA_SUCCESS || chunk == 0) {
                    break;
                }
                std::memcpy(dst + (size_t)total_read * channels, ptr, (size_t)chunk * bytes_per_frame);
                ma_pcm_rb_commit_read(rb, chunk);
                total_read += chunk;
                remaining -= chunk;
            }
            if (out_read) *out_read = total_read;
        }
    }

    // -------------------------------------------------------------------------
    // InputStreamBuffer
    // -------------------------------------------------------------------------

    InputStreamBuffer::InputStreamBuffer(uint32_t channels, uint32_t sample_rate)
        : channel_count(channels), sample_rate(sample_rate) {
        if (ma_pcm_rb_init(ma_format_f32, channel_count, kInputRingCapacityFrames,
                           nullptr, nullptr, &rb) == MA_SUCCESS) {
            rb_initialized = true;
        }

        ma_linear_resampler_config rcfg = ma_linear_resampler_config_init(
            ma_format_f32, channel_count, sample_rate, sample_rate);
        rcfg.lpfOrder = 0; // 1-frame latency, minimal CPU for small clock-drift ratios
        if (ma_linear_resampler_init(&rcfg, nullptr, &resampler) == MA_SUCCESS) {
            resampler_initialized = true;
        }

        pull_scratch.resize(2048 * channel_count, 0.0f);
        tick_buffer.resize(2048 * channel_count, 0.0f);
    }

    InputStreamBuffer::~InputStreamBuffer() {
        if (resampler_initialized) {
            ma_linear_resampler_uninit(&resampler, nullptr);
            resampler_initialized = false;
        }
        if (rb_initialized) {
            ma_pcm_rb_uninit(&rb);
            rb_initialized = false;
        }
    }

    void InputStreamBuffer::Reset() {
        if (rb_initialized) ma_pcm_rb_reset(&rb);
        current_ratio.store(1.0f, std::memory_order_relaxed);
        buffered_frames.store(0.0f, std::memory_order_relaxed);
        peak_level.store(0.0f, std::memory_order_relaxed);
        reset_requested.store(true, std::memory_order_release);
    }

    uint32_t InputStreamBuffer::AvailableReadFrames() const {
        if (!rb_initialized) return 0;
        return ma_pcm_rb_available_read(const_cast<ma_pcm_rb*>(&rb));
    }

    void InputStreamBuffer::PushFrames(const float* samples, uint32_t frames) {
        if (!samples || frames == 0) return;

        if (!rb_initialized) {
            float peak = 0.0f;
            size_t total = (size_t)frames * channel_count;
            for (size_t i = 0; i < total; ++i) {
                float s = std::isfinite(samples[i]) ? samples[i] : 0.0f;
                float a = std::fabs(s);
                if (a > peak) peak = a;
            }
            peak_level.store(peak, std::memory_order_relaxed);
            return;
        }

        float peak = 0.0f;
        const float* src = samples;
        ma_uint32 remaining = frames;
        while (remaining > 0) {
            ma_uint32 chunk = remaining;
            void* write_ptr = nullptr;
            if (ma_pcm_rb_acquire_write(&rb, &chunk, &write_ptr) != MA_SUCCESS || chunk == 0) {
                break;
            }
            float* dst = static_cast<float*>(write_ptr);
            size_t count = (size_t)chunk * channel_count;
            for (size_t i = 0; i < count; ++i) {
                float s = std::isfinite(src[i]) ? src[i] : 0.0f;
                dst[i] = s;
                float a = std::fabs(s);
                if (a > peak) peak = a;
            }
            ma_pcm_rb_commit_write(&rb, chunk);
            src += count;
            remaining -= chunk;
        }
        peak_level.store(peak, std::memory_order_relaxed);
    }

    const float* InputStreamBuffer::PullFrames(uint32_t out_frames, uint32_t target_latency_ms) {
        if (reset_requested.exchange(false, std::memory_order_acq_rel)) {
            if (resampler_initialized) ma_linear_resampler_reset(&resampler);
            primed = false;
            first_fill = true;
            needs_fade_in = false;
            smoothed_err = 0.0f;
            integral_err = 0.0f;
            last_rate_n = 10000;
            current_ratio.store(1.0f, std::memory_order_relaxed);
            last_frame[0] = 0.0f;
            last_frame[1] = 0.0f;
            pending_frames = 0;
        }

        if (tick_buffer.size() < (size_t)out_frames * channel_count) {
            tick_buffer.resize((size_t)out_frames * channel_count, 0.0f);
        }

        auto emit_silence_fade = [&]() {
            buffered_frames.store(0.0f, std::memory_order_relaxed);
            const uint32_t fade_frames = std::min<uint32_t>(out_frames, 32);
            for (uint32_t f = 0; f < out_frames; ++f) {
                float gain = (f < fade_frames) ? (1.0f - (float)(f + 1) / (float)fade_frames) : 0.0f;
                for (uint32_t c = 0; c < channel_count; ++c) {
                    tick_buffer[(size_t)f * channel_count + c] = (c < 2 ? last_frame[c] : 0.0f) * gain;
                }
            }
            last_frame[0] = 0.0f;
            last_frame[1] = 0.0f;
            needs_fade_in = true;
            return tick_buffer.data();
        };

        if (!rb_initialized || !resampler_initialized) {
            std::fill_n(tick_buffer.data(), (size_t)out_frames * channel_count, 0.0f);
            return tick_buffer.data();
        }

        uint32_t clamped_ms = std::clamp(target_latency_ms, 5u, 200u);
        ma_uint32 target_frames = sample_rate * clamped_ms / 1000;
        ma_uint32 resume_frames = std::max<ma_uint32>(target_frames / 2, sample_rate * 5 / 1000);

        ma_uint32 avail = ma_pcm_rb_available_read(&rb);
        if (!primed) {
            ma_uint32 needed = first_fill ? target_frames : resume_frames;
            if (avail < needed) {
                return emit_silence_fade();
            }
            primed = true;
            first_fill = false;
            smoothed_err = 0.0f;
            integral_err = 0.0f;
        }

        // Prevent runaway latency if a burst arrived or mixer was paused
        ma_uint32 max_allowed = std::max<ma_uint32>(target_frames * 4, out_frames * 4);
        if (avail > max_allowed) {
            DiscardRingFrames(&rb, avail - target_frames);
            avail = ma_pcm_rb_available_read(&rb);
            smoothed_err = 0.0f;
            integral_err = 0.0f;
        }

        // Adaptive PI drift controller: keep buffer centered at target_frames (critically damped)
        float err = static_cast<float>((int32_t)avail - (int32_t)target_frames);
        smoothed_err = 0.95f * smoothed_err + 0.05f * err;
        buffered_frames.store(std::max(0.0f, static_cast<float>(target_frames) + smoothed_err),
            std::memory_order_relaxed);
        integral_err = std::clamp(integral_err + smoothed_err, -250000.0f, 250000.0f);
        float ratio = std::clamp(1.0f + smoothed_err * 0.000020f + integral_err * 0.00000002f, 0.995f, 1.005f);
        uint32_t rate_n = static_cast<uint32_t>(std::lround(ratio * 10000.0f));
        float quantized_ratio = static_cast<float>(rate_n) / 10000.0f;
        current_ratio.store(quantized_ratio, std::memory_order_relaxed);
        if (rate_n != last_rate_n) {
            last_rate_n = rate_n;
            ma_linear_resampler_set_rate(&resampler, rate_n, 10000);
        }

        ma_uint64 req_in = 0;
        ma_linear_resampler_get_required_input_frame_count(&resampler, out_frames, &req_in);
        if (req_in == 0) req_in = out_frames;

        if (pull_scratch.size() < (size_t)req_in * channel_count) {
            pull_scratch.resize((size_t)req_in * channel_count, 0.0f);
        }

        if (pending_frames < (uint32_t)req_in) {
            uint32_t need = (uint32_t)req_in - pending_frames;
            uint32_t read_frames = 0;
            ReadRingFrames(&rb, pull_scratch.data() + (size_t)pending_frames * channel_count,
                           need, channel_count, &read_frames);
            pending_frames += read_frames;
        }

        if (pending_frames == 0) {
            primed = false;
            return emit_silence_fade();
        }

        if (pending_frames < (uint32_t)req_in) {
            // Underrun mid-tick: pad tail with zeros and re-prime on next tick
            primed = false;
            std::fill_n(pull_scratch.data() + (size_t)pending_frames * channel_count,
                (size_t)((uint32_t)req_in - pending_frames) * channel_count, 0.0f);
            pending_frames = (uint32_t)req_in;
        }

        ma_uint64 in_count = pending_frames;
        ma_uint64 out_count = out_frames;
        ma_linear_resampler_process_pcm_frames(
            &resampler, pull_scratch.data(), &in_count, tick_buffer.data(), &out_count);

        if (in_count < pending_frames) {
            uint32_t leftover = pending_frames - (uint32_t)in_count;
            std::memmove(pull_scratch.data(),
                pull_scratch.data() + (size_t)in_count * channel_count,
                (size_t)leftover * channel_count * sizeof(float));
            pending_frames = leftover;
        } else {
            pending_frames = 0;
        }

        if (out_count < out_frames) {
            std::fill_n(tick_buffer.data() + (size_t)out_count * channel_count,
                (size_t)(out_frames - out_count) * channel_count, 0.0f);
        }

        if (needs_fade_in && out_frames > 0) {
            const uint32_t fade_frames = std::min<uint32_t>(out_frames, 32);
            for (uint32_t f = 0; f < fade_frames; ++f) {
                float gain = static_cast<float>(f + 1) / static_cast<float>(fade_frames);
                for (uint32_t c = 0; c < channel_count; ++c) {
                    tick_buffer[(size_t)f * channel_count + c] *= gain;
                }
            }
            needs_fade_in = false;
        }

        if (out_frames > 0) {
            size_t base = (size_t)(out_frames - 1) * channel_count;
            last_frame[0] = tick_buffer[base];
            last_frame[1] = (channel_count > 1) ? tick_buffer[base + 1] : tick_buffer[base];
        }

        return tick_buffer.data();
    }

    // -------------------------------------------------------------------------
    // Output
    // -------------------------------------------------------------------------

    Output::Output(uint32_t id, DeviceInfo device, ma_context* context, ma_format fmt,
        uint32_t channels, uint32_t sample_rate, AudioEngine* engine)
        : id_(id), device_(std::move(device)), context_(context), format_(fmt),
        channel_count_(channels), sample_rate_(sample_rate), engine_(engine) {
        ma_uint32 buffer_frames = sample_rate_ / 5; // 200 ms capacity
        if (ma_pcm_rb_init(format_, channel_count_, buffer_frames, nullptr, nullptr,
            &ring_buffer_) == MA_SUCCESS) {
            ring_initialized_ = true;
        }
        ma_linear_resampler_config rcfg = ma_linear_resampler_config_init(
            ma_format_f32, channel_count_, sample_rate_, sample_rate_);
        rcfg.lpfOrder = 0;
        if (ma_linear_resampler_init(&rcfg, nullptr, &resampler_) == MA_SUCCESS) {
            resampler_initialized_ = true;
        }
        cb_scratch_.resize(4096 * channel_count_, 0.0f);
    }

    Output::~Output() {
        Stop();
        if (resampler_initialized_) {
            ma_linear_resampler_uninit(&resampler_, nullptr);
            resampler_initialized_ = false;
        }
        if (ring_initialized_) {
            ma_pcm_rb_uninit(&ring_buffer_);
            ring_initialized_ = false;
        }
    }

    void Output::NotificationCallback(const ma_device_notification* notification) {
        if (!notification || !notification->pDevice) return;
        auto* self = static_cast<Output*>(notification->pDevice->pUserData);
        if (!self) return;

        if (notification->type == ma_device_notification_type_stopped ||
            notification->type == ma_device_notification_type_interruption_began) {
            if (self->want_running_.load(std::memory_order_acquire)) {
                self->device_lost_.store(true, std::memory_order_release);
                self->running_.store(false, std::memory_order_release);
                if (self->engine_) self->engine_->MarkTopologyDirty();
            }
        }
    }

    void Output::PlaybackCallback(ma_device* device, void* output, const void*,
        ma_uint32 frame_count) {
        auto* self = static_cast<Output*>(device->pUserData);
        if (!self || !output || frame_count == 0) return;

        float* out = static_cast<float*>(output);
        if (!self->ring_initialized_ || !self->resampler_initialized_ || self->format_ != ma_format_f32) {
            std::memset(out, 0, (size_t)frame_count * self->channel_count_ * sizeof(float));
            self->peak_level_.store(0.0f, std::memory_order_relaxed);
            return;
        }

        const ma_uint32 target_frames = self->sample_rate_ * 20 / 1000; // 20 ms
        const ma_uint32 resume_frames = self->sample_rate_ * 10 / 1000; // 10 ms
        ma_uint32 avail = ma_pcm_rb_available_read(&self->ring_buffer_);

        if (!self->primed_) {
            ma_uint32 needed = self->first_fill_ ? target_frames : resume_frames;
            if (avail < needed) {
                const uint32_t fade = std::min<uint32_t>(frame_count, 32);
                for (uint32_t f = 0; f < frame_count; ++f) {
                    float g = (f < fade) ? (1.0f - (float)(f + 1) / (float)fade) : 0.0f;
                    for (uint32_t c = 0; c < self->channel_count_; ++c) {
                        out[(size_t)f * self->channel_count_ + c] = (c < 2 ? self->last_frame_[c] : 0.0f) * g;
                    }
                }
                self->last_frame_[0] = 0.0f;
                self->last_frame_[1] = 0.0f;
                self->needs_fade_in_ = true;
                self->peak_level_.store(0.0f, std::memory_order_relaxed);
                return;
            }
            self->primed_ = true;
            self->first_fill_ = false;
            self->smoothed_err_ = 0.0f;
        }

        ma_uint32 max_allowed = std::max<ma_uint32>(target_frames * 4, frame_count * 4);
        if (avail > max_allowed) {
            DiscardRingFrames(&self->ring_buffer_, avail - target_frames);
            avail = ma_pcm_rb_available_read(&self->ring_buffer_);
            self->smoothed_err_ = 0.0f;
            self->integral_err_ = 0.0f;
        }

        float err = static_cast<float>((int32_t)avail - (int32_t)target_frames);
        self->smoothed_err_ = 0.95f * self->smoothed_err_ + 0.05f * err;
        self->integral_err_ = std::clamp(self->integral_err_ + self->smoothed_err_, -250000.0f, 250000.0f);
        float ratio = std::clamp(
            1.0f + self->smoothed_err_ * 0.000012f + self->integral_err_ * 0.000000015f,
            0.995f, 1.005f);
        uint32_t rate_n = static_cast<uint32_t>(std::lround(ratio * 10000.0f));
        if (rate_n != self->last_rate_n_) {
            self->last_rate_n_ = rate_n;
            ma_linear_resampler_set_rate(&self->resampler_, rate_n, 10000);
        }

        ma_uint64 req_in = 0;
        ma_linear_resampler_get_required_input_frame_count(&self->resampler_, frame_count, &req_in);
        if (req_in == 0) req_in = frame_count;

        if (self->cb_scratch_.size() < (size_t)req_in * self->channel_count_) {
            // PlaybackCallback should never grow after first callback, but guard against unexpected sizes
            std::memset(out, 0, (size_t)frame_count * self->channel_count_ * sizeof(float));
            return;
        }

        if (self->cb_pending_frames_ < (uint32_t)req_in) {
            uint32_t need = (uint32_t)req_in - self->cb_pending_frames_;
            uint32_t read_frames = 0;
            ReadRingFrames(&self->ring_buffer_,
                           self->cb_scratch_.data() + (size_t)self->cb_pending_frames_ * self->channel_count_,
                           need, self->channel_count_, &read_frames);
            self->cb_pending_frames_ += read_frames;
        }

        if (self->cb_pending_frames_ == 0) {
            self->primed_ = false;
            const uint32_t fade = std::min<uint32_t>(frame_count, 32);
            for (uint32_t f = 0; f < frame_count; ++f) {
                float g = (f < fade) ? (1.0f - (float)(f + 1) / (float)fade) : 0.0f;
                for (uint32_t c = 0; c < self->channel_count_; ++c) {
                    out[(size_t)f * self->channel_count_ + c] = (c < 2 ? self->last_frame_[c] : 0.0f) * g;
                }
            }
            self->last_frame_[0] = 0.0f;
            self->last_frame_[1] = 0.0f;
            self->needs_fade_in_ = true;
            self->peak_level_.store(0.0f, std::memory_order_relaxed);
            return;
        }

        if (self->cb_pending_frames_ < (uint32_t)req_in) {
            self->primed_ = false;
            std::fill_n(self->cb_scratch_.data() + (size_t)self->cb_pending_frames_ * self->channel_count_,
                (size_t)((uint32_t)req_in - self->cb_pending_frames_) * self->channel_count_, 0.0f);
            self->cb_pending_frames_ = (uint32_t)req_in;
        }

        ma_uint64 in_count = self->cb_pending_frames_;
        ma_uint64 out_count = frame_count;
        ma_linear_resampler_process_pcm_frames(
            &self->resampler_, self->cb_scratch_.data(), &in_count, out, &out_count);

        if (in_count < self->cb_pending_frames_) {
            uint32_t leftover = self->cb_pending_frames_ - (uint32_t)in_count;
            std::memmove(self->cb_scratch_.data(),
                self->cb_scratch_.data() + (size_t)in_count * self->channel_count_,
                (size_t)leftover * self->channel_count_ * sizeof(float));
            self->cb_pending_frames_ = leftover;
        } else {
            self->cb_pending_frames_ = 0;
        }

        if (out_count < frame_count) {
            std::fill_n(out + (size_t)out_count * self->channel_count_,
                (size_t)(frame_count - out_count) * self->channel_count_, 0.0f);
        }

        if (self->needs_fade_in_) {
            const uint32_t fade = std::min<uint32_t>(frame_count, 32);
            for (uint32_t f = 0; f < fade; ++f) {
                float fg = static_cast<float>(f + 1) / static_cast<float>(fade);
                for (uint32_t c = 0; c < self->channel_count_; ++c) {
                    out[(size_t)f * self->channel_count_ + c] *= fg;
                }
            }
            self->needs_fade_in_ = false;
        }

        const float target_gain = self->muted_.load(std::memory_order_relaxed)
            ? 0.0f : self->volume_.load(std::memory_order_relaxed);
        const float peak = ApplyOutputGain(out, frame_count, self->channel_count_, self->smoothed_gain_,
            target_gain, self->limiter_);
        self->peak_level_.store(peak, std::memory_order_relaxed);

        if (frame_count > 0) {
            size_t base = (size_t)(frame_count - 1) * self->channel_count_;
            self->last_frame_[0] = out[base];
            self->last_frame_[1] = (self->channel_count_ > 1) ? out[base + 1] : out[base];
        }
    }

    bool Output::Start() {
        if (running_.load(std::memory_order_acquire)) return true;
        if (!ring_initialized_) return false;

        if (device_initialized_) {
            ma_device_uninit(&playback_device_);
            device_initialized_ = false;
        }

        device_lost_.store(false, std::memory_order_release);
        ma_pcm_rb_reset(&ring_buffer_);
        if (resampler_initialized_) ma_linear_resampler_reset(&resampler_);
        primed_ = false;
        first_fill_ = true;
        needs_fade_in_ = false;
        smoothed_err_ = 0.0f;
        integral_err_ = 0.0f;
        last_rate_n_ = 10000;
        cb_pending_frames_ = 0;
        limiter_.Reset();
        smoothed_gain_ = muted_.load(std::memory_order_relaxed) ? 0.0f : volume_.load(std::memory_order_relaxed);

        ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
        cfg.playback.pDeviceID = &device_.id;
        cfg.playback.format = format_;
        cfg.playback.channels = channel_count_;
        cfg.sampleRate = sample_rate_;
        cfg.dataCallback = &Output::PlaybackCallback;
        cfg.notificationCallback = &Output::NotificationCallback;
        cfg.pUserData = this;
        cfg.performanceProfile = ma_performance_profile_low_latency;
        cfg.periodSizeInMilliseconds = 10;
        cfg.playback.shareMode = ma_share_mode_shared;

        if (ma_device_init(context_, &cfg, &playback_device_) != MA_SUCCESS) {
            std::cerr << "[audio] failed to init playback device: " << device_.name << "\n";
            return false;
        }
        device_initialized_ = true;

        want_running_.store(true, std::memory_order_release);
        if (ma_device_start(&playback_device_) != MA_SUCCESS) {
            std::cerr << "[audio] failed to start playback device: " << device_.name << "\n";
            want_running_.store(false, std::memory_order_release);
            ma_device_uninit(&playback_device_);
            device_initialized_ = false;
            return false;
        }

        running_.store(true, std::memory_order_release);

#ifdef _WIN32
        ResetOutputSessionVolume(device_.id);
#endif
        return true;
    }

    void Output::Stop() {
        want_running_.store(false, std::memory_order_release);
        if (device_initialized_) {
            ma_device_uninit(&playback_device_);
            device_initialized_ = false;
        }
        device_lost_.store(false, std::memory_order_release);
        running_.store(false, std::memory_order_release);
    }

    void Output::AttachChannel(uint32_t channel_id) {
        if (std::find(channel_ids_.begin(), channel_ids_.end(), channel_id) == channel_ids_.end()) {
            channel_ids_.push_back(channel_id);
        }
    }

    void Output::DetachChannel(uint32_t channel_id) {
        channel_ids_.erase(std::remove(channel_ids_.begin(), channel_ids_.end(), channel_id),
            channel_ids_.end());
    }

    std::vector<uint32_t> Output::ChannelIds() const {
        return channel_ids_;
    }

    void Output::WriteMixBlock(const float* samples, ma_uint32 frame_count) {
        if (!ring_initialized_ || !samples || frame_count == 0) return;

        const ma_uint8* src = reinterpret_cast<const ma_uint8*>(samples);
        ma_uint32 bytes_per_frame = channel_count_ * sizeof(float);
        ma_uint32 remaining = frame_count;
        while (remaining > 0) {
            ma_uint32 chunk = remaining;
            void* write_ptr = nullptr;
            if (ma_pcm_rb_acquire_write(&ring_buffer_, &chunk, &write_ptr) != MA_SUCCESS || chunk == 0) {
                break;
            }
            std::memcpy(write_ptr, src, (size_t)chunk * bytes_per_frame);
            ma_pcm_rb_commit_write(&ring_buffer_, chunk);
            src += (size_t)chunk * bytes_per_frame;
            remaining -= chunk;
        }
    }

    // -------------------------------------------------------------------------
    // Channel
    // -------------------------------------------------------------------------

    Channel::Channel(uint32_t id, std::string name, uint32_t channel_count, uint32_t sample_rate)
        : id_(id), name_(std::move(name)), channel_count_(channel_count), sample_rate_(sample_rate) {
    }

    void Channel::AddInput(uint32_t input_id) {
        if (!HasInput(input_id)) {
            input_ids_.push_back(input_id);
            GetOrCreateInputControl(input_id);
        }
    }

    void Channel::RemoveInput(uint32_t input_id) {
        input_ids_.erase(std::remove(input_ids_.begin(), input_ids_.end(), input_id),
            input_ids_.end());
        input_controls_.erase(input_id);
    }

    bool Channel::HasInput(uint32_t input_id) const {
        return std::find(input_ids_.begin(), input_ids_.end(), input_id) != input_ids_.end();
    }

    void Channel::AddChannelSource(uint32_t channel_id) {
        if (!HasChannelSource(channel_id)) channel_source_ids_.push_back(channel_id);
    }

    void Channel::RemoveChannelSource(uint32_t channel_id) {
        channel_source_ids_.erase(
            std::remove(channel_source_ids_.begin(), channel_source_ids_.end(), channel_id),
            channel_source_ids_.end());
        source_gates_.erase(channel_id);
    }

    bool Channel::HasChannelSource(uint32_t channel_id) const {
        return std::find(channel_source_ids_.begin(), channel_source_ids_.end(), channel_id) !=
               channel_source_ids_.end();
    }

    std::shared_ptr<ControlGain> Channel::GetOrCreateInputControl(uint32_t input_id) {
        auto it = input_controls_.find(input_id);
        if (it != input_controls_.end()) return it->second;
        auto ctrl = std::make_shared<ControlGain>();
        input_controls_[input_id] = ctrl;
        return ctrl;
    }

    std::shared_ptr<ControlGain> Channel::GetOrCreateSourceGate(uint32_t channel_id) {
        auto& gate = source_gates_[channel_id];
        if (!gate) gate = std::make_shared<ControlGain>();
        return gate;
    }

    void Channel::SetInputVolume(uint32_t input_id, float volume) {
        GetOrCreateInputControl(input_id)->volume.store(volume, std::memory_order_relaxed);
    }

    float Channel::InputVolume(uint32_t input_id) const {
        auto it = input_controls_.find(input_id);
        return it != input_controls_.end() ? it->second->volume.load(std::memory_order_relaxed) : 1.0f;
    }

    void Channel::SetInputMuted(uint32_t input_id, bool muted) {
        GetOrCreateInputControl(input_id)->muted.store(muted, std::memory_order_relaxed);
    }

    bool Channel::InputMuted(uint32_t input_id) const {
        auto it = input_controls_.find(input_id);
        return it != input_controls_.end() && it->second->muted.load(std::memory_order_relaxed);
    }

    void Channel::SetTap(TapFn tap) {
        auto shared = std::make_shared<const TapFn>(std::move(tap));
        std::lock_guard<std::mutex> lock(tap_mutex_);
        tap_ = std::move(shared);
    }

    void Channel::ClearTap() {
        std::lock_guard<std::mutex> lock(tap_mutex_);
        tap_.reset();
    }

    void Channel::InvokeTap(const float* samples, uint32_t frames) const {
        std::shared_ptr<const TapFn> fn;
        {
            std::lock_guard<std::mutex> lock(tap_mutex_);
            fn = tap_;
        }
        if (fn && *fn) {
            (*fn)(samples, frames);
        }
    }

    // -------------------------------------------------------------------------
    // AudioEngine Mixer Thread & Snapshot Publishing
    // -------------------------------------------------------------------------

    void AudioEngine::PublishRoutingSnapshotLocked() {
        auto snap = std::make_shared<RoutingSnapshot>();

        std::unordered_map<uint32_t, size_t> input_idx_by_id;
        snap->inputs.reserve(inputs_.size());
        for (size_t i = 0; i < inputs_.size(); ++i) {
            uint32_t id = inputs_[i]->Id();
            auto& ctrl = input_controls_[id];
            if (!ctrl) ctrl = std::make_shared<ControlGain>();
            input_idx_by_id[id] = i;
            snap->inputs.push_back({ id, inputs_[i], ctrl });
        }

        snap->outputs.reserve(outputs_.size());
        std::unordered_map<uint32_t, size_t> output_idx_by_id;
        for (size_t i = 0; i < outputs_.size(); ++i) {
            output_idx_by_id[outputs_[i]->Id()] = i;
            snap->outputs.push_back({ outputs_[i]->Id(), outputs_[i] });
        }

        // Topological sort of channels (upstream sources before downstream targets)
        std::unordered_map<uint32_t, std::shared_ptr<Channel>> chan_by_id;
        for (auto& c : channels_) chan_by_id[c->Id()] = c;

        std::vector<std::shared_ptr<Channel>> sorted;
        sorted.reserve(channels_.size());
        std::unordered_set<uint32_t> visited;

        auto visit = [&](auto& self, const std::shared_ptr<Channel>& ch) -> void {
            if (!ch || !visited.insert(ch->Id()).second) return;
            for (uint32_t src_id : ch->ChannelSourceIds()) {
                auto it = chan_by_id.find(src_id);
                if (it != chan_by_id.end()) self(self, it->second);
            }
            sorted.push_back(ch);
        };
        for (auto& c : channels_) visit(visit, c);

        std::unordered_map<uint32_t, size_t> chan_idx_by_id;
        for (size_t i = 0; i < sorted.size(); ++i) {
            chan_idx_by_id[sorted[i]->Id()] = i;
        }

        snap->channels.reserve(sorted.size());
        for (size_t i = 0; i < sorted.size(); ++i) {
            auto& ch = sorted[i];
            RoutingSnapshot::ChannelEntry entry;
            entry.id = ch->Id();
            entry.channel = ch;

            for (uint32_t iid : ch->InputIds()) {
                auto it = input_idx_by_id.find(iid);
                if (it != input_idx_by_id.end()) {
                    entry.inputs.push_back({ it->second, ch->GetOrCreateInputControl(iid) });
                }
            }
            for (uint32_t src_cid : ch->ChannelSourceIds()) {
                auto it = chan_idx_by_id.find(src_cid);
                if (it != chan_idx_by_id.end()) {
                    entry.sources.push_back({ it->second, ch->GetOrCreateSourceGate(src_cid) });
                }
            }
            for (size_t oi = 0; oi < outputs_.size(); ++oi) {
                auto attached = outputs_[oi]->ChannelIds();
                if (std::find(attached.begin(), attached.end(), ch->Id()) != attached.end()) {
                    entry.output_indices.push_back(oi);
                }
            }
            snap->channels.push_back(std::move(entry));
        }

        if (std::any_of(sorted.begin(), sorted.end(), [](const auto& ch) { return ch->Solo(); })) {
            // `feeds`: soloed, or mixed into a soloed channel. `carries`: soloed, or mixed from one.
            std::vector<bool> feeds(sorted.size()), carries(sorted.size());
            for (size_t i = 0; i < sorted.size(); ++i) feeds[i] = carries[i] = sorted[i]->Solo();
            for (size_t i = 0; i < sorted.size(); ++i) {
                for (const auto& src : snap->channels[i].sources) {
                    if (carries[src.channel_index]) carries[i] = true;
                }
            }
            for (size_t i = sorted.size(); i-- > 0;) {
                for (const auto& src : snap->channels[i].sources) {
                    if (feeds[i]) feeds[src.channel_index] = true;
                }
            }
            for (size_t i = 0; i < sorted.size(); ++i) {
                auto& entry = snap->channels[i];
                entry.inputs_open = feeds[i];
                entry.outputs_open = carries[i];
                for (auto& src : entry.sources) src.open = feeds[i] || carries[src.channel_index];
            }
        }

        active_snapshot_.store(std::move(snap), std::memory_order_release);
    }

    void AudioEngine::StartMixerThreadIfNeeded() {
        if (!auto_start_mixer_thread_) return;
        bool expected = false;
        if (mixer_running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            mixer_thread_ = std::thread([this]() { MixerThreadMain(); });
        }
    }

    void AudioEngine::StopMixerThread() {
        if (mixer_running_.exchange(false, std::memory_order_acq_rel)) {
            if (mixer_thread_.joinable()) mixer_thread_.join();
        }
    }

    void AudioEngine::MixerThreadMain() {
#ifdef _WIN32
        ScopedMmcssThread mmcss(L"Pro Audio");
        HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (timer) {
            LARGE_INTEGER due{};
            due.QuadPart = -(LONGLONG)kMixerTickMs * 10000LL; // 5 ms in 100-ns units
            SetWaitableTimer(timer, &due, (LONG)kMixerTickMs, nullptr, nullptr, FALSE);
            while (mixer_running_.load(std::memory_order_acquire)) {
                WaitForSingleObject(timer, 20);
                if (!mixer_running_.load(std::memory_order_acquire)) break;
                ProcessMixerTick(kMixerTickFrames);
            }
            CancelWaitableTimer(timer);
            CloseHandle(timer);
            return;
        }
        timeBeginPeriod(1);
#endif
        auto tick = std::chrono::microseconds(kMixerTickMs * 1000ULL);
        auto next_tick = std::chrono::steady_clock::now();
        while (mixer_running_.load(std::memory_order_acquire)) {
            ProcessMixerTick(kMixerTickFrames);
            next_tick += tick;
            auto now = std::chrono::steady_clock::now();
            if (next_tick > now) {
                std::this_thread::sleep_until(next_tick);
            } else {
                next_tick = now;
            }
        }
#ifdef _WIN32
        timeEndPeriod(1);
#endif
    }

    void AudioEngine::ProcessMixerTickForTest(uint32_t frame_count) {
        ProcessMixerTick(frame_count);
    }

    void AudioEngine::ProcessMixerTick(uint32_t frame_count) {
        if (frame_count == 0) return;
        std::shared_ptr<const RoutingSnapshot> snap = active_snapshot_.load(std::memory_order_acquire);
        if (!snap) return;

        const size_t total_floats = (size_t)frame_count * channel_count_;
        const size_t num_inputs = snap->inputs.size();
        const size_t num_channels = snap->channels.size();
        const size_t num_outputs = snap->outputs.size();

        // 1. Pull one tick block from every active input stream
        // Store pointers into each input's pre-allocated tick_buffer
        static thread_local std::vector<const float*> input_ptrs;
        input_ptrs.assign(num_inputs, nullptr);
        for (size_t i = 0; i < num_inputs; ++i) {
            auto& in = snap->inputs[i];
            if (!in.source || !in.source->IsRunning()) continue;
            InputStreamBuffer* sbuf = in.source->StreamBuffer();
            if (!sbuf) continue;
            input_ptrs[i] = sbuf->PullFrames(frame_count, in.source->TargetLatencyMs());
        }

        // Scratch space: channels followed by outputs, then one block for a channel that solo is fading
        size_t needed_scratch = (num_channels + num_outputs + 1) * total_floats;
        if (mixer_channel_scratch_.size() < needed_scratch) {
            mixer_channel_scratch_.resize(needed_scratch, 0.0f);
        }
        if (needed_scratch > 0) {
            std::fill_n(mixer_channel_scratch_.data(), needed_scratch, 0.0f);
        }

        auto channel_buf = [&](size_t ci) -> float* {
            return mixer_channel_scratch_.data() + ci * total_floats;
        };
        auto output_buf = [&](size_t oi) -> float* {
            return mixer_channel_scratch_.data() + (num_channels + oi) * total_floats;
        };

        // 2. Mix channels in topological order
        for (size_t ci = 0; ci < num_channels; ++ci) {
            const auto& ch_entry = snap->channels[ci];
            float* dst = channel_buf(ci);
            bool boosted = false; // any gain above 100% on the way through this channel

            // Sum attached inputs
            for (const auto& iref : ch_entry.inputs) {
                const auto& g_ctrl = snap->inputs[iref.input_index].global_gain;
                float global_gain = (g_ctrl && g_ctrl->muted.load(std::memory_order_relaxed))
                    ? 0.0f : (g_ctrl ? g_ctrl->volume.load(std::memory_order_relaxed) : 1.0f);
                float ch_in_gain = (iref.channel_gain && iref.channel_gain->muted.load(std::memory_order_relaxed))
                    ? 0.0f : (iref.channel_gain ? iref.channel_gain->volume.load(std::memory_order_relaxed) : 1.0f);
                float combined_gain = ch_entry.inputs_open ? global_gain * ch_in_gain : 0.0f;

                const float* src = input_ptrs[iref.input_index];
                if (!src) {
                    if (iref.channel_gain) iref.channel_gain->smoothed_gain = combined_gain;
                    continue;
                }

                float prev_gain = iref.channel_gain ? iref.channel_gain->smoothed_gain : combined_gain;
                if (prev_gain == 0.0f && combined_gain == 0.0f) {
                    continue;
                }
                boosted = boosted || prev_gain > 1.0f || combined_gain > 1.0f;

                float g = prev_gain;
                const float step = (combined_gain - prev_gain) / static_cast<float>(frame_count);
                for (uint32_t f = 0; f < frame_count; ++f) {
                    g += step;
                    size_t base = (size_t)f * channel_count_;
                    for (uint32_t c = 0; c < channel_count_; ++c) {
                        dst[base + c] += src[base + c] * g;
                    }
                }
                if (iref.channel_gain) iref.channel_gain->smoothed_gain = combined_gain;
            }

            // Sum upstream channels
            for (const auto& source : ch_entry.sources) {
                const float* src = channel_buf(source.channel_index);
                const float to = source.open ? 1.0f : 0.0f;
                float g = source.gate->smoothed_gain;
                source.gate->smoothed_gain = to;
                if (g == 1.0f && to == 1.0f) {
                    for (size_t k = 0; k < total_floats; ++k) {
                        dst[k] += src[k];
                    }
                } else if (g != 0.0f || to != 0.0f) {
                    const float step = (to - g) / static_cast<float>(frame_count);
                    for (uint32_t f = 0; f < frame_count; ++f) {
                        g += step;
                        for (uint32_t c = 0; c < channel_count_; ++c) {
                            dst[(size_t)f * channel_count_ + c] += src[(size_t)f * channel_count_ + c] * g;
                        }
                    }
                }
            }

            // Apply channel gain/mute with per-tick ramping, limit, and compute VU peak
            float target_ch_gain = ch_entry.channel->Muted() ? 0.0f : ch_entry.channel->Volume();
            float cg = ch_entry.channel->SmoothedGain();
            boosted = boosted || cg > 1.0f || target_ch_gain > 1.0f;
            const float cstep = (target_ch_gain - cg) / static_cast<float>(frame_count);
            float peak = 0.0f;
            for (uint32_t f = 0; f < frame_count; ++f) {
                cg += cstep;
                size_t base = (size_t)f * channel_count_;
                for (uint32_t c = 0; c < channel_count_; ++c) dst[base + c] *= cg;
            }
            ch_entry.channel->limiter.Process(dst, frame_count, channel_count_, boosted);
            for (size_t k = 0; k < total_floats; ++k) {
                dst[k] = SoftLimit(dst[k]);
                peak = std::max(peak, std::fabs(dst[k]));
            }
            ch_entry.channel->SetSmoothedGain(target_ch_gain);
            ch_entry.channel->SetPeakLevel(peak);

            // Channels mixed from this one read `dst` later, so solo fades a copy
            const float* sent = dst;
            const float gate_to = ch_entry.outputs_open ? 1.0f : 0.0f;
            float gate = ch_entry.channel->output_gate;
            if (gate != 1.0f || gate_to != 1.0f) {
                float* faded = output_buf(num_outputs);
                const float step = (gate_to - gate) / static_cast<float>(frame_count);
                for (uint32_t f = 0; f < frame_count; ++f) {
                    // Exactly silent, whatever the rounding of the steps
                    gate = f + 1 == frame_count ? gate_to : gate + step;
                    for (uint32_t c = 0; c < channel_count_; ++c) {
                        faded[(size_t)f * channel_count_ + c] = dst[(size_t)f * channel_count_ + c] * gate;
                    }
                }
                ch_entry.channel->output_gate = gate_to;
                sent = faded;
            }

            // Invoke lock-free network tap (if any)
            ch_entry.channel->InvokeTap(sent, frame_count);

            // Accumulate into attached outputs
            for (size_t oi : ch_entry.output_indices) {
                float* out_dst = output_buf(oi);
                for (size_t k = 0; k < total_floats; ++k) {
                    out_dst[k] += sent[k];
                }
            }
        }

        // 3. Soft-limit and push summed mix to each active output's ring buffer
        for (size_t oi = 0; oi < num_outputs; ++oi) {
            auto& out = snap->outputs[oi].output;
            if (!out || !out->IsRunning()) continue;
            float* buf = output_buf(oi);
            for (size_t k = 0; k < total_floats; ++k) {
                buf[k] = SoftLimit(buf[k]);
            }
            out->WriteMixBlock(buf, frame_count);
        }
    }

}
