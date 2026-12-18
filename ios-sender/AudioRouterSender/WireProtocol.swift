import Foundation

enum WireProtocol {
    static let discoveryPort: UInt16 = 47990
    static let defaultAudioPort: UInt16 = 47991
    static let protocolVersion: UInt8 = 1
    static let audioFormatF32: UInt8 = 0
    static let audioFormatS16LE: UInt8 = 1
    static let deviceNameMaxLen = 32

    static let maxPacketFrames = 240

    struct AnnouncePacket {
        let receiverName: String
        let audioPort: UInt16
        let sampleRate: UInt32
        let channels: UInt8
    }

    private static func readU16BE(_ b: [UInt8], at offset: Int) -> UInt16 {
        (UInt16(b[offset]) << 8) | UInt16(b[offset + 1])
    }

    private static func readU32BE(_ b: [UInt8], at offset: Int) -> UInt32 {
        (UInt32(b[offset]) << 24) | (UInt32(b[offset + 1]) << 16)
            | (UInt32(b[offset + 2]) << 8) | UInt32(b[offset + 3])
    }

    private static func writeU32BE(_ v: UInt32) -> [UInt8] {
        [UInt8((v >> 24) & 0xFF), UInt8((v >> 16) & 0xFF), UInt8((v >> 8) & 0xFF), UInt8(v & 0xFF)]
    }

    private static func writeU64BE(_ v: UInt64) -> [UInt8] {
        (0..<8).map { i in UInt8((v >> UInt64(56 - 8 * i)) & 0xFF) }
    }

    private static func readName(_ b: [UInt8], at offset: Int, length: Int) -> String {
        var end = offset
        let limit = offset + length
        while end < limit, b[end] != 0 { end += 1 }
        return String(decoding: b[offset..<end], as: UTF8.self)
    }

    private static func nameField(_ s: String, length: Int = deviceNameMaxLen) -> [UInt8] {
        var bytes = Array(s.utf8.prefix(length - 1))
        bytes.append(contentsOf: repeatElement(UInt8(0), count: length - bytes.count))
        return bytes
    }

    static func parseAnnounce(_ data: Data) -> AnnouncePacket? {
        guard data.count >= 46 else { return nil }
        let b = [UInt8](data)
        guard b[0] == 0x41, b[1] == 0x52, b[2] == 0x44, b[3] == 0x41 else { return nil }
        guard b[4] == protocolVersion else { return nil }

        let channels = b[5]
        let audioPort = readU16BE(b, at: 8)
        let sampleRate = readU32BE(b, at: 10)
        let name = readName(b, at: 14, length: deviceNameMaxLen)
        return AnnouncePacket(receiverName: name, audioPort: audioPort, sampleRate: sampleRate, channels: channels)
    }

    static func buildAudioPacket(deviceId: UInt32, deviceName: String, seq: UInt32,
                                  timestampUs: UInt64, sampleRate: UInt32, channels: UInt8,
                                  format: UInt8 = audioFormatS16LE,
                                  samples: [Float], offset: Int, frameCount: Int) -> Data {
        let sampleCount = frameCount * Int(channels)
        let payloadBytes = sampleCount * (format == audioFormatS16LE ? 2 : 4)
        var packet = Data(capacity: 64 + payloadBytes)

        packet.append(contentsOf: [0x41, 0x52, 0x41, 0x55])
        packet.append(protocolVersion)
        packet.append(format)
        packet.append(channels)
        packet.append(0)
        packet.append(contentsOf: writeU32BE(sampleRate))
        packet.append(contentsOf: writeU32BE(deviceId))
        packet.append(contentsOf: nameField(deviceName))
        packet.append(contentsOf: writeU32BE(seq))
        packet.append(contentsOf: writeU64BE(timestampUs))
        packet.append(contentsOf: writeU32BE(UInt32(frameCount)))

        if format == audioFormatS16LE {
            for i in 0..<sampleCount {
                let raw = samples[offset + i].isFinite ? samples[offset + i] : 0.0
                let clamped = max(-1.0, min(1.0, raw))
                let scaled = Int32(clamped * 32767.0 + (clamped >= 0.0 ? 0.5 : -0.5))
                let q = Int16(max(-32768, min(32767, scaled)))
                var le = q.littleEndian
                withUnsafeBytes(of: &le) { packet.append(contentsOf: $0) }
            }
        } else {
            for i in 0..<sampleCount {
                var bits = samples[offset + i].bitPattern.littleEndian
                withUnsafeBytes(of: &bits) { packet.append(contentsOf: $0) }
            }
        }
        return packet
    }
}
