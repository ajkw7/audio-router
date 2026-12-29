#include "audio_engine.h"
#include "audio_internal.h"
#include "config_store.h"
#include "default_devices.h"
#include "net_protocol.h"
#include "net_sockets.h"
#include "network_sender.h"
#include "pending_routes.h"
#include "source_watcher.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef __linux__
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#endif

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
        std::memset(&invalid.id, 0xAB, sizeof(invalid.id));
        EXPECT_TRUE(engine.AddInput(invalid) == 0);
        EXPECT_TRUE(engine.CreateOutput(invalid) == 0);

        // An empty id is not a device either, except on a machine without sound: miniaudio then
        // offers null devices, and theirs is all zeros.
        std::memset(&invalid.id, 0, sizeof(invalid.id));
        auto offered = [&](const std::vector<audio::DeviceInfo>& devices) {
            return std::any_of(devices.begin(), devices.end(), [&](const audio::DeviceInfo& d) {
                return std::memcmp(&d.id, &invalid.id, sizeof(d.id)) == 0;
            });
        };
        const auto captures = engine.EnumerateCaptureDevices();
        const auto playbacks = engine.EnumeratePlaybackDevices();
        const bool null_backend = captures.size() == 1 && captures[0].name == "NULL Capture Device";
        EXPECT_TRUE(offered(captures) == null_backend && offered(playbacks) == null_backend);
        if (!null_backend) {
            EXPECT_TRUE(engine.AddInput(invalid) == 0);
            EXPECT_TRUE(engine.CreateOutput(invalid) == 0);
        }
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
        EXPECT_TRUE(server.StartNetworkServer("LoopbackTest", kTestAudioPort, kTestDiscPort, true));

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
        EXPECT_TRUE(clamped.outputs.size() == 1 && clamped.outputs[0].volume == 2.0f);
        EXPECT_TRUE(clamped.inputs.size() == 1 && clamped.inputs[0].volume >= 0.0f);
        EXPECT_TRUE(clamped.block_direct_audio == false);

        // Boosted volumes survive a round trip
        config::AppConfig boosted;
        boosted.outputs = { { "Spk", 1.35f, false } };
        config::AppConfig reloaded;
        EXPECT_TRUE(config::ParseConfigJson(config::SerializeConfigJson(boosted), &reloaded));
        EXPECT_TRUE(reloaded.outputs.size() == 1 && std::fabs(reloaded.outputs[0].volume - 1.35f) < 1e-5f);

        // Characters above U+FFFF are written as two halves; a half on its own is no character
        auto name_from = [](const std::string& escaped) {
            config::AppConfig c;
            const bool ok = config::ParseConfigJson("{\"channels\":[{\"name\":\"" + escaped + "\"}]}", &c);
            return ok && c.channels.size() == 1 ? c.channels[0].name : std::string("(failed)");
        };
        const std::string unknown = "\xEF\xBF\xBD";
        EXPECT_TRUE(name_from("a\\ud83d\\uDE00b") == "a\xF0\x9F\x98\x80" "b");
        EXPECT_TRUE(name_from("\\udbff\\udfff") == "\xF4\x8F\xBF\xBF");
        EXPECT_TRUE(name_from("\\ud83d") == unknown);
        EXPECT_TRUE(name_from("\\ud83d\\n") == unknown + "\n");
        EXPECT_TRUE(name_from("\\ude00\\ud83d") == unknown + unknown);
        EXPECT_TRUE(name_from("\\ud83d\\u00e9") == unknown + "\xC3\xA9");
        EXPECT_TRUE(name_from("\\ud83d\\ud83d\\ude00") == unknown + "\xF0\x9F\x98\x80");
        EXPECT_TRUE(name_from("\\ud83d\\uzzzz") == "(failed)" && name_from("\\ud83d\\u00") == "(failed)");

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
    void TestRegressionEdgeCases(bool allow_system_changes) {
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
        if (allow_system_changes) { // listens on every interface
            net::ReceiverScanner scanner;
            scanner.Start(12345);
            scanner.Stop();
        }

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
    // 8b. Gain above 100%: bounded, free of clicks, and nothing changes at or below 100%
    // -------------------------------------------------------------------------
    void TestGainAboveUnity() {
        std::cout << "Running TestGainAboveUnity...\n";
        constexpr uint32_t kFrames = 240;
        size_t position = 0;
        auto sine = [&](float amplitude) {
            std::vector<float> block(kFrames * 2);
            for (uint32_t f = 0; f < kFrames; ++f, ++position) {
                block[f * 2] = amplitude * (float)std::sin(2.0 * kPi * 440.0 * (double)position / 48000.0);
                block[f * 2 + 1] = 0.5f * block[f * 2];
            }
            return block;
        };
        auto peak_of = [](const std::vector<float>& block) {
            float peak = 0.0f;
            for (float x : block) peak = std::max(peak, std::fabs(x));
            return peak;
        };

        // The output stage does exactly the old arithmetic while every gain is at most 100%
        audio::PeakLimiter limiter;
        float gain = 1.0f;
        for (float target : { 1.0f, 1.0f, 0.3f, 0.0f, 0.7f, 1.0f, 1.0f }) {
            std::vector<float> block = sine(1.0f);
            std::vector<float> expected = block;
            float g = gain;
            const float step = (target - g) / (float)kFrames;
            for (uint32_t f = 0; f < kFrames; ++f) {
                g += step;
                expected[f * 2] *= g;
                expected[f * 2 + 1] *= g;
            }
            audio::ApplyOutputGain(block.data(), kFrames, 2, gain, target, limiter);
            EXPECT_TRUE(std::memcmp(block.data(), expected.data(), block.size() * sizeof(float)) == 0);
            EXPECT_TRUE(!limiter.Active() && gain == target);
        }

        // A boost that stays below full scale is a plain gain
        gain = 2.0f;
        std::vector<float> quiet = sine(0.4f);
        std::vector<float> doubled = quiet;
        for (float& x : doubled) x *= 2.0f;
        EXPECT_TRUE(audio::ApplyOutputGain(quiet.data(), kFrames, 2, gain, 2.0f, limiter) < 0.81f);
        EXPECT_TRUE(quiet == doubled && !limiter.Active());

        // Loud audio is turned down, not clipped, and every step of the volume stays smooth
        gain = 1.0f;
        std::vector<float> all;
        float target = 1.0f;
        for (int block_index = 0; block_index < 1200; ++block_index) {
            if (block_index == 10) target = 2.0f;
            if (block_index == 200) target = 1.2f;
            if (block_index == 250) target = 2.0f;
            if (block_index == 400) target = 1.0f;
            std::vector<float> block = sine(0.95f);
            const float peak = audio::ApplyOutputGain(block.data(), kFrames, 2, gain, target, limiter);
            EXPECT_TRUE(peak <= 1.0f && peak == peak_of(block));
            if (block_index == 199) {
                EXPECT_TRUE(limiter.Active() && peak > 0.95f);
                EXPECT_TRUE(std::count_if(block.begin(), block.end(),
                    [](float x) { return std::fabs(x) == 1.0f; }) < 3);
                // Both sides are turned down alike
                EXPECT_TRUE(std::fabs(block[61] / block[60] - 0.5f) < 0.02f);
            }
            for (uint32_t f = 0; f < kFrames; ++f) all.push_back(block[f * 2]);
        }
        EXPECT_TRUE(!limiter.Active()); // back at 100% it lets go completely
        float largest_step = 0.0f;
        for (size_t i = 1; i < all.size(); ++i) largest_step = std::max(largest_step, std::fabs(all[i] - all[i - 1]));
        EXPECT_TRUE(largest_step < 0.12f); // the tone itself at 200% has steps of 0.11

        // An impulse and broken samples cannot get past full scale
        gain = 2.0f;
        std::vector<float> spike(kFrames * 2, 0.0f);
        spike[100] = 1.0f;
        spike[201] = -1.0f;
        EXPECT_TRUE(audio::ApplyOutputGain(spike.data(), kFrames, 2, gain, 2.0f, limiter) <= 1.0f);

        // Through the engine: three volumes at 200% reach the stream bounded, and 100% restores it
        audio::AudioEngine engine;
        engine.SetAutoStartMixerThread(false);
        EXPECT_TRUE(engine.Init());
        const uint32_t in = engine.AddSyntheticInput("Tone");
        const uint32_t ch = engine.CreateChannel("Boost");
        EXPECT_TRUE(engine.AddInputToChannel(ch, in));
        std::vector<float> tapped;
        EXPECT_TRUE(engine.SetChannelTap(ch, [&](const float* samples, uint32_t frames) {
            tapped.assign(samples, samples + (size_t)frames * 2);
        }));
        auto run = [&](int ticks, float amplitude) {
            float peak = 0.0f;
            for (int i = 0; i < ticks; ++i) {
                engine.PushSyntheticAudio(in, sine(amplitude).data(), kFrames);
                engine.ProcessMixerTickForTest(kFrames);
                peak = std::max(peak, peak_of(tapped));
            }
            return peak;
        };
        EXPECT_TRUE(std::fabs(run(40, 0.2f) - 0.2f) < 0.01f);
        engine.SetInputVolume(in, 2.0f);
        run(5, 0.2f);
        EXPECT_TRUE(std::fabs(run(20, 0.2f) - 0.4f) < 0.01f);
        engine.SetChannelInputVolume(ch, in, 2.0f);
        engine.SetChannelVolume(ch, 50.0f); // held at 200%
        EXPECT_TRUE(engine.Channels()[0].volume == audio::kMaxGain);
        engine.SetChannelVolume(ch, std::numeric_limits<float>::quiet_NaN());
        EXPECT_TRUE(engine.Channels()[0].volume == 1.0f);
        engine.SetChannelVolume(ch, 2.0f);
        const float loud = run(200, 0.9f);
        EXPECT_TRUE(loud > 0.95f && loud <= 1.0f);
        engine.SetInputVolume(in, 1.0f);
        engine.SetChannelInputVolume(ch, in, 1.0f);
        engine.SetChannelVolume(ch, 1.0f);
        run(600, 0.2f);
        EXPECT_TRUE(std::fabs(run(20, 0.2f) - 0.2f) < 0.005f);
        engine.Shutdown();
    }

    // -------------------------------------------------------------------------
    // 8c. Solo
    // -------------------------------------------------------------------------
    void TestSolo() {
        std::cout << "Running TestSolo...\n";
        audio::AudioEngine engine;
        engine.SetAutoStartMixerThread(false);
        EXPECT_TRUE(engine.Init());
        // source -> bus -> master, and a separate channel. Each has its own input level.
        const std::vector<float> levels{ 0.01f, 0.02f, 0.04f, 0.08f };
        std::vector<uint32_t> in, ch;
        std::vector<std::vector<float>> heard(4);
        for (size_t i = 0; i < 4; ++i) {
            in.push_back(engine.AddSyntheticInput("in" + std::to_string(i)));
            ch.push_back(engine.CreateChannel("ch" + std::to_string(i)));
            EXPECT_TRUE(engine.AddInputToChannel(ch[i], in[i]));
            EXPECT_TRUE(engine.SetChannelTap(ch[i], [&heard, i](const float* samples, uint32_t frames) {
                heard[i].assign(samples, samples + (size_t)frames * 2);
            }));
        }
        const uint32_t source = ch[0], bus = ch[1], master = ch[2], separate = ch[3];
        EXPECT_TRUE(engine.AddChannelToChannel(bus, source));
        EXPECT_TRUE(engine.AddChannelToChannel(master, bus));
        auto tick = [&](int count) {
            for (int t = 0; t < count; ++t) {
                for (size_t i = 0; i < 4; ++i) {
                    engine.PushSyntheticAudio(in[i], std::vector<float>(480, levels[i]).data(), 240);
                }
                engine.ProcessMixerTickForTest(240);
            }
        };
        auto sent = [&](float a, float b, float c, float d) {
            tick(3);
            const float want[] = { a, b, c, d };
            bool ok = true;
            for (size_t i = 0; i < 4; ++i) ok = ok && std::fabs(heard[i].back() - want[i]) < 1e-4f;
            return ok;
        };
        tick(20);
        EXPECT_TRUE(sent(0.01f, 0.03f, 0.07f, 0.08f));

        engine.SetChannelSolo(bus, true);
        tick(1);
        EXPECT_TRUE(heard[3].front() > 0.07f && heard[3].back() == 0.0f); // fades out within the tick
        // Its source is still heard through it, and the master passes it on without its own input
        EXPECT_TRUE(sent(0.0f, 0.03f, 0.03f, 0.0f));
        EXPECT_TRUE(engine.Channels()[1].solo && !engine.Channels()[3].solo);

        engine.SetChannelSolo(separate, true);
        EXPECT_TRUE(sent(0.0f, 0.03f, 0.03f, 0.08f));
        engine.SetChannelSolo(bus, false);
        EXPECT_TRUE(sent(0.0f, 0.0f, 0.0f, 0.08f));
        // Mute wins, and a muted solo still silences the others
        engine.SetChannelMuted(separate, true);
        EXPECT_TRUE(sent(0.0f, 0.0f, 0.0f, 0.0f));
        engine.SetChannelMuted(separate, false);
        engine.SetChannelSolo(source, true);
        EXPECT_TRUE(sent(0.01f, 0.01f, 0.01f, 0.08f));

        // Solo ends with its last channel
        engine.SetChannelSolo(source, false);
        EXPECT_TRUE(engine.RemoveChannel(separate));
        tick(3);
        EXPECT_TRUE(std::fabs(heard[2].back() - 0.07f) < 1e-4f);
        engine.Shutdown();
    }

    // -------------------------------------------------------------------------
    // 8d. Packet loss and receive buffer of a stream
    // -------------------------------------------------------------------------
    void TestStreamStatistics() {
        std::cout << "Running TestStreamStatistics...\n";
        using std::chrono::seconds;
        const std::chrono::steady_clock::time_point t0{ std::chrono::hours(1) };
        const std::vector<float> samples(240 * 2, 0.5f);
        std::vector<float> gap;
        audio::NetworkStreamTracker tracker;
        audio::LossWindow loss;
        auto packet = [&](uint32_t seq, std::chrono::steady_clock::time_point now) {
            EXPECT_TRUE(tracker.AcceptSource(1, now));
            if (!tracker.ProcessPacket(seq, samples.data(), 240, gap)) return false;
            loss.AddReceived(now, tracker.lost_before);
            return true;
        };
        EXPECT_TRUE(loss.Percent(t0) == 0.0f);
        EXPECT_TRUE(packet(4294967294u, t0) && packet(4294967295u, t0));
        EXPECT_TRUE(packet(0, t0) && loss.Percent(t0) == 0.0f); // the sequence wraps
        EXPECT_TRUE(packet(6, t0)); // 5 lost, 4 received
        EXPECT_TRUE(!packet(6, t0) && !packet(3, t0)); // a duplicate, and one that is too late to play
        EXPECT_TRUE(std::fabs(loss.Percent(t0) - 100.0f * 5.0f / 9.0f) < 0.01f);
        EXPECT_TRUE(packet(107, t0 + seconds(2)) && gap.empty()); // too long to fill, but still lost
        EXPECT_TRUE(std::fabs(loss.Percent(t0 + seconds(2)) - 100.0f * 105.0f / 110.0f) < 0.01f);
        // A restarted sender is not loss, and old seconds drop out
        EXPECT_TRUE(packet(5000, t0 + seconds(4)) && tracker.lost_before == 0);
        EXPECT_TRUE(packet(0, t0 + seconds(5)) && tracker.lost_before == 0);
        EXPECT_TRUE(loss.Percent(t0 + seconds(11)) > 90.0f && loss.Percent(t0 + seconds(12)) == 0.0f);

        // The whole way through the engine, over loopback
        constexpr uint16_t kPort = 48993;
        audio::AudioEngine engine;
        engine.SetAutoStartMixerThread(false);
        EXPECT_TRUE(engine.Init());
        EXPECT_TRUE(engine.NetworkStreamStats().empty());
        EXPECT_TRUE(engine.StartNetworkServer("StatsTest", kPort, 48992, true));
        net::SocketHandle sock = net::CreateUdpSocket();
        const sockaddr_in to = net::LoopbackAddress(kPort);
        auto send = [&](uint32_t seq) {
            net::AudioPacketHeader h;
            h.format = net::kAudioFormatS16LE;
            h.channels = 2;
            h.sample_rate = 48000;
            h.device_id = 77;
            h.device_name = "Stats";
            h.seq = seq;
            h.frame_count = 240;
            std::array<uint8_t, net::kMaxPacketBytes> bytes{};
            size_t size = 0;
            EXPECT_TRUE(net::EncodeAudioPacketInto(bytes.data(), bytes.size(), h, samples.data(), &size));
            (void)sendto(sock, reinterpret_cast<const char*>(bytes.data()), (int)size, 0,
                reinterpret_cast<const sockaddr*>(&to), sizeof(to));
        };
        auto wait_for = [&](auto done) {
            for (int i = 0; i < 200 && !done(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return done();
        };
        send(1);
        EXPECT_TRUE(wait_for([&] { return engine.EnumerateNetworkSenders().size() == 1; }));
        const uint32_t input = engine.AddNetworkInput(77);
        EXPECT_TRUE(input != 0);
        for (uint32_t seq : { 2u, 3u, 5u, 6u, 7u, 8u, 9u, 10u }) send(seq);
        EXPECT_TRUE(wait_for([&] { return engine.InputBufferAvailableFrames(input) == 9 * 240; }));
        engine.ProcessMixerTickForTest(240);
        const auto stats = engine.NetworkStreamStats();
        EXPECT_TRUE(stats.size() == 1 && stats[0].input_id == input && stats[0].receiving);
        EXPECT_TRUE(!stats.empty() && std::fabs(stats[0].loss_percent - 10.0f) < 0.01f); // 1 of 10
        EXPECT_TRUE(!stats.empty() && stats[0].buffer_ms > 25.0f && stats[0].buffer_ms < 50.0f);
        for (int i = 0; i < 20; ++i) engine.ProcessMixerTickForTest(240);
        EXPECT_TRUE(engine.NetworkStreamStats()[0].buffer_ms == 0.0f); // all played
        net::CloseSocket(sock);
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

    struct TempDir {
        std::filesystem::path path;
        explicit TempDir(const std::string& name)
            : path(std::filesystem::temp_directory_path() / ("audio_router_test_" + name)) {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
            std::filesystem::create_directories(path);
        }
        ~TempDir() {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
        std::string File(const char* name) const { return (path / name).string(); }
    };

    void WriteText(const std::string& path, const std::string& text) {
        std::ofstream(path, std::ios::binary) << text;
    }

    std::string ReadText(const std::string& path) {
        std::ifstream f(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }

    // -------------------------------------------------------------------------
    // 10. Device names on the wire are always valid UTF-8
    // -------------------------------------------------------------------------
    void TestDeviceNameUtf8() {
        std::cout << "Running TestDeviceNameUtf8...\n";
        const std::string bad = "\xEF\xBF\xBD";

        std::vector<uint8_t> packet = net::EncodeAnnounce({ "x", 1, 48000, 2, 7 });
        uint8_t* name = &packet[net::announce_offsets::kName];
        auto decode = [&](const std::string& raw) {
            std::memset(name, 0, net::kDeviceNameMaxLen);
            std::memcpy(name, raw.data(), raw.size());
            net::AnnouncePacket out;
            EXPECT_TRUE(net::DecodeAnnounce(packet.data(), packet.size(), &out));
            return out.receiver_name;
        };
        EXPECT_TRUE(decode("Caf\xC3\xA9") == "Caf\xC3\xA9");
        EXPECT_TRUE(decode("\xF0\x9F\x8E\xA7") == "\xF0\x9F\x8E\xA7");
        EXPECT_TRUE(decode("A\xFF" "B") == "A" + bad + "B");
        EXPECT_TRUE(decode("Caf\xE9") == "Caf" + bad);                // Latin-1
        EXPECT_TRUE(decode("A\xE6\x97") == "A" + bad + bad);          // cut mid-character
        EXPECT_TRUE(decode("\xC0\xAF") == bad + bad);                // overlong
        EXPECT_TRUE(decode("\xED\xA0\x80") == bad + bad + bad);      // surrogate
        EXPECT_TRUE(decode("\xF4\x90\x80\x80") == bad + bad + bad + bad);

        // 11 three-byte characters are 33 bytes; only 10 whole ones fit into 31.
        std::string wide_name, expected;
        for (int i = 0; i < 11; ++i) wide_name += "\xE6\x97\xA5";
        for (int i = 0; i < 10; ++i) expected += "\xE6\x97\xA5";
        packet = net::EncodeAnnounce({ wide_name, 1, 48000, 2, 7 });
        net::AnnouncePacket out;
        EXPECT_TRUE(net::DecodeAnnounce(packet.data(), packet.size(), &out));
        EXPECT_TRUE(out.receiver_name == expected);

        const std::string local = net::LocalDeviceName("fallback");
        EXPECT_TRUE(!local.empty() && net::detail::SanitizeUtf8(local) == local);
    }

    // -------------------------------------------------------------------------
    // 11. Config version, backup of damaged files, and atomic save
    // -------------------------------------------------------------------------
    void TestConfigVersionAndBackup() {
        std::cout << "Running TestConfigVersionAndBackup...\n";
        TempDir dir("config");
        const std::string path = dir.File("config.json");
        config::AppConfig cfg;

        auto r = config::LoadConfigWithBackup(path, &cfg);
        EXPECT_TRUE(r.status == config::LoadStatus::Missing && r.safe_to_save);

        // A file written before versions existed
        WriteText(path, "{\"network_latency_ms\": 40, \"channels\": [{\"name\": \"Mix\", "
            "\"streams\": [{\"target_name\": \"PC\", \"ip\": \"10.0.0.2\", \"port\": 47991}]}]}");
        r = config::LoadConfigWithBackup(path, &cfg);
        EXPECT_TRUE(r.status == config::LoadStatus::Loaded && r.backup_path.empty());
        EXPECT_TRUE(cfg.network_latency_ms == 40 && cfg.channels.size() == 1);
        EXPECT_TRUE(cfg.channels[0].streams.size() == 1 && cfg.channels[0].sender_id == 0);

        cfg.channels[0].sender_id = 0xFFFFFFFEu;
        cfg.inputs.push_back({ "network", "Phone", 0.5f, true, 4000000000u });
        cfg.channels[0].inputs.push_back({ "network", "Phone", 0.25f, false, 4000000000u });
        EXPECT_TRUE(config::SaveConfigToFile(path, cfg));
        EXPECT_TRUE(ReadText(path).find("\"version\": 1") != std::string::npos);
        EXPECT_TRUE(!std::filesystem::exists(path + ".tmp"));
        config::AppConfig again;
        r = config::LoadConfigWithBackup(path, &again);
        EXPECT_TRUE(r.status == config::LoadStatus::Loaded);
        EXPECT_TRUE(again.channels[0].sender_id == 0xFFFFFFFEu);
        EXPECT_TRUE(again.inputs.size() == 1 && again.inputs[0].network_id == 4000000000u);
        EXPECT_TRUE(again.channels[0].inputs.size() == 1 &&
            again.channels[0].inputs[0].network_id == 4000000000u);

        // Damaged files are kept, and an earlier backup is not replaced
        WriteText(path, "{\"channels\": [{\"na");
        r = config::LoadConfigWithBackup(path, &again);
        EXPECT_TRUE(r.status == config::LoadStatus::Corrupt && r.safe_to_save);
        EXPECT_TRUE(r.backup_path == path + ".bak");
        EXPECT_TRUE(!std::filesystem::exists(path));
        EXPECT_TRUE(ReadText(path + ".bak") == "{\"channels\": [{\"na");
        WriteText(path, "");
        r = config::LoadConfigWithBackup(path, &again);
        EXPECT_TRUE(r.status == config::LoadStatus::Corrupt && r.backup_path == path + ".bak1");
        EXPECT_TRUE(ReadText(path + ".bak") == "{\"channels\": [{\"na");

        // A newer file is loaded as far as it is understood, and kept
        const std::string newer = "{\"version\": 2, \"network_latency_ms\": 55, \"future\": 1}";
        WriteText(path, newer);
        r = config::LoadConfigWithBackup(path, &again);
        EXPECT_TRUE(r.status == config::LoadStatus::NewerVersion && again.network_latency_ms == 55);
        EXPECT_TRUE(!r.backup_path.empty() && ReadText(r.backup_path) == newer);

        // A failed save leaves the old file alone
#ifdef _WIN32
        {
            HANDLE h = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            EXPECT_TRUE(h != INVALID_HANDLE_VALUE);
            EXPECT_TRUE(!config::SaveConfigToFile(path, cfg));
            CloseHandle(h);
            EXPECT_TRUE(ReadText(path) == newer);
            EXPECT_TRUE(!std::filesystem::exists(path + ".tmp"));

            // A file that cannot be read is not treated as damaged
            h = CreateFileA(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            r = config::LoadConfigWithBackup(path, &again);
            EXPECT_TRUE(r.status == config::LoadStatus::Unreadable && !r.safe_to_save);
            CloseHandle(h);
        }
#endif
    }

    void TestChannelLinksWithSameNames() {
        std::cout << "Running TestChannelLinksWithSameNames...\n";
        using Links = std::vector<std::vector<size_t>>;
        config::AppConfig cfg;
        cfg.channels.resize(4);
        cfg.channels[0].name = "Mix";
        cfg.channels[1].name = "Mix";
        cfg.channels[2].name = "Out";
        cfg.channels[3].name = "Mix";
        cfg.channels[2].channel_sources = { "Mix", "Mix" };
        cfg.channels[2].channel_source_indexes = { 0, 1 };
        cfg.channels[3].channel_sources = { "Out", "Mix" };
        cfg.channels[3].channel_source_indexes = { 2, 0 };
        const std::string json = config::SerializeConfigJson(cfg);
        config::AppConfig loaded;
        EXPECT_TRUE(config::ParseConfigJson(json, &loaded));
        EXPECT_TRUE(config::ResolveChannelSources(loaded.channels) == (Links{ {}, {}, { 0, 1 }, { 2, 0 } }));
        // Older versions read the names
        EXPECT_TRUE(json.find("\"channel_sources\": [\"Mix\", \"Mix\"]") != std::string::npos);

        // Files from older versions have names only
        const std::string old = "{\"channels\":[{\"name\":\"Music\"},{\"name\":\"Out\",\"channel_sources\":[\"Music\",\"Gone\"]}]}";
        EXPECT_TRUE(config::ParseConfigJson(old, &loaded));
        EXPECT_TRUE(config::ResolveChannelSources(loaded.channels) == (Links{ {}, { 0 } }));

        // Indexes that do not fit after an edit by hand
        for (const char* indexes : { "[1]", "[99]", "[-1]", "[\"0\"]", "[0, 0]", "[]", "7" }) {
            const std::string edited = std::string("{\"channels\":[{\"name\":\"Music\"},{\"name\":\"Out\","
                "\"channel_sources\":[\"Music\"],\"channel_source_indexes\":") + indexes + "}]}";
            EXPECT_TRUE(config::ParseConfigJson(edited, &loaded));
            EXPECT_TRUE(config::ResolveChannelSources(loaded.channels) == (Links{ {}, { 0 } }));
        }
    }

    void TestRenameChannelRejectsDuplicateName() {
        std::cout << "Running TestRenameChannelRejectsDuplicateName...\n";
        audio::AudioEngine engine;
        const uint32_t ch1 = engine.CreateChannel("Music");
        const uint32_t ch2 = engine.CreateChannel("Voice");
        EXPECT_TRUE(ch1 != 0 && ch2 != 0);
        // Renaming to another channel's name must be rejected
        EXPECT_TRUE(!engine.RenameChannel(ch2, "Music"));
        // Renaming to its own current name is a no-op and succeeds
        EXPECT_TRUE(engine.RenameChannel(ch2, "Voice"));
        // Renaming to a unique name succeeds
        EXPECT_TRUE(engine.RenameChannel(ch2, "Chat"));
        const auto channels = engine.Channels();
        auto find_name = [&](uint32_t id) {
            for (const auto& c : channels) {
                if (c.id == id) return c.name;
            }
            return std::string();
        };
        EXPECT_TRUE(find_name(ch1) == "Music");
        EXPECT_TRUE(find_name(ch2) == "Chat");
        // Unknown channel id fails
        EXPECT_TRUE(!engine.RenameChannel(99999, "Other"));
    }

#ifndef _WIN32
    void TestConfigFileIsPrivate() {
        std::cout << "Running TestConfigFileIsPrivate...\n";
        namespace fs = std::filesystem;
        TempDir dir("private");
        const std::string path = dir.File("config.json");
        auto mode = [](const std::string& p) { return fs::status(p).permissions() & fs::perms::all; };
        const fs::perms owner_only = fs::perms::owner_read | fs::perms::owner_write;
        const fs::perms wide = owner_only | fs::perms::group_read | fs::perms::others_read;
        config::AppConfig cfg;
        cfg.lan_key = "secret key";

        EXPECT_TRUE(config::SaveConfigToFile(path, cfg) && mode(path) == owner_only);

        // From an older version: the file itself, and a temporary file left by a crash
        fs::permissions(path, wide);
        WriteText(path + ".tmp", "old");
        fs::permissions(path + ".tmp", wide);
        {
            std::ifstream reader(path + ".tmp"); // someone who has the old one open sees nothing new
            EXPECT_TRUE(config::SaveConfigToFile(path, cfg) && mode(path) == owner_only);
            std::string seen;
            std::getline(reader, seen);
            EXPECT_TRUE(seen == "old");
        }

        // Closed when it is loaded, and so are the backups made from it
        fs::permissions(path, wide);
        config::AppConfig loaded;
        EXPECT_TRUE(config::LoadConfigWithBackup(path, &loaded).status == config::LoadStatus::Loaded);
        EXPECT_TRUE(loaded.lan_key == cfg.lan_key && mode(path) == owner_only);
        for (const char* text : { "{\"version\": 2, \"lan_key\": \"secret key\"}", "{\"lan_key\": \"secret key\"" }) {
            WriteText(path, text);
            fs::permissions(path, wide);
            const auto r = config::LoadConfigWithBackup(path, &loaded);
            EXPECT_TRUE(!r.backup_path.empty() && mode(r.backup_path) == owner_only);
        }
    }
#endif

    // -------------------------------------------------------------------------
    // 12. Router-Only Mode state survives a crash (file and matching logic only)
    // -------------------------------------------------------------------------
    void TestRouterStateJournal() {
        std::cout << "Running TestRouterStateJournal...\n";
        TempDir dir("router");
        const std::string path = dir.File("router_state.json");
        const config::MutedSession game{ "ep1", "game|pid1", "game" };
        const config::MutedSession chat{ "ep1", "chat|pid2", "chat" };

        {
            config::RouterStateJournal journal;
            journal.Open(path);
            journal.SetOwnerPid(1234);
            EXPECT_TRUE(!std::filesystem::exists(path));
            EXPECT_TRUE(journal.Update([](config::RouterState& s) { s.previous_default_device = "{dev}\\1"; }));
            EXPECT_TRUE(journal.Update([&](config::RouterState& s) { s.muted_sessions = { game, chat }; }));
            // Destroyed without cleaning up, as in a crash
        }

        config::RouterStateJournal next;
        next.Open(path);
        config::RouterState left = next.Get();
        EXPECT_TRUE(left.owner_pid == 1234 && left.previous_default_device == "{dev}\\1");
        EXPECT_TRUE(left.muted_sessions.size() == 2 && left.muted_sessions[0].instance == "game|pid1");

        // The game restarted with a new instance, the chat app is not running
        const std::vector<config::MutedSession> live{
            { "ep1", "music|pid3", "music" }, { "ep2", "game|pid4", "game" }, { "ep1", "game|pid5", "game" } };
        auto saved = left.muted_sessions;
        EXPECT_TRUE(config::TakeSessionsToUnmute(saved, live) == std::vector<size_t>{ 2 });
        EXPECT_TRUE(saved.size() == 1 && saved[0].session == "chat");

        // While the muted instance is there, another one of the same app is left alone
        saved = { game };
        EXPECT_TRUE(config::TakeSessionsToUnmute(saved,
            { { "ep1", "game|pid9", "game" }, game }) == std::vector<size_t>{ 1 });
        EXPECT_TRUE(saved.empty());

        // Nothing left to undo: the file goes away
        EXPECT_TRUE(next.Update([](config::RouterState& s) { s = {}; }));
        EXPECT_TRUE(!std::filesystem::exists(path));

        // If the state cannot be written the change must be refused
        WriteText(dir.File("blocker"), "");
        config::RouterStateJournal unwritable;
        unwritable.Open(dir.File("blocker") + "/router_state.json");
        EXPECT_TRUE(!unwritable.Update([&](config::RouterState& s) { s.muted_sessions = { game }; }));
        EXPECT_TRUE(unwritable.Get().muted_sessions.empty());
        next.SetReadOnly();
        EXPECT_TRUE(!next.Update([&](config::RouterState& s) { s.muted_sessions = { game }; }));

        // Damaged state is set aside
        WriteText(path, "{oops");
        config::RouterStateJournal damaged;
        damaged.Open(path);
        EXPECT_TRUE(damaged.Get().Empty() && !damaged.ReadOnly());
        EXPECT_TRUE(std::filesystem::exists(path + ".bak"));
    }

    // -------------------------------------------------------------------------
    // 13. Saved routes for absent devices, apps and senders
    // -------------------------------------------------------------------------
    void TestPendingRoutes() {
        std::cout << "Running TestPendingRoutes...\n";
        config::PendingRoutes pending;
        pending.outputs = { { "Speakers", 0.8f, false }, { "Headset", 0.4f, true } };
        pending.inputs = { { "physical", "USB Mic", 0.5f, true }, { "app", "game.exe", 0.6f, false },
            { "network", "Phone", 0.7f, false, 77 } };
        pending.channels[1] = { { { "physical", "USB Mic", 0.3f, false }, { "network", "Phone", 0.2f, true, 77 } },
            { "Speakers", "Headset" } };
        pending.channels[2] = { { { "app", "game.exe", 0.9f, false } }, { "Headset" } };

        std::vector<std::string> present{ "Speakers" };
        std::vector<std::string> log;
        int opens = 0;
        auto index = [&](const std::string& key) -> uint32_t {
            auto it = std::find(present.begin(), present.end(), key);
            return it == present.end() ? 0 : (uint32_t)(it - present.begin()) + 1;
        };
        config::PendingRoutes::Host host;
        host.find_output = index;
        host.apply_output = [&](uint32_t, const config::SavedOutput& o) { log.push_back("out " + o.device_name); };
        host.connect_output = [&](uint32_t cid, uint32_t oid) {
            log.push_back("ch" + std::to_string(cid) + ">" + present[oid - 1]);
            return true;
        };
        host.find_or_open_input = [&](const std::string& kind, const std::string& name, uint32_t id) {
            ++opens;
            return index(kind == "network" ? "net" + std::to_string(id) : name);
        };
        host.apply_input = [&](uint32_t, const config::SavedInput& in) { log.push_back("in " + in.name); };
        host.connect_input = [&](uint32_t cid, uint32_t, const config::SavedChannelInput& in) {
            log.push_back(in.name + ">ch" + std::to_string(cid));
            return true;
        };

        EXPECT_TRUE(pending.Attach(host));
        EXPECT_TRUE((log == std::vector<std::string>{ "out Speakers", "ch1>Speakers" }));
        EXPECT_TRUE(opens == 3); // each absent input is tried once per pass

        // An autosave now must not lose anything
        config::AppConfig cfg;
        cfg.outputs = { { "Speakers", 1.0f, false } };
        cfg.channels.resize(2);
        cfg.channels[0].outputs = { "Speakers" };
        pending.MergeInto(&cfg, { 1, 2 });
        EXPECT_TRUE(cfg.outputs.size() == 2 && cfg.outputs[0].volume == 1.0f && cfg.outputs[1].muted);
        EXPECT_TRUE(cfg.inputs.size() == 3);
        EXPECT_TRUE(cfg.channels[0].inputs.size() == 2 && cfg.channels[0].outputs.size() == 2);
        EXPECT_TRUE(cfg.channels[1].inputs.size() == 1 && cfg.channels[1].outputs.size() == 1);

        // The phone comes back under its id
        log.clear();
        present.push_back("net77");
        EXPECT_TRUE(pending.Attach(host));
        EXPECT_TRUE((log == std::vector<std::string>{ "in Phone", "Phone>ch1" }));
        EXPECT_TRUE(!pending.Attach(host));

        // Single routes can be removed. The input stays known while another channel uses it.
        config::PendingRoutes some = pending;
        some.channels[2].inputs.push_back({ "physical", "USB Mic", 0.1f, false });
        EXPECT_TRUE(some.RemoveInputRoute(1, some.channels[1].inputs[0]));
        EXPECT_TRUE(some.channels[1].inputs.empty() && some.inputs.size() == 2);
        EXPECT_TRUE(!some.RemoveInputRoute(1, { "physical", "USB Mic" }));
        EXPECT_TRUE(some.RemoveInputRoute(2, { "physical", "USB Mic" }));
        EXPECT_TRUE(some.inputs.size() == 1 && some.inputs[0].name == "game.exe");
        EXPECT_TRUE(some.RemoveOutputRoute(1, some.channels[1].outputs[0]));
        EXPECT_TRUE(!some.RemoveOutputRoute(1, "Headset") && !some.RemoveOutputRoute(9, "Headset"));
        config::AppConfig after_removal;
        after_removal.channels.resize(2);
        some.MergeInto(&after_removal, { 1, 2 });
        EXPECT_TRUE(after_removal.channels[0].inputs.empty() && after_removal.channels[0].outputs.empty());
        EXPECT_TRUE(after_removal.channels[1].outputs.size() == 1);

        // A deleted channel takes its own absent inputs with it
        pending.RemoveChannel(2);
        EXPECT_TRUE(pending.inputs.size() == 1 && pending.inputs[0].name == "USB Mic");
        present.push_back("USB Mic");
        present.push_back("Headset");
        EXPECT_TRUE(pending.Attach(host));
        EXPECT_TRUE(pending.Empty());
    }

    // -------------------------------------------------------------------------
    // 14. A stream belongs to its source address
    // -------------------------------------------------------------------------
    void TestStreamSourceBinding() {
        std::cout << "Running TestStreamSourceBinding...\n";
        using std::chrono::milliseconds;
        const std::chrono::steady_clock::time_point t0{ std::chrono::hours(1) };
        std::vector<float> samples(240 * 2, 0.5f);
        std::vector<float> gap;

        audio::NetworkStreamTracker tracker;
        EXPECT_TRUE(tracker.AcceptSource(1, t0));
        EXPECT_TRUE(tracker.ProcessPacket(300, samples.data(), 240, gap));
        EXPECT_TRUE(!tracker.AcceptSource(2, t0 + milliseconds(2000)));
        EXPECT_TRUE(tracker.AcceptSource(1, t0 + milliseconds(2500)));
        // Rejected packets do not count as activity, and the owner's do
        EXPECT_TRUE(!tracker.AcceptSource(2, t0 + milliseconds(5400)));
        EXPECT_TRUE(tracker.AcceptSource(2, t0 + milliseconds(5500)));
        EXPECT_TRUE(!tracker.AcceptSource(1, t0 + milliseconds(5600)));
        // The new source starts its own sequence
        EXPECT_TRUE(tracker.ProcessPacket(0, samples.data(), 240, gap));
        EXPECT_TRUE(gap.empty());
    }

    std::shared_ptr<const net::PacketKey> TestKey(uint8_t fill) {
        net::Sha256::Digest raw;
        raw.fill(fill);
        return std::make_shared<const net::PacketKey>(raw);
    }

    void TestSenderRestartsEarly() {
        std::cout << "Running TestSenderRestartsEarly...\n";
        const std::vector<float> samples(240 * 2, 0.5f);
        std::vector<float> gap;
        constexpr uint32_t kRestart = audio::NetworkStreamTracker::kRestartPackets;
        constexpr uint64_t kUnixUs = 1'800'000'000'000'000ull;

        // Signed: the time shows the new run with its first packet
        audio::NetworkStreamTracker tracker;
        auto packet = [&](uint32_t seq, uint64_t us) {
            return tracker.ProcessPacket(seq, samples.data(), 240, gap, us);
        };
        for (uint32_t i = 0; i <= 300; ++i) EXPECT_TRUE(packet(i, kUnixUs + i * 5000));
        EXPECT_TRUE(!packet(300, kUnixUs + 300 * 5000) && !packet(299, kUnixUs + 299 * 5000));
        EXPECT_TRUE(packet(0, kUnixUs + 2'000'000) && gap.empty() && tracker.lost_before == 0);
        EXPECT_TRUE(packet(1, kUnixUs + 2'005'000));

        // Unsigned: times start again too, so it takes a run of late packets
        tracker = {};
        for (uint32_t i = 0; i <= 300; ++i) EXPECT_TRUE(packet(i, i * 5000));
        for (uint32_t i = 0; i + 1 < kRestart; ++i) EXPECT_TRUE(!packet(i, i * 5000));
        EXPECT_TRUE(packet(kRestart - 1, (kRestart - 1) * 5000) && gap.empty() && tracker.lost_before == 0);
        EXPECT_TRUE(packet(kRestart, kRestart * 5000) && !packet(3, 3 * 5000));

        // Late, doubled and shuffled packets of the running stream are no restart
        tracker = {};
        for (uint32_t i = 0; i <= 200; ++i) EXPECT_TRUE(packet(i, i * 5000));
        for (uint32_t i = 0; i < 100; ++i) {
            EXPECT_TRUE(!packet(200, 200 * 5000));                        // the same one again and again
            if (i % 2 == 0) EXPECT_TRUE(!packet(150 - i, (150 - i) * 5000)); // going back
        }
        for (uint32_t i = 201; i <= 300; ++i) {
            EXPECT_TRUE(!packet(i - 150, (i - 150) * 5000)); // old ones in between
            EXPECT_TRUE(packet(i, i * 5000) && gap.empty());
        }
    }

    // Recorded signed packets stay refused, though a restart is now accepted at once
    void TestReplayAfterEarlyRestart() {
        std::cout << "Running TestReplayAfterEarlyRestart...\n";
        constexpr uint16_t kPort = 48999;
        constexpr uint32_t kId = 0x5151u;
        audio::AudioEngine server;
        server.SetAutoStartMixerThread(false);
        EXPECT_TRUE(server.Init());
        const auto key = TestKey(3);
        server.SetNetworkKey(key);
        EXPECT_TRUE(server.StartNetworkServer("RestartTest", kPort, 48998, true));
        net::SocketHandle sock = net::CreateUdpSocket();
        const sockaddr_in to = net::LoopbackAddress(kPort);
        const std::vector<float> buf(240 * 2, 0.25f);
        const auto since_1970 = std::chrono::system_clock::now().time_since_epoch();
        uint64_t us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(since_1970).count();
        auto record = [&](uint32_t seq) {
            net::AudioPacketHeader h;
            h.device_id = kId;
            h.device_name = "Restarting";
            h.frame_count = 240;
            h.seq = seq;
            h.timestamp_us = us += 5000;
            return net::EncodeAudioPacket(h, buf.data(), key.get());
        };
        auto send = [&](const std::vector<uint8_t>& p) {
            (void)sendto(sock, reinterpret_cast<const char*>(p.data()), (int)p.size(), 0,
                reinterpret_cast<const sockaddr*>(&to), sizeof(to));
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        };
        std::vector<std::vector<uint8_t>> first_run;
        for (uint32_t i = 0; i < 40; ++i) first_run.push_back(record(i));
        send(first_run[0]);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const uint32_t input = server.AddNetworkInput(kId);
        EXPECT_TRUE(input != 0);
        for (uint32_t i = 1; i < 5; ++i) send(first_run[i]);
        for (uint32_t i = 35; i < 40; ++i) send(first_run[i]);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        uint32_t before = server.InputBufferAvailableFrames(input);
        for (uint32_t i = 0; i < 3; ++i) send(record(i)); // restarted
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        EXPECT_TRUE(server.InputBufferAvailableFrames(input) == before + 3 * 240);

        before = server.InputBufferAvailableFrames(input);
        for (const auto& p : first_run) send(p);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        EXPECT_TRUE(server.InputBufferAvailableFrames(input) == before);
        net::CloseSocket(sock);
        server.Shutdown();
    }

    // -------------------------------------------------------------------------
    // 15. A restarted sender reconnects, another address cannot take over (loopback UDP)
    // -------------------------------------------------------------------------
    void TestSenderReconnect() {
        std::cout << "Running TestSenderReconnect...\n";
        constexpr uint16_t kPort = 48995;
        constexpr uint32_t kId = 0xABCD1234u;
        audio::AudioEngine server;
        server.SetAutoStartMixerThread(false);
        EXPECT_TRUE(server.Init());
        EXPECT_TRUE(server.StartNetworkServer("ReconnectTest", kPort, 48994, true));

        std::vector<float> buf(240 * 2, 0.25f);
        auto stream = [&](const char* name) {
            net::NetworkSender sender;
            EXPECT_TRUE(sender.StartExternal(name, "127.0.0.1:" + std::to_string(kPort), kId));
            for (int i = 0; i < 20; ++i) {
                sender.PushSamples(buf.data(), 240);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        };

        stream("First");
        auto senders = server.EnumerateNetworkSenders();
        EXPECT_TRUE(senders.size() == 1 && senders[0].device_id == kId && senders[0].persistent_id);
        uint32_t input = server.AddNetworkInput(kId);
        EXPECT_TRUE(input != 0);
        auto inputs = server.Inputs();
        EXPECT_TRUE(inputs.size() == 1 && inputs[0].network_device_id == kId && inputs[0].persistent_id);

#ifdef _WIN32
        // Same id from another address while the owner is active
        net::SocketHandle other = net::CreateUdpSocket();
        sockaddr_in from{};
        from.sin_family = AF_INET;
        inet_pton(AF_INET, "127.0.0.2", &from.sin_addr);
        EXPECT_TRUE(bind(other, reinterpret_cast<sockaddr*>(&from), sizeof(from)) == 0);
        net::AudioPacketHeader h;
        h.device_id = kId;
        h.device_name = "Intruder";
        h.frame_count = 240;
        sockaddr_in to = net::LoopbackAddress(kPort);
        const uint32_t before = server.InputBufferAvailableFrames(input);
        for (uint32_t i = 0; i < 5; ++i) {
            h.seq = 1000 + i;
            auto packet = net::EncodeAudioPacket(h, buf.data());
            sendto(other, reinterpret_cast<const char*>(packet.data()), (int)packet.size(), 0,
                reinterpret_cast<const sockaddr*>(&to), sizeof(to));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        EXPECT_TRUE(server.InputBufferAvailableFrames(input) == before);
        senders = server.EnumerateNetworkSenders();
        EXPECT_TRUE(senders.size() == 1 && senders[0].name == "First");
        net::CloseSocket(other);
#endif

        // The sender app is restarted: new socket, sequence from 0, same id, same input
        std::this_thread::sleep_for(std::chrono::milliseconds(3200));
        const uint32_t before_restart = server.InputBufferAvailableFrames(input);
        stream("Second");
        EXPECT_TRUE(server.InputBufferAvailableFrames(input) > before_restart);
        EXPECT_TRUE(server.Inputs().size() == 1);
        server.Shutdown();
    }

    // -------------------------------------------------------------------------
    // LAN key: published test vectors, signed packets, and refusal of all others
    // -------------------------------------------------------------------------
    std::string Hex(const net::Sha256::Digest& digest) {
        std::string out;
        for (uint8_t b : digest) {
            out += "0123456789abcdef"[b >> 4];
            out += "0123456789abcdef"[b & 15];
        }
        return out;
    }

    void TestPacketSigning() {
        std::cout << "Running TestPacketSigning...\n";
        auto bytes = [](const std::string& s) { return reinterpret_cast<const uint8_t*>(s.data()); };
        auto sha = [&](const std::string& s) {
            net::Sha256 hash;
            // In uneven pieces, which must not matter
            for (size_t i = 0; i < s.size(); i += 7) hash.Update(bytes(s) + i, std::min<size_t>(7, s.size() - i));
            return Hex(hash.Finish());
        };
        // FIPS 180-4
        EXPECT_TRUE(sha("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
        EXPECT_TRUE(sha("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        EXPECT_TRUE(sha("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")
            == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
        EXPECT_TRUE(sha(std::string(1'000'000, 'a'))
            == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
        // RFC 4231, cases 2 and 6 (a key longer than a block)
        const std::string text = "what do ya want for nothing?";
        EXPECT_TRUE(Hex(net::HmacSha256(bytes("Jefe"), 4).Sign(bytes(text), text.size()))
            == "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
        const std::string long_key(131, '\xaa');
        const std::string text6 = "Test Using Larger Than Block-Size Key - Hash Key First";
        EXPECT_TRUE(Hex(net::HmacSha256(bytes(long_key), long_key.size()).Sign(bytes(text6), text6.size()))
            == "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
        // RFC 7914, section 11 (first half of the 64 bytes)
        EXPECT_TRUE(Hex(net::Pbkdf2Sha256("passwd", "salt", 1))
            == "55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc");
        EXPECT_TRUE(Hex(net::Pbkdf2Sha256("Password", "NaCl", 80000))
            == "4ddcd8f60b98be21830cee5ef22701f9641a4418d04c0414aeff08876b34ab56");

        const auto key = TestKey(1);
        net::AudioPacketHeader h;
        h.device_id = 7;
        h.device_name = "Signed";
        h.frame_count = 2;
        const float samples[4] = { 0.5f, -0.5f, 0.25f, -0.25f };
        const auto packet = net::EncodeAudioPacket(h, samples, key.get());
        const auto plain = net::EncodeAudioPacket(h, samples);
        EXPECT_TRUE(packet.size() == plain.size() + net::kAuthTagBytes);
        net::AudioPacketHeader out;
        float decoded[4] = {};
        size_t count = 0;
        auto decode = [&](const std::vector<uint8_t>& p) {
            return net::DecodeAudioPacket(p.data(), p.size(), &out, decoded, 4, &count);
        };
        auto check = [&](const std::vector<uint8_t>& p, const net::PacketKey& k) {
            return net::CheckAudioSignature(p.data(), p.size(), k);
        };
        EXPECT_TRUE(decode(packet) && count == 4 && std::fabs(decoded[0] - 0.5f) < 1e-3f);
        EXPECT_TRUE(check(packet, *key) == net::SignatureCheck::Valid);
        EXPECT_TRUE(check(packet, *TestKey(2)) == net::SignatureCheck::Invalid);
        EXPECT_TRUE(decode(plain) && check(plain, *key) == net::SignatureCheck::NotSigned);
        // No byte can be changed
        for (size_t i = 0; i < packet.size(); ++i) {
            auto changed = packet;
            changed[i] ^= 0x10;
            EXPECT_TRUE(!decode(changed) || check(changed, *key) != net::SignatureCheck::Valid);
        }
        auto shorter = packet;
        shorter.pop_back();
        EXPECT_TRUE(!decode(shorter));

        net::ReplayGuard guard;
        using Result = net::ReplayGuard::Result;
        constexpr uint64_t now = 1'800'000'000'000'000ull;
        constexpr uint64_t window = net::ReplayGuard::kMaxClockDifferenceUs;
        EXPECT_TRUE(guard.Check(now - window - 1, now) == Result::ClockDiffers);
        EXPECT_TRUE(guard.Check(now + window + 1, now) == Result::ClockDiffers);
        EXPECT_TRUE(guard.Check(now, now) == Result::Fresh);
        EXPECT_TRUE(guard.Check(now, now) == Result::Old);
        EXPECT_TRUE(guard.Check(now - 1, now) == Result::Old);
        EXPECT_TRUE(guard.Check(now + 1, now) == Result::Fresh);

        // A sender whose clock is set back goes on from its last time, unless that is too far ahead
        EXPECT_TRUE(net::NextSignedTime(0, now) == now && net::NextSignedTime(now - 5000, now) == now);
        EXPECT_TRUE(net::NextSignedTime(now, now) == now + 1);
        EXPECT_TRUE(net::NextSignedTime(now + 120'000'000, now) == now + 120'000'001);
        EXPECT_TRUE(net::NextSignedTime(now + window, now) == now);
        EXPECT_TRUE(guard.Check(net::NextSignedTime(now + window - 1, now), now) == Result::Fresh);

        net::OldPacketRun run;
        const net::OldPacketRun::TimePoint start{};
        bool reported = false;
        for (int ms = 0; ms < 2900; ms += 100) reported |= run.AddOld(start + std::chrono::milliseconds(ms));
        EXPECT_TRUE(!reported && run.AddOld(start + std::chrono::milliseconds(3000)));
        run.AddFresh();
        EXPECT_TRUE(!run.AddOld(start + std::chrono::milliseconds(3100)));
        EXPECT_TRUE(!run.AddOld(start + std::chrono::seconds(60))); // a single one, much later

        net::AnnouncePacket ann;
        ann.needs_key = true;
        auto encoded = net::EncodeAnnounce(ann);
        net::AnnouncePacket heard;
        EXPECT_TRUE(net::DecodeAnnounce(encoded.data(), encoded.size(), &heard) && heard.needs_key);

        config::AppConfig cfg;
        cfg.lan_key = "a \"quoted\" key";
        config::AppConfig loaded;
        config::SavedChannel channel;
        channel.name = "Mix";
        channel.last_signed_us = now + 1;
        cfg.channels = { channel };
        EXPECT_TRUE(config::ParseConfigJson(config::SerializeConfigJson(cfg), &loaded) && loaded.lan_key == cfg.lan_key);
        EXPECT_TRUE(loaded.channels.size() == 1 && loaded.channels[0].last_signed_us == now + 1);
    }

    template <class F>
    bool WaitUntil(F done) {
        // Generous, because only a failing test waits this long.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (!done()) {
            if (std::chrono::steady_clock::now() > deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return true;
    }

    // A sender that is started again after its clock was set back is still heard, and a receiver says
    // why it refuses one that does not continue from its last time.
    void TestSenderClockSetBack() {
        std::cout << "Running TestSenderClockSetBack...\n";
        constexpr uint16_t kPort = 48989;
        constexpr uint32_t kId = 0x7171u;
        const auto key = TestKey(4);
        audio::AudioEngine server;
        server.SetAutoStartMixerThread(false);
        EXPECT_TRUE(server.Init());
        server.SetNetworkKey(key);
        EXPECT_TRUE(server.StartNetworkServer("ClockTest", kPort, 48988, true));

        // The last packet before the clock was corrected, two minutes ahead
        const auto since_1970 = std::chrono::system_clock::now().time_since_epoch();
        const uint64_t ahead = 120'000'000 +
            (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(since_1970).count();
        const std::vector<float> buf(240 * 2, 0.25f);
        net::AudioPacketHeader h;
        h.device_id = kId;
        h.device_name = "Clock";
        h.frame_count = 240;
        h.timestamp_us = ahead;
        net::SocketHandle sock = net::CreateUdpSocket();
        const sockaddr_in to = net::LoopbackAddress(kPort);
        auto send = [&] {
            const auto p = net::EncodeAudioPacket(h, buf.data(), key.get());
            (void)sendto(sock, reinterpret_cast<const char*>(p.data()), (int)p.size(), 0,
                reinterpret_cast<const sockaddr*>(&to), sizeof(to));
        };
        send();
        EXPECT_TRUE(WaitUntil([&] { return !server.EnumerateNetworkSenders().empty(); }));
        const uint32_t input = server.AddNetworkInput(kId);
        EXPECT_TRUE(input != 0);

        net::NetworkSender::RestoreLastSignedUs(kId, ahead);
        {
            net::NetworkSender sender;
            sender.SetKey(key);
            EXPECT_TRUE(sender.StartExternal("Clock", "127.0.0.1:" + std::to_string(kPort), kId));
            for (int i = 0; i < 20; ++i) {
                sender.PushSamples(buf.data(), 240);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        EXPECT_TRUE(server.InputBufferAvailableFrames(input) >= 10 * 240);
        EXPECT_TRUE(net::NetworkSender::LastSignedUs(kId) > ahead);
        EXPECT_TRUE(server.RefusedNetworkSender().empty());

        h.timestamp_us = ahead - 60'000'000;
        for (int i = 0; i < 34; ++i) {
            h.timestamp_us += 5000;
            send();
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        EXPECT_TRUE(server.RefusedNetworkSender().find("set back") != std::string::npos);
        net::CloseSocket(sock);
        server.Shutdown();
    }

    // -------------------------------------------------------------------------
    // Patchbay positions follow their channel, whose id is another one in the next run
    // -------------------------------------------------------------------------
    void TestChannelPositionKeys() {
        std::cout << "Running TestChannelPositionKeys...\n";
        // Channel 1 of 1, 2 and 3 was deleted; the next run numbers the others 1 and 2
        const std::vector<uint32_t> before{ 2, 3 };
        const std::vector<uint32_t> after{ 1, 2 };
        auto next_run = [&](const char* key) {
            return config::PositionKeyFromFile(config::PositionKeyForFile(key, before), after);
        };
        EXPECT_TRUE(next_run("channel:2") == "channel:1" && next_run("channel:3") == "channel:2");
        EXPECT_TRUE(config::PositionKeyForFile("channel:1", before).empty());
        // Left over from older versions, or of a channel that could not be created
        EXPECT_TRUE(config::PositionKeyFromFile("channel:3", after).empty());
        EXPECT_TRUE(config::PositionKeyFromFile("channel:1", { 0, 1 }).empty());
        EXPECT_TRUE(config::PositionKeyFromFile("channel:2", { 0, 1 }) == "channel:1");
        for (const char* other : { "output:Speakers", "source:network:Phone", "channel:Game 1", "channel:" }) {
            EXPECT_TRUE(next_run(other) == other);
        }
    }

    // -------------------------------------------------------------------------
    // Devices that come back are noticed where the system does not report it
    // -------------------------------------------------------------------------
    void TestDeviceListMonitor() {
        std::cout << "Running TestDeviceListMonitor...\n";
        auto device = [](const char* name, char id) {
            audio::DeviceInfo d;
            d.name = name;
            std::memset(&d.id, id, sizeof(d.id));
            return d;
        };
        const auto speakers = device("Speakers", 1);
        const auto headset = device("Headset", 2);
        const auto mic = device("Mic", 3);
        audio::DeviceListMonitor monitor;
        EXPECT_TRUE(monitor.Differs({ speakers }, { mic }));
        monitor.Seen({ speakers, headset }, { mic });
        EXPECT_TRUE(!monitor.Differs({ headset, speakers }, { mic }));
        EXPECT_TRUE(monitor.Differs({ speakers }, { mic }));
        // The engine looked while the headset was gone. It counts as new until the engine looks again.
        monitor.Seen({ speakers }, { mic });
        EXPECT_TRUE(monitor.Differs({ speakers, headset }, { mic }));
        EXPECT_TRUE(monitor.Differs({ speakers, headset }, { mic }));
        monitor.Seen({ speakers, headset }, { mic });
        EXPECT_TRUE(!monitor.Differs({ speakers, headset }, { mic }));
        EXPECT_TRUE(monitor.Differs({ speakers, headset }, {}));
        EXPECT_TRUE(monitor.Differs({ speakers, headset }, { device("Mic", 4) }));
    }

    void TestLanKeyOnTheWire() {
        std::cout << "Running TestLanKeyOnTheWire...\n";
        constexpr uint16_t kPort = 48997;
        audio::AudioEngine server;
        server.SetAutoStartMixerThread(false);
        EXPECT_TRUE(server.Init());
        server.SetNetworkKey(TestKey(1));
        EXPECT_TRUE(server.StartNetworkServer("KeyTest", kPort, 48996, true));

        std::vector<float> buf(240 * 2, 0.25f);
        // Returns whether the server has seen the sender
        auto stream = [&](uint32_t id, std::shared_ptr<const net::PacketKey> key) {
            net::NetworkSender sender;
            sender.SetKey(std::move(key));
            EXPECT_TRUE(sender.StartExternal("Sender", "127.0.0.1:" + std::to_string(kPort), id));
            for (int i = 0; i < 20; ++i) {
                sender.PushSamples(buf.data(), 240);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            for (const auto& s : server.EnumerateNetworkSenders()) {
                if (s.device_id == id) return true;
            }
            return false;
        };
        EXPECT_TRUE(!stream(1, nullptr));
        EXPECT_TRUE(server.RefusedNetworkSender().find("no LAN key") != std::string::npos);
        EXPECT_TRUE(!stream(2, TestKey(2)));
        EXPECT_TRUE(server.RefusedNetworkSender().find("different") != std::string::npos);
        EXPECT_TRUE(stream(3, TestKey(1)));

        // A packet that is recorded and sent again
        const uint32_t input = server.AddNetworkInput(3);
        EXPECT_TRUE(input != 0);
        net::SocketHandle other = net::CreateUdpSocket();
        sockaddr_in to = net::LoopbackAddress(kPort);
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        net::AudioPacketHeader h;
        h.device_id = 3;
        h.device_name = "Sender";
        h.frame_count = 240;
        h.seq = 100;
        h.timestamp_us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(now).count();
        auto send = [&] {
            const auto packet = net::EncodeAudioPacket(h, buf.data(), TestKey(1).get());
            const uint32_t before = server.InputBufferAvailableFrames(input);
            sendto(other, reinterpret_cast<const char*>(packet.data()), (int)packet.size(), 0,
                reinterpret_cast<const sockaddr*>(&to), sizeof(to));
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            return server.InputBufferAvailableFrames(input) > before;
        };
        EXPECT_TRUE(send());
        // Longer than kSourceTimeout, after which the sequence number no longer protects
        std::this_thread::sleep_for(std::chrono::milliseconds(3200));
        EXPECT_TRUE(!send());
        h.timestamp_us += 4'000'000;
        EXPECT_TRUE(send());
        h.timestamp_us += 3'600'000'000ull;
        EXPECT_TRUE(!send());
        EXPECT_TRUE(server.RefusedNetworkSender().find("clock") != std::string::npos);
        net::CloseSocket(other);

        // Without a key everyone is accepted, also those that sign
        server.SetNetworkKey(nullptr);
        EXPECT_TRUE(stream(4, nullptr));
        EXPECT_TRUE(stream(5, TestKey(2)));
        EXPECT_TRUE(server.RefusedNetworkSender().empty());
        server.Shutdown();
    }

    // -------------------------------------------------------------------------
    // 16. Only one copy runs, and a crashed one does not block the next
    // -------------------------------------------------------------------------
    void TestInstanceLock(const char* self) {
        std::cout << "Running TestInstanceLock...\n";
        using Result = config::InstanceLock::Result;
        TempDir dir("instance");
        const std::string path = dir.File("sub") + "/instance.lock"; // the folder does not exist yet

        {
            config::InstanceLock first;
            config::InstanceLock second;
            EXPECT_TRUE(first.Acquire(path) == Result::Acquired);
            EXPECT_TRUE(second.Acquire(path) == Result::HeldByOther);
            first.Release();
            EXPECT_TRUE(std::filesystem::exists(path)); // a file that is left over does not block
            EXPECT_TRUE(second.Acquire(path) == Result::Acquired);
        }
        WriteText(dir.File("blocker"), "");
        config::InstanceLock impossible;
        EXPECT_TRUE(impossible.Acquire(dir.File("blocker") + "/instance.lock") == Result::Unavailable);

#ifdef _WIN32
        // Another process takes the lock and is killed
        const std::string held = dir.File("held");
        std::string command = std::string("\"") + self + "\" --hold-instance-lock \"" + path + "\" \"" + held + "\"";
        STARTUPINFOA startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION child{};
        const bool started = CreateProcessA(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr,
            nullptr, &startup, &child) != 0;
        EXPECT_TRUE(started);
        if (!started) return;
        EXPECT_TRUE(WaitUntil([&] { return std::filesystem::exists(held); }));
        config::InstanceLock next;
        EXPECT_TRUE(next.Acquire(path) == Result::HeldByOther);
        TerminateProcess(child.hProcess, 1);
        WaitForSingleObject(child.hProcess, INFINITE);
        CloseHandle(child.hThread);
        CloseHandle(child.hProcess);
        EXPECT_TRUE(WaitUntil([&] { return next.Acquire(path) == Result::Acquired; }));
#else
        (void)self;
#endif
    }

    // -------------------------------------------------------------------------
    // 17. Default and communications devices are restored separately (no real device is touched)
    // -------------------------------------------------------------------------
    void TestDefaultDevices() {
        std::cout << "Running TestDefaultDevices...\n";
        using Role = audio::DefaultDevices::Role;
        TempDir dir("defaults");
        const std::string path = dir.File("router_state.json");
        std::map<Role, std::string> now{ { Role::Main, "speakers" }, { Role::Communications, "headset" } };
        std::string refused; // this device cannot be set
        audio::DefaultDevices devices;
        devices.get = [&](Role role) { return now[role]; };
        devices.set = [&](Role role, const std::string& id) {
            if (id == refused) return false;
            now[role] = id;
            return true;
        };
        auto is_cable = [](const std::string& id) { return id == "cable"; };
        auto both = [&](const char* main, const char* communications) {
            return now[Role::Main] == main && now[Role::Communications] == communications;
        };

        {
            config::RouterStateJournal journal;
            journal.Open(path);
            EXPECT_TRUE(devices.SwitchTo("cable", journal));
            EXPECT_TRUE(both("cable", "cable"));
        }
        // After a crash the file has both, and the headset cannot be restored yet
        config::RouterStateJournal journal;
        journal.Open(path);
        refused = "headset";
        EXPECT_TRUE(devices.Restore(journal, is_cable));
        EXPECT_TRUE(both("speakers", "cable"));
        EXPECT_TRUE(journal.Get().previous_default_device.empty() && !journal.Get().Empty());
        // Turning the mode on again must not take the cable for the user's own choice
        EXPECT_TRUE(devices.SwitchTo("cable", journal));
        EXPECT_TRUE(journal.Get().previous_communications_device == "headset");
        refused.clear();
        EXPECT_TRUE(devices.Restore(journal));
        EXPECT_TRUE(both("speakers", "headset"));
        EXPECT_TRUE(!std::filesystem::exists(path));

        // A role that the user has moved since is left alone
        EXPECT_TRUE(devices.SwitchTo("cable", journal));
        now[Role::Main] = "monitor";
        EXPECT_TRUE(devices.Restore(journal, is_cable));
        EXPECT_TRUE(both("monitor", "headset") && journal.Get().Empty());

        // A file from an older version has one device for every role
        WriteText(path, "{\"version\": 1, \"owner_pid\": 5, \"previous_default_device\": \"speakers\", "
            "\"muted_sessions\": []}");
        journal.Open(path);
        now = { { Role::Main, "cable" }, { Role::Communications, "cable" } };
        EXPECT_TRUE(devices.Restore(journal, is_cable));
        EXPECT_TRUE(both("speakers", "speakers") && journal.Get().Empty());

        // If the cable cannot be set, or the state cannot be saved, nothing changes
        now[Role::Communications] = "headset";
        refused = "cable";
        EXPECT_TRUE(!devices.SwitchTo("cable", journal));
        EXPECT_TRUE(both("speakers", "headset") && journal.Get().Empty());
        refused.clear();
        journal.SetReadOnly();
        EXPECT_TRUE(!devices.SwitchTo("cable", journal));
        EXPECT_TRUE(both("speakers", "headset"));
    }

    // -------------------------------------------------------------------------
    // 17b. macOS and Linux have one default device (no real device is touched)
    // -------------------------------------------------------------------------
    void TestSingleDefaultDevice() {
        std::cout << "Running TestSingleDefaultDevice...\n";
        using Role = audio::DefaultDevices::Role;
        TempDir dir("single_default");
        const std::string path = dir.File("router_state.json");
        std::string now = "speakers";
        std::string refused;
        audio::DefaultDevices devices;
        devices.get = [&](Role role) { return role == Role::Main ? now : std::string{}; };
        devices.set = [&](Role role, const std::string& id) {
            if (role == Role::Communications) return true;
            if (id == refused) return false;
            now = id;
            return true;
        };
        auto is_cable = [](const std::string& id) { return id == "cable"; };
        {
            config::RouterStateJournal journal;
            journal.Open(path);
            EXPECT_TRUE(devices.SwitchTo("cable", journal) && now == "cable");
        }
        // The device is unplugged at the first start after the crash: say so, and keep it for later
        config::RouterStateJournal journal;
        journal.Open(path);
        refused = "speakers";
        EXPECT_TRUE(!devices.Restore(journal, is_cable));
        EXPECT_TRUE(now == "cable" && journal.Get().previous_default_device == "speakers");
        refused.clear();
        journal.Open(path);
        EXPECT_TRUE(devices.Restore(journal, is_cable));
        EXPECT_TRUE(now == "speakers" && journal.Get().Empty() && !std::filesystem::exists(path));

        // The user has picked another device since, or the cable is gone
        EXPECT_TRUE(devices.SwitchTo("cable", journal));
        now = "monitor";
        EXPECT_TRUE(!devices.Restore(journal, is_cable));
        EXPECT_TRUE(now == "monitor" && journal.Get().Empty());

        const std::string modules = "1\tmodule-alsa-card\tname=x\n"
            "536870913\tmodule-null-sink\tsink_name=audiorouter_cable sink_properties=device.description=A\n"
            "7\tmodule-null-sink\tsink_name=audiorouter_cable_2\n"
            "8\tmodule-loopback\tsink_name=audiorouter_cable\n"
            "-9\tmodule-null-sink\tsink_name=audiorouter_cable\n\n";
        EXPECT_TRUE(audio::CableModuleIndexes(modules, "audiorouter_cable") ==
            std::vector<std::string>{ "536870913" });
        EXPECT_TRUE(audio::CableModuleIndexes("", "audiorouter_cable").empty());
    }

#ifdef __linux__
    // Runs the real Linux code against a stand-in for pactl that keeps its state in files.
    void TestLinuxCrashRecovery() {
        std::cout << "Running TestLinuxCrashRecovery...\n";
        TempDir dir("pactl");
        const std::string path = dir.File("router_state.json");
        const std::string sink = dir.File("sink");
        const std::string modules = dir.File("modules");
        WriteText(dir.File("pactl"), "#!/bin/sh\ncd '" + dir.path.string() + "'\n"
            "case \"$1\" in\n"
            "get-default-sink) cat sink ;;\n"
            "set-default-sink) echo \"$2\" > sink ;;\n"
            "list) cat modules ;;\n"
            // Like some sound servers, make a new sink the default right away
            "load-module) printf '42\\t%s\\t%s\\n' \"$2\" \"$3 $4\" >> modules; echo \"${3#*=}\" > sink; echo 42 ;;\n"
            "unload-module) sed -i \"/^$2\\t/d\" modules ;;\n"
            "esac\n");
        std::filesystem::permissions(dir.File("pactl"), std::filesystem::perms::owner_all);
        WriteText(sink, "speakers\n");
        WriteText(modules, "1\tmodule-alsa-card\t\n");
        const std::string old_path = std::getenv("PATH");
        setenv("PATH", (dir.path.string() + ":" + old_path).c_str(), 1);

        const std::string state = "{\"version\": 1, \"owner_pid\": OWNER, \"previous_default_device\": "
            "\"speakers\", \"previous_communications_device\": \"speakers\", \"muted_sessions\": []}";
        auto left_by = [&](const std::string& pid) {
            std::string text = state;
            WriteText(path, text.replace(text.find("OWNER"), 5, pid));
            WriteText(sink, "audiorouter_cable\n");
            WriteText(modules, "1\tmodule-alsa-card\t\n42\tmodule-null-sink\tsink_name=audiorouter_cable x=y\n");
        };
        {
            audio::AudioEngine engine;
            EXPECT_TRUE(!engine.RecoverRouterState(path));
            EXPECT_TRUE(engine.EnableVirtualCable());
            EXPECT_TRUE(ReadText(sink) == "audiorouter_cable\n");
            config::RouterState saved;
            EXPECT_TRUE(config::ParseRouterStateJson(ReadText(path), &saved));
            EXPECT_TRUE(saved.previous_default_device == "speakers");
            engine.DisableVirtualCable();
            EXPECT_TRUE(ReadText(sink) == "speakers\n" && !std::filesystem::exists(path));
            EXPECT_TRUE(ReadText(modules) == "1\tmodule-alsa-card\t\n");
        }
        // Pid 1 is alive but is another program, 4294967295 can only come from a damaged file
        for (const char* pid : { "0", "1", "4294967295" }) {
            left_by(pid);
            audio::AudioEngine engine;
            EXPECT_TRUE(engine.RecoverRouterState(path) && !engine.RouterStateLocked());
            EXPECT_TRUE(ReadText(sink) == "speakers\n" && !std::filesystem::exists(path));
            EXPECT_TRUE(ReadText(modules) == "1\tmodule-alsa-card\t\n");
        }
        // Another AudioRouter that is still running keeps its state
        const pid_t other = fork();
        if (other == 0) {
            pause();
            _exit(0);
        }
        left_by(std::to_string(other));
        {
            audio::AudioEngine engine;
            EXPECT_TRUE(!engine.RecoverRouterState(path) && engine.RouterStateLocked());
            EXPECT_TRUE(!engine.EnableVirtualCable());
            EXPECT_TRUE(ReadText(sink) == "audiorouter_cable\n" && std::filesystem::exists(path));
        }
        kill(other, SIGKILL);
        waitpid(other, nullptr, 0);
        setenv("PATH", old_path.c_str(), 1);
    }
#endif

    // -------------------------------------------------------------------------
    // 18. A stream only counts as live while its receiver announces itself
    // -------------------------------------------------------------------------
    void TestReceiverPresence() {
        std::cout << "Running TestReceiverPresence...\n";
        using State = net::ReceiverPresence::State;
        const net::ReceiverInfo pc{ "PC", "10.0.0.2", 47991 };
        const net::ReceiverInfo other{ "Other", "10.0.0.3", 47991 };
        const net::ReceiverInfo moved{ "PC", "10.0.0.9", 47991 };

        net::ReceiverPresence stream(pc.ip, pc.port, pc.name);
        EXPECT_TRUE(!stream.Update({ other }));
        EXPECT_TRUE(stream.Current() == State::Unconfirmed); // never heard: could be another subnet
        EXPECT_TRUE(stream.Update({ other, pc }));
        EXPECT_TRUE(stream.Current() == State::Online);
        EXPECT_TRUE(stream.Update({ other }));
        EXPECT_TRUE(stream.Current() == State::Offline && stream.SameNameAt().empty());
        EXPECT_TRUE(!stream.Update({ other }));
        EXPECT_TRUE(stream.Update({ other, moved }));
        EXPECT_TRUE(stream.Current() == State::Offline && stream.SameNameAt() == "10.0.0.9:47991");
        EXPECT_TRUE(stream.Update({ moved, pc }));
        EXPECT_TRUE(stream.Current() == State::Online && stream.SameNameAt().empty());

        // A saved stream whose receiver got a new address while AudioRouter was closed
        net::ReceiverPresence saved(pc.ip, pc.port, pc.name);
        EXPECT_TRUE(saved.Update({ moved }));
        EXPECT_TRUE(saved.Current() == State::Offline && saved.SameNameAt() == "10.0.0.9:47991");

        // Same address, but another program's port
        net::ReceiverPresence port(pc.ip, 5000, "Manual");
        EXPECT_TRUE(!port.Update({ pc }));
    }

    // -------------------------------------------------------------------------
    // 19. New sources are found in the background
    // -------------------------------------------------------------------------
    void TestSourceWatcher() {
        std::cout << "Running TestSourceWatcher...\n";
        std::mutex mutex;
        audio::SourceScan present;
        std::thread::id scanned_on;
        std::atomic<bool> hang{ true };
        std::atomic<bool> hanging{ false };
        audio::SourceWatcher watcher([&] {
            audio::SourceScan scan;
            {
                std::lock_guard<std::mutex> lock(mutex);
                scan = present;
                scanned_on = std::this_thread::get_id();
            }
            while (hang && !scan.apps.empty()) {
                hanging = true;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return scan;
        });

        watcher.Refresh();
        const audio::SourceScan shown = watcher.Latest();
        EXPECT_TRUE(scanned_on == std::this_thread::get_id() && shown.apps.empty());
        watcher.Start(std::chrono::milliseconds(1));

        // An app starts while a scan hangs: reading the last result must not wait for the scan
        {
            std::lock_guard<std::mutex> lock(mutex);
            present.apps = { { 10, "game.exe" } };
        }
        EXPECT_TRUE(WaitUntil([&] { return hanging.load(); }));
        EXPECT_TRUE(audio::SameSources(watcher.Latest(), shown));
        hang = false;
        EXPECT_TRUE(WaitUntil([&] { return !audio::SameSources(watcher.Latest(), shown); }));
        EXPECT_TRUE(watcher.Latest().apps.size() == 1);
        {
            std::lock_guard<std::mutex> lock(mutex);
            EXPECT_TRUE(scanned_on != std::this_thread::get_id());
        }
        watcher.Stop();

        audio::NetworkSenderInfo phone;
        phone.device_id = 7;
        phone.name = "Phone";
        audio::NetworkSenderInfo restarted = phone;
        restarted.device_id = 8;
        EXPECT_TRUE(audio::SameSenders({ phone }, { phone }));
        EXPECT_TRUE(!audio::SameSenders({ phone }, {}) && !audio::SameSenders({ phone }, { restarted }));

        // A choice made just before the list changed must still mean the same source
        audio::StableIds ids;
        const uint32_t game = ids.For("app:10:game.exe");
        EXPECT_TRUE(game != 0 && ids.For("app:9:chat.exe") != game && ids.For("app:10:game.exe") == game);
    }

}

// --no-system-changes leaves out the parts that mute other apps, change the default playback
// device or listen on the LAN.
int main(int argc, char** argv) {
    if (argc == 4 && std::string(argv[1]) == "--hold-instance-lock") {
        // Child process of TestInstanceLock, which kills it.
        config::InstanceLock lock;
        if (lock.Acquire(argv[2]) != config::InstanceLock::Result::Acquired) return 1;
        WriteText(argv[3], "");
        std::this_thread::sleep_for(std::chrono::minutes(5));
        return 0;
    }
    const bool allow_system_changes = !(argc > 1 && std::string(argv[1]) == "--no-system-changes");
    TestInvalidDeviceIdsFailFast();
    TestMultiInputSameChannelSumming();
    TestChannelToChannelDagAndCycle();
    TestClockDriftAndBurstClamping();
    TestWireProtocolAndNetworkStreaming();
    TestConfigStore();
    TestConcurrencyStress();
    TestRegressionEdgeCases(allow_system_changes);
    TestGainRampingSoftLimiterAndNanSanitization();
    TestGainAboveUnity();
    TestSolo();
    TestStreamStatistics();
    TestDeviceNameUtf8();
    TestConfigVersionAndBackup();
    TestChannelLinksWithSameNames();
    TestRenameChannelRejectsDuplicateName();
#ifndef _WIN32
    TestConfigFileIsPrivate();
#endif
    TestRouterStateJournal();
    TestPendingRoutes();
    TestStreamSourceBinding();
    TestSenderRestartsEarly();
    TestReplayAfterEarlyRestart();
    TestSenderReconnect();
    TestPacketSigning();
    TestLanKeyOnTheWire();
    TestSenderClockSetBack();
    TestChannelPositionKeys();
    TestDeviceListMonitor();
    TestInstanceLock(argv[0]);
    TestDefaultDevices();
    TestSingleDefaultDevice();
#ifdef __linux__
    TestLinuxCrashRecovery();
#endif
    TestReceiverPresence();
    TestSourceWatcher();
    if (allow_system_changes) {
        TestBlockDirectAudioLifecycle();
    } else {
        std::cout << "SKIPPED (--no-system-changes): TestBlockDirectAudioLifecycle, ReceiverScanner\n";
    }

    if (g_failures == 0) {
        std::cout << "ALL TESTS PASSED\n";
        return 0;
    }
    std::cerr << g_failures << " TEST(S) FAILED\n";
    return 1;
}
