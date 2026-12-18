import AVFoundation
import Combine
import Network
import UIKit

final class AudioStreamer: NSObject, ObservableObject {
    enum State: String {
        case idle, searching, connected, streaming, error
    }

    @Published private(set) var state: State = .idle
    @Published private(set) var receiverName: String = ""
    @Published private(set) var statusMessage: String = "Not started"

    private let engine = AVAudioEngine()
    private var converter: AVAudioConverter?
    private let connectionLock = NSLock()
    private var connection: NWConnection?
    private let discovery = DiscoveryClient()

    private let deviceId = UInt32.random(in: 1...0xFFFF_FFFE)
    private var deviceName: String { UIDevice.current.name }
    private var seq: UInt32 = 0
    private let startTime = Date()
    private var pendingSamples: [Float] = []

    private let channels: UInt8 = 2
    private let sampleRate: Double = 48000

    func start() {
        guard state == .idle || state == .error else { return }
        requestMicPermissionThenStart()
    }

    func stop() {
        engine.inputNode.removeTap(onBus: 0)
        if engine.isRunning { engine.stop() }
        connectionLock.lock()
        let conn = connection
        connection = nil
        connectionLock.unlock()
        conn?.cancel()
        discovery.stop()
        pendingSamples.removeAll(keepingCapacity: false)
        state = .idle
        statusMessage = "Stopped"
    }

    private func requestMicPermissionThenStart() {
        AVAudioSession.sharedInstance().requestRecordPermission { [weak self] granted in
            DispatchQueue.main.async {
                guard let self = self else { return }
                guard granted else {
                    self.state = .error
                    self.statusMessage = "Microphone permission denied - enable it in Settings"
                    return
                }
                self.beginCaptureAndDiscovery()
            }
        }
    }

    private func beginCaptureAndDiscovery() {
        do {
            try startCapture()
        } catch {
            state = .error
            statusMessage = "Audio setup failed: \(error.localizedDescription)"
            return
        }

        state = .searching
        statusMessage = "Looking for a receiver on the LAN\u{2026}"
        discovery.onFound = { [weak self] ip, port, name in
            DispatchQueue.main.async {
                self?.connectToReceiver(ip: ip, port: port, name: name)
            }
        }
        discovery.start()
    }

    private func connectToReceiver(ip: String, port: UInt16, name: String) {
        guard let nwPort = NWEndpoint.Port(rawValue: port) else { return }
        let conn = NWConnection(host: NWEndpoint.Host(ip), port: nwPort, using: .udp)
        conn.start(queue: .global(qos: .userInitiated))
        connectionLock.lock()
        connection = conn
        connectionLock.unlock()
        receiverName = name
        state = .streaming
        statusMessage = "Streaming to \(name) (\(ip))"
    }

    private func startCapture() throws {
        pendingSamples.removeAll(keepingCapacity: false)
        let session = AVAudioSession.sharedInstance()
        try session.setCategory(.record, mode: .measurement, options: [])
        try session.setPreferredSampleRate(sampleRate)
        try session.setPreferredIOBufferDuration(0.005)
        try session.setActive(true)

        engine.prepare()
        let inputNode = engine.inputNode
        let inputFormat = inputNode.inputFormat(forBus: 0)

        guard let outputFormat = AVAudioFormat(commonFormat: .pcmFormatFloat32,
                                                sampleRate: sampleRate,
                                                channels: AVAudioChannelCount(channels),
                                                interleaved: false) else {
            throw NSError(domain: "AudioStreamer", code: 1,
                           userInfo: [NSLocalizedDescriptionKey: "Could not create target audio format"])
        }
        guard let converter = AVAudioConverter(from: inputFormat, to: outputFormat) else {
            throw NSError(domain: "AudioStreamer", code: 2,
                           userInfo: [NSLocalizedDescriptionKey: "Could not create audio converter"])
        }
        self.converter = converter

        inputNode.installTap(onBus: 0, bufferSize: 1024, format: inputFormat) { [weak self] buffer, _ in
            self?.handleCaptured(buffer: buffer, inputFormat: inputFormat, outputFormat: outputFormat)
        }

        try engine.start()
    }

    private func handleCaptured(buffer: AVAudioPCMBuffer, inputFormat: AVAudioFormat, outputFormat: AVAudioFormat) {
        guard let converter = converter else { return }

        let ratio = outputFormat.sampleRate / inputFormat.sampleRate
        let outCapacity = AVAudioFrameCount(Double(buffer.frameLength) * ratio) + 16
        guard let converted = AVAudioPCMBuffer(pcmFormat: outputFormat, frameCapacity: outCapacity) else { return }

        var consumed = false
        var conversionError: NSError?
        converter.convert(to: converted, error: &conversionError) { _, outStatus in
            if consumed {
                outStatus.pointee = .noDataNow
                return nil
            }
            consumed = true
            outStatus.pointee = .haveData
            return buffer
        }
        guard conversionError == nil, let channelData = converted.floatChannelData else { return }

        let frameCount = Int(converted.frameLength)
        guard frameCount > 0 else { return }
        let left = channelData[0]
        let right = channelData[1]

        var interleaved = [Float](repeating: 0, count: frameCount * Int(channels))
        for i in 0..<frameCount {
            interleaved[2 * i] = left[i]
            interleaved[2 * i + 1] = right[i]
        }
        appendAndFlush(interleaved)
    }

    private func appendAndFlush(_ samples: [Float]) {
        pendingSamples.append(contentsOf: samples)

        let chunkFloats = WireProtocol.maxPacketFrames * Int(channels)
        var offset = 0
        while pendingSamples.count - offset >= chunkFloats {
            sendChunk(from: pendingSamples, offset: offset, frameCount: WireProtocol.maxPacketFrames)
            offset += chunkFloats
        }
        if offset > 0 {
            pendingSamples.removeFirst(offset)
        }
    }

    private func sendChunk(from samples: [Float], offset: Int, frameCount: Int) {
        connectionLock.lock()
        let conn = connection
        connectionLock.unlock()
        guard let connection = conn else { return }

        let micros = UInt64(Date().timeIntervalSince(startTime) * 1_000_000)
        let packet = WireProtocol.buildAudioPacket(
            deviceId: deviceId, deviceName: deviceName, seq: seq, timestampUs: micros,
            sampleRate: UInt32(sampleRate), channels: channels,
            format: WireProtocol.audioFormatS16LE,
            samples: samples, offset: offset, frameCount: frameCount)
        seq = seq &+ 1
        connection.send(content: packet, completion: .contentProcessed { _ in })
    }
}
