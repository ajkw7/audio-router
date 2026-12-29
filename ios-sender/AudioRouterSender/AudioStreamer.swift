import AVFoundation
import Combine
import CryptoKit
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
    private var packetKey: SymmetricKey? // guarded by connectionLock
    // Receivers refuse an earlier time, so this is also kept across launches: the clock may be set back.
    private var signedClock = SignedClock(
        last: (UserDefaults.standard.object(forKey: AudioStreamer.signedUntilDefault) as? NSNumber)?.uint64Value ?? 0)
    private let discovery = DiscoveryClient()

    // Kept across launches, so a receiver that already uses this phone reconnects by itself.
    private let deviceId: UInt32 = {
        let key = "senderDeviceId"
        if let saved = (UserDefaults.standard.object(forKey: key) as? NSNumber)?.uint32Value, saved != 0 {
            return saved
        }
        let id = UInt32.random(in: 1...0xFFFF_FFFE)
        UserDefaults.standard.set(NSNumber(value: id), forKey: key)
        return id
    }()
    private var deviceName: String { UIDevice.current.name }
    private var seq: UInt32 = 0
    private let startTime = Date()
    // Guards converter, pendingSamples and pacer, which the tap thread and the send timer use
    private let captureLock = NSLock()
    private var pendingSamples: [Float] = []
    private var pacer = PacketPacer(packetDuration: Double(WireProtocol.maxPacketFrames) / 48000)
    private var sendTimer: DispatchSourceTimer?
    private let sendQueue = DispatchQueue(label: "AudioRouterSender.send", qos: .userInteractive)
    private var startRequest = 0 // only the latest start may go on once the permission is known
    private var interrupted = false
    private var interruptionObserver: NSObjectProtocol?
    private var routeChangeObserver: NSObjectProtocol?

    override init() {
        super.init()
        if let saved = UserDefaults.standard.string(forKey: Self.lanKeyDefault) { usePassword(saved) }
    }

    private static let lanKeyDefault = "lanKey"
    private static let signedUntilDefault = "signedUntilUs"

    /// Signs the audio from now on, or no longer if the key is empty.
    func setLanKey(_ password: String) {
        guard password.isEmpty || password.utf8.count >= WireProtocol.minLanKeyLength else {
            statusMessage = "The LAN key needs at least \(WireProtocol.minLanKeyLength) characters"
            return
        }
        UserDefaults.standard.set(password.isEmpty ? nil : password, forKey: Self.lanKeyDefault)
        usePassword(password)
        statusMessage = password.isEmpty ? "LAN key removed" : "LAN key set"
    }

    private func usePassword(_ password: String) {
        let key = password.isEmpty ? nil : WireProtocol.packetKey(fromPassword: password)
        connectionLock.lock()
        packetKey = key
        connectionLock.unlock()
    }

    deinit {
        removeAudioNotifications()
    }

    private let channels: UInt8 = 2
    private let sampleRate: Double = 48000

    func start() {
        guard state == .idle || state == .error else { return }
        requestMicPermissionThenStart(manualIP: nil)
    }

    func startManual(ip: String, port: UInt16 = WireProtocol.defaultAudioPort) {
        guard let address = WireProtocol.receiverAddress(ip) else {
            statusMessage = "Enter the receiver's IPv4 address, for example 192.168.1.50"
            return
        }
        if state == .streaming || state == .searching {
            discovery.stop()
            connectToReceiver(ip: address, port: port, name: address)
            return
        }
        requestMicPermissionThenStart(manualIP: (address, port))
    }

    func stop() {
        tearDown()
        state = .idle
        statusMessage = "Stopped"
    }

    private func fail(_ message: String) {
        tearDown()
        state = .error
        statusMessage = message
    }

    private func tearDown() {
        startRequest += 1
        interrupted = false
        removeAudioNotifications()
        engine.inputNode.removeTap(onBus: 0)
        if engine.isRunning { engine.stop() }
        sendTimer?.cancel()
        sendTimer = nil
        connectionLock.lock()
        let conn = connection
        connection = nil
        connectionLock.unlock()
        conn?.cancel()
        discovery.stop()
        captureLock.lock()
        pendingSamples.removeAll(keepingCapacity: false)
        captureLock.unlock()
        receiverName = ""
    }

    private func requestMicPermissionThenStart(manualIP: (String, UInt16)?) {
        startRequest += 1
        let request = startRequest
        let handleResult: (Bool) -> Void = { [weak self] granted in
            DispatchQueue.main.async {
                guard let self = self, request == self.startRequest else { return }
                guard granted else {
                    self.fail("Microphone permission denied - enable it in Settings")
                    return
                }
                if let (ip, port) = manualIP {
                    self.beginCaptureAndConnectManual(ip: ip, port: port)
                } else {
                    self.beginCaptureAndDiscovery()
                }
            }
        }
        if #available(iOS 17.0, *) {
            AVAudioApplication.requestRecordPermission(completionHandler: handleResult)
        } else {
            AVAudioSession.sharedInstance().requestRecordPermission(handleResult)
        }
    }

    private func beginCaptureAndConnectManual(ip: String, port: UInt16) {
        do {
            try startCapture()
        } catch {
            fail("Audio setup failed: \(error.localizedDescription)")
            return
        }
        connectToReceiver(ip: ip, port: port, name: ip)
    }

    private func beginCaptureAndDiscovery() {
        do {
            try startCapture()
        } catch {
            fail("Audio setup failed: \(error.localizedDescription)")
            return
        }

        state = .searching
        statusMessage = "Looking for a receiver on the LAN\u{2026}"
        discovery.onFound = { [weak self] ip, port, name in
            DispatchQueue.main.async {
                // It may have been stopped, or connected by hand, in the meantime.
                guard let self = self, self.state == .searching else { return }
                self.connectToReceiver(ip: ip, port: port, name: name)
            }
        }
        discovery.onWaiting = { [weak self] message in
            DispatchQueue.main.async {
                guard let self = self, self.state == .searching else { return }
                self.statusMessage = "Cannot search yet: \(message). Check that local network access is allowed in Settings."
            }
        }
        discovery.onError = { [weak self] message in
            DispatchQueue.main.async {
                guard let self = self, self.state == .searching else { return }
                self.fail("Discovery failed: \(message)")
            }
        }
        discovery.start()
    }

    private func connectToReceiver(ip: String, port: UInt16, name: String) {
        guard let nwPort = NWEndpoint.Port(rawValue: port) else { return }
        let conn = NWConnection(host: NWEndpoint.Host(ip), port: nwPort, using: .udp)
        conn.start(queue: .global(qos: .userInitiated))
        connectionLock.lock()
        let previous = connection
        connection = conn
        connectionLock.unlock()
        previous?.cancel()
        receiverName = name
        state = .streaming
        statusMessage = "Streaming to \(name) (\(ip))"
    }

    // Also restarts a running capture. A second tap on the same bus would crash.
    private func startCapture() throws {
        engine.inputNode.removeTap(onBus: 0)
        if engine.isRunning { engine.stop() }
        let session = AVAudioSession.sharedInstance()
        try session.setCategory(.record, mode: .measurement, options: [])
        try session.setPreferredSampleRate(sampleRate)
        try session.setPreferredIOBufferDuration(0.005)
        try session.setActive(true)

        engine.prepare()
        let inputNode = engine.inputNode
        let inputFormat = inputNode.inputFormat(forBus: 0)
        // Without an input device the format is empty, and installing a tap with it would crash.
        guard inputFormat.sampleRate > 0, inputFormat.channelCount > 0 else {
            throw NSError(domain: "AudioStreamer", code: 3,
                           userInfo: [NSLocalizedDescriptionKey: "No microphone is available"])
        }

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
        captureLock.lock()
        self.converter = converter
        pendingSamples.removeAll(keepingCapacity: false)
        captureLock.unlock()

        inputNode.installTap(onBus: 0, bufferSize: 1024, format: inputFormat) { [weak self] buffer, _ in
            self?.handleCaptured(buffer: buffer, inputFormat: inputFormat, outputFormat: outputFormat)
        }

        try engine.start()
        startSendTimer()
        installAudioNotifications()
    }

    private func startSendTimer() {
        sendTimer?.cancel()
        let timer = DispatchSource.makeTimerSource(flags: .strict, queue: sendQueue)
        timer.schedule(deadline: .now(), repeating: .milliseconds(5), leeway: .milliseconds(1))
        timer.setEventHandler { [weak self] in
            guard let self = self else { return }
            self.captureLock.lock()
            defer { self.captureLock.unlock() }
            self.sendDue()
        }
        timer.activate()
        sendTimer = timer
    }

    private func installAudioNotifications() {
        removeAudioNotifications()
        let center = NotificationCenter.default
        interruptionObserver = center.addObserver(
            forName: AVAudioSession.interruptionNotification,
            object: AVAudioSession.sharedInstance(),
            queue: .main
        ) { [weak self] note in
            self?.handleInterruption(note)
        }
        routeChangeObserver = center.addObserver(
            forName: AVAudioSession.routeChangeNotification,
            object: AVAudioSession.sharedInstance(),
            queue: .main
        ) { [weak self] note in
            self?.handleRouteChange(note)
        }
    }

    private func removeAudioNotifications() {
        let center = NotificationCenter.default
        if let obs = interruptionObserver {
            center.removeObserver(obs)
            interruptionObserver = nil
        }
        if let obs = routeChangeObserver {
            center.removeObserver(obs)
            routeChangeObserver = nil
        }
    }

    private func handleInterruption(_ note: Notification) {
        guard let info = note.userInfo,
              let rawType = info[AVAudioSessionInterruptionTypeKey] as? UInt,
              let type = AVAudioSession.InterruptionType(rawValue: rawType) else { return }
        // Only a stream that is running is paused and resumed.
        guard state == .streaming || state == .searching else { return }
        switch type {
        case .began:
            interrupted = true
            if engine.isRunning { engine.pause() }
            statusMessage = "Audio interrupted"
        case .ended:
            interrupted = false
            restartCapture(orFail: "Resume failed")
        @unknown default:
            break
        }
    }

    private func handleRouteChange(_ note: Notification) {
        // During an interruption the session cannot be activated. The end of it restarts the capture.
        guard state == .streaming || state == .searching, !interrupted else { return }
        let rawReason = note.userInfo?[AVAudioSessionRouteChangeReasonKey] as? UInt ?? 0
        switch AVAudioSession.RouteChangeReason(rawValue: rawReason) {
        case .newDeviceAvailable, .oldDeviceUnavailable:
            break
        default:
            // Starting the capture causes route changes itself. Act only if the engine has stopped.
            guard !engine.isRunning else { return }
        }
        restartCapture(orFail: "Route change failed")
    }

    private func restartCapture(orFail reason: String) {
        do {
            try startCapture()
            statusMessage = state == .searching
                ? "Looking for a receiver on the LAN\u{2026}"
                : "Streaming to \(receiverName)"
        } catch {
            fail("\(reason): \(error.localizedDescription)")
        }
    }

    private func handleCaptured(buffer: AVAudioPCMBuffer, inputFormat: AVAudioFormat, outputFormat: AVAudioFormat) {
        captureLock.lock()
        defer { captureLock.unlock() }
        // A last buffer from before a route change does not fit the new converter.
        guard let converter = converter, converter.inputFormat == buffer.format else { return }

        let ratio = outputFormat.sampleRate / inputFormat.sampleRate
        let outCapacity = AVAudioFrameCount(Double(buffer.frameLength) * ratio) + 16
        guard let converted = AVAudioPCMBuffer(pcmFormat: outputFormat, frameCapacity: outCapacity) else { return }

        var consumed = false
        var conversionError: NSError?
        let status = converter.convert(to: converted, error: &conversionError) { _, outStatus in
            if consumed {
                outStatus.pointee = .noDataNow
                return nil
            }
            consumed = true
            outStatus.pointee = .haveData
            return buffer
        }
        guard status != .error,
              conversionError == nil,
              converted.format.channelCount >= 2,
              let channelData = converted.floatChannelData else { return }

        let frameCount = Int(converted.frameLength)
        guard frameCount > 0 else { return }
        let left = channelData[0]
        let right = channelData[1]

        var interleaved = [Float](repeating: 0, count: frameCount * Int(channels))
        for i in 0..<frameCount {
            interleaved[2 * i] = left[i]
            interleaved[2 * i + 1] = right[i]
        }
        pendingSamples.append(contentsOf: interleaved)
        sendDue()
    }

    // Needs captureLock. The tap delivers some 100 ms at once (documented: 100 to 400 ms), which is
    // more than receivers buffer, so the packets are spread over the time until the next delivery.
    private func sendDue() {
        let chunkFloats = WireProtocol.maxPacketFrames * Int(channels)
        let now = Double(DispatchTime.now().uptimeNanoseconds) / 1e9
        var offset = 0
        for _ in 0..<pacer.due(now: now, queued: pendingSamples.count / chunkFloats) {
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
        let key = packetKey
        connectionLock.unlock()
        guard let connection = conn else { return }

        var micros = UInt64(Date().timeIntervalSince(startTime) * 1_000_000)
        if key != nil {
            micros = signedClock.next(now: UInt64(Date().timeIntervalSince1970 * 1_000_000))
            if let until = signedClock.takeValueToSave() {
                UserDefaults.standard.set(NSNumber(value: until), forKey: Self.signedUntilDefault)
            }
        }
        let packet = WireProtocol.buildAudioPacket(
            deviceId: deviceId, deviceName: deviceName, seq: seq, timestampUs: micros,
            sampleRate: UInt32(sampleRate), channels: channels,
            format: WireProtocol.audioFormatS16LE,
            samples: samples, offset: offset, frameCount: frameCount, key: key)
        seq = seq &+ 1
        connection.send(content: packet, completion: .contentProcessed { _ in })
    }
}
