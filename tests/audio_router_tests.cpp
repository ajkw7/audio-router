#include "audio_engine.h"
#include "audio_internal.h"
#include "config_store.h"
#include "net_protocol.h"
#include "network_sender.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

    constexpr double kPi = 3.14159265358979323846;

    int g_failures = 0;

    void Check(bool cond, const char* expr, int line) {
        if (!cond) {
            std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
            ++g_failures;
        }
    }

#define EXPECT_TRUE(x) Check((x), #x, __LINE__)

    // -------------------------------------------------------------------------
    // 1. Multi-input same-channel linear summing at 1x real-time rate
    // -------------------------------------------------------------------------
    void TestMultiInputSameChannelSumming() {
        std::cout << "Running TestMultiInputSameChannelSumming...\n";
        audio::AudioEngine engine;
        engine.SetAutoStartMixerThread(false);
        EXPECT_TRUE(engine.Init());

        uint32_t in1 = engine.AddSyntheticInput("Sine440");
        uint32_t in2 = engine.AddSyntheticInput("Sine880");
        uint32_t ch = engine.CreateChannel("Mix");
        EXPECT_TRUE(in1 != 0 && in2 != 0 && ch != 0);
        EXPECT_TRUE(engine.AddInputToChannel(ch, in1));
        EXPECT_TRUE(engine.AddInputToChannel(ch, in2));

        std::vector<float> captured;
        EXPECT_TRUE(engine.SetChannelTap(ch, [&](const float* samples, uint32_t frames) {
            captured.insert(captured.end(), samples, samples + (size_t)frames * 2);
        }));

        constexpr uint32_t kSr = 48000;
        constexpr uint32_t kTickFrames = 240; // 5 ms
        constexpr uint32_t kTotalTicks = 250; // 1.25 seconds

        uint64_t sample_idx1 = 0;
        uint64_t sample_idx2 = 0;
        auto push_sine = [&](uint32_t id, double freq, float amp, uint64_t& idx, uint32_t frames) {
            std::vector<float> buf((size_t)frames * 2);
            for (uint32_t f = 0; f < frames; ++f) {
                float s = amp * (float)std::sin(2.0 * kPi * freq * (double)(idx++) / (double)kSr);
                buf[(size_t)f * 2] = s;
                buf[(size_t)f * 2 + 1] = s;
            }
            engine.PushSyntheticAudio(id, buf.data(), frames);
        };

        // Pre-fill 15 ms (3 ticks) so when tick 0 pushes 5 ms, buffer starts right at target 20 ms (960 frames)
        for (int t = 0; t < 3; ++t) {
            push_sine(in1, 440.0, 0.30f, sample_idx1, kTickFrames);
            push_sine(in2, 880.0, 0.40f, sample_idx2, kTickFrames);
        }

        for (uint32_t t = 0; t < kTotalTicks; ++t) {
            push_sine(in1, 440.0, 0.30f, sample_idx1, kTickFrames);
            push_sine(in2, 880.0, 0.40f, sample_idx2, kTickFrames);
            engine.ProcessMixerTickForTest(kTickFrames);
        }

        // Output must be EXACTLY 1x tick frame rate (not 2x!)
        EXPECT_TRUE(captured.size() == (size_t)kTotalTicks * kTickFrames * 2);

        // Verify steady-state region (skip first 10 ticks for priming/resampler settle)
        // Compute correlation / RMS of difference against expected 440Hz + 880Hz sum
        // Note: inputs had a 4-tick pre-fill offset relative to output, so check energy & spectrum:
        // Peak of 0.3*sin(440) + 0.4*sin(880) is ~0.68, RMS is sqrt((0.3^2 + 0.4^2)/2) = sqrt(0.125) = 0.35355
        double sum_sq = 0.0;
        size_t start_sample = 20 * kTickFrames * 2;
        size_t count = captured.size() - start_sample;
        for (size_t i = start_sample; i < captured.size(); ++i) {
            sum_sq += (double)captured[i] * (double)captured[i];
        }
        double rms = std::sqrt(sum_sq / (double)count);
        // Expected RMS of 0.3*sin + 0.4*sin = 0.35355.
        // If they were alternating (bug #1), RMS would still be ~0.3535, OR if one dominated it'd be 0.21/0.28.
        // Let's also verify via DFT at 440 Hz and 880 Hz that BOTH frequencies are present simultaneously!
        double re440 = 0.0, im440 = 0.0, re880 = 0.0, im880 = 0.0;
        size_t frames_checked = count / 2;
        for (size_t f = 0; f < frames_checked; ++f) {
            double s = captured[start_sample + f * 2];
            double a1 = 2.0 * kPi * 440.0 * (double)f / (double)kSr;
            double a2 = 2.0 * kPi * 880.0 * (double)f / (double)kSr;
            re440 += s * std::cos(a1);
            im440 += s * std::sin(a1);
            re880 += s * std::cos(a2);
            im880 += s * std::sin(a2);
        }
        double mag440 = 2.0 * std::sqrt(re440 * re440 + im440 * im440) / (double)frames_checked;
        double mag880 = 2.0 * std::sqrt(re880 * re880 + im880 * im880) / (double)frames_checked;

        EXPECT_TRUE(rms > 0.33 && rms < 0.38);
        EXPECT_TRUE(mag440 > 0.25 && mag440 < 0.35);
        EXPECT_TRUE(mag880 > 0.35 && mag880 < 0.45);

        engine.Shutdown();
    }

    void TestInvalidDeviceIdsFailFast() {
        std::cout << "Running TestInvalidDeviceIdsFailFast...\n";
        audio::AudioEngine engine;
        engine.SetAutoStartMixerThread(false);
        EXPECT_TRUE(engine.Init());
        audio::DeviceInfo invalid{};
        invalid.name = "invalid regression device";
        EXPECT_TRUE(engine.AddInput(invalid) == 0);
        EXPECT_TRUE(engine.CreateOutput(invalid) == 0);
        engine.Shutdown();
    }

    // -------------------------------------------------------------------------
    // 2. Channel-to-Channel Topological DAG Mixing & Cycle Rejection
    // -------------------------------------------------------------------------
    void TestChannelToChannelDagAndCycle() {
        std::cout << "Running TestChannelToChannelDagAndCycle...\n";
        audio::AudioEngine engine;
        engine.SetAutoStartMixerThread(false);
        EXPECT_TRUE(engine.Init());

        uint32_t in1 = engine.AddSyntheticInput("DC1");
        uint32_t in2 = engine.AddSyntheticInput("DC2");
        uint32_t ch1 = engine.CreateChannel("Upstream");
        uint32_t ch2 = engine.CreateChannel("Downstream");

        EXPECT_TRUE(engine.AddInputToChannel(ch1, in1));
        EXPECT_TRUE(engine.AddInputToChannel(ch2, in2));
        EXPECT_TRUE(engine.AddChannelToChannel(ch2, ch1));

        // Self-cycle and reverse-cycle must be rejected
        EXPECT_TRUE(!engine.AddChannelToChannel(ch1, ch1));
        EXPECT_TRUE(!engine.AddChannelToChannel(ch1, ch2));
        EXPECT_TRUE(engine.WouldCreateChannelCycle(ch2, ch1));

        std::vector<float> ch2_out;
        EXPECT_TRUE(engine.SetChannelTap(ch2, [&](const float* s, uint32_t f) {
            ch2_out.insert(ch2_out.end(), s, s + (size_t)f * 2);
        }));

        // Push constant 0.25 on in1 and 0.50 on in2 for 30 ms (6 ticks)
        std::vector<float> b1(240 * 2, 0.25f);
        std::vector<float> b2(240 * 2, 0.50f);
        for (int i = 0; i < 6; ++i) {
            engine.PushSyntheticAudio(in1, b1.data(), 240);
            engine.PushSyntheticAudio(in2, b2.data(), 240);
        }
        for (int i = 0; i < 4; ++i) {
            engine.ProcessMixerTickForTest(240);
        }

        // Last tick of ch2 should be 0.25 + 0.50 = 0.75
        EXPECT_TRUE(!ch2_out.empty());
        float last = ch2_out.back();
        EXPECT_TRUE(std::fabs(last - 0.75f) < 0.02f);

        engine.Shutdown();
    }

    // -------------------------------------------------------------------------
    // 3. Adaptive Clock Drift Compensation & Burst Clamping
    // -------------------------------------------------------------------------
    void TestClockDriftAndBurstClamping() {
        std::cout << "Running TestClockDriftAndBurstClamping...\n";
        audio::AudioEngine engine;
        engine.SetAutoStartMixerThread(false);
        EXPECT_TRUE(engine.Init());

        uint32_t in_fast = engine.AddSyntheticInput("FastClock");
        uint32_t in_slow = engine.AddSyntheticInput("SlowClock");
        uint32_t ch = engine.CreateChannel("DriftTest");
        EXPECT_TRUE(engine.AddInputToChannel(ch, in_fast));
        EXPECT_TRUE(engine.AddInputToChannel(ch, in_slow));

        // Pre-fill 15 ms (720 frames) so tick 0 starts at ~960 frames (20 ms target)
        std::vector<float> prime_buf(720 * 2, 0.1f);
        engine.PushSyntheticAudio(in_fast, prime_buf.data(), 720);
        engine.PushSyntheticAudio(in_slow, prime_buf.data(), 720);

        // Run 1500 ticks (7.5 seconds) with +0.3% fast clock (240.72 frames/tick) and -0.3% slow clock (239.28 frames/tick)
        double fast_acc = 0.0;
        double slow_acc = 0.0;
        std::vector<float> scratch(300 * 2, 0.1f);
        for (int t = 0; t < 1500; ++t) {
            fast_acc += 240.72;
            uint32_t f_frames = (uint32_t)fast_acc;
            fast_acc -= (double)f_frames;
            engine.PushSyntheticAudio(in_fast, scratch.data(), f_frames);

            slow_acc += 239.28;
            uint32_t s_frames = (uint32_t)slow_acc;
            slow_acc -= (double)s_frames;
            engine.PushSyntheticAudio(in_slow, scratch.data(), s_frames);

            engine.ProcessMixerTickForTest(240);
        }

        uint32_t fast_avail = engine.InputBufferAvailableFrames(in_fast);
        uint32_t slow_avail = engine.InputBufferAvailableFrames(in_slow);
        float fast_ratio = engine.InputResamplerRatio(in_fast);
        float slow_ratio = engine.InputResamplerRatio(in_slow);

        // Both buffers should remain bounded near 960 frames (20 ms), neither overflowing nor underrunning!
        EXPECT_TRUE(fast_avail > 480 && fast_avail < 1800);
        EXPECT_TRUE(slow_avail > 300 && slow_avail < 1600);
        EXPECT_TRUE(fast_ratio > 1.001f); // fast input speeds up consumption
        EXPECT_TRUE(slow_ratio < 0.999f); // slow input slows down consumption

        // Burst test: push 150 ms (7200 frames) at once; PullFrames must clamp back down near target (960)
        std::vector<float> burst(7200 * 2, 0.1f);
        engine.PushSyntheticAudio(in_fast, burst.data(), 7200);
        engine.ProcessMixerTickForTest(240);
        uint32_t after_burst = engine.InputBufferAvailableFrames(in_fast);
        EXPECT_TRUE(after_burst <= 1200);

        engine.Shutdown();
    }

    // -------------------------------------------------------------------------
    // 4. Wire Protocol, PLC Gap-Fill, and UDP Loopback Streaming
    // -------------------------------------------------------------------------
    void TestWireProtocolAndNetworkStreaming() {
        std::cout << "Running TestWireProtocolAndNetworkStreaming...\n";

        // Test S16LE & F32 round-trip
        std::vector<float> src(net::kMaxPacketFrames * 2);
        for (size_t i = 0; i < src.size(); ++i) {
            src[i] = 0.5f * (float)std::sin(0.05 * (double)i);
        }

        for (uint8_t fmt : { net::kAudioFormatS16LE, net::kAudioFormatF32 }) {
            net::AudioPacketHeader h;
            h.format = fmt;
            h.channels = 2;
            h.sample_rate = 48000;
            h.device_id = 0x12345678u;
            h.device_name = "TestSender";
            h.seq = 42;
            h.timestamp_us = 999999ULL;
            h.frame_count = net::kMaxPacketFrames;

            uint8_t wire[net::kMaxPacketBytes]{};
            size_t wire_len = 0;
            EXPECT_TRUE(net::EncodeAudioPacketInto(wire, sizeof(wire), h, src.data(), &wire_len));
            if (fmt == net::kAudioFormatS16LE) {
                EXPECT_TRUE(wire_len == 64 + net::kMaxPacketFrames * 2 * 2);
            } else {
                EXPECT_TRUE(wire_len == 64 + net::kMaxPacketFrames * 2 * 4);
            }

            net::AudioPacketHeader dec_h;
            std::vector<float> dec_samples(net::kMaxPacketFrames * 2, 0.0f);
            size_t dec_count = 0;
            EXPECT_TRUE(net::DecodeAudioPacket(wire, wire_len, &dec_h,
                dec_samples.data(), dec_samples.size(), &dec_count));
            EXPECT_TRUE(dec_h.seq == 42);
            EXPECT_TRUE(dec_h.device_name == "TestSender");
            EXPECT_TRUE(dec_count == src.size());

            float tol = (fmt == net::kAudioFormatS16LE) ? 1e-3f : 1e-6f;
            for (size_t i = 0; i < src.size(); ++i) {
                EXPECT_TRUE(std::fabs(dec_samples[i] - src[i]) < tol);
            }
        }

        // Test PLC gap-fill & late packet rejection
        audio::NetworkStreamTracker tracker;
        std::vector<float> gap;
        std::vector<float> pkt_samples(240 * 2, 0.8f);
        EXPECT_TRUE(tracker.ProcessPacket(10, pkt_samples.data(), 240, gap));
        EXPECT_TRUE(gap.empty());

        // Duplicate / late seq 10 or 9 -> rejected
        EXPECT_TRUE(!tracker.ProcessPacket(10, pkt_samples.data(), 240, gap));
        EXPECT_TRUE(!tracker.ProcessPacket(9, pkt_samples.data(), 240, gap));

        // Skip seq 11 & 12 -> seq 13 arrives: should synthesize 2 * 240 gap frames fading from 0.8 to 0
        EXPECT_TRUE(tracker.ProcessPacket(13, pkt_samples.data(), 240, gap));
        EXPECT_TRUE(gap.size() == 2 * 240 * 2);
        EXPECT_TRUE(gap[0] > 0.7f && gap[0] < 0.8f);
        EXPECT_TRUE(std::fabs(gap.back()) < 1e-6f);

        // End-to-end loopback UDP test (non-default ports to avoid colliding with running instance)
        audio::AudioEngine server;
        server.SetAutoStartMixerThread(false);
        EXPECT_TRUE(server.Init());
        constexpr uint16_t kTestAudioPort = 48991;
        constexpr uint16_t kTestDiscPort = 48990;
        EXPECT_TRUE(server.StartNetworkServer("LoopbackTest", kTestAudioPort, kTestDiscPort));

        net::NetworkSender sender;
        EXPECT_TRUE(sender.StartExternal("SenderUnit", "127.0.0.1:" + std::to_string(kTestAudioPort)));

        // Wait briefly for sender worker to enter Streaming state
        for (int i = 0; i < 50; ++i) {
            if (sender.GetStatus().state == net::NetworkSender::State::Streaming) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_TRUE(sender.GetStatus().state == net::NetworkSender::State::Streaming);

        // Push a few chunks so server discovers the sender
        std::vector<float> send_buf(240 * 2, 0.25f);
        for (int i = 0; i < 5; ++i) {
            sender.PushSamples(send_buf.data(), 240);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(30));

        auto senders = server.EnumerateNetworkSenders();
        EXPECT_TRUE(!senders.empty());
        if (!senders.empty()) {
            uint32_t net_in = server.AddNetworkInput(senders[0].device_id);
            EXPECT_TRUE(net_in != 0);
            for (int i = 0; i < 10; ++i) {
                sender.PushSamples(send_buf.data(), 240);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            EXPECT_TRUE(server.InputBufferAvailableFrames(net_in) > 0);
        }

        sender.Stop();
        server.Shutdown();
    }

    // -------------------------------------------------------------------------
    // 5. Config Store JSON Round-Trip & Resilience
    // -------------------------------------------------------------------------
    void TestConfigStore() {
        std::cout << "Running TestConfigStore...\n";
        config::AppConfig cfg;
        cfg.network_latency_ms = 45;
        cfg.view_mode = "graph";
        cfg.block_direct_audio = true;
        cfg.outputs.push_back({ "Speakers (Realtek \"HD\" Audio)", 0.85f, false });
        cfg.inputs.push_back({ "app", "firefox.exe", 0.7f, true });
        config::SavedChannel ch;
        ch.name = "Game & Chat\nLine 1";
        ch.volume = 0.9f;
        ch.muted = false;
        ch.inputs.push_back({ "physical", "Mic \\ USB", 0.65f, false });
        ch.channel_sources.push_back("Music");
        ch.outputs.push_back("Speakers (Realtek \"HD\" Audio)");
        ch.streams.push_back({ "LivingRoomPC", "192.168.1.42", 47991 });
        cfg.channels.push_back(ch);
        cfg.graph_positions["channel:Game & Chat\nLine 1"] = { 310.5f, 120.25f };

        std::filesystem::path tmp = std::filesystem::temp_directory_path() / "audio_router_test_cfg.json";
        EXPECT_TRUE(config::SaveConfigToFile(tmp.string(), cfg));

        config::AppConfig loaded;
        EXPECT_TRUE(config::LoadConfigFromFile(tmp.string(), &loaded));
        EXPECT_TRUE(loaded.network_latency_ms == 45);
        EXPECT_TRUE(loaded.view_mode == "graph");
        EXPECT_TRUE(loaded.block_direct_audio == true);
        EXPECT_TRUE(loaded.outputs.size() == 1 && loaded.outputs[0].device_name == cfg.outputs[0].device_name);
        EXPECT_TRUE(loaded.inputs.size() == 1 && loaded.inputs[0].muted == true);
        EXPECT_TRUE(loaded.channels.size() == 1 && loaded.channels[0].name == cfg.channels[0].name);
        EXPECT_TRUE(loaded.channels[0].inputs.size() == 1 && loaded.channels[0].inputs[0].name == "Mic \\ USB");
        EXPECT_TRUE(loaded.channels[0].streams.size() == 1 && loaded.channels[0].streams[0].ip == "192.168.1.42");
        EXPECT_TRUE(loaded.graph_positions.count("channel:Game & Chat\nLine 1") == 1);

        std::error_code ec;
        std::filesystem::remove(tmp, ec);

        // Malformed JSON must fail cleanly
        config::AppConfig bad;
        EXPECT_TRUE(!config::ParseConfigJson("{broken json", &bad));
        EXPECT_TRUE(!config::ParseConfigJson("[]", &bad));

        // Non-finite numbers in JSON must be rejected; out-of-range volumes clamped
        EXPECT_TRUE(!config::ParseConfigJson("{\"network_latency_ms\": 1e500}", &bad));
        config::AppConfig clamped;
        EXPECT_TRUE(config::ParseConfigJson(
            "{\"outputs\":[{\"device_name\":\"Spk\",\"volume\":2.5,\"muted\":false}],"
            "\"inputs\":[{\"kind\":\"physical\",\"name\":\"Mic\",\"volume\":-0.5,\"muted\":false}]}",
            &clamped));
        EXPECT_TRUE(clamped.outputs.size() == 1 && clamped.outputs[0].volume <= 1.0f);
        EXPECT_TRUE(clamped.inputs.size() == 1 && clamped.inputs[0].volume >= 0.0f);
        EXPECT_TRUE(clamped.block_direct_audio == false);

        // UTF-8 non-ASCII config path round-trip
        std::filesystem::path u8_tmp = std::filesystem::temp_directory_path() / L"audio_router_cfg_\u00e9\u65e5.json";
        std::u8string u8s = u8_tmp.u8string();
        std::string u8_path(u8s.begin(), u8s.end());
        EXPECT_TRUE(config::SaveConfigToFile(u8_path, cfg));
        config::AppConfig u8_loaded;
        EXPECT_TRUE(config::LoadConfigFromFile(u8_path, &u8_loaded));
        EXPECT_TRUE(u8_loaded.network_latency_ms == 45);
        std::filesystem::remove(u8_tmp, ec);
    }

    // -------------------------------------------------------------------------
    // 7. Regression Tests: NaN Sanitization & NetworkSender Restart
    // -------------------------------------------------------------------------
    void TestRegressionEdgeCases() {
        std::cout << "Running TestRegressionEdgeCases...\n";

        // NaN/Inf in S16LE encode & F32 decode must be sanitized to 0.0f
        std::vector<float> nan_samples(4 * 2, std::numeric_limits<float>::quiet_NaN());
        nan_samples[0] = std::numeric_limits<float>::infinity();
        nan_samples[1] = -std::numeric_limits<float>::infinity();
        net::AudioPacketHeader h;
        h.format = net::kAudioFormatS16LE;
        h.channels = 2;
        h.sample_rate = 48000;
        h.frame_count = 4;
        uint8_t wire[net::kMaxPacketBytes]{};
        size_t wire_len = 0;
        EXPECT_TRUE(net::EncodeAudioPacketInto(wire, sizeof(wire), h, nan_samples.data(), &wire_len));
        std::vector<float> dec(4 * 2, 1.0f);
        size_t dec_count = 0;
        EXPECT_TRUE(net::DecodeAudioPacket(wire, wire_len, &h, dec.data(), dec.size(), &dec_count));
        for (float s : dec) EXPECT_TRUE(std::isfinite(s) && std::fabs(s) < 1e-4f);

        h.format = net::kAudioFormatF32;
        EXPECT_TRUE(net::EncodeAudioPacketInto(wire, sizeof(wire), h, nan_samples.data(), &wire_len));
        EXPECT_TRUE(net::DecodeAudioPacket(wire, wire_len, &h, dec.data(), dec.size(), &dec_count));
        for (float s : dec) EXPECT_TRUE(std::isfinite(s) && s == 0.0f);

        // NetworkSender restart after early exit (port 0) must not std::terminate
        net::NetworkSender sender;
        EXPECT_TRUE(sender.StartExternal("FailPort0", "127.0.0.1:0"));
        for (int i = 0; i < 30; ++i) {
            if (!sender.IsRunning()) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_TRUE(sender.StartExternal("RestartOk", "127.0.0.1:48999"));
        sender.Stop();

        // Standalone ReceiverScanner Start/Stop
        net::ReceiverScanner scanner;
        scanner.Start(12345);
        scanner.Stop();

        // Tight-loop PushSamples contention test on NetworkSender (binary_semaphore wake)
        net::NetworkSender burst_sender;
        EXPECT_TRUE(burst_sender.StartExternal("BurstTest", "127.0.0.1:48998"));
        for (int i = 0; i < 50; ++i) {
            if (burst_sender.GetStatus().state == net::NetworkSender::State::Streaming) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        EXPECT_TRUE(burst_sender.GetStatus().state == net::NetworkSender::State::Streaming);
        std::vector<float> burst_pcm(240 * 2, 0.1f);
        for (int i = 0; i < 100; ++i) {
            burst_sender.PushSamples(burst_pcm.data(), 240);
        }
        burst_sender.Stop();
        EXPECT_TRUE(burst_sender.StartExternal("BurstRestart", "127.0.0.1:48997"));
        burst_sender.Stop();

        // Invalid port overrides must transition NetworkSender to State::Error
        for (const char* bad_target : { "127.0.0.1:99999", "127.0.0.1:abc", "127.0.0.1:" }) {
            net::NetworkSender bad_sender;
            EXPECT_TRUE(bad_sender.StartExternal("BadPort", bad_target));
            for (int i = 0; i < 50; ++i) {
                if (bad_sender.GetStatus().state == net::NetworkSender::State::Error) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            EXPECT_TRUE(bad_sender.GetStatus().state == net::NetworkSender::State::Error);
            bad_sender.Stop();
        }
    }

    // -------------------------------------------------------------------------
    // 8. Gain Ramping, Soft Limiter, and NaN Sanitization in Mixer
    // -------------------------------------------------------------------------
    void TestGainRampingSoftLimiterAndNanSanitization() {
        std::cout << "Running TestGainRampingSoftLimiterAndNanSanitization...\n";
        audio::AudioEngine engine;
        engine.SetAutoStartMixerThread(false);
        EXPECT_TRUE(engine.Init());

        uint32_t in1 = engine.AddSyntheticInput("Tone1");
        uint32_t in2 = engine.AddSyntheticInput("Tone2");
        uint32_t ch = engine.CreateChannel("LimMix");
        EXPECT_TRUE(engine.AddInputToChannel(ch, in1));
        EXPECT_TRUE(engine.AddInputToChannel(ch, in2));

        std::vector<float> tapped;
        EXPECT_TRUE(engine.SetChannelTap(ch, [&](const float* samples, uint32_t frames) {
            tapped.assign(samples, samples + (size_t)frames * 2);
        }));

        // 1. Linear 1:1 below 0.90 (0.40 + 0.40 = 0.80)
        std::vector<float> b1(240 * 2, 0.40f);
        std::vector<float> b2(240 * 2, 0.40f);
        for (int i = 0; i < 6; ++i) {
            engine.PushSyntheticAudio(in1, b1.data(), 240);
            engine.PushSyntheticAudio(in2, b2.data(), 240);
        }
        engine.ProcessMixerTickForTest(240);
        EXPECT_TRUE(tapped.size() == 240 * 2);
        EXPECT_TRUE(std::fabs(tapped.back() - 0.80f) < 0.01f);

        // 2. Soft limiter above 0.90: 0.80 + 0.80 = 1.60 -> smoothly bounded in (0.90, 1.0)
        std::fill(b1.begin(), b1.end(), 0.80f);
        std::fill(b2.begin(), b2.end(), 0.80f);
        for (int i = 0; i < 8; ++i) {
            engine.PushSyntheticAudio(in1, b1.data(), 240);
            engine.PushSyntheticAudio(in2, b2.data(), 240);
            engine.ProcessMixerTickForTest(240);
        }
        float limited = tapped.back();
        EXPECT_TRUE(limited > 0.90f && limited < 1.0f);

        // 3. Muting channel mid-stream ramps smoothly across the tick (first > last == 0)
        engine.PushSyntheticAudio(in1, b1.data(), 240);
        engine.PushSyntheticAudio(in2, b2.data(), 240);
        engine.SetChannelMuted(ch, true);
        engine.ProcessMixerTickForTest(240);
        EXPECT_TRUE(tapped.front() > 0.50f);
        EXPECT_TRUE(std::fabs(tapped.back()) < 1e-5f);

        // 4. NaN / +/-Inf sanitization in PushSyntheticAudio
        engine.SetChannelMuted(ch, false);
        std::vector<float> nan_buf(240 * 2, std::numeric_limits<float>::quiet_NaN());
        nan_buf[0] = std::numeric_limits<float>::infinity();
        nan_buf[1] = -std::numeric_limits<float>::infinity();
        for (int i = 0; i < 6; ++i) {
            engine.PushSyntheticAudio(in1, nan_buf.data(), 240);
            engine.PushSyntheticAudio(in2, nan_buf.data(), 240);
            engine.ProcessMixerTickForTest(240);
        }
        for (float s : tapped) {
            EXPECT_TRUE(std::isfinite(s) && std::fabs(s) < 1e-5f);
        }
        for (const auto& cs : engine.Channels()) {
            if (cs.id == ch) EXPECT_TRUE(std::isfinite(cs.peak_level));
        }

        engine.Shutdown();
    }

    // -------------------------------------------------------------------------
    // 9. Router-Only Mode (Direct Audio Blocker) Lifecycle
    // -------------------------------------------------------------------------
    void TestBlockDirectAudioLifecycle() {
        std::cout << "Running TestBlockDirectAudioLifecycle...\n";
        audio::AudioEngine engine;
        engine.SetAutoStartMixerThread(false);
        EXPECT_TRUE(engine.Init());
        EXPECT_TRUE(!engine.BlockDirectAudio());

#ifdef _WIN32
        EXPECT_TRUE(engine.SetBlockDirectAudio(true));
        EXPECT_TRUE(engine.BlockDirectAudio());
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        EXPECT_TRUE(engine.SetBlockDirectAudio(false));
        EXPECT_TRUE(!engine.BlockDirectAudio());
        EXPECT_TRUE(engine.BlockedSessionCount() == 0);
#endif

        engine.Shutdown();
    }

    // -------------------------------------------------------------------------
    // 6. Concurrency Stress Test
    // -------------------------------------------------------------------------
    void TestConcurrencyStress() {
        std::cout << "Running TestConcurrencyStress...\n";
        audio::AudioEngine engine;
        EXPECT_TRUE(engine.Init());

        uint32_t ins[4]{};
        for (int i = 0; i < 4; ++i) {
            ins[i] = engine.AddSyntheticInput("StressIn" + std::to_string(i));
        }
        uint32_t ch1 = engine.CreateChannel("StressCh1");
        uint32_t ch2 = engine.CreateChannel("StressCh2");
        for (int i = 0; i < 2; ++i) engine.AddInputToChannel(ch1, ins[i]);
        for (int i = 2; i < 4; ++i) engine.AddInputToChannel(ch2, ins[i]);
        engine.AddChannelToChannel(ch2, ch1);

        std::atomic<bool> stop{ false };
        std::vector<std::thread> threads;

        // 4 audio producer threads
        for (int i = 0; i < 4; ++i) {
            threads.emplace_back([&, i]() {
                std::vector<float> buf(240 * 2, 0.1f * (float)(i + 1));
                while (!stop.load(std::memory_order_relaxed)) {
                    engine.PushSyntheticAudio(ins[i], buf.data(), 240);
                    std::this_thread::sleep_for(std::chrono::milliseconds(4));
                }
            });
        }

        // Snapshot reader thread (simulating 30Hz+ UI polling)
        threads.emplace_back([&]() {
            while (!stop.load(std::memory_order_relaxed)) {
                (void)engine.Inputs();
                (void)engine.Channels();
                (void)engine.Outputs();
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        });

        // Control mutator thread
        threads.emplace_back([&]() {
            int iter = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                float v = (float)(iter % 100) / 100.0f;
                engine.SetChannelVolume(ch1, v);
                engine.SetChannelInputVolume(ch1, ins[0], v);
                engine.SetInputMuted(ins[1], (iter % 2) == 0);
                ++iter;
                std::this_thread::sleep_for(std::chrono::milliseconds(3));
            }
        });

        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        stop.store(true, std::memory_order_release);
        for (auto& t : threads) t.join();

        EXPECT_TRUE(engine.Channels().size() == 2);
        engine.Shutdown();
    }

}

int main() {
    TestInvalidDeviceIdsFailFast();
    TestMultiInputSameChannelSumming();
    TestChannelToChannelDagAndCycle();
    TestClockDriftAndBurstClamping();
    TestWireProtocolAndNetworkStreaming();
    TestConfigStore();
    TestConcurrencyStress();
    TestRegressionEdgeCases();
    TestGainRampingSoftLimiterAndNanSanitization();
    TestBlockDirectAudioLifecycle();

    if (g_failures == 0) {
        std::cout << "ALL TESTS PASSED\n";
        return 0;
    }
    std::cerr << g_failures << " TEST(S) FAILED\n";
    return 1;
}
