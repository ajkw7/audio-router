#pragma once
#include "net_auth.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace net {

    constexpr uint16_t kDiscoveryPort = 47990;
    constexpr uint16_t kAudioPort = 47991;
    constexpr uint8_t kProtocolVersion = 1;
    constexpr uint8_t kAudioFormatF32 = 0;
    constexpr uint8_t kAudioFormatS16LE = 1;
    constexpr uint8_t kAudioFlagPersistentId = 0x01;
    // The packet ends with a signature (net_auth.h) and its timestamp is the time since 1970.
    constexpr uint8_t kAudioFlagSigned = 0x02;
    constexpr uint8_t kAnnounceFlagNeedsKey = 0x01;
    constexpr size_t kDeviceNameMaxLen = 32;

    // 5 ms at 48 kHz; fits comfortably under 1500-byte Ethernet MTU for S16LE (64 + 960 = 1024 B)
    // and under kMaxPacketBytes for F32 (64 + 1920 = 1984 B).
    constexpr uint32_t kMaxPacketFrames = 240;

    constexpr size_t kMaxPacketBytes = 2048;

    namespace detail {
        inline void WriteU16(uint8_t* p, uint16_t v) {
            p[0] = uint8_t(v >> 8); p[1] = uint8_t(v);
        }
        inline uint16_t ReadU16(const uint8_t* p) {
            return uint16_t((uint16_t(p[0]) << 8) | p[1]);
        }
        inline void WriteU32(uint8_t* p, uint32_t v) {
            p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16);
            p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
        }
        inline uint32_t ReadU32(const uint8_t* p) {
            return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
                   (uint32_t(p[2]) << 8) | uint32_t(p[3]);
        }
        inline void WriteU64(uint8_t* p, uint64_t v) {
            for (int i = 0; i < 8; ++i) p[i] = uint8_t(v >> (56 - 8 * i));
        }
        inline uint64_t ReadU64(const uint8_t* p) {
            uint64_t v = 0;
            for (int i = 0; i < 8; ++i) v = (v << 8) | p[i];
            return v;
        }
        inline void WriteS16LE(uint8_t* p, int16_t v) {
            uint16_t u = static_cast<uint16_t>(v);
            p[0] = uint8_t(u & 0xFFu);
            p[1] = uint8_t((u >> 8) & 0xFFu);
        }
        inline int16_t ReadS16LE(const uint8_t* p) {
            uint16_t u = uint16_t(p[0]) | (uint16_t(p[1]) << 8);
            return static_cast<int16_t>(u);
        }
        inline void WriteF32LE(uint8_t* p, float v) {
            uint32_t u = 0;
            std::memcpy(&u, &v, sizeof(u));
            p[0] = uint8_t(u & 0xFFu);
            p[1] = uint8_t((u >> 8) & 0xFFu);
            p[2] = uint8_t((u >> 16) & 0xFFu);
            p[3] = uint8_t((u >> 24) & 0xFFu);
        }
        inline float ReadF32LE(const uint8_t* p) {
            uint32_t u = uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
                         (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
            float v = 0.0f;
            std::memcpy(&v, &u, sizeof(v));
            return v;
        }

        // Length of the valid UTF-8 sequence starting at s[i], or 0 if there is none.
        inline size_t Utf8SequenceLength(const std::string& s, size_t i) {
            auto at = [&](size_t k) { return static_cast<uint8_t>(s[k]); };
            const uint8_t lead = at(i);
            if (lead < 0x80) return 1;
            size_t len = 0;
            uint8_t lo = 0x80, hi = 0xBF; // allowed range of the second byte
            if (lead >= 0xC2 && lead <= 0xDF) {
                len = 2;
            } else if (lead >= 0xE0 && lead <= 0xEF) {
                len = 3;
                if (lead == 0xE0) lo = 0xA0; // overlong
                if (lead == 0xED) hi = 0x9F; // surrogates
            } else if (lead >= 0xF0 && lead <= 0xF4) {
                len = 4;
                if (lead == 0xF0) lo = 0x90; // overlong
                if (lead == 0xF4) hi = 0x8F; // above U+10FFFF
            } else {
                return 0;
            }
            if (i + len > s.size() || at(i + 1) < lo || at(i + 1) > hi) return 0;
            for (size_t k = 2; k < len; ++k) {
                if (at(i + k) < 0x80 || at(i + k) > 0xBF) return 0;
            }
            return len;
        }

        // Replaces every byte that is not part of valid UTF-8 with U+FFFD.
        inline std::string SanitizeUtf8(const std::string& s) {
            std::string out;
            out.reserve(s.size());
            for (size_t i = 0; i < s.size();) {
                size_t len = Utf8SequenceLength(s, i);
                if (len == 0) {
                    out += "\xEF\xBF\xBD";
                    ++i;
                } else {
                    out.append(s, i, len);
                    i += len;
                }
            }
            return out;
        }

        // Longest prefix of at most max_bytes that does not split a character.
        inline size_t Utf8PrefixLength(const std::string& s, size_t max_bytes) {
            if (s.size() <= max_bytes) return s.size();
            size_t len = max_bytes;
            while (len > 0 && (static_cast<uint8_t>(s[len]) & 0xC0) == 0x80) --len;
            return len;
        }

        inline void WriteName(uint8_t* p, const std::string& name) {
            std::memset(p, 0, kDeviceNameMaxLen);
            std::memcpy(p, name.data(), Utf8PrefixLength(name, kDeviceNameMaxLen - 1));
        }
        inline std::string ReadName(const uint8_t* p) {
            size_t len = 0;
            while (len < kDeviceNameMaxLen && p[len] != 0) ++len;
            return SanitizeUtf8(std::string(reinterpret_cast<const char*>(p), len));
        }
    }

    struct AnnouncePacket {
        std::string receiver_name;
        uint16_t audio_port = kAudioPort;
        uint32_t sample_rate = 48000;
        uint8_t channels = 2;
        uint32_t instance_id = 0;
        bool needs_key = false; // unsigned audio is refused
    };

    namespace announce_offsets {
        constexpr size_t kMagic = 0;
        constexpr size_t kVersion = 4;
        constexpr size_t kChannels = 5;
        constexpr size_t kFlags = 6; // zero in packets from older receivers
        constexpr size_t kAudioPortOffset = 8;
        constexpr size_t kSampleRate = 10;
        constexpr size_t kName = 14;
        constexpr size_t kInstanceId = kName + kDeviceNameMaxLen;
        constexpr size_t kTotalSize = kInstanceId + 4;
    }

    inline std::vector<uint8_t> EncodeAnnounce(const AnnouncePacket& a) {
        using namespace announce_offsets;
        std::vector<uint8_t> buf(kTotalSize, 0);
        buf[0] = 'A'; buf[1] = 'R'; buf[2] = 'D'; buf[3] = 'A';
        buf[kVersion] = kProtocolVersion;
        buf[kChannels] = a.channels;
        buf[kFlags] = a.needs_key ? kAnnounceFlagNeedsKey : 0;
        detail::WriteU16(&buf[kAudioPortOffset], a.audio_port);
        detail::WriteU32(&buf[kSampleRate], a.sample_rate);
        detail::WriteName(&buf[kName], a.receiver_name);
        detail::WriteU32(&buf[kInstanceId], a.instance_id);
        return buf;
    }

    inline bool DecodeAnnounce(const uint8_t* data, size_t len, AnnouncePacket* out) {
        using namespace announce_offsets;
        if (len < kTotalSize) return false;
        if (data[0] != 'A' || data[1] != 'R' || data[2] != 'D' || data[3] != 'A') return false;
        if (data[kVersion] != kProtocolVersion) return false;

        out->channels = data[kChannels];
        out->needs_key = (data[kFlags] & kAnnounceFlagNeedsKey) != 0;
        out->audio_port = detail::ReadU16(&data[kAudioPortOffset]);
        out->sample_rate = detail::ReadU32(&data[kSampleRate]);
        out->receiver_name = detail::ReadName(&data[kName]);
        out->instance_id = detail::ReadU32(&data[kInstanceId]);
        return true;
    }

    struct AudioPacketHeader {
        uint8_t format = kAudioFormatS16LE;
        uint8_t channels = 2;
        uint32_t sample_rate = 48000;
        uint32_t device_id = 0;
        bool persistent_id = false; // device_id stays the same when the sender restarts
        std::string device_name;
        uint32_t seq = 0;
        uint64_t timestamp_us = 0;
        uint32_t frame_count = 0;
    };

    namespace audio_offsets {
        constexpr size_t kMagic = 0;
        constexpr size_t kVersion = 4;
        constexpr size_t kFormat = 5;
        constexpr size_t kChannels = 6;
        constexpr size_t kFlags = 7; // zero in packets from older senders
        constexpr size_t kSampleRate = 8;
        constexpr size_t kDeviceId = 12;
        constexpr size_t kName = 16;
        constexpr size_t kSeq = 48;
        constexpr size_t kTimestampUs = 52;
        constexpr size_t kFrameCount = 60;
        constexpr size_t kHeaderSize = 64;
    }

    inline size_t AudioPayloadBytes(uint8_t format, uint32_t frame_count, uint8_t channels) {
        size_t sample_size = (format == kAudioFormatS16LE) ? sizeof(int16_t) : sizeof(float);
        return (size_t)frame_count * channels * sample_size;
    }

    inline bool EncodeAudioPacketInto(uint8_t* out_buf, size_t buf_cap,
        const AudioPacketHeader& h, const float* samples, size_t* out_len, const PacketKey* key = nullptr) {
        using namespace audio_offsets;
        if (h.format != kAudioFormatF32 && h.format != kAudioFormatS16LE) return false;
        if (h.channels == 0 || h.channels > 8) return false;

        size_t payload_bytes = AudioPayloadBytes(h.format, h.frame_count, h.channels);
        const size_t signed_bytes = kHeaderSize + payload_bytes;
        const size_t total = signed_bytes + (key ? kAuthTagBytes : 0);
        if (total > buf_cap) return false;

        out_buf[0] = 'A'; out_buf[1] = 'R'; out_buf[2] = 'A'; out_buf[3] = 'U';
        out_buf[kVersion] = kProtocolVersion;
        out_buf[kFormat] = h.format;
        out_buf[kChannels] = h.channels;
        out_buf[kFlags] = uint8_t((h.persistent_id ? kAudioFlagPersistentId : 0) | (key ? kAudioFlagSigned : 0));
        detail::WriteU32(&out_buf[kSampleRate], h.sample_rate);
        detail::WriteU32(&out_buf[kDeviceId], h.device_id);
        detail::WriteName(&out_buf[kName], h.device_name);
        detail::WriteU32(&out_buf[kSeq], h.seq);
        detail::WriteU64(&out_buf[kTimestampUs], h.timestamp_us);
        detail::WriteU32(&out_buf[kFrameCount], h.frame_count);

        size_t sample_count = (size_t)h.frame_count * h.channels;
        if (sample_count > 0 && samples != nullptr) {
            if (h.format == kAudioFormatS16LE) {
                uint8_t* dst = &out_buf[kHeaderSize];
                for (size_t i = 0; i < sample_count; ++i) {
                    float raw = std::isfinite(samples[i]) ? samples[i] : 0.0f;
                    float s = std::clamp(raw, -1.0f, 1.0f);
                    int32_t q = static_cast<int32_t>(s * 32767.0f + (s >= 0.0f ? 0.5f : -0.5f));
                    q = std::clamp(q, -32768, 32767);
                    detail::WriteS16LE(dst + i * 2, static_cast<int16_t>(q));
                }
            } else {
                uint8_t* dst = &out_buf[kHeaderSize];
                for (size_t i = 0; i < sample_count; ++i) {
                    detail::WriteF32LE(dst + i * 4, samples[i]);
                }
            }
        }

        if (key) key->WriteTag(out_buf, signed_bytes, &out_buf[signed_bytes]);
        if (out_len) *out_len = total;
        return true;
    }

    inline std::vector<uint8_t> EncodeAudioPacket(const AudioPacketHeader& h, const float* samples,
        const PacketKey* key = nullptr) {
        size_t total = audio_offsets::kHeaderSize + AudioPayloadBytes(h.format, h.frame_count, h.channels)
            + (key ? kAuthTagBytes : 0);
        std::vector<uint8_t> buf(total);
        size_t written = 0;
        if (!EncodeAudioPacketInto(buf.data(), buf.size(), h, samples, &written, key)) return {};
        buf.resize(written);
        return buf;
    }

    enum class SignatureCheck { NotSigned, Valid, Invalid };

    // `data` must have passed DecodeAudioPacket.
    inline SignatureCheck CheckAudioSignature(const uint8_t* data, size_t len, const PacketKey& key) {
        if ((data[audio_offsets::kFlags] & kAudioFlagSigned) == 0) return SignatureCheck::NotSigned;
        const size_t signed_bytes = len - kAuthTagBytes;
        return key.CheckTag(data, signed_bytes, data + signed_bytes) ? SignatureCheck::Valid : SignatureCheck::Invalid;
    }

    // Does not check the signature of a signed packet.
    inline bool DecodeAudioPacket(const uint8_t* data, size_t len, AudioPacketHeader* out,
        float* out_samples, size_t max_sample_count, size_t* out_sample_count) {
        using namespace audio_offsets;
        if (len < kHeaderSize) return false;
        if (data[0] != 'A' || data[1] != 'R' || data[2] != 'A' || data[3] != 'U') return false;
        if (data[kVersion] != kProtocolVersion) return false;

        out->format = data[kFormat];
        out->channels = data[kChannels];
        out->sample_rate = detail::ReadU32(&data[kSampleRate]);
        out->device_id = detail::ReadU32(&data[kDeviceId]);
        out->persistent_id = (data[kFlags] & kAudioFlagPersistentId) != 0;
        out->device_name = detail::ReadName(&data[kName]);
        out->seq = detail::ReadU32(&data[kSeq]);
        out->timestamp_us = detail::ReadU64(&data[kTimestampUs]);
        out->frame_count = detail::ReadU32(&data[kFrameCount]);

        if (out->format != kAudioFormatF32 && out->format != kAudioFormatS16LE) return false;
        if (out->channels == 0 || out->channels > 8) return false;

        size_t sample_count = (size_t)out->frame_count * out->channels;
        if (sample_count > max_sample_count) return false;

        size_t expected_payload = AudioPayloadBytes(out->format, out->frame_count, out->channels);
        const size_t tag_bytes = (data[kFlags] & kAudioFlagSigned) != 0 ? kAuthTagBytes : 0;
        if (len != kHeaderSize + expected_payload + tag_bytes) return false;

        const uint8_t* src = &data[kHeaderSize];
        if (out->format == kAudioFormatS16LE) {
            constexpr float kInv32768 = 1.0f / 32768.0f;
            for (size_t i = 0; i < sample_count; ++i) {
                out_samples[i] = static_cast<float>(detail::ReadS16LE(src + i * 2)) * kInv32768;
            }
        } else {
            for (size_t i = 0; i < sample_count; ++i) {
                float s = detail::ReadF32LE(src + i * 4);
                out_samples[i] = std::isfinite(s) ? s : 0.0f;
            }
        }

        if (out_sample_count) *out_sample_count = sample_count;
        return true;
    }

}
