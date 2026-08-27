import Foundation
import Network

final class DiscoveryClient {
    private var listener: NWListener?
    private var activeConnections: [NWConnection] = []
    private var found = false

    var onFound: ((_ ip: String, _ audioPort: UInt16, _ receiverName: String) -> Void)?

    func start() {
        stop()
        found = false

        let params = NWParameters.udp
        params.allowLocalEndpointReuse = true
        guard let port = NWEndpoint.Port(rawValue: WireProtocol.discoveryPort) else { return }

        do {
            let listener = try NWListener(using: params, on: port)
            self.listener = listener
            listener.newConnectionHandler = { [weak self] connection in
                self?.handle(connection)
            }
            listener.start(queue: .global(qos: .userInitiated))
        } catch {
            print("[discovery] failed to start listener: \(error)")
        }
    }

    func stop() {
        listener?.cancel()
        listener = nil
        activeConnections.forEach { $0.cancel() }
        activeConnections.removeAll()
    }

    private func handle(_ connection: NWConnection) {
        activeConnections.append(connection)
        connection.start(queue: .global(qos: .userInitiated))
        receiveNext(on: connection)
    }

    private func receiveNext(on connection: NWConnection) {
        connection.receiveMessage { [weak self] data, _, _, error in
            guard let self = self else { return }

            if let data = data, !self.found, let announce = WireProtocol.parseAnnounce(data) {
                self.found = true
                let ip = Self.remoteIP(of: connection) ?? ""
                self.onFound?(ip, announce.audioPort, announce.receiverName)
                self.stop()
                return
            }

            if error == nil, !self.found {
                self.receiveNext(on: connection)
            }
        }
    }

    private static func remoteIP(of connection: NWConnection) -> String? {
        guard case let .hostPort(host, _) = connection.currentPath?.remoteEndpoint else { return nil }
        switch host {
        case .ipv4(let address): return "\(address)"
        case .ipv6(let address): return "\(address)"
        default: return nil
        }
    }
}
