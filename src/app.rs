use crate::ffi::ffi::{self, AudioBackend, BackendSnapshot, GraphPosition};
use crate::graph::{self, GraphEdge, GraphEvent, GraphNode, GraphPort, NodeKind, PortKind};
use crate::{theme, widgets};
use cxx::UniquePtr;
use iced::keyboard;
use iced::widget::{
    button, column, container, mouse_area, pick_list, row, scrollable, slider, stack, text,
    text_input, Space,
};
use iced::window;
use iced::{Alignment, Element, Length, Padding, Point, Subscription, Task, Theme};
use std::collections::HashMap;
use std::fmt;
use std::time::{Duration, Instant};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ViewMode {
    Cards,
    Graph,
}

impl ViewMode {
    pub fn as_str(self) -> &'static str {
        match self {
            Self::Cards => "cards",
            Self::Graph => "graph",
        }
    }
}

/// As `kMinLanKeyLen` in `net_auth.h`.
const MIN_LAN_KEY_LEN: usize = 8;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Modal {
    VirtualCable,
    NetworkSettings,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SourceChoice {
    pub id: u32,
    pub label: String,
}

impl fmt::Display for SourceChoice {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{}", self.label)
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ChannelChoice {
    pub id: u32,
    pub name: String,
}

impl fmt::Display for ChannelChoice {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{}", self.name)
    }
}

#[derive(Debug, Clone)]
pub enum Message {
    Tick,
    SetViewMode(ViewMode),
    RescanDevices,
    OpenModal(Modal),
    CloseModal,
    EscapePressed,
    CloseRequested(window::Id),

    AddChannel,
    RemoveChannel(u32),
    StartRenameChannel(u32, String),
    RenameInputChanged(String),
    CommitRenameChannel,

    ToggleStreamDrawer(u32),
    StreamStart(u32, String, u16),
    StreamStop(u32, String, u16),
    ManualStreamInputChanged(String),
    ManualStreamConnect(u32),

    AddSourceToChannel(u32, SourceChoice),
    CaptureAllSources(u32),
    RemoveInputFromChannel(u32, u32),
    ForgetAbsentRoute(u32, u32),
    ChannelInputVolumeChanged(u32, u32, u32),
    ToggleChannelInputMute(u32, u32),

    ChannelVolumeChanged(u32, u32),
    ToggleChannelMute(u32),
    ToggleChannelSolo(u32),

    AddChannelSource(u32, ChannelChoice),
    RemoveChannelSource(u32, u32),

    OutputAddChannel(u32, ChannelChoice),
    OutputRemoveChannel(u32, u32),
    OutputVolumeChanged(u32, u32),
    ToggleOutputMute(u32),

    NetworkLatencyChanged(u32),
    LanKeyInputChanged(String),
    LanKeyApply,
    LanKeyRemove,
    VirtualCablePrimary,
    VirtualCableRecheck,
    ToggleBlockDirectAudio,

    Graph(GraphEvent),
    GraphAutoLayout,
    GraphResetPan,
    PanFrame(Instant),
}

#[derive(Debug, Clone, Copy)]
struct PanAnimation {
    start: Point,
    target: Point,
    started_at: Option<Instant>,
    duration: Duration,
}

pub fn pan_animation_duration(start: Point, target: Point) -> Duration {
    let dist = (target.x - start.x).hypot(target.y - start.y);
    let ms = (220.0 + dist.sqrt() * 8.5).clamp(260.0, 480.0);
    Duration::from_millis(ms.round() as u64)
}

pub fn interpolate_pan(start: Point, target: Point, t: f32) -> Point {
    let t = t.clamp(0.0, 1.0);
    let ease = t * t * t * (t * (t * 6.0 - 15.0) + 10.0);
    Point::new(
        start.x + (target.x - start.x) * ease,
        start.y + (target.y - start.y) * ease,
    )
}

pub struct AudioRouterApp {
    backend: UniquePtr<AudioBackend>,
    snapshot: BackendSnapshot,
    view_mode: ViewMode,
    status_text: String,
    active_modal: Option<Modal>,
    open_stream_drawer: Option<u32>,
    manual_stream_input: String,
    lan_key_input: String,
    /// Whose LAN audio is being refused, and why.
    refused_sender: String,
    editing_channel: Option<(u32, String)>,

    smoothed_output_vu: HashMap<u32, f32>,
    peak_output_vu: HashMap<u32, f32>,
    smoothed_channel_vu: HashMap<u32, f32>,
    peak_channel_vu: HashMap<u32, f32>,
    smoothed_input_vu: HashMap<u32, f32>,
    stream_stats: HashMap<u32, ffi::StreamStatItem>,

    node_positions: HashMap<String, (f32, f32)>,
    graph_pan: Point,
    graph_pan_anim: Option<PanAnimation>,
    graph_nodes: Vec<GraphNode>,
    graph_edges: Vec<GraphEdge>,
    graph_ports: Vec<GraphPort>,

    tick_counter: u32,
    config_dirty: bool,
    dirty_ticks: u32,
}

pub fn parse_stream_target(raw: &str) -> Result<(String, u16), String> {
    let trimmed = raw.trim();
    if trimmed.is_empty() {
        return Err("Enter an IPv4 address (e.g. 192.168.1.50).".to_string());
    }
    let (ip_part, port) = match trimmed.split_once(':') {
        Some((ip_str, port_str)) => {
            if port_str.contains(':') {
                return Err("Invalid address — use IPv4 or IPv4:port.".to_string());
            }
            let p: u16 = port_str
                .trim()
                .parse()
                .map_err(|_| "Port must be a number between 1 and 65535.".to_string())?;
            if p == 0 {
                return Err("Port must be between 1 and 65535.".to_string());
            }
            (ip_str.trim(), p)
        }
        None => (trimmed, 47991),
    };
    let ip: std::net::Ipv4Addr = ip_part
        .parse()
        .map_err(|_| format!("Invalid IPv4 address \"{ip_part}\"."))?;
    Ok((ip.to_string(), port))
}

const APP_CAPTURE_NOTE: &str = "Capturing a single app works on Windows only.";

fn source_kinds(app_capture: bool) -> &'static str {
    if app_capture {
        "mic, app, or network stream"
    } else {
        "mic or network stream"
    }
}

fn stream_button_label(state: &str, live: u32, total: u32) -> String {
    match state {
        "streaming" if live < total => format!("Live · {live} of {total}"),
        "streaming" if total > 1 => format!("Live · {total}"),
        "streaming" => "Live".to_string(),
        "connecting" => "Connecting…".to_string(),
        "unconfirmed" => "Not confirmed".to_string(),
        "offline" => "No receiver".to_string(),
        "error" => "Retry".to_string(),
        _ => "Stream".to_string(),
    }
}

fn receiver_state_label(state: &str, detail: &str) -> String {
    match state {
        "streaming" => "Streaming".to_string(),
        "connecting" => "Connecting…".to_string(),
        _ if !detail.is_empty() => detail.to_string(),
        _ => "Error".to_string(),
    }
}

/// Nodes for absent things have negative ids, which graph edges carry as `u32`.
fn absent_route_from_edge(remove_kind: &str, a: u32, b: u32) -> Option<(u32, u32)> {
    let route_id = |node: u32| (node as i32).unsigned_abs();
    match remove_kind {
        "absent-input" => Some((b, route_id(a))),
        "absent-output" => Some((a, route_id(b))),
        _ => None,
    }
}

/// Only what the receiver can measure: the time in the network is not known.
fn stream_stats_label(stats: Option<&ffi::StreamStatItem>) -> String {
    match stats {
        Some(s) if s.receiving => format!(
            "Loss {:.1}% · Buffer {:.0} ms",
            s.loss_percent, s.buffer_ms
        ),
        _ => "No packets arriving".to_string(),
    }
}

fn rename_input_id() -> iced::widget::Id {
    iced::widget::Id::new("channel-rename-input")
}

pub fn smooth_vu_step(prev: f32, peak_hold: f32, raw_peak: f32) -> (f32, f32) {
    let next = if raw_peak > prev {
        raw_peak.min(1.0)
    } else {
        prev * 0.85
    };
    let next_hold = if next >= peak_hold {
        next
    } else {
        (peak_hold - 0.008).max(next)
    };
    (next, next_hold)
}

impl AudioRouterApp {
    pub fn boot() -> (Self, Task<Message>) {
        let mut backend = ffi::create_backend();
        let init = backend.pin_mut().init();
        let snapshot = backend.pin_mut().snapshot();

        let view_mode = if init.view_mode == "graph" {
            ViewMode::Graph
        } else {
            ViewMode::Cards
        };

        let mut node_positions = HashMap::new();
        for gp in init.graph_positions {
            node_positions.insert(gp.key, (gp.x, gp.y));
        }

        let mut app = Self {
            backend,
            snapshot,
            view_mode,
            status_text: init.status_text,
            active_modal: None,
            open_stream_drawer: None,
            manual_stream_input: String::new(),
            lan_key_input: String::new(),
            refused_sender: String::new(),
            editing_channel: None,
            smoothed_output_vu: HashMap::new(),
            peak_output_vu: HashMap::new(),
            smoothed_channel_vu: HashMap::new(),
            peak_channel_vu: HashMap::new(),
            smoothed_input_vu: HashMap::new(),
            stream_stats: HashMap::new(),
            node_positions,
            graph_pan: Point::ORIGIN,
            graph_pan_anim: None,
            graph_nodes: Vec::new(),
            graph_edges: Vec::new(),
            graph_ports: Vec::new(),
            tick_counter: 0,
            config_dirty: false,
            dirty_ticks: 0,
        };
        app.rebuild_graph_cache();
        (app, Task::none())
    }

    pub fn theme(&self) -> Theme {
        theme::studio_theme()
    }

    pub fn subscription(&self) -> Subscription<Message> {
        let ticks = iced::time::every(Duration::from_millis(33)).map(|_| Message::Tick);
        let closes = window::close_requests().map(Message::CloseRequested);
        let keys = keyboard::listen().filter_map(|event| match event {
            keyboard::Event::KeyPressed {
                key: keyboard::Key::Named(keyboard::key::Named::Escape),
                ..
            } => Some(Message::EscapePressed),
            _ => None,
        });
        if self.graph_pan_anim.is_some() {
            let frames = window::frames().map(Message::PanFrame);
            Subscription::batch([ticks, closes, keys, frames])
        } else {
            Subscription::batch([ticks, closes, keys])
        }
    }

    fn start_pan_reset(&mut self) {
        if self.graph_pan.x.abs() < 0.5 && self.graph_pan.y.abs() < 0.5 {
            self.graph_pan = Point::ORIGIN;
            self.graph_pan_anim = None;
        } else {
            self.graph_pan_anim = Some(PanAnimation {
                start: self.graph_pan,
                target: Point::ORIGIN,
                started_at: None,
                duration: pan_animation_duration(self.graph_pan, Point::ORIGIN),
            });
        }
    }

    fn mark_dirty(&mut self) {
        self.config_dirty = true;
        self.dirty_ticks = 0;
    }

    fn save_now(&mut self) {
        let positions: Vec<GraphPosition> = self
            .node_positions
            .iter()
            .map(|(k, &(x, y))| GraphPosition {
                key: k.clone(),
                x,
                y,
            })
            .collect();
        self.backend
            .pin_mut()
            .save_config(self.view_mode.as_str(), &positions);
        self.config_dirty = false;
        self.dirty_ticks = 0;
    }

    fn refresh_snapshot(&mut self) {
        self.snapshot = self.backend.pin_mut().snapshot();
        self.smoothed_output_vu
            .retain(|id, _| self.snapshot.outputs.iter().any(|o| o.id == *id));
        self.peak_output_vu
            .retain(|id, _| self.snapshot.outputs.iter().any(|o| o.id == *id));
        self.smoothed_channel_vu
            .retain(|id, _| self.snapshot.channels.iter().any(|c| c.id == *id));
        self.peak_channel_vu
            .retain(|id, _| self.snapshot.channels.iter().any(|c| c.id == *id));
        self.smoothed_input_vu
            .retain(|id, _| self.snapshot.inputs.iter().any(|i| i.id == *id));
        self.rebuild_graph_cache();
    }

    fn apply_action(&mut self, res: ffi::ActionResult, rebuild: bool) {
        if !res.status_message.is_empty() {
            self.status_text = res.status_message;
        }
        if res.dirty {
            self.mark_dirty();
        }
        if rebuild {
            self.refresh_snapshot();
        }
    }

    fn position_for(&mut self, key: &str, legacy_key: Option<&str>, col: usize, row: usize) -> (f32, f32) {
        if let Some(&pos) = self.node_positions.get(key) {
            return pos;
        }
        if let Some(lk) = legacy_key {
            if let Some(pos) = self.node_positions.remove(lk) {
                self.node_positions.insert(key.to_string(), pos);
                return pos;
            }
        }
        let pos = graph::default_position(col, row);
        self.node_positions.insert(key.to_string(), pos);
        pos
    }

    /// Returns false if the node is already there because another channel uses the same thing.
    fn push_absent_node(
        &mut self,
        nodes: &mut Vec<GraphNode>,
        kind: NodeKind,
        route: &ffi::AbsentRouteItem,
        row: usize,
    ) -> bool {
        let id = -(route.id as i32);
        if nodes.iter().any(|n| n.kind == kind && n.id == id) {
            return false;
        }
        let (mut key, column, (badge, tint)) = if kind == NodeKind::Output {
            (
                format!("output:{}", route.name),
                2,
                theme::output_badge_and_tint("unknown"),
            )
        } else {
            (
                format!("source:{}:{}", route.kind, route.name),
                0,
                theme::source_badge_and_tint(&route.kind, "unknown"),
            )
        };
        // Present but not attached yet: do not draw both nodes in one place.
        if nodes.iter().any(|n| n.pos_key == key) {
            key = format!("absent:{key}");
        }
        let (x, y) = self.position_for(&key, None, column, row);
        nodes.push(GraphNode {
            kind,
            id,
            pos_key: key,
            badge,
            name: route.name.clone(),
            tint,
            x,
            y,
            pending: true,
            absent: true,
            volume: 100,
            muted: false,
            solo: false,
            vu_level: 0.0,
        });
        true
    }

    fn rebuild_graph_cache(&mut self) {
        let inputs = self.snapshot.inputs.clone();
        let pending = self.snapshot.pending_sources.clone();
        let channels = self.snapshot.channels.clone();
        let outputs = self.snapshot.outputs.clone();

        let mut nodes = Vec::new();
        for (i, inp) in inputs.iter().enumerate() {
            let key = format!("source:{}:{}", inp.kind, inp.name);
            let legacy = format!("input:{}", inp.id);
            let (x, y) = self.position_for(&key, Some(&legacy), 0, i);
            let (badge, tint) = theme::source_badge_and_tint(&inp.kind, &inp.device_type);
            let vu = self
                .smoothed_input_vu
                .get(&inp.id)
                .copied()
                .unwrap_or(inp.peak_level);
            nodes.push(GraphNode {
                kind: NodeKind::Input,
                id: inp.id as i32,
                pos_key: key,
                badge,
                name: inp.name.clone(),
                tint,
                x,
                y,
                pending: false,
                absent: false,
                volume: inp.volume,
                muted: inp.muted,
                solo: false,
                vu_level: vu,
            });
        }

        let mut row = inputs.len();
        for pend in &pending {
            let key = format!("source:{}:{}", pend.kind, pend.name);
            let legacy = format!("pending:{}", pend.name);
            let (x, y) = self.position_for(&key, Some(&legacy), 0, row);
            row += 1;
            let (badge, tint) = theme::source_badge_and_tint(&pend.kind, &pend.device_type);
            nodes.push(GraphNode {
                kind: NodeKind::Input,
                id: pend.id,
                pos_key: key,
                badge,
                name: pend.name.clone(),
                tint,
                x,
                y,
                pending: true,
                absent: false,
                volume: 100,
                muted: false,
                solo: false,
                vu_level: 0.0,
            });
        }

        let mut output_row = outputs.len();
        for ch in &channels {
            for route in &ch.absent_inputs {
                if self.push_absent_node(&mut nodes, NodeKind::Input, route, row) {
                    row += 1;
                }
            }
            for route in &ch.absent_outputs {
                if self.push_absent_node(&mut nodes, NodeKind::Output, route, output_row) {
                    output_row += 1;
                }
            }
        }

        for (i, ch) in channels.iter().enumerate() {
            let key = format!("channel:{}", ch.id);
            let (x, y) = self.position_for(&key, None, 1, i);
            let vu = self
                .smoothed_channel_vu
                .get(&ch.id)
                .copied()
                .unwrap_or(ch.peak_level);
            nodes.push(GraphNode {
                kind: NodeKind::Channel,
                id: ch.id as i32,
                pos_key: key,
                badge: "BUS",
                name: ch.name.clone(),
                tint: theme::ACCENT_BLUE,
                x,
                y,
                pending: false,
                absent: false,
                volume: ch.volume,
                muted: ch.muted,
                solo: ch.solo,
                vu_level: vu,
            });
        }

        for (i, out) in outputs.iter().enumerate() {
            let key = format!("output:{}", out.name);
            let legacy = format!("output:{}", out.id);
            let (x, y) = self.position_for(&key, Some(&legacy), 2, i);
            let (badge, tint) = theme::output_badge_and_tint(&out.device_type);
            let vu = self
                .smoothed_output_vu
                .get(&out.id)
                .copied()
                .unwrap_or(out.peak_level);
            nodes.push(GraphNode {
                kind: NodeKind::Output,
                id: out.id as i32,
                pos_key: key,
                badge,
                name: out.name.clone(),
                tint,
                x,
                y,
                pending: false,
                absent: false,
                volume: out.volume,
                muted: out.muted,
                solo: false,
                vu_level: vu,
            });
        }

        let ports = graph::build_graph_ports(&nodes);
        let find_port = |kind: PortKind, id: i32| -> Option<(f32, f32)> {
            ports
                .iter()
                .find(|p| p.kind == kind && p.id == id)
                .map(|p| (p.x, p.y))
        };

        let mut edges = Vec::new();
        for ch in &channels {
            let ch_vu = self.smoothed_channel_vu.get(&ch.id).copied().unwrap_or(0.0);
            for inp in &ch.inputs {
                if let (Some((x1, y1)), Some((x2, y2))) = (
                    find_port(PortKind::Input, inp.input_id as i32),
                    find_port(PortKind::ChannelIn, ch.id as i32),
                ) {
                    let in_vu = self
                        .smoothed_input_vu
                        .get(&inp.input_id)
                        .copied()
                        .unwrap_or(0.0);
                    edges.push(GraphEdge {
                        remove_kind: "input-channel",
                        a: inp.input_id,
                        b: ch.id,
                        x1,
                        y1,
                        x2,
                        y2,
                        active: in_vu > 0.02 && !inp.muted,
                    });
                }
            }
            for src in &ch.channel_sources {
                if let (Some((x1, y1)), Some((x2, y2))) = (
                    find_port(PortKind::ChannelOut, src.id as i32),
                    find_port(PortKind::ChannelIn, ch.id as i32),
                ) {
                    let src_vu = self.smoothed_channel_vu.get(&src.id).copied().unwrap_or(0.0);
                    edges.push(GraphEdge {
                        remove_kind: "channel-channel",
                        a: src.id,
                        b: ch.id,
                        x1,
                        y1,
                        x2,
                        y2,
                        active: src_vu > 0.02,
                    });
                }
            }
            let _ = ch_vu;

            for route in &ch.absent_inputs {
                let node = -(route.id as i32);
                if let (Some((x1, y1)), Some((x2, y2))) = (
                    find_port(PortKind::Input, node),
                    find_port(PortKind::ChannelIn, ch.id as i32),
                ) {
                    edges.push(GraphEdge {
                        remove_kind: "absent-input",
                        a: node as u32,
                        b: ch.id,
                        x1,
                        y1,
                        x2,
                        y2,
                        active: false,
                    });
                }
            }
            for route in &ch.absent_outputs {
                let node = -(route.id as i32);
                if let (Some((x1, y1)), Some((x2, y2))) = (
                    find_port(PortKind::ChannelOut, ch.id as i32),
                    find_port(PortKind::Output, node),
                ) {
                    edges.push(GraphEdge {
                        remove_kind: "absent-output",
                        a: ch.id,
                        b: node as u32,
                        x1,
                        y1,
                        x2,
                        y2,
                        active: false,
                    });
                }
            }
        }

        for out in &outputs {
            for ch in &out.channels {
                if let (Some((x1, y1)), Some((x2, y2))) = (
                    find_port(PortKind::ChannelOut, ch.id as i32),
                    find_port(PortKind::Output, out.id as i32),
                ) {
                    let ch_vu = self.smoothed_channel_vu.get(&ch.id).copied().unwrap_or(0.0);
                    edges.push(GraphEdge {
                        remove_kind: "channel-output",
                        a: ch.id,
                        b: out.id,
                        x1,
                        y1,
                        x2,
                        y2,
                        active: ch_vu > 0.02 && !out.muted,
                    });
                }
            }
        }

        self.graph_nodes = nodes;
        self.graph_ports = ports;
        self.graph_edges = edges;
    }

    pub fn update(&mut self, message: Message) -> Task<Message> {
        match message {
            Message::Tick => {
                self.tick_counter = self.tick_counter.wrapping_add(1);
                let poll_slow =
                    self.graph_pan_anim.is_none() && self.tick_counter.is_multiple_of(30);
                let poll = self.backend.pin_mut().poll_tick(poll_slow);

                if !poll.status_message.is_empty() {
                    self.status_text = poll.status_message;
                }
                self.snapshot.blocked_session_count = poll.blocked_session_count;
                if poll_slow {
                    self.stream_stats = poll
                        .stream_stats
                        .iter()
                        .map(|s| (s.input_id, s.clone()))
                        .collect();
                }

                for r in &poll.output_peaks {
                    let prev = self.smoothed_output_vu.get(&r.id).copied().unwrap_or(0.0);
                    let hold = self.peak_output_vu.get(&r.id).copied().unwrap_or(0.0);
                    let (next, next_hold) = smooth_vu_step(prev, hold, r.peak_level);
                    self.smoothed_output_vu.insert(r.id, next);
                    self.peak_output_vu.insert(r.id, next_hold);
                }

                for r in &poll.channel_peaks {
                    let prev = self.smoothed_channel_vu.get(&r.id).copied().unwrap_or(0.0);
                    let hold = self.peak_channel_vu.get(&r.id).copied().unwrap_or(0.0);
                    let (next, next_hold) = smooth_vu_step(prev, hold, r.peak_level);
                    self.smoothed_channel_vu.insert(r.id, next);
                    self.peak_channel_vu.insert(r.id, next_hold);
                }

                for r in &poll.input_peaks {
                    let prev = self.smoothed_input_vu.get(&r.id).copied().unwrap_or(0.0);
                    let (next, _) = smooth_vu_step(prev, 0.0, r.peak_level);
                    self.smoothed_input_vu.insert(r.id, next);
                }

                if poll_slow {
                    self.refused_sender = poll.refused_sender;
                }

                if poll.topology_changed || poll.sender_states_changed || poll.receivers_changed {
                    self.refresh_snapshot();
                } else if self.view_mode == ViewMode::Graph {
                    // Keep node VU meters and active cable glow updated in Patchbay mode
                    for n in &mut self.graph_nodes {
                        if n.pending {
                            continue;
                        }
                        n.vu_level = match n.kind {
                            NodeKind::Input => self
                                .smoothed_input_vu
                                .get(&(n.id as u32))
                                .copied()
                                .unwrap_or(0.0),
                            NodeKind::Channel => self
                                .smoothed_channel_vu
                                .get(&(n.id as u32))
                                .copied()
                                .unwrap_or(0.0),
                            NodeKind::Output => self
                                .smoothed_output_vu
                                .get(&(n.id as u32))
                                .copied()
                                .unwrap_or(0.0),
                        };
                    }
                    for e in &mut self.graph_edges {
                        e.active = match e.remove_kind {
                            "input-channel" => {
                                let vu = self.smoothed_input_vu.get(&e.a).copied().unwrap_or(0.0);
                                let global_muted = self
                                    .snapshot
                                    .inputs
                                    .iter()
                                    .find(|i| i.id == e.a)
                                    .is_some_and(|i| i.muted);
                                let ch_in_muted = self
                                    .snapshot
                                    .channels
                                    .iter()
                                    .find(|c| c.id == e.b)
                                    .and_then(|c| c.inputs.iter().find(|ci| ci.input_id == e.a))
                                    .is_some_and(|ci| ci.muted);
                                vu > 0.02 && !global_muted && !ch_in_muted
                            }
                            "channel-channel" => {
                                let vu = self.smoothed_channel_vu.get(&e.a).copied().unwrap_or(0.0);
                                let ch_muted = self
                                    .snapshot
                                    .channels
                                    .iter()
                                    .find(|c| c.id == e.a)
                                    .is_some_and(|c| c.muted);
                                vu > 0.02 && !ch_muted
                            }
                            "channel-output" => {
                                let vu = self.smoothed_channel_vu.get(&e.a).copied().unwrap_or(0.0);
                                let out_muted = self
                                    .snapshot
                                    .outputs
                                    .iter()
                                    .find(|o| o.id == e.b)
                                    .is_some_and(|o| o.muted);
                                vu > 0.02 && !out_muted
                            }
                            _ => false,
                        };
                    }
                }

                if self.config_dirty {
                    self.dirty_ticks += 1;
                    if self.dirty_ticks >= 15 {
                        self.save_now();
                    }
                }
            }

            Message::SetViewMode(mode) => {
                if self.view_mode != mode {
                    self.view_mode = mode;
                    self.mark_dirty();
                    if mode == ViewMode::Graph {
                        self.rebuild_graph_cache();
                    }
                }
            }

            Message::RescanDevices => {
                let res = self.backend.pin_mut().rescan_devices();
                self.apply_action(res, true);
            }

            Message::OpenModal(modal) => {
                if modal == Modal::VirtualCable {
                    self.snapshot.vcable = self.backend.pin_mut().vcable_state();
                }
                self.active_modal = Some(modal);
            }

            Message::CloseModal => {
                self.active_modal = None;
                self.lan_key_input.clear();
            }

            Message::EscapePressed => {
                if self.editing_channel.is_some() {
                    self.editing_channel = None;
                } else if self.active_modal.is_some() {
                    self.active_modal = None;
                } else if self.open_stream_drawer.is_some() {
                    self.open_stream_drawer = None;
                }
            }

            Message::CloseRequested(_id) => {
                self.save_now();
                self.backend.pin_mut().shutdown();
                return iced::exit();
            }

            Message::AddChannel => {
                let res = self.backend.pin_mut().add_channel();
                self.apply_action(res, true);
            }

            Message::RemoveChannel(id) => {
                if self.open_stream_drawer == Some(id) {
                    self.open_stream_drawer = None;
                }
                if self.editing_channel.as_ref().map(|(cid, _)| *cid) == Some(id) {
                    self.editing_channel = None;
                }
                let res = self.backend.pin_mut().remove_channel(id);
                self.apply_action(res, true);
            }

            Message::StartRenameChannel(id, current) => {
                self.editing_channel = Some((id, current));
                return iced::widget::operation::focus(rename_input_id());
            }

            Message::RenameInputChanged(val) => {
                if let Some((_, buf)) = &mut self.editing_channel {
                    *buf = val;
                }
            }

            Message::CommitRenameChannel => {
                if let Some((id, name)) = self.editing_channel.take() {
                    let res = self.backend.pin_mut().rename_channel(id, &name);
                    self.apply_action(res, true);
                }
            }

            Message::ToggleStreamDrawer(id) => {
                self.manual_stream_input.clear();
                self.open_stream_drawer = if self.open_stream_drawer == Some(id) {
                    None
                } else {
                    Some(id)
                };
            }

            Message::StreamStart(cid, ip, port) => {
                let res = self.backend.pin_mut().channel_stream_start(cid, &ip, port);
                self.apply_action(res, true);
            }

            Message::StreamStop(cid, ip, port) => {
                let res = self.backend.pin_mut().channel_stream_stop(cid, &ip, port);
                self.apply_action(res, true);
            }

            Message::ManualStreamInputChanged(val) => {
                self.manual_stream_input = val;
            }

            Message::ManualStreamConnect(cid) => {
                match parse_stream_target(&self.manual_stream_input) {
                    Ok((ip, port)) => {
                        let res = self.backend.pin_mut().channel_stream_start(cid, &ip, port);
                        if res.ok {
                            self.manual_stream_input.clear();
                        }
                        self.apply_action(res, true);
                    }
                    Err(msg) => {
                        self.status_text = msg;
                    }
                }
            }

            Message::AddSourceToChannel(cid, choice) => {
                let res = self
                    .backend
                    .pin_mut()
                    .add_input_to_channel(cid, choice.id);
                self.apply_action(res, true);
            }

            Message::CaptureAllSources(cid) => {
                let res = self.backend.pin_mut().capture_all_sources(cid);
                self.apply_action(res, true);
            }

            Message::RemoveInputFromChannel(cid, iid) => {
                let res = self.backend.pin_mut().remove_input_from_channel(cid, iid);
                self.apply_action(res, true);
            }

            Message::ForgetAbsentRoute(cid, route_id) => {
                let res = self.backend.pin_mut().forget_absent_route(cid, route_id);
                self.apply_action(res, true);
            }

            Message::ChannelInputVolumeChanged(cid, iid, vol) => {
                self.backend
                    .pin_mut()
                    .set_channel_input_volume(cid, iid, vol);
                if let Some(ch) = self.snapshot.channels.iter_mut().find(|c| c.id == cid) {
                    if let Some(inp) = ch.inputs.iter_mut().find(|i| i.input_id == iid) {
                        inp.volume = vol;
                    }
                }
                self.mark_dirty();
            }

            Message::ToggleChannelInputMute(cid, iid) => {
                let res = self.backend.pin_mut().toggle_channel_input_mute(cid, iid);
                self.apply_action(res, true);
            }

            Message::ChannelVolumeChanged(cid, vol) => {
                self.backend.pin_mut().set_channel_volume(cid, vol);
                if let Some(ch) = self.snapshot.channels.iter_mut().find(|c| c.id == cid) {
                    ch.volume = vol;
                }
                if let Some(n) = self
                    .graph_nodes
                    .iter_mut()
                    .find(|n| n.kind == NodeKind::Channel && n.id == cid as i32)
                {
                    n.volume = vol;
                }
                self.mark_dirty();
            }

            Message::ToggleChannelMute(cid) => {
                let res = self.backend.pin_mut().toggle_channel_mute(cid);
                self.apply_action(res, true);
            }

            Message::ToggleChannelSolo(cid) => {
                let res = self.backend.pin_mut().toggle_channel_solo(cid);
                self.apply_action(res, true);
            }

            Message::AddChannelSource(target_cid, choice) => {
                let res = self
                    .backend
                    .pin_mut()
                    .add_channel_source(target_cid, choice.id);
                self.apply_action(res, true);
            }

            Message::RemoveChannelSource(target_cid, source_cid) => {
                let res = self
                    .backend
                    .pin_mut()
                    .remove_channel_source(target_cid, source_cid);
                self.apply_action(res, true);
            }

            Message::OutputAddChannel(oid, choice) => {
                let res = self.backend.pin_mut().output_add_channel(oid, choice.id);
                self.apply_action(res, true);
            }

            Message::OutputRemoveChannel(oid, cid) => {
                let res = self.backend.pin_mut().output_remove_channel(oid, cid);
                self.apply_action(res, true);
            }

            Message::OutputVolumeChanged(oid, vol) => {
                self.backend.pin_mut().set_output_volume(oid, vol);
                if let Some(out) = self.snapshot.outputs.iter_mut().find(|o| o.id == oid) {
                    out.volume = vol;
                }
                if let Some(n) = self
                    .graph_nodes
                    .iter_mut()
                    .find(|n| n.kind == NodeKind::Output && n.id == oid as i32)
                {
                    n.volume = vol;
                }
                self.mark_dirty();
            }

            Message::ToggleOutputMute(oid) => {
                let res = self.backend.pin_mut().toggle_output_mute(oid);
                self.apply_action(res, true);
            }

            Message::NetworkLatencyChanged(ms) => {
                self.backend.pin_mut().set_network_latency_ms(ms);
                self.snapshot.network_latency_ms = ms;
                self.mark_dirty();
            }

            Message::LanKeyInputChanged(key) => self.lan_key_input = key,

            Message::LanKeyApply => {
                if self.lan_key_input.len() >= MIN_LAN_KEY_LEN {
                    let res = self.backend.pin_mut().set_lan_key(&self.lan_key_input);
                    if res.ok {
                        self.lan_key_input.clear();
                        self.refused_sender.clear();
                    }
                    self.apply_action(res, true);
                }
            }

            Message::LanKeyRemove => {
                let res = self.backend.pin_mut().set_lan_key("");
                self.refused_sender.clear();
                self.apply_action(res, true);
            }

            Message::VirtualCablePrimary => {
                self.snapshot.vcable = self.backend.pin_mut().vcable_primary_action();
                self.refresh_snapshot();
            }

            Message::VirtualCableRecheck => {
                self.snapshot.vcable = self.backend.pin_mut().vcable_state();
            }

            Message::ToggleBlockDirectAudio => {
                self.active_modal = None;
                let res = self.backend.pin_mut().toggle_block_direct_audio();
                self.apply_action(res, true);
            }

            Message::Graph(ev) => match ev {
                GraphEvent::NodeMoved { pos_key, x, y } => {
                    self.node_positions.insert(pos_key.clone(), (x, y));
                    if let Some(n) = self.graph_nodes.iter_mut().find(|n| n.pos_key == pos_key) {
                        n.x = x;
                        n.y = y;
                    }
                    let ports = graph::build_graph_ports(&self.graph_nodes);
                    let find_port = |kind: PortKind, id: i32| -> Option<(f32, f32)> {
                        ports
                            .iter()
                            .find(|p| p.kind == kind && p.id == id)
                            .map(|p| (p.x, p.y))
                    };
                    for e in &mut self.graph_edges {
                        let (pk1, pk2) = match e.remove_kind {
                            "input-channel" | "absent-input" => {
                                (PortKind::Input, PortKind::ChannelIn)
                            }
                            "channel-output" | "absent-output" => (PortKind::ChannelOut, PortKind::Output),
                            _ => (PortKind::ChannelOut, PortKind::ChannelIn),
                        };
                        if let (Some((x1, y1)), Some((x2, y2))) =
                            (find_port(pk1, e.a as i32), find_port(pk2, e.b as i32))
                        {
                            e.x1 = x1;
                            e.y1 = y1;
                            e.x2 = x2;
                            e.y2 = y2;
                        }
                    }
                    self.graph_ports = ports;
                    self.mark_dirty();
                }

                GraphEvent::PanChanged { x, y } => {
                    self.graph_pan_anim = None;
                    self.graph_pan = Point::new(x, y);
                }

                GraphEvent::ConnectPorts {
                    from_kind,
                    from_id,
                    to_kind,
                    to_id,
                } => {
                    let absent = |id: i32| self.graph_nodes.iter().any(|n| n.absent && n.id == id);
                    if absent(from_id) || absent(to_id) {
                        self.status_text =
                            "That device, app or sender isn't available right now.".to_string();
                        return Task::none();
                    }
                    let res = self.backend.pin_mut().graph_connect_ports(
                        from_kind.as_str(),
                        from_id,
                        to_kind.as_str(),
                        to_id,
                    );
                    self.apply_action(res, true);
                }

                GraphEvent::DisconnectEdge { remove_kind, a, b } => {
                    let res = match absent_route_from_edge(remove_kind, a, b) {
                        Some((cid, route)) => {
                            self.backend.pin_mut().forget_absent_route(cid, route)
                        }
                        None => self.backend.pin_mut().graph_disconnect(remove_kind, a, b),
                    };
                    self.apply_action(res, true);
                }

                GraphEvent::VolumeChanged { kind, id, volume } => {
                    match kind {
                        NodeKind::Input => {
                            self.backend.pin_mut().set_input_volume(id as u32, volume);
                            if let Some(inp) =
                                self.snapshot.inputs.iter_mut().find(|i| i.id == id as u32)
                            {
                                inp.volume = volume;
                            }
                        }
                        NodeKind::Channel => {
                            self.backend.pin_mut().set_channel_volume(id as u32, volume);
                            if let Some(ch) =
                                self.snapshot.channels.iter_mut().find(|c| c.id == id as u32)
                            {
                                ch.volume = volume;
                            }
                        }
                        NodeKind::Output => {
                            self.backend.pin_mut().set_output_volume(id as u32, volume);
                            if let Some(out) =
                                self.snapshot.outputs.iter_mut().find(|o| o.id == id as u32)
                            {
                                out.volume = volume;
                            }
                        }
                    }
                    if let Some(n) = self
                        .graph_nodes
                        .iter_mut()
                        .find(|n| n.kind == kind && n.id == id)
                    {
                        n.volume = volume;
                    }
                    self.mark_dirty();
                }

                GraphEvent::ToggleMute { kind, id } => {
                    let res = match kind {
                        NodeKind::Input => self.backend.pin_mut().toggle_input_mute(id as u32),
                        NodeKind::Channel => self.backend.pin_mut().toggle_channel_mute(id as u32),
                        NodeKind::Output => self.backend.pin_mut().toggle_output_mute(id as u32),
                    };
                    self.apply_action(res, true);
                }

                GraphEvent::ToggleSolo { id } => {
                    let res = self.backend.pin_mut().toggle_channel_solo(id);
                    self.apply_action(res, true);
                }

                GraphEvent::RemoveChannel { id } => {
                    if self.open_stream_drawer == Some(id) {
                        self.open_stream_drawer = None;
                    }
                    if self.editing_channel.as_ref().map(|(cid, _)| *cid) == Some(id) {
                        self.editing_channel = None;
                    }
                    let res = self.backend.pin_mut().remove_channel(id);
                    self.apply_action(res, true);
                }
            },

            Message::GraphAutoLayout => {
                let mut input_keys: Vec<String> = self
                    .snapshot
                    .inputs
                    .iter()
                    .map(|i| format!("source:{}:{}", i.kind, i.name))
                    .collect();
                for p in &self.snapshot.pending_sources {
                    input_keys.push(format!("source:{}:{}", p.kind, p.name));
                }
                let absent_keys = |kind: NodeKind| {
                    self.graph_nodes
                        .iter()
                        .filter(move |n| n.absent && n.kind == kind)
                        .map(|n| n.pos_key.clone())
                };
                input_keys.extend(absent_keys(NodeKind::Input));
                let channel_keys: Vec<String> = self
                    .snapshot
                    .channels
                    .iter()
                    .map(|c| format!("channel:{}", c.id))
                    .collect();
                let output_keys: Vec<String> = self
                    .snapshot
                    .outputs
                    .iter()
                    .map(|o| format!("output:{}", o.name))
                    .chain(absent_keys(NodeKind::Output))
                    .collect();
                let fresh = graph::auto_layout_positions(&input_keys, &channel_keys, &output_keys);
                for (k, pos) in fresh {
                    self.node_positions.insert(k, pos);
                }
                self.start_pan_reset();
                self.rebuild_graph_cache();
                self.mark_dirty();
            }

            Message::GraphResetPan => {
                self.start_pan_reset();
            }

            Message::PanFrame(now) => {
                if let Some(anim) = &mut self.graph_pan_anim {
                    let started = *anim.started_at.get_or_insert(now);
                    let elapsed = now.saturating_duration_since(started).as_secs_f32();
                    let t = elapsed / anim.duration.as_secs_f32();
                    if t >= 1.0 {
                        self.graph_pan = anim.target;
                        self.graph_pan_anim = None;
                    } else {
                        self.graph_pan = interpolate_pan(anim.start, anim.target, t);
                    }
                }
            }
        }

        Task::none()
    }

    pub fn view(&self) -> Element<'_, Message> {
        let header = self.view_header();
        let workspace: Element<'_, Message> = match self.view_mode {
            ViewMode::Cards => self.view_mixer(),
            ViewMode::Graph => self.view_graph(),
        };
        let footer = self.view_footer();

        let base = container(
            column![header, workspace, footer]
                .width(Length::Fill)
                .height(Length::Fill),
        )
        .width(Length::Fill)
        .height(Length::Fill)
        .style(|_| iced::widget::container::Style {
            background: Some(iced::Background::Color(theme::BG_WINDOW)),
            ..Default::default()
        });

        if let Some(modal) = self.active_modal {
            let sheet = match modal {
                Modal::VirtualCable => self.view_vcable_modal(),
                Modal::NetworkSettings => self.view_settings_modal(),
            };
            let backdrop = mouse_area(
                container(Space::new().width(Length::Fill).height(Length::Fill))
                    .width(Length::Fill)
                    .height(Length::Fill)
                    .style(theme::scrim_style),
            )
            .on_press(Message::CloseModal);

            let centered_sheet = container(mouse_area(sheet))
                .width(Length::Fill)
                .height(Length::Fill)
                .center_x(Length::Fill)
                .center_y(Length::Fill);

            stack![base, backdrop, centered_sheet].into()
        } else {
            base.into()
        }
    }

    fn view_header(&self) -> Element<'_, Message> {
        let lan_color = if self.snapshot.network_running {
            theme::SIGNAL_GREEN
        } else {
            theme::DANGER_RED
        };
        let lan_label = if self.snapshot.network_running {
            "LAN · UDP 47991"
        } else {
            "LAN offline"
        };

        let brand = row![
            text("AudioRouter").size(16).color(theme::TEXT_PRIMARY),
            container(
                row![
                    text("●").size(8).color(lan_color),
                    text(lan_label).size(11).color(theme::TEXT_SECONDARY),
                ]
                .spacing(6)
                .align_y(Alignment::Center)
            )
            .padding([4, 10])
            .style(theme::well_style),
        ]
        .spacing(12)
        .align_y(Alignment::Center);

        let switcher = container(
            row![
                button(text("Mixer").size(12))
                    .padding([6, 16])
                    .style(theme::segmented_button(self.view_mode == ViewMode::Cards))
                    .on_press(Message::SetViewMode(ViewMode::Cards)),
                button(text("Patchbay").size(12))
                    .padding([6, 16])
                    .style(theme::segmented_button(self.view_mode == ViewMode::Graph))
                    .on_press(Message::SetViewMode(ViewMode::Graph)),
            ]
            .spacing(4),
        )
        .padding(3)
        .style(theme::well_style);

        let block_dot_color = if self.snapshot.block_direct_audio {
            theme::SIGNAL_GREEN
        } else if self.snapshot.vcable.installed {
            theme::METER_AMBER
        } else {
            theme::TEXT_MUTED
        };
        let block_label = if self.snapshot.block_direct_audio && self.snapshot.blocked_session_count > 0 {
            format!("Router Only · {}", self.snapshot.blocked_session_count)
        } else {
            "Router Only".to_string()
        };
        let block_msg = if self.snapshot.block_direct_audio || self.snapshot.vcable.installed {
            Message::ToggleBlockDirectAudio
        } else {
            Message::OpenModal(Modal::VirtualCable)
        };

        let actions = row![
            button(text("Rescan").size(12))
                .padding([7, 14])
                .style(theme::pill_secondary)
                .on_press(Message::RescanDevices),
            button(
                row![
                    text("●").size(8).color(block_dot_color),
                    text(block_label).size(12),
                ]
                .spacing(6)
                .align_y(Alignment::Center)
            )
            .padding([7, 14])
            .style(if self.snapshot.block_direct_audio {
                theme::pill_primary
            } else {
                theme::pill_secondary
            })
            .on_press(block_msg),
            button(text(format!("Latency · {} ms", self.snapshot.network_latency_ms)).size(12))
                .padding([7, 14])
                .style(theme::pill_secondary)
                .on_press(Message::OpenModal(Modal::NetworkSettings)),
        ]
        .spacing(8)
        .align_y(Alignment::Center);

        container(
            row![
                brand,
                Space::new().width(Length::Fill),
                switcher,
                Space::new().width(Length::Fill),
                actions,
            ]
            .align_y(Alignment::Center)
            .width(Length::Fill),
        )
        .padding([12, 20])
        .width(Length::Fill)
        .style(theme::bar_style)
        .into()
    }

    fn view_mixer(&self) -> Element<'_, Message> {
        let channels_header = row![
            text("CHANNELS").size(11).color(theme::TEXT_SECONDARY),
            container(
                text(format!("{}", self.snapshot.channels.len()))
                    .size(11)
                    .color(theme::TEXT_SECONDARY)
            )
            .padding([2, 8])
            .style(theme::well_style),
            Space::new().width(Length::Fill),
            button(text("+ New Channel").size(12))
                .padding([6, 14])
                .style(theme::pill_primary)
                .on_press(Message::AddChannel),
        ]
        .spacing(8)
        .align_y(Alignment::Center);

        let channels_list: Element<'_, Message> = if self.snapshot.channels.is_empty() {
            container(
                column![
                    text("No channels yet").size(14).color(theme::TEXT_PRIMARY),
                    text("Create a channel bus to mix your audio sources.")
                        .size(12)
                        .color(theme::TEXT_MUTED),
                    button(text("+ Create First Channel").size(12))
                        .padding([8, 16])
                        .style(theme::pill_primary)
                        .on_press(Message::AddChannel),
                ]
                .spacing(10)
                .align_x(Alignment::Center),
            )
            .padding(28)
            .width(Length::Fill)
            .style(theme::card_style(theme::BORDER_CARD, 1.0))
            .into()
        } else {
            let mut col = column![].spacing(12).width(Length::Fill);
            for ch in &self.snapshot.channels {
                col = col.push(self.view_channel_card(ch));
            }
            scrollable(col.padding(Padding {
                top: 0.0,
                right: 8.0,
                bottom: 8.0,
                left: 0.0,
            }))
                .height(Length::Fill)
                .style(theme::studio_scrollable)
                .into()
        };

        let left_pane = column![channels_header, channels_list]
            .spacing(12)
            .width(Length::FillPortion(5))
            .height(Length::Fill);

        let outputs_header = row![
            text("OUTPUTS").size(11).color(theme::TEXT_SECONDARY),
            container(
                text(format!("{}", self.snapshot.outputs.len()))
                    .size(11)
                    .color(theme::TEXT_SECONDARY)
            )
            .padding([2, 8])
            .style(theme::well_style),
        ]
        .spacing(8)
        .align_y(Alignment::Center);

        let outputs_list: Element<'_, Message> = if self.snapshot.outputs.is_empty() {
            container(
                column![
                    text("No playback devices found")
                        .size(14)
                        .color(theme::TEXT_PRIMARY),
                    text("Connect headphones or speakers, then click Rescan above.")
                        .size(12)
                        .color(theme::TEXT_MUTED),
                ]
                .spacing(6)
                .align_x(Alignment::Center),
            )
            .padding(28)
            .width(Length::Fill)
            .style(theme::card_style(theme::BORDER_CARD, 1.0))
            .into()
        } else {
            let mut col = column![].spacing(12).width(Length::Fill);
            for out in &self.snapshot.outputs {
                col = col.push(self.view_output_card(out));
            }
            scrollable(col.padding(Padding {
                top: 0.0,
                right: 8.0,
                bottom: 8.0,
                left: 0.0,
            }))
                .height(Length::Fill)
                .style(theme::studio_scrollable)
                .into()
        };

        let right_pane = column![outputs_header, outputs_list]
            .spacing(12)
            .width(Length::FillPortion(6))
            .height(Length::Fill);

        container(
            row![left_pane, right_pane]
                .spacing(20)
                .width(Length::Fill)
                .height(Length::Fill),
        )
        .padding([16, 20])
        .width(Length::Fill)
        .height(Length::Fill)
        .into()
    }

    fn view_channel_card<'a>(&'a self, ch: &'a ffi::ChannelItem) -> Element<'a, Message> {
        let border_color = theme::send_state_color(&ch.send_state);
        let border_w = if ch.send_state == "idle" { 1.0 } else { 1.5 };

        let name_widget: Element<'a, Message> = match &self.editing_channel {
            Some((eid, buf)) if *eid == ch.id => text_input("Channel name", buf)
                .id(rename_input_id())
                .size(14)
                .padding([4, 8])
                .style(theme::studio_text_input)
                .on_input(Message::RenameInputChanged)
                .on_submit(Message::CommitRenameChannel)
                .width(Length::Fill)
                .into(),
            _ => button(text(&ch.name).size(14).color(theme::TEXT_PRIMARY))
                .padding([2, 6])
                .style(theme::ghost_text_button)
                .width(Length::Fill)
                .on_press(Message::StartRenameChannel(ch.id, ch.name.clone()))
                .into(),
        };

        let stream_label =
            stream_button_label(&ch.send_state, ch.live_stream_count, ch.stream_count);
        let drawer_open = self.open_stream_drawer == Some(ch.id);

        let header = row![
            widgets::category_badge("BUS", theme::ACCENT_BLUE),
            name_widget,
            button(text(stream_label).size(11))
                .padding([5, 11])
                .style(if drawer_open || ch.send_state == "streaming" {
                    theme::pill_primary
                } else {
                    theme::pill_secondary
                })
                .on_press(Message::ToggleStreamDrawer(ch.id)),
            button(text("×").size(14))
                .padding([3, 8])
                .style(theme::icon_remove_button)
                .on_press(Message::RemoveChannel(ch.id)),
        ]
        .spacing(8)
        .align_y(Alignment::Center);

        let ch_vu = self.smoothed_channel_vu.get(&ch.id).copied().unwrap_or(0.0);
        let ch_hold = self.peak_channel_vu.get(&ch.id).copied().unwrap_or(0.0);

        let master_row = row![
            button(text("M").size(11))
                .padding([4, 8])
                .style(theme::mute_button(ch.muted))
                .on_press(Message::ToggleChannelMute(ch.id)),
            button(text("S").size(11))
                .padding([4, 8])
                .style(theme::solo_button(ch.solo))
                .on_press(Message::ToggleChannelSolo(ch.id)),
            slider(0..=graph::MAX_VOLUME, ch.volume, move |v| {
                Message::ChannelVolumeChanged(ch.id, v)
            })
            .default(100u32)
            .width(Length::Fill)
            .style(theme::studio_slider),
            text(if ch.muted {
                "MUTED".to_string()
            } else {
                format!("{}%", ch.volume)
            })
            .size(11)
            .color(theme::volume_color(ch.volume, ch.muted))
            .width(Length::Fixed(42.0)),
        ]
        .spacing(10)
        .align_y(Alignment::Center);

        let mut content = column![
            header,
            master_row,
            widgets::vu_meter(ch_vu, ch_hold, Length::Fill, 5.0),
        ]
        .spacing(10);

        if drawer_open {
            let mut drawer = column![
                row![
                    text("LAN STREAMING").size(10).color(theme::TEXT_SECONDARY),
                    Space::new().width(Length::Fill),
                    text("48 kHz · s16le").size(10).color(theme::TEXT_MUTED),
                ]
                .align_y(Alignment::Center),
            ]
            .spacing(6);

            if ch.receivers.is_empty() {
                drawer = drawer.push(
                    text("No AudioRouter receivers discovered on your LAN yet.")
                        .size(12)
                        .color(theme::TEXT_MUTED),
                );
            } else {
                for r in &ch.receivers {
                    let ip = r.ip.clone();
                    let port = r.port;
                    let state_txt = if r.active {
                        receiver_state_label(&r.state, &r.detail)
                    } else {
                        "Idle".to_string()
                    };
                    let state_col = if r.active {
                        theme::send_state_color(&r.state)
                    } else {
                        theme::TEXT_MUTED
                    };
                    let btn_label = if r.active { "Stop" } else { "Stream" };
                    let msg = if r.active {
                        Message::StreamStop(ch.id, ip, port)
                    } else {
                        Message::StreamStart(ch.id, ip, port)
                    };

                    drawer = drawer.push(
                        row![
                            column![
                                text(&r.label).size(12).color(theme::TEXT_PRIMARY),
                                text(format!("{}:{} · {}", r.ip, r.port, state_txt))
                                    .size(10)
                                    .color(state_col),
                            ]
                            .width(Length::Fill),
                            button(text(btn_label).size(11))
                                .padding([4, 12])
                                .style(if r.active {
                                    theme::pill_danger
                                } else {
                                    theme::pill_primary
                                })
                                .on_press(msg),
                        ]
                        .spacing(8)
                        .align_y(Alignment::Center),
                    );
                }
            }

            let cid = ch.id;
            drawer = drawer.push(
                row![
                    text_input("Manual IP[:port], e.g. 192.168.1.50", &self.manual_stream_input)
                        .size(11)
                        .padding([5, 8])
                        .style(theme::studio_text_input)
                        .on_input(Message::ManualStreamInputChanged)
                        .on_submit(Message::ManualStreamConnect(cid))
                        .width(Length::Fill),
                    button(text("Connect").size(11))
                        .padding([5, 12])
                        .style(theme::pill_secondary)
                        .on_press(Message::ManualStreamConnect(cid)),
                ]
                .spacing(6)
                .align_y(Alignment::Center),
            );

            content = content.push(
                container(drawer)
                    .padding(10)
                    .width(Length::Fill)
                    .style(theme::well_style),
            );
        }

        // Inputs section
        if ch.inputs.is_empty() && ch.absent_inputs.is_empty() {
            content = content.push(
                container(
                    text(format!(
                        "No sources routed here — pick a {} below.",
                        source_kinds(cfg!(windows))
                    ))
                    .size(12)
                    .color(theme::TEXT_MUTED),
                )
                .padding(10)
                .width(Length::Fill)
                .style(theme::well_style),
            );
        } else {
            let mut strips = column![].spacing(6);
            for inp in &ch.inputs {
                let (badge, tint) = theme::source_badge_and_tint(&inp.kind, &inp.device_type);
                let iid = inp.input_id;
                let cid = ch.id;
                let in_vu = self.smoothed_input_vu.get(&iid).copied().unwrap_or(0.0);
                let stats = (inp.kind == "network").then(|| {
                    text(stream_stats_label(self.stream_stats.get(&iid)))
                        .size(10)
                        .color(theme::TEXT_MUTED)
                });
                strips = strips.push(
                    container(
                        column![
                            row![
                                widgets::category_badge(badge, tint),
                                text(&inp.name)
                                    .size(12)
                                    .color(if inp.available {
                                        theme::TEXT_PRIMARY
                                    } else {
                                        theme::TEXT_MUTED
                                    })
                                    .width(Length::Fill),
                                text(if inp.available { "" } else { "Unavailable" })
                                    .size(10)
                                    .color(theme::METER_AMBER),
                                button(text("M").size(10))
                                    .padding([3, 7])
                                    .style(theme::mute_button(inp.muted))
                                    .on_press(Message::ToggleChannelInputMute(cid, iid)),
                                slider(0..=graph::MAX_VOLUME, inp.volume, move |v| {
                                    Message::ChannelInputVolumeChanged(cid, iid, v)
                                })
                                .default(100u32)
                                .width(Length::Fixed(72.0))
                                .style(theme::studio_slider),
                                text(if inp.muted {
                                    "OFF".to_string()
                                } else {
                                    format!("{}%", inp.volume)
                                })
                                .size(10)
                                .color(theme::volume_color(inp.volume, inp.muted))
                                .width(Length::Fixed(32.0)),
                                button(text("×").size(13))
                                    .padding([2, 6])
                                    .style(theme::icon_remove_button)
                                    .on_press(Message::RemoveInputFromChannel(cid, iid)),
                            ]
                            .spacing(8)
                            .align_y(Alignment::Center),
                            widgets::vu_meter(in_vu, 0.0, Length::Fill, 3.0),
                        ]
                        .push(stats)
                        .spacing(5),
                    )
                    .padding([6, 10])
                    .width(Length::Fill)
                    .style(theme::well_style),
                );
            }
            for route in &ch.absent_inputs {
                let (badge, tint) = theme::source_badge_and_tint(&route.kind, "unknown");
                strips = strips.push(absent_route_row(ch.id, route, badge, tint));
            }
            content = content.push(strips);
        }

        if !ch.absent_outputs.is_empty() {
            let mut rows =
                column![text("SAVED OUTPUTS").size(10).color(theme::TEXT_MUTED)].spacing(6);
            for route in &ch.absent_outputs {
                let (badge, tint) = theme::output_badge_and_tint("unknown");
                rows = rows.push(absent_route_row(ch.id, route, badge, tint));
            }
            content = content.push(rows);
        }

        if !ch.available_sources.is_empty() {
            let options: Vec<SourceChoice> = ch
                .available_sources
                .iter()
                .map(|s| SourceChoice {
                    id: s.id,
                    label: format!("[{}] {}", s.kind.to_uppercase(), s.name),
                })
                .collect();
            let cid = ch.id;
            let mut add_row = row![
                pick_list(options, None::<SourceChoice>, move |choice| {
                    Message::AddSourceToChannel(cid, choice)
                })
                .placeholder("+ Add audio source…")
                .text_size(12)
                .padding([6, 10])
                .width(Length::Fill)
                .style(theme::studio_pick_list)
                .menu_style(theme::studio_pick_list_menu),
            ]
            .spacing(8)
            .align_y(Alignment::Center);

            if ch.available_sources.len() > 1 {
                add_row = add_row.push(
                    button(text("Capture All").size(11))
                        .padding([6, 12])
                        .style(theme::pill_secondary)
                        .on_press(Message::CaptureAllSources(cid)),
                );
            }
            content = content.push(add_row);
        }

        if !cfg!(windows) {
            content = content.push(text(APP_CAPTURE_NOTE).size(11).color(theme::TEXT_MUTED));
        }

        // Channel-to-channel bus routing
        if !ch.channel_sources.is_empty() || !ch.available_channel_sources.is_empty() {
            let mut bus_col = column![
                text("BUS INPUTS").size(10).color(theme::TEXT_MUTED),
            ]
            .spacing(6);

            for src in &ch.channel_sources {
                let target_cid = ch.id;
                let src_id = src.id;
                bus_col = bus_col.push(
                    container(
                        row![
                            widgets::category_badge("BUS", theme::ACCENT_BLUE),
                            text(&src.name)
                                .size(12)
                                .color(theme::TEXT_PRIMARY)
                                .width(Length::Fill),
                            button(text("×").size(13))
                                .padding([2, 6])
                                .style(theme::icon_remove_button)
                                .on_press(Message::RemoveChannelSource(target_cid, src_id)),
                        ]
                        .spacing(8)
                        .align_y(Alignment::Center),
                    )
                    .padding([5, 10])
                    .width(Length::Fill)
                    .style(theme::chip_style(theme::ACCENT_BLUE)),
                );
            }

            if !ch.available_channel_sources.is_empty() {
                let ch_opts: Vec<ChannelChoice> = ch
                    .available_channel_sources
                    .iter()
                    .map(|c| ChannelChoice {
                        id: c.id,
                        name: c.name.clone(),
                    })
                    .collect();
                let target_cid = ch.id;
                bus_col = bus_col.push(
                    pick_list(ch_opts, None::<ChannelChoice>, move |choice| {
                        Message::AddChannelSource(target_cid, choice)
                    })
                    .placeholder("+ Route from another channel…")
                    .text_size(12)
                    .padding([6, 10])
                    .width(Length::Fill)
                    .style(theme::studio_pick_list)
                    .menu_style(theme::studio_pick_list_menu),
                );
            }

            content = content.push(bus_col);
        }

        container(content)
            .padding(16)
            .width(Length::Fill)
            .style(theme::card_style(border_color, border_w))
            .into()
    }

    fn view_output_card<'a>(&'a self, out: &'a ffi::OutputItem) -> Element<'a, Message> {
        let (badge, tint) = theme::output_badge_and_tint(&out.device_type);
        let vu = self.smoothed_output_vu.get(&out.id).copied().unwrap_or(0.0);
        let hold = self.peak_output_vu.get(&out.id).copied().unwrap_or(0.0);

        let status_col = if out.running {
            theme::SIGNAL_GREEN
        } else {
            theme::TEXT_MUTED
        };

        let header = row![
            widgets::category_badge(badge, tint),
            text(&out.name)
                .size(14)
                .color(theme::TEXT_PRIMARY)
                .width(Length::Fill),
            text(if out.running { "● Active" } else { "○ Unavailable" })
                .size(11)
                .color(status_col),
        ]
        .spacing(10)
        .align_y(Alignment::Center);

        let mut content = column![
            header,
            widgets::vu_meter(vu, hold, Length::Fill, 8.0),
        ]
        .spacing(10);

        if out.channels.is_empty() {
            content = content.push(
                container(
                    text("No channels routed here yet — attach one below.")
                        .size(12)
                        .color(theme::TEXT_MUTED),
                )
                .padding(10)
                .width(Length::Fill)
                .style(theme::well_style),
            );
        } else {
            let mut chips_col = column![].spacing(6);
            for ch in &out.channels {
                let oid = out.id;
                let cid = ch.id;
                chips_col = chips_col.push(
                    container(
                        row![
                            widgets::category_badge("BUS", theme::ACCENT_BLUE),
                            text(&ch.name)
                                .size(12)
                                .color(theme::TEXT_PRIMARY)
                                .width(Length::Fill),
                            button(text("×").size(13))
                                .padding([2, 6])
                                .style(theme::icon_remove_button)
                                .on_press(Message::OutputRemoveChannel(oid, cid)),
                        ]
                        .spacing(8)
                        .align_y(Alignment::Center),
                    )
                    .padding([5, 10])
                    .width(Length::Fill)
                    .style(theme::chip_style(theme::ACCENT_BLUE)),
                );
            }
            content = content.push(chips_col);
        }

        if !out.available_channels.is_empty() {
            let ch_opts: Vec<ChannelChoice> = out
                .available_channels
                .iter()
                .map(|c| ChannelChoice {
                    id: c.id,
                    name: c.name.clone(),
                })
                .collect();
            let oid = out.id;
            content = content.push(
                pick_list(ch_opts, None::<ChannelChoice>, move |choice| {
                    Message::OutputAddChannel(oid, choice)
                })
                .placeholder("+ Route channel to this output…")
                .text_size(12)
                .padding([6, 10])
                .width(Length::Fill)
                .style(theme::studio_pick_list)
                .menu_style(theme::studio_pick_list_menu),
            );
        }

        let oid = out.id;
        let master = row![
            button(text("M").size(11))
                .padding([5, 9])
                .style(theme::mute_button(out.muted))
                .on_press(Message::ToggleOutputMute(oid)),
            slider(0..=graph::MAX_VOLUME, out.volume, move |v| {
                Message::OutputVolumeChanged(oid, v)
            })
            .default(100u32)
            .width(Length::Fill)
            .style(theme::studio_slider),
            text(if out.muted {
                "MUTED".to_string()
            } else {
                format!("{}%", out.volume)
            })
            .size(11)
            .color(theme::volume_color(out.volume, out.muted))
            .width(Length::Fixed(44.0)),
        ]
        .spacing(10)
        .align_y(Alignment::Center);

        content = content.push(master);

        container(content)
            .padding(16)
            .width(Length::Fill)
            .style(theme::card_style(theme::BORDER_CARD, 1.0))
            .into()
    }

    fn view_graph(&self) -> Element<'_, Message> {
        let canvas_view = graph::view_patchbay(
            &self.graph_nodes,
            &self.graph_edges,
            &self.graph_ports,
            self.graph_pan,
        )
        .map(Message::Graph);

        let overlay_bar = container(
            container(
                row![
                    button(text("+ Add Channel").size(12))
                        .padding([6, 14])
                        .style(theme::pill_primary)
                        .on_press(Message::AddChannel),
                    button(text("Auto-Layout").size(12))
                        .padding([6, 12])
                        .style(theme::pill_secondary)
                        .on_press(Message::GraphAutoLayout),
                    button(text("Reset Pan").size(12))
                        .padding([6, 12])
                        .style(theme::pill_secondary)
                        .on_press(Message::GraphResetPan),
                    text("Drag ports to connect · Drag background to pan")
                        .size(11)
                        .color(theme::TEXT_MUTED),
                ]
                .spacing(8)
                .align_y(Alignment::Center),
            )
            .padding([8, 12])
            .style(theme::card_style(theme::BORDER_CARD, 1.0)),
        )
        .padding(16);

        stack![canvas_view, overlay_bar]
            .width(Length::Fill)
            .height(Length::Fill)
            .into()
    }

    fn view_vcable_modal(&self) -> Element<'_, Message> {
        let vc = &self.snapshot.vcable;
        let status_color = if vc.active {
            theme::SIGNAL_GREEN
        } else if vc.installed {
            theme::METER_AMBER
        } else {
            theme::DANGER_RED
        };

        let primary_msg = if vc.installed {
            Message::ToggleBlockDirectAudio
        } else {
            Message::VirtualCablePrimary
        };

        let mut col = column![
            row![
                widgets::category_badge("SYS", theme::ACCENT_BLUE),
                text(&vc.title)
                    .size(16)
                    .color(theme::TEXT_PRIMARY)
                    .width(Length::Fill),
                button(text("×").size(16))
                    .padding([2, 8])
                    .style(theme::icon_remove_button)
                    .on_press(Message::CloseModal),
            ]
            .spacing(10)
            .align_y(Alignment::Center),
            text(&vc.description).size(13).color(theme::TEXT_SECONDARY),
            container(
                row![
                    text("●").size(9).color(status_color),
                    text(&vc.status_label).size(12).color(status_color),
                ]
                .spacing(8)
                .align_y(Alignment::Center),
            )
            .padding([6, 12])
            .style(theme::chip_style(status_color)),
            row![
                button(text(&vc.primary_text).size(12))
                    .padding([8, 16])
                    .style(theme::pill_primary)
                    .on_press(primary_msg),
                Space::new().width(Length::Fill),
                button(text("Close").size(12))
                    .padding([8, 14])
                    .style(theme::pill_secondary)
                    .on_press(Message::CloseModal),
            ]
            .spacing(8)
            .align_y(Alignment::Center),
        ]
        .spacing(14);

        if vc.show_recheck {
            col = col.push(
                button(text("I've installed it — recheck").size(12))
                    .padding([7, 14])
                    .style(theme::pill_secondary)
                    .on_press(Message::VirtualCableRecheck),
            );
        }

        if !vc.installed {
            col = col.push(
                container(
                    column![
                        text("Only routing microphones or LAN audio? You can mute all local Windows apps without VB-Cable (note: Windows also silences local [APP] captures when muted).")
                            .size(11)
                            .color(theme::TEXT_MUTED),
                        button(text("Mute local apps anyway (mics & LAN only)").size(11))
                            .padding([6, 12])
                            .style(theme::pill_secondary)
                            .on_press(Message::ToggleBlockDirectAudio),
                    ]
                    .spacing(8),
                )
                .padding(12)
                .width(Length::Fill)
                .style(theme::well_style),
            );
        }

        container(col)
            .padding(22)
            .width(Length::Fixed(420.0))
            .style(theme::modal_style)
            .into()
    }

    fn view_lan_key(&self) -> Element<'_, Message> {
        let is_set = self.snapshot.lan_key_set;
        let state = if is_set {
            "On: only senders with the same key are accepted"
        } else {
            "Off: audio from anyone on the network is accepted"
        };
        let mut entry = row![
            text_input(
                if is_set { "New key" } else { "At least 8 characters" },
                &self.lan_key_input
            )
            .secure(true)
            .on_input(Message::LanKeyInputChanged)
            .on_submit(Message::LanKeyApply)
            .size(12)
            .width(Length::Fill)
            .style(theme::studio_text_input),
            button(text("Set key").size(11))
                .padding([5, 11])
                .style(theme::segmented_button(false))
                .on_press_maybe(
                    (self.lan_key_input.len() >= MIN_LAN_KEY_LEN).then_some(Message::LanKeyApply)
                ),
        ]
        .spacing(6)
        .align_y(Alignment::Center);
        if is_set {
            entry = entry.push(
                button(text("Remove").size(11))
                    .padding([5, 11])
                    .style(theme::segmented_button(false))
                    .on_press(Message::LanKeyRemove),
            );
        }
        let mut col = column![
            row![
                text("LAN Key").size(12).color(theme::TEXT_SECONDARY),
                Space::new().width(Length::Fill),
                text(state).size(11).color(theme::TEXT_MUTED),
            ]
            .align_y(Alignment::Center),
            entry,
        ]
        .spacing(8);
        if !self.refused_sender.is_empty() {
            col = col.push(
                text(&self.refused_sender)
                    .size(11)
                    .color(theme::DANGER_RED),
            );
        }
        container(col)
            .padding(14)
            .width(Length::Fill)
            .style(theme::well_style)
            .into()
    }

    fn view_settings_modal(&self) -> Element<'_, Message> {
        let ms = self.snapshot.network_latency_ms;
        let presets = row![
            button(text("15 ms · Fast").size(11))
                .padding([5, 11])
                .style(theme::segmented_button(ms == 15))
                .on_press(Message::NetworkLatencyChanged(15)),
            button(text("30 ms · Balanced").size(11))
                .padding([5, 11])
                .style(theme::segmented_button(ms == 30))
                .on_press(Message::NetworkLatencyChanged(30)),
            button(text("60 ms · Steady").size(11))
                .padding([5, 11])
                .style(theme::segmented_button(ms == 60))
                .on_press(Message::NetworkLatencyChanged(60)),
        ]
        .spacing(6);

        let col = column![
            row![
                widgets::category_badge("NET", theme::TINT_NETWORK),
                text("Network Streaming Buffer")
                    .size(16)
                    .color(theme::TEXT_PRIMARY)
                    .width(Length::Fill),
                button(text("×").size(16))
                    .padding([2, 8])
                    .style(theme::icon_remove_button)
                    .on_press(Message::CloseModal),
            ]
            .spacing(10)
            .align_y(Alignment::Center),
            text("Controls how much incoming LAN audio is buffered before playback. Lower values cut latency; higher values absorb Wi-Fi jitter.")
                .size(13)
                .color(theme::TEXT_SECONDARY),
            container(
                column![
                    row![
                        text("Jitter Buffer").size(12).color(theme::TEXT_SECONDARY),
                        Space::new().width(Length::Fill),
                        text(format!("{ms} ms")).size(18).color(theme::TEXT_PRIMARY),
                    ]
                    .align_y(Alignment::Center),
                    slider(10..=100, ms, Message::NetworkLatencyChanged)
                        .width(Length::Fill)
                        .style(theme::studio_slider),
                    row![
                        text("10 ms (Faster)").size(10).color(theme::TEXT_MUTED),
                        Space::new().width(Length::Fill),
                        text("100 ms (Steadier)").size(10).color(theme::TEXT_MUTED),
                    ],
                ]
                .spacing(8),
            )
            .padding(14)
            .width(Length::Fill)
            .style(theme::well_style),
            presets,
            self.view_lan_key(),
            row![
                text("UDP 47990 discovery · UDP 47991 audio")
                    .size(11)
                    .color(theme::TEXT_MUTED),
                Space::new().width(Length::Fill),
                button(text("Done").size(12))
                    .padding([8, 16])
                    .style(theme::pill_primary)
                    .on_press(Message::CloseModal),
            ]
            .align_y(Alignment::Center),
        ]
        .spacing(14);

        container(col)
            .padding(22)
            .width(Length::Fixed(430.0))
            .style(theme::modal_style)
            .into()
    }

    fn view_footer(&self) -> Element<'_, Message> {
        let telemetry = format!(
            "48 kHz · Stereo · {} ch · {} out",
            self.snapshot.channels.len(),
            self.snapshot.outputs.len()
        );

        container(
            row![
                text("●").size(8).color(theme::SIGNAL_GREEN),
                text(&self.status_text)
                    .size(11)
                    .color(theme::TEXT_SECONDARY)
                    .width(Length::Fill),
                text(telemetry).size(11).color(theme::TEXT_MUTED),
            ]
            .spacing(8)
            .align_y(Alignment::Center),
        )
        .padding([8, 20])
        .width(Length::Fill)
        .style(theme::bar_style)
        .into()
    }
}

fn absent_route_row<'a>(
    channel_id: u32,
    route: &'a ffi::AbsentRouteItem,
    badge: &'static str,
    tint: iced::Color,
) -> Element<'a, Message> {
    let reason = if route.kind == "app" && !cfg!(windows) {
        "Windows only"
    } else {
        "Unavailable"
    };
    container(
        row![
            widgets::category_badge(badge, tint),
            text(&route.name)
                .size(12)
                .color(theme::TEXT_MUTED)
                .width(Length::Fill),
            text(reason).size(10).color(theme::METER_AMBER),
            button(text("×").size(13))
                .padding([2, 6])
                .style(theme::icon_remove_button)
                .on_press(Message::ForgetAbsentRoute(channel_id, route.id)),
        ]
        .spacing(8)
        .align_y(Alignment::Center),
    )
    .padding([6, 10])
    .width(Length::Fill)
    .style(theme::well_style)
    .into()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_stream_labels_only_claim_confirmed_receivers() {
        assert_eq!(stream_button_label("streaming", 1, 1), "Live");
        assert_eq!(stream_button_label("streaming", 2, 2), "Live · 2");
        assert_eq!(stream_button_label("streaming", 1, 2), "Live · 1 of 2");
        for state in ["offline", "unconfirmed", "connecting", "error"] {
            assert!(!stream_button_label(state, 0, 1).contains("Live"));
            assert_ne!(receiver_state_label(state, "why"), "Streaming");
        }
        assert_eq!(receiver_state_label("offline", "Receiver is off"), "Receiver is off");
    }

    #[test]
    fn test_stream_stats_label() {
        let mut stats = ffi::StreamStatItem {
            input_id: 1,
            receiving: true,
            loss_percent: 1.26,
            buffer_ms: 31.4,
        };
        assert_eq!(stream_stats_label(Some(&stats)), "Loss 1.3% · Buffer 31 ms");
        stats.receiving = false;
        assert_eq!(stream_stats_label(Some(&stats)), "No packets arriving");
        assert_eq!(stream_stats_label(None), "No packets arriving");
    }

    #[test]
    fn test_absent_route_survives_edge_ids() {
        let node = -7i32;
        assert_eq!(absent_route_from_edge("absent-input", node as u32, 3), Some((3, 7)));
        assert_eq!(absent_route_from_edge("absent-output", 3, node as u32), Some((3, 7)));
        assert_eq!(absent_route_from_edge("input-channel", 1, 2), None);
    }

    #[test]
    fn test_app_capture_is_offered_on_windows_only() {
        assert!(source_kinds(true).contains("app"));
        assert!(!source_kinds(false).contains("app"));
        assert!(APP_CAPTURE_NOTE.contains("Windows only"));
    }

    #[test]
    fn test_vu_smoothing_attack_and_decay() {
        let (lvl, hold) = smooth_vu_step(0.1, 0.2, 0.8);
        assert!((lvl - 0.8).abs() < 1e-5);
        assert!((hold - 0.8).abs() < 1e-5);

        let (lvl2, hold2) = smooth_vu_step(lvl, hold, 0.0);
        assert!((lvl2 - 0.8 * 0.85).abs() < 1e-5);
        assert!(hold2 > lvl2 && hold2 < hold);
    }

    #[test]
    fn test_backend_create_and_shutdown() {
        let mut backend = ffi::create_backend();
        assert!(!backend.is_null());
        backend.pin_mut().shutdown();
    }

    #[test]
    fn test_parse_stream_target() {
        assert_eq!(
            parse_stream_target("192.168.1.50"),
            Ok(("192.168.1.50".to_string(), 47991))
        );
        assert_eq!(
            parse_stream_target("  10.0.0.4 : 48000  "),
            Ok(("10.0.0.4".to_string(), 48000))
        );
        assert!(parse_stream_target("").is_err());
        assert!(parse_stream_target("192.168.1.50:0").is_err());
        assert!(parse_stream_target("192.168.1.50:70000").is_err());
        assert!(parse_stream_target("192.168.1.50:abc").is_err());
        assert!(parse_stream_target("not-an-ip").is_err());
        assert!(parse_stream_target("192.168.1.1:47991:1").is_err());
    }

    #[test]
    fn test_interpolate_pan_smootherstep() {
        let start = Point::new(200.0, -100.0);
        let target = Point::ORIGIN;
        let p0 = interpolate_pan(start, target, 0.0);
        let p_quarter = interpolate_pan(start, target, 0.25);
        let p_mid = interpolate_pan(start, target, 0.5);
        let p_three_quarter = interpolate_pan(start, target, 0.75);
        let p1 = interpolate_pan(start, target, 1.0);

        assert!((p0.x - 200.0).abs() < 1e-4 && (p0.y + 100.0).abs() < 1e-4);
        // Gentle ease-in at t=0.25 (smootherstep ~0.1035 -> ~179.3)
        assert!(p_quarter.x > 170.0 && p_quarter.x < 190.0);
        // Symmetric midpoint at t=0.5 (ease=0.5)
        assert!((p_mid.x - 100.0).abs() < 1e-4 && (p_mid.y + 50.0).abs() < 1e-4);
        // Gentle ease-out at t=0.75 (smootherstep ~0.8965 -> ~20.7)
        assert!(p_three_quarter.x > 10.0 && p_three_quarter.x < 30.0);
        assert!(p1.x.abs() < 1e-4 && p1.y.abs() < 1e-4);

        let short_dur = pan_animation_duration(Point::new(10.0, 0.0), target);
        let long_dur = pan_animation_duration(Point::new(4000.0, 3000.0), target);
        assert!(short_dur >= Duration::from_millis(260));
        assert!(long_dur <= Duration::from_millis(480));
        assert!(long_dur > short_dur);
    }
}
