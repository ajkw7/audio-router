#[cxx::bridge(namespace = "bridge")]
pub mod ffi {
    #[derive(Debug, Clone)]
    pub struct GraphPosition {
        pub key: String,
        pub x: f32,
        pub y: f32,
    }

    #[derive(Debug, Clone)]
    pub struct InitResult {
        pub ok: bool,
        pub status_text: String,
        pub view_mode: String,
        pub network_latency_ms: u32,
        pub network_running: bool,
        pub graph_positions: Vec<GraphPosition>,
    }

    #[derive(Debug, Clone)]
    pub struct InputItem {
        pub id: u32,
        pub kind: String,        // "physical" | "app" | "network"
        pub device_type: String, // "speaker" | "wired" | "bluetooth" | "unknown"
        pub name: String,
        pub volume: u32, // 0..=200
        pub muted: bool,
        pub peak_level: f32,
    }

    #[derive(Debug, Clone)]
    pub struct PendingSourceItem {
        pub id: i32,             // negative synthetic id
        pub kind: String,        // "physical" | "app" | "network"
        pub device_type: String, // "speaker" | "wired" | "bluetooth" | "unknown"
        pub name: String,
    }

    #[derive(Debug, Clone)]
    pub struct ChannelInputItem {
        pub input_id: u32,
        pub kind: String,
        pub device_type: String,
        pub name: String,
        pub volume: u32,
        pub muted: bool,
        pub available: bool, // false while its device, app or LAN sender is gone
    }

    // A saved route whose device, app or LAN sender has not been seen since AudioRouter started.
    #[derive(Debug, Clone)]
    pub struct AbsentRouteItem {
        pub id: u32,
        pub kind: String, // "physical" | "system" | "app" | "network" | "output"
        pub name: String,
    }

    #[derive(Debug, Clone)]
    pub struct ChannelRefItem {
        pub id: u32,
        pub name: String,
    }

    #[derive(Debug, Clone)]
    pub struct SourceOption {
        pub id: u32,
        pub kind: String,
        pub name: String,
    }

    #[derive(Debug, Clone)]
    pub struct ReceiverItem {
        pub label: String,
        pub ip: String,
        pub port: u16,
        pub active: bool,
        // "idle" | "connecting" | "streaming" | "unconfirmed" | "offline" | "error"
        pub state: String,
        pub detail: String, // explains any state that is not simply working
    }

    #[derive(Debug, Clone)]
    pub struct ChannelItem {
        pub id: u32,
        pub name: String,
        pub volume: u32,
        pub muted: bool,
        pub solo: bool,
        pub peak_level: f32,
        pub send_state: String,
        pub stream_count: u32,
        pub live_stream_count: u32, // streams whose receiver is known to be there
        pub inputs: Vec<ChannelInputItem>,
        pub absent_inputs: Vec<AbsentRouteItem>,
        pub absent_outputs: Vec<AbsentRouteItem>,
        pub available_sources: Vec<SourceOption>,
        pub channel_sources: Vec<ChannelRefItem>,
        pub available_channel_sources: Vec<ChannelRefItem>,
        pub receivers: Vec<ReceiverItem>,
    }

    #[derive(Debug, Clone)]
    pub struct OutputItem {
        pub id: u32,
        pub name: String,
        pub device_type: String, // "speaker" | "wired" | "bluetooth" | "unknown"
        pub running: bool,
        pub volume: u32,
        pub muted: bool,
        pub peak_level: f32,
        pub channels: Vec<ChannelRefItem>,
        pub available_channels: Vec<ChannelRefItem>,
    }

    #[derive(Debug, Clone)]
    pub struct VirtualCableInfo {
        pub installed: bool,
        pub active: bool,
        pub show_recheck: bool,
        pub title: String,
        pub description: String,
        pub status_label: String,
        pub primary_text: String,
    }

    #[derive(Debug, Clone)]
    pub struct BackendSnapshot {
        pub inputs: Vec<InputItem>,
        pub pending_sources: Vec<PendingSourceItem>,
        pub channels: Vec<ChannelItem>,
        pub outputs: Vec<OutputItem>,
        pub network_latency_ms: u32,
        pub network_running: bool,
        pub lan_key_set: bool,
        pub block_direct_audio: bool,
        pub blocked_session_count: u32,
        pub vcable: VirtualCableInfo,
    }

    #[derive(Debug, Clone)]
    pub struct PeakReading {
        pub id: u32,
        pub peak_level: f32,
    }

    #[derive(Debug, Clone)]
    pub struct StreamStatItem {
        pub input_id: u32,
        pub receiving: bool,
        pub loss_percent: f32, // over the last 10 seconds
        pub buffer_ms: f32,    // delay added by the receive buffer
    }

    #[derive(Debug, Clone)]
    pub struct PollResult {
        pub output_peaks: Vec<PeakReading>,
        pub channel_peaks: Vec<PeakReading>,
        pub input_peaks: Vec<PeakReading>,
        pub stream_stats: Vec<StreamStatItem>, // filled when poll_devices_and_receivers is set
        pub topology_changed: bool,
        pub sender_states_changed: bool,
        pub receivers_changed: bool,
        pub blocked_session_count: u32,
        pub refused_sender: String, // filled when poll_devices_and_receivers is set
        pub status_message: String,
    }

    #[derive(Debug, Clone)]
    pub struct ActionResult {
        pub ok: bool,
        pub dirty: bool,
        pub status_message: String,
    }

    unsafe extern "C++" {
        include!("bridge/audio_bridge.h");

        type AudioBackend;

        fn create_backend() -> UniquePtr<AudioBackend>;

        fn acquire_instance_lock() -> bool;
        fn show_already_running();

        fn init(self: Pin<&mut AudioBackend>) -> InitResult;
        fn shutdown(self: Pin<&mut AudioBackend>);

        fn snapshot(self: Pin<&mut AudioBackend>) -> BackendSnapshot;
        fn poll_tick(self: Pin<&mut AudioBackend>, poll_devices_and_receivers: bool) -> PollResult;

        fn add_channel(self: Pin<&mut AudioBackend>) -> ActionResult;
        fn remove_channel(self: Pin<&mut AudioBackend>, channel_id: u32) -> ActionResult;
        fn rename_channel(self: Pin<&mut AudioBackend>, channel_id: u32, name: &str) -> ActionResult;

        fn add_input_to_channel(
            self: Pin<&mut AudioBackend>,
            channel_id: u32,
            source_id: u32,
        ) -> ActionResult;
        fn capture_all_sources(self: Pin<&mut AudioBackend>, channel_id: u32) -> ActionResult;
        fn remove_input_from_channel(
            self: Pin<&mut AudioBackend>,
            channel_id: u32,
            input_id: u32,
        ) -> ActionResult;
        fn forget_absent_route(
            self: Pin<&mut AudioBackend>,
            channel_id: u32,
            route_id: u32,
        ) -> ActionResult;

        fn set_channel_input_volume(
            self: Pin<&mut AudioBackend>,
            channel_id: u32,
            input_id: u32,
            volume_pct: u32,
        );
        fn toggle_channel_input_mute(
            self: Pin<&mut AudioBackend>,
            channel_id: u32,
            input_id: u32,
        ) -> ActionResult;

        fn set_channel_volume(self: Pin<&mut AudioBackend>, channel_id: u32, volume_pct: u32);
        fn toggle_channel_mute(self: Pin<&mut AudioBackend>, channel_id: u32) -> ActionResult;
        fn toggle_channel_solo(self: Pin<&mut AudioBackend>, channel_id: u32) -> ActionResult;

        fn add_channel_source(
            self: Pin<&mut AudioBackend>,
            target_channel_id: u32,
            source_channel_id: u32,
        ) -> ActionResult;
        fn remove_channel_source(
            self: Pin<&mut AudioBackend>,
            target_channel_id: u32,
            source_channel_id: u32,
        ) -> ActionResult;

        fn output_add_channel(
            self: Pin<&mut AudioBackend>,
            output_id: u32,
            channel_id: u32,
        ) -> ActionResult;
        fn output_remove_channel(
            self: Pin<&mut AudioBackend>,
            output_id: u32,
            channel_id: u32,
        ) -> ActionResult;
        fn set_output_volume(self: Pin<&mut AudioBackend>, output_id: u32, volume_pct: u32);
        fn toggle_output_mute(self: Pin<&mut AudioBackend>, output_id: u32) -> ActionResult;

        fn set_input_volume(self: Pin<&mut AudioBackend>, input_id: u32, volume_pct: u32);
        fn toggle_input_mute(self: Pin<&mut AudioBackend>, input_id: u32) -> ActionResult;

        fn rescan_devices(self: Pin<&mut AudioBackend>) -> ActionResult;
        fn set_network_latency_ms(self: Pin<&mut AudioBackend>, ms: u32);
        fn set_lan_key(self: Pin<&mut AudioBackend>, key: &str) -> ActionResult;

        fn vcable_primary_action(self: Pin<&mut AudioBackend>) -> VirtualCableInfo;
        fn vcable_state(self: Pin<&mut AudioBackend>) -> VirtualCableInfo;
        fn toggle_block_direct_audio(self: Pin<&mut AudioBackend>) -> ActionResult;

        fn channel_stream_start(
            self: Pin<&mut AudioBackend>,
            channel_id: u32,
            ip: &str,
            port: u16,
        ) -> ActionResult;
        fn channel_stream_stop(
            self: Pin<&mut AudioBackend>,
            channel_id: u32,
            ip: &str,
            port: u16,
        ) -> ActionResult;

        fn graph_connect_ports(
            self: Pin<&mut AudioBackend>,
            from_kind: &str,
            from_id: i32,
            to_kind: &str,
            to_id: i32,
        ) -> ActionResult;
        fn graph_disconnect(
            self: Pin<&mut AudioBackend>,
            remove_kind: &str,
            a: u32,
            b: u32,
        ) -> ActionResult;

        fn save_config(
            self: Pin<&mut AudioBackend>,
            view_mode: &str,
            graph_positions: &[GraphPosition],
        );
    }
}
