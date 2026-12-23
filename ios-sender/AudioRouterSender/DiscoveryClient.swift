import Foundation
import Network

final class DiscoveryClient {
    private var listener: NWListener?
    private let stateLock = NSLock()
    private var activeConnections: [NWConnection] = []
    private var found = false

    var onFound: ((_ ip: String, _ audioPort: UInt16, _ receiverName: String) -> Void)?
    var onWaiting: ((_ message: String) -> Void)? // may still recover by itself
    var onError: ((_ message: String) -> Void)?

    func start() {
        stop()
        stateLock.lock()
        found = false
        stateLock.unlock()

        let params = NWParameters.udp
        params.allowLocalEndpointReuse = true
        guard let port = NWEndpoint.Port(rawValue: WireProtocol.discoveryPort) else { return }

        do {
            let listener = try NWListener(using: params, on: port)
            listener.stateUpdateHandler = { [weak self] newState in
                switch newState {
                case .waiting(let error): self?.onWaiting?(error.localizedDescription)
                case .failed(let error): self?.onError?(error.localizedDescription)
                default: break
                }
            }
            listener.newConnectionHandler = { [weak self] connection in
                self?.handle(connection)
            }
            stateLock.lock()
            self.listener = listener
            stateLock.unlock()
            listener.start(queue: .global(qos: .userInitiated))
        } catch {
            onError?(error.localizedDescription)
        }
    }

    func stop() {
        stateLock.lock()
        let oldListener = listener
        listener = nil
        let conns = activeConnections
        activeConnections.removeAll()
        stateLock.unlock()
        oldListener?.cancel()
        conns.forEach { $0.cancel() }
    }

    private func handle(_ connection: NWConnection) {
        stateLock.lock()
        activeConnections.append(connection)
        stateLock.unlock()
        connection.start(queue: .global(qos: .userInitiated))
        receiveNext(on: connection)
    }

    private func receiveNext(on connection: NWConnection) {
        connection.receiveMessage { [weak self] data, _, _, error in
            guard let self = self else { return }

            self.stateLock.lock()
            let alreadyFound = self.found
            if !alreadyFound, let data = data, let announce = WireProtocol.parseAnnounce(data) {
                self.found = true
                self.stateLock.unlock()
                let ip = Self.remoteIP(of: connection) ?? ""
                self.onFound?(ip, announce.audioPort, announce.receiverName)
                self.stop()
                return
            }
            self.stateLock.unlock()

            if error == nil, !alreadyFound {
                self.receiveNext(on: connection)
            }
        }
    }

    private static func remoteIP(of connection: NWConnection) -> String? {
        let endpoint = connection.currentPath?.remoteEndpoint ?? connection.endpoint
        guard case let .hostPort(host, _) = endpoint else { return nil }
        switch host {
        case .ipv4(let address):
            return address.debugDescription.split(separator: "%", maxSplits: 1).first.map(String.init)
        case .ipv6(let address):
            return address.debugDescription
        case .name(let hostname, _):
            return hostname
        @unknown default:
            return nil
        }
    }
}
