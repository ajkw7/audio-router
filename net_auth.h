#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>

// Signs LAN audio packets with a key that both sides know. This proves where a packet comes from;
// the audio itself is not encrypted.
namespace net {

    class Sha256 {
    public:
        using Digest = std::array<uint8_t, 32>;

        void Update(const uint8_t* data, size_t len) {
            total_ += len;
            while (len > 0) {
                const size_t n = std::min(len, block_.size() - used_);
                std::memcpy(block_.data() + used_, data, n);
                used_ += n;
                data += n;
                len -= n;
                if (used_ == block_.size()) {
                    Compress();
                    used_ = 0;
                }
            }
        }

        Digest Finish() {
            const uint64_t bits = total_ * 8;
            const uint8_t one = 0x80, zero = 0;
            Update(&one, 1);
            while (used_ != 56) Update(&zero, 1);
            uint8_t length[8];
            for (int i = 0; i < 8; ++i) length[i] = uint8_t(bits >> (56 - 8 * i));
            Update(length, sizeof(length));
            Digest out{};
            for (size_t i = 0; i < out.size(); ++i) out[i] = uint8_t(state_[i / 4] >> (24 - 8 * (i % 4)));
            return out;
        }

    private:
        void Compress() {
            static constexpr uint32_t k[64] = {
                0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
                0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
                0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
                0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
                0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
                0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
                0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
                0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
            };
            uint32_t w[64];
            for (size_t i = 0; i < 16; ++i) {
                w[i] = (uint32_t(block_[4 * i]) << 24) | (uint32_t(block_[4 * i + 1]) << 16) |
                       (uint32_t(block_[4 * i + 2]) << 8) | uint32_t(block_[4 * i + 3]);
            }
            for (size_t i = 16; i < 64; ++i) {
                const uint32_t s0 = std::rotr(w[i - 15], 7) ^ std::rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
                const uint32_t s1 = std::rotr(w[i - 2], 17) ^ std::rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
                w[i] = w[i - 16] + s0 + w[i - 7] + s1;
            }
            auto [a, b, c, d, e, f, g, h] = state_;
            for (size_t i = 0; i < 64; ++i) {
                const uint32_t s1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
                const uint32_t t1 = h + s1 + ((e & f) ^ (~e & g)) + k[i] + w[i];
                const uint32_t s0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
                const uint32_t t2 = s0 + ((a & b) ^ (a & c) ^ (b & c));
                h = g; g = f; f = e; e = d + t1;
                d = c; c = b; b = a; a = t1 + t2;
            }
            const std::array<uint32_t, 8> add{ a, b, c, d, e, f, g, h };
            for (size_t i = 0; i < 8; ++i) state_[i] += add[i];
        }

        std::array<uint32_t, 8> state_{ 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
            0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
        std::array<uint8_t, 64> block_{};
        size_t used_ = 0;
        uint64_t total_ = 0;
    };

    class HmacSha256 {
    public:
        HmacSha256(const uint8_t* key, size_t len) {
            std::array<uint8_t, 64> pad{};
            if (len > pad.size()) {
                Sha256 hash;
                hash.Update(key, len);
                const auto digest = hash.Finish();
                std::copy(digest.begin(), digest.end(), pad.begin());
            } else if (len > 0) {
                std::memcpy(pad.data(), key, len);
            }
            for (auto& b : pad) b ^= 0x36;
            inner_.Update(pad.data(), pad.size());
            for (auto& b : pad) b ^= 0x36 ^ 0x5c;
            outer_.Update(pad.data(), pad.size());
        }

        Sha256::Digest Sign(const uint8_t* data, size_t len) const {
            Sha256 inner = inner_;
            inner.Update(data, len);
            const auto digest = inner.Finish();
            Sha256 outer = outer_;
            outer.Update(digest.data(), digest.size());
            return outer.Finish();
        }

    private:
        Sha256 inner_;
        Sha256 outer_;
    };

    // The first 32 bytes of PBKDF2-HMAC-SHA-256.
    inline Sha256::Digest Pbkdf2Sha256(const std::string& password, const std::string& salt, uint32_t rounds) {
        const HmacSha256 mac(reinterpret_cast<const uint8_t*>(password.data()), password.size());
        const std::string first = salt + std::string("\0\0\0\1", 4);
        auto u = mac.Sign(reinterpret_cast<const uint8_t*>(first.data()), first.size());
        auto out = u;
        for (uint32_t i = 1; i < rounds; ++i) {
            u = mac.Sign(u.data(), u.size());
            for (size_t k = 0; k < out.size(); ++k) out[k] ^= u[k];
        }
        return out;
    }

    constexpr size_t kAuthTagBytes = 16;
    constexpr size_t kMinLanKeyLen = 8;

    class PacketKey {
    public:
        explicit PacketKey(const Sha256::Digest& key) : mac_(key.data(), key.size()) {}

        // The iOS sender derives the same key, so none of this can change. Slow on purpose: someone
        // who recorded packets could otherwise try many passwords quickly.
        static std::shared_ptr<const PacketKey> FromPassword(const std::string& password) {
            return std::make_shared<const PacketKey>(Pbkdf2Sha256(password, "AudioRouter LAN key v1", 100'000));
        }

        void WriteTag(const uint8_t* data, size_t len, uint8_t* tag_out) const {
            const auto digest = mac_.Sign(data, len);
            std::copy_n(digest.begin(), kAuthTagBytes, tag_out);
        }

        bool CheckTag(const uint8_t* data, size_t len, const uint8_t* tag) const {
            const auto digest = mac_.Sign(data, len);
            // Looks at all bytes, so the time taken does not tell how many were right.
            uint8_t diff = 0;
            for (size_t i = 0; i < kAuthTagBytes; ++i) diff |= uint8_t(digest[i] ^ tag[i]);
            return diff == 0;
        }

    private:
        HmacSha256 mac_;
    };

    // Refuses signed packets that were recorded and sent again. Signed packets carry the time at
    // which they were sent, and that has to be recent and later than in the packet before.
    class ReplayGuard {
    public:
        static constexpr uint64_t kMaxClockDifferenceUs = 5ull * 60 * 1'000'000;

        enum class Result { Fresh, Old, ClockDiffers };

        Result Check(uint64_t sent_us, uint64_t now_us) {
            const uint64_t difference = sent_us > now_us ? sent_us - now_us : now_us - sent_us;
            if (difference > kMaxClockDifferenceUs) return Result::ClockDiffers;
            if (sent_us <= last_us_) return Result::Old;
            last_us_ = sent_us;
            return Result::Fresh;
        }

    private:
        uint64_t last_us_ = 0;
    };

    // The time to sign the next packet with. Later than `last_us`, also when the clock was set back
    // since, but not so far ahead of the clock that receivers would refuse it for that.
    inline uint64_t NextSignedTime(uint64_t last_us, uint64_t now_us) {
        if (last_us > now_us && last_us - now_us >= ReplayGuard::kMaxClockDifferenceUs) return now_us;
        return std::max(last_us + 1, now_us);
    }

    // Tells a sender whose packets are all old, because its clock was set back, from single packets
    // that are late or doubled.
    class OldPacketRun {
    public:
        using TimePoint = std::chrono::steady_clock::time_point;
        static constexpr auto kReportAfter = std::chrono::seconds(3);
        static constexpr auto kMaxPause = std::chrono::seconds(1);

        // Call for each old packet. Returns true if there has been nothing else for a while.
        bool AddOld(TimePoint now) {
            if (!running_ || now - last_ > kMaxPause) first_ = now;
            running_ = true;
            last_ = now;
            return now - first_ >= kReportAfter;
        }
        void AddFresh() { running_ = false; }

    private:
        bool running_ = false;
        TimePoint first_{};
        TimePoint last_{};
    };

}
