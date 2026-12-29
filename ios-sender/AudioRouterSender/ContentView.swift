import Combine
import SwiftUI
import WebKit

struct ContentView: View {
    @StateObject private var streamer = AudioStreamer()

    var body: some View {
        WebViewContainer(streamer: streamer)
            .ignoresSafeArea()
            .onAppear { streamer.start() }
    }
}

struct WebViewContainer: UIViewRepresentable {
    @ObservedObject var streamer: AudioStreamer

    func makeCoordinator() -> Coordinator {
        Coordinator(streamer: streamer)
    }

    func makeUIView(context: Context) -> WKWebView {
        let contentController = WKUserContentController()
        contentController.add(context.coordinator, name: "native")
        let config = WKWebViewConfiguration()
        config.userContentController = contentController

        let webView = WKWebView(frame: .zero, configuration: config)
        webView.navigationDelegate = context.coordinator
        webView.isOpaque = false
        webView.backgroundColor = UIColor(red: 0x16 / 255, green: 0x15 / 255, blue: 0x1C / 255, alpha: 1)
        context.coordinator.webView = webView

        if let url = Bundle.main.url(forResource: "ui", withExtension: "html") {
            webView.loadFileURL(url, allowingReadAccessTo: url.deletingLastPathComponent())
        }
        return webView
    }

    func updateUIView(_ webView: WKWebView, context: Context) {
        context.coordinator.pushState()
    }

    final class Coordinator: NSObject, WKScriptMessageHandler, WKNavigationDelegate {
        let streamer: AudioStreamer
        weak var webView: WKWebView?
        private var cancellable: AnyCancellable?

        init(streamer: AudioStreamer) {
            self.streamer = streamer
            super.init()
            cancellable = streamer.$state
                .combineLatest(streamer.$statusMessage, streamer.$receiverName)
                .sink { [weak self] _ in self?.pushState() }
        }

        // Before this the page has no updateStatus, and anything pushed to it is lost.
        func webView(_ webView: WKWebView, didFinish navigation: WKNavigation!) {
            pushState()
        }

        func pushState() {
            let payload: [String: String] = [
                "state": streamer.state.rawValue,
                "message": streamer.statusMessage,
                "receiverName": streamer.receiverName,
            ]
            guard let data = try? JSONSerialization.data(withJSONObject: payload),
                  let json = String(data: data, encoding: .utf8) else { return }
            webView?.evaluateJavaScript("window.updateStatus && window.updateStatus(\(json));")
        }

        func userContentController(_ userContentController: WKUserContentController,
                                    didReceive message: WKScriptMessage) {
            guard let body = message.body as? [String: Any],
                  let action = body["action"] as? String else { return }
            switch action {
            case "toggle":
                if streamer.state == .idle || streamer.state == .error {
                    streamer.start()
                } else {
                    streamer.stop()
                }
            case "connectManual":
                if let ip = body["ip"] as? String {
                    streamer.startManual(ip: ip)
                }
            case "setLanKey":
                if let key = body["key"] as? String {
                    streamer.setLanKey(key)
                }
            default:
                break
            }
        }
    }
}
