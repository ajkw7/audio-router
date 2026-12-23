use crate::theme;
use iced::mouse;
use iced::widget::canvas::{self, Canvas, Event, Frame, Geometry, Path, Stroke, Text};
use iced::{Color, Element, Length, Point, Rectangle, Renderer, Size, Theme};
use std::collections::HashMap;

pub const MAX_VOLUME: u32 = 200; // percent
pub const NODE_WIDTH: f32 = 212.0;
pub const NODE_HEIGHT: f32 = 104.0;
pub const COLUMN_GAP: f32 = 280.0;
pub const ROW_GAP: f32 = 124.0;
pub const PORT_RADIUS: f32 = 6.5;
pub const PORT_HIT_RADIUS: f32 = 28.0;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum NodeKind {
    Input,
    Channel,
    Output,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PortKind {
    Input,
    ChannelIn,
    ChannelOut,
    Output,
}

impl PortKind {
    pub fn as_str(self) -> &'static str {
        match self {
            Self::Input => "input",
            Self::ChannelIn => "channel-in",
            Self::ChannelOut => "channel-out",
            Self::Output => "output",
        }
    }
}

#[derive(Debug, Clone)]
pub struct GraphNode {
    pub kind: NodeKind,
    pub id: i32,
    pub pos_key: String,
    pub badge: &'static str,
    pub name: String,
    pub tint: Color,
    pub x: f32,
    pub y: f32,
    pub pending: bool,
    pub absent: bool, // a saved route's device, app or sender that is not there; also pending
    pub volume: u32,
    pub muted: bool,
    pub solo: bool, // channels only
    pub vu_level: f32,
}

#[derive(Debug, Clone)]
pub struct GraphEdge {
    pub remove_kind: &'static str,
    pub a: u32,
    pub b: u32,
    pub x1: f32,
    pub y1: f32,
    pub x2: f32,
    pub y2: f32,
    pub active: bool,
}

#[derive(Debug, Clone)]
pub struct GraphPort {
    pub kind: PortKind,
    pub id: i32,
    pub x: f32,
    pub y: f32,
}

#[derive(Debug, Clone)]
pub enum GraphEvent {
    NodeMoved {
        pos_key: String,
        x: f32,
        y: f32,
    },
    PanChanged {
        x: f32,
        y: f32,
    },
    ConnectPorts {
        from_kind: PortKind,
        from_id: i32,
        to_kind: PortKind,
        to_id: i32,
    },
    DisconnectEdge {
        remove_kind: &'static str,
        a: u32,
        b: u32,
    },
    VolumeChanged {
        kind: NodeKind,
        id: i32,
        volume: u32,
    },
    ToggleMute {
        kind: NodeKind,
        id: i32,
    },
    ToggleSolo {
        id: u32,
    },
    RemoveChannel {
        id: u32,
    },
}

#[derive(Debug, Clone, Default)]
pub struct CanvasState {
    dragging: Option<DragAction>,
    hover_pos: Option<Point>,
}

#[derive(Debug, Clone)]
enum DragAction {
    Node {
        pos_key: String,
        offset_x: f32,
        offset_y: f32,
    },
    Wire {
        from_kind: PortKind,
        from_id: i32,
        from_world: Point,
        cursor_world: Point,
    },
    Volume {
        kind: NodeKind,
        id: i32,
        node_x: f32,
    },
    Pan {
        start_screen: Point,
        start_pan: Point,
    },
}

pub struct GraphPatchbay<'a> {
    pub nodes: &'a [GraphNode],
    pub edges: &'a [GraphEdge],
    pub ports: &'a [GraphPort],
    pub pan: Point,
}

pub fn compatible_ports(a: PortKind, b: PortKind) -> bool {
    matches!(
        (a, b),
        (PortKind::Input, PortKind::ChannelIn)
            | (PortKind::ChannelIn, PortKind::Input)
            | (PortKind::ChannelOut, PortKind::Output)
            | (PortKind::Output, PortKind::ChannelOut)
            | (PortKind::ChannelOut, PortKind::ChannelIn)
            | (PortKind::ChannelIn, PortKind::ChannelOut)
    )
}

pub fn bezier_midpoint(x1: f32, y1: f32, x2: f32, y2: f32) -> Point {
    let dx = (x2 - x1).abs().max(60.0) * 0.45;
    let c1x = x1 + dx;
    let c2x = x2 - dx;
    // Cubic Bezier at t = 0.5: (p0 + 3*c1 + 3*c2 + p3) / 8
    Point::new(
        (x1 + 3.0 * c1x + 3.0 * c2x + x2) / 8.0,
        (y1 + 3.0 * y1 + 3.0 * y2 + y2) / 8.0,
    )
}

pub fn hit_test_port(
    ports: &[GraphPort],
    world: Point,
    filter_from: Option<(PortKind, i32)>,
) -> Option<&GraphPort> {
    let max_dist_sq = PORT_HIT_RADIUS * PORT_HIT_RADIUS;
    let mut best: Option<(&GraphPort, f32)> = None;
    for p in ports {
        if let Some((from_kind, from_id)) = filter_from {
            if !compatible_ports(from_kind, p.kind) {
                continue;
            }
            if from_id == p.id
                && matches!(
                    (from_kind, p.kind),
                    (PortKind::ChannelOut, PortKind::ChannelIn)
                        | (PortKind::ChannelIn, PortKind::ChannelOut)
                )
            {
                continue;
            }
        }
        let dx = p.x - world.x;
        let dy = p.y - world.y;
        let d2 = dx * dx + dy * dy;
        if d2 <= max_dist_sq && best.is_none_or(|(_, bd)| d2 < bd) {
            best = Some((p, d2));
        }
    }
    best.map(|(p, _)| p)
}

pub fn default_position(column: usize, row: usize) -> (f32, f32) {
    (44.0 + column as f32 * COLUMN_GAP, 82.0 + row as f32 * ROW_GAP)
}

pub fn build_graph_ports(nodes: &[GraphNode]) -> Vec<GraphPort> {
    let mut ports = Vec::with_capacity(nodes.len() * 2);
    for n in nodes {
        let cy = n.y + NODE_HEIGHT * 0.5;
        match n.kind {
            NodeKind::Input => ports.push(GraphPort {
                kind: PortKind::Input,
                id: n.id,
                x: n.x + NODE_WIDTH,
                y: cy,
            }),
            NodeKind::Channel => {
                ports.push(GraphPort {
                    kind: PortKind::ChannelIn,
                    id: n.id,
                    x: n.x,
                    y: cy,
                });
                ports.push(GraphPort {
                    kind: PortKind::ChannelOut,
                    id: n.id,
                    x: n.x + NODE_WIDTH,
                    y: cy,
                });
            }
            NodeKind::Output => ports.push(GraphPort {
                kind: PortKind::Output,
                id: n.id,
                x: n.x,
                y: cy,
            }),
        }
    }
    ports
}

fn slider_rect(node: &GraphNode) -> Rectangle {
    Rectangle::new(
        Point::new(node.x + 42.0, node.y + 72.0),
        Size::new(NODE_WIDTH - 88.0, 16.0),
    )
}

fn mute_rect(node: &GraphNode) -> Rectangle {
    Rectangle::new(Point::new(node.x + 12.0, node.y + 69.0), Size::new(22.0, 22.0))
}

fn delete_rect(node: &GraphNode) -> Rectangle {
    Rectangle::new(
        Point::new(node.x + NODE_WIDTH - 28.0, node.y + 10.0),
        Size::new(20.0, 20.0),
    )
}

fn solo_rect(node: &GraphNode) -> Rectangle {
    Rectangle::new(
        Point::new(node.x + NODE_WIDTH - 52.0, node.y + 10.0),
        Size::new(20.0, 20.0),
    )
}

fn volume_from_world_x(node_x: f32, world_x: f32) -> u32 {
    let bar_x = node_x + 42.0;
    let bar_w = NODE_WIDTH - 88.0;
    let ratio = ((world_x - bar_x) / bar_w).clamp(0.0, 1.0);
    let volume = (ratio * MAX_VOLUME as f32).round() as u32;
    // One pixel is more than 1%, so make exactly 100% easy to hit.
    if volume.abs_diff(100) <= 3 {
        100
    } else {
        volume
    }
}

fn draw_bezier(frame: &mut Frame, p1: Point, p2: Point, color: Color, width: f32) {
    let dx = (p2.x - p1.x).abs().max(60.0) * 0.45;
    let path = Path::new(|b| {
        b.move_to(p1);
        b.bezier_curve_to(
            Point::new(p1.x + dx, p1.y),
            Point::new(p2.x - dx, p2.y),
            p2,
        );
    });
    frame.stroke(
        &path,
        Stroke::default().with_color(color).with_width(width),
    );
}

fn truncate_name(s: &str, max_chars: usize) -> String {
    let count = s.chars().count();
    if count <= max_chars {
        s.to_string()
    } else {
        let mut out: String = s.chars().take(max_chars.saturating_sub(1)).collect();
        out.push('…');
        out
    }
}

impl<'a> canvas::Program<GraphEvent> for GraphPatchbay<'a> {
    type State = CanvasState;

    fn update(
        &self,
        state: &mut Self::State,
        event: &Event,
        bounds: Rectangle,
        cursor: mouse::Cursor,
    ) -> Option<canvas::Action<GraphEvent>> {
        let screen_pos = cursor.position_in(bounds);
        if let Some(sp) = screen_pos {
            state.hover_pos = Some(sp);
        } else if matches!(event, Event::Mouse(mouse::Event::CursorLeft)) {
            state.hover_pos = None;
        }

        let to_world = |sp: Point| Point::new(sp.x - self.pan.x, sp.y - self.pan.y);

        match event {
            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)) => {
                let sp = screen_pos?;
                let wp = to_world(sp);

                // 1. Check port hit (18px visual/interactive radius)
                if let Some(port) = hit_test_port(self.ports, wp, None) {
                    let dx = port.x - wp.x;
                    let dy = port.y - wp.y;
                    if dx * dx + dy * dy <= 18.0 * 18.0 {
                        state.dragging = Some(DragAction::Wire {
                            from_kind: port.kind,
                            from_id: port.id,
                            from_world: Point::new(port.x, port.y),
                            cursor_world: wp,
                        });
                        return Some(canvas::Action::request_redraw().and_capture());
                    }
                }

                // 2. Check edge midpoint disconnect button
                for e in self.edges {
                    let mid = bezier_midpoint(e.x1, e.y1, e.x2, e.y2);
                    let dx = mid.x - wp.x;
                    let dy = mid.y - wp.y;
                    if dx * dx + dy * dy <= 13.0 * 13.0 {
                        return Some(
                            canvas::Action::publish(GraphEvent::DisconnectEdge {
                                remove_kind: e.remove_kind,
                                a: e.a,
                                b: e.b,
                            })
                            .and_capture(),
                        );
                    }
                }

                // 3. Check nodes (reverse draw order = top-most first)
                for n in self.nodes.iter().rev() {
                    let nrect = Rectangle::new(Point::new(n.x, n.y), Size::new(NODE_WIDTH, NODE_HEIGHT));
                    if !nrect.contains(wp) {
                        continue;
                    }

                    if n.kind == NodeKind::Channel && delete_rect(n).contains(wp) {
                        return Some(
                            canvas::Action::publish(GraphEvent::RemoveChannel { id: n.id as u32 })
                                .and_capture(),
                        );
                    }

                    if n.kind == NodeKind::Channel && solo_rect(n).contains(wp) {
                        return Some(
                            canvas::Action::publish(GraphEvent::ToggleSolo { id: n.id as u32 })
                                .and_capture(),
                        );
                    }

                    if !n.pending && mute_rect(n).contains(wp) {
                        return Some(
                            canvas::Action::publish(GraphEvent::ToggleMute {
                                kind: n.kind,
                                id: n.id,
                            })
                            .and_capture(),
                        );
                    }

                    if !n.pending && slider_rect(n).contains(wp) {
                        let vol = volume_from_world_x(n.x, wp.x);
                        state.dragging = Some(DragAction::Volume {
                            kind: n.kind,
                            id: n.id,
                            node_x: n.x,
                        });
                        return Some(
                            canvas::Action::publish(GraphEvent::VolumeChanged {
                                kind: n.kind,
                                id: n.id,
                                volume: vol,
                            })
                            .and_capture(),
                        );
                    }

                    state.dragging = Some(DragAction::Node {
                        pos_key: n.pos_key.clone(),
                        offset_x: wp.x - n.x,
                        offset_y: wp.y - n.y,
                    });
                    return Some(canvas::Action::request_redraw().and_capture());
                }

                // 4. Empty space drag -> pan canvas
                state.dragging = Some(DragAction::Pan {
                    start_screen: sp,
                    start_pan: self.pan,
                });
                Some(canvas::Action::request_redraw().and_capture())
            }

            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Middle)) => {
                let sp = screen_pos?;
                state.dragging = Some(DragAction::Pan {
                    start_screen: sp,
                    start_pan: self.pan,
                });
                Some(canvas::Action::request_redraw().and_capture())
            }

            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Right)) => {
                if state.dragging.is_some() {
                    state.dragging = None;
                    return Some(canvas::Action::request_redraw().and_capture());
                }
                None
            }

            Event::Mouse(mouse::Event::CursorMoved { .. }) => {
                let sp = if state.dragging.is_some() {
                    screen_pos.or_else(|| {
                        cursor
                            .position()
                            .map(|p| Point::new(p.x - bounds.x, p.y - bounds.y))
                    })?
                } else {
                    screen_pos?
                };
                let wp = to_world(sp);
                match state.dragging.as_mut() {
                    Some(DragAction::Node {
                        pos_key,
                        offset_x,
                        offset_y,
                    }) => Some(
                        canvas::Action::publish(GraphEvent::NodeMoved {
                            pos_key: pos_key.clone(),
                            x: (wp.x - *offset_x).max(-400.0),
                            y: (wp.y - *offset_y).max(20.0),
                        })
                        .and_capture(),
                    ),
                    Some(DragAction::Wire { cursor_world, .. }) => {
                        *cursor_world = wp;
                        Some(canvas::Action::request_redraw().and_capture())
                    }
                    Some(DragAction::Volume { kind, id, node_x }) => {
                        let vol = volume_from_world_x(*node_x, wp.x);
                        Some(
                            canvas::Action::publish(GraphEvent::VolumeChanged {
                                kind: *kind,
                                id: *id,
                                volume: vol,
                            })
                            .and_capture(),
                        )
                    }
                    Some(DragAction::Pan {
                        start_screen,
                        start_pan,
                    }) => Some(
                        canvas::Action::publish(GraphEvent::PanChanged {
                            x: start_pan.x + (sp.x - start_screen.x),
                            y: start_pan.y + (sp.y - start_screen.y),
                        })
                        .and_capture(),
                    ),
                    None => Some(canvas::Action::request_redraw()),
                }
            }

            Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left | mouse::Button::Middle)) => {
                let drag = state.dragging.take()?;
                if let DragAction::Wire {
                    from_kind,
                    from_id,
                    cursor_world,
                    ..
                } = drag
                {
                    let drop_world = screen_pos.map(to_world).unwrap_or(cursor_world);
                    if let Some(target) =
                        hit_test_port(self.ports, drop_world, Some((from_kind, from_id)))
                    {
                        return Some(
                            canvas::Action::publish(GraphEvent::ConnectPorts {
                                from_kind,
                                from_id,
                                to_kind: target.kind,
                                to_id: target.id,
                            })
                            .and_capture(),
                        );
                    }
                }
                Some(canvas::Action::request_redraw().and_capture())
            }

            _ => None,
        }
    }

    fn mouse_interaction(
        &self,
        state: &Self::State,
        bounds: Rectangle,
        cursor: mouse::Cursor,
    ) -> mouse::Interaction {
        match &state.dragging {
            Some(DragAction::Node { .. }) | Some(DragAction::Pan { .. }) => {
                return mouse::Interaction::Grabbing;
            }
            Some(DragAction::Wire { .. }) | Some(DragAction::Volume { .. }) => {
                return mouse::Interaction::Pointer;
            }
            None => {}
        }

        if let Some(sp) = cursor.position_in(bounds) {
            let wp = Point::new(sp.x - self.pan.x, sp.y - self.pan.y);
            if let Some(port) = hit_test_port(self.ports, wp, None) {
                let dx = port.x - wp.x;
                let dy = port.y - wp.y;
                if dx * dx + dy * dy <= 18.0 * 18.0 {
                    return mouse::Interaction::Pointer;
                }
            }
            for e in self.edges {
                let mid = bezier_midpoint(e.x1, e.y1, e.x2, e.y2);
                let dx = mid.x - wp.x;
                let dy = mid.y - wp.y;
                if dx * dx + dy * dy <= 13.0 * 13.0 {
                    return mouse::Interaction::Pointer;
                }
            }
            for n in self.nodes.iter().rev() {
                let nrect = Rectangle::new(Point::new(n.x, n.y), Size::new(NODE_WIDTH, NODE_HEIGHT));
                if nrect.contains(wp) {
                    if (n.kind == NodeKind::Channel && delete_rect(n).contains(wp))
                        || (!n.pending && (mute_rect(n).contains(wp) || slider_rect(n).contains(wp)))
                    {
                        return mouse::Interaction::Pointer;
                    }
                    return mouse::Interaction::Grab;
                }
            }
        }

        mouse::Interaction::Idle
    }

    fn draw(
        &self,
        state: &Self::State,
        renderer: &Renderer,
        _theme: &Theme,
        bounds: Rectangle,
        _cursor: mouse::Cursor,
    ) -> Vec<Geometry> {
        let mut frame = Frame::new(renderer, bounds.size());

        // Background
        frame.fill_rectangle(
            Point::ORIGIN,
            bounds.size(),
            theme::BG_WINDOW,
        );

        // Dot grid (24px spacing), batched into a single path
        let step = 24.0;
        let ox = self.pan.x.rem_euclid(step);
        let oy = self.pan.y.rem_euclid(step);
        let dot_color = theme::BORDER_SUBTLE;
        let dots = Path::new(|b| {
            let mut gx = ox;
            while gx < bounds.width {
                let mut gy = oy;
                while gy < bounds.height {
                    b.rectangle(Point::new(gx, gy), Size::new(1.5, 1.5));
                    gy += step;
                }
                gx += step;
            }
        });
        frame.fill(&dots, dot_color);

        let hover_world = state
            .hover_pos
            .map(|sp| Point::new(sp.x - self.pan.x, sp.y - self.pan.y));

        // 1. Patch cables
        for e in self.edges {
            let p1 = Point::new(e.x1 + self.pan.x, e.y1 + self.pan.y);
            let p2 = Point::new(e.x2 + self.pan.x, e.y2 + self.pan.y);
            if e.active {
                draw_bezier(&mut frame, p1, p2, theme::with_alpha(theme::ACCENT_BLUE, 0.22), 6.0);
                draw_bezier(&mut frame, p1, p2, theme::ACCENT_BLUE, 2.2);
            } else {
                draw_bezier(
                    &mut frame,
                    p1,
                    p2,
                    theme::BORDER_STRONG,
                    2.0,
                );
            }

            let mid_w = bezier_midpoint(e.x1, e.y1, e.x2, e.y2);
            let mid_s = Point::new(mid_w.x + self.pan.x, mid_w.y + self.pan.y);
            let hovered = hover_world.is_some_and(|hw| {
                let dx = hw.x - mid_w.x;
                let dy = hw.y - mid_w.y;
                dx * dx + dy * dy <= 13.0 * 13.0
            });
            let badge_bg = if hovered { theme::DANGER_BG_HOVER } else { theme::BG_CARD };
            let badge_border = if hovered { theme::DANGER_RED } else { theme::BORDER_STRONG };
            let badge_fg = if hovered { theme::DANGER_RED } else { theme::TEXT_SECONDARY };
            let circle = Path::circle(mid_s, 10.5);
            frame.fill(&circle, badge_bg);
            frame.stroke(&circle, Stroke::default().with_color(badge_border).with_width(1.0));
            frame.fill_text(Text {
                content: "×".to_string(),
                position: Point::new(mid_s.x - 4.0, mid_s.y - 7.0),
                color: badge_fg,
                size: 12.0.into(),
                ..Default::default()
            });
        }

        // 2. Active rubber-band wire
        let active_wire_from = if let Some(DragAction::Wire {
            from_kind,
            from_id,
            from_world,
            cursor_world,
        }) = &state.dragging
        {
            let p1 = Point::new(from_world.x + self.pan.x, from_world.y + self.pan.y);
            let p2 = Point::new(cursor_world.x + self.pan.x, cursor_world.y + self.pan.y);
            draw_bezier(&mut frame, p1, p2, theme::with_alpha(theme::ACCENT_BLUE, 0.28), 6.0);
            draw_bezier(&mut frame, p1, p2, theme::ACCENT_BLUE_HOVER, 2.2);
            Some((*from_kind, *from_id))
        } else {
            None
        };

        // 3. Nodes
        for n in self.nodes {
            let sx = n.x + self.pan.x;
            let sy = n.y + self.pan.y;
            let alpha = if n.pending { 0.62 } else { 1.0 };

            // Card body
            let rect_path = Path::rounded_rectangle(
                Point::new(sx, sy),
                Size::new(NODE_WIDTH, NODE_HEIGHT),
                12.0.into(),
            );
            frame.fill(&rect_path, theme::with_alpha(theme::BG_CARD, alpha));

            let is_hovered = hover_world.is_some_and(|hw| {
                Rectangle::new(Point::new(n.x, n.y), Size::new(NODE_WIDTH, NODE_HEIGHT))
                    .contains(hw)
            });
            let border_c = if is_hovered {
                theme::BORDER_STRONG
            } else {
                theme::BORDER_CARD
            };
            frame.stroke(
                &rect_path,
                Stroke::default()
                    .with_color(theme::with_alpha(border_c, alpha))
                    .with_width(1.0),
            );

            // Top category accent strip
            frame.fill_rectangle(
                Point::new(sx + 12.0, sy + 1.0),
                Size::new(NODE_WIDTH - 24.0, 2.5),
                theme::with_alpha(n.tint, alpha),
            );

            // Category badge
            let badge_bg = Path::rounded_rectangle(
                Point::new(sx + 12.0, sy + 12.0),
                Size::new(34.0, 18.0),
                5.0.into(),
            );
            frame.fill(&badge_bg, theme::with_alpha(n.tint, 0.16 * alpha));
            frame.fill_text(Text {
                content: n.badge.to_string(),
                position: Point::new(sx + 18.0, sy + 15.0),
                color: theme::with_alpha(n.tint, alpha),
                size: 10.0.into(),
                ..Default::default()
            });

            // Title
            let max_title = if n.kind == NodeKind::Channel { 16 } else { 19 };
            frame.fill_text(Text {
                content: truncate_name(&n.name, max_title),
                position: Point::new(sx + 52.0, sy + 14.0),
                color: theme::with_alpha(theme::TEXT_PRIMARY, alpha),
                size: 12.0.into(),
                ..Default::default()
            });

            // Channel solo and delete buttons
            if n.kind == NodeKind::Channel {
                let solo = Path::rounded_rectangle(
                    Point::new(sx + NODE_WIDTH - 52.0, sy + 10.0),
                    Size::new(20.0, 20.0),
                    5.0.into(),
                );
                frame.fill(
                    &solo,
                    if n.solo {
                        theme::with_alpha(theme::METER_AMBER, 0.18)
                    } else {
                        theme::BG_CONTROL
                    },
                );
                frame.fill_text(Text {
                    content: "S".to_string(),
                    position: Point::new(sx + NODE_WIDTH - 45.5, sy + 13.5),
                    color: if n.solo { theme::METER_AMBER } else { theme::TEXT_SECONDARY },
                    size: 10.5.into(),
                    ..Default::default()
                });
                let del_hovered = hover_world.is_some_and(|hw| delete_rect(n).contains(hw));
                if del_hovered {
                    let dr = Path::rounded_rectangle(
                        Point::new(sx + NODE_WIDTH - 28.0, sy + 10.0),
                        Size::new(20.0, 20.0),
                        5.0.into(),
                    );
                    frame.fill(&dr, theme::DANGER_BG_HOVER);
                }
                frame.fill_text(Text {
                    content: "×".to_string(),
                    position: Point::new(sx + NODE_WIDTH - 22.0, sy + 12.0),
                    color: if del_hovered { theme::DANGER_RED } else { theme::TEXT_MUTED },
                    size: 13.0.into(),
                    ..Default::default()
                });
            }

            // Mini VU bar (row 2)
            let vu_w = NODE_WIDTH - 24.0;
            frame.fill_rectangle(
                Point::new(sx + 12.0, sy + 44.0),
                Size::new(vu_w, 5.0),
                theme::BG_WELL,
            );
            let vu = n.vu_level.clamp(0.0, 1.0);
            if !n.pending && vu > 0.01 {
                let vu_color = if vu > 0.90 {
                    theme::DANGER_RED
                } else if vu > 0.70 {
                    theme::METER_AMBER
                } else {
                    theme::SIGNAL_GREEN
                };
                frame.fill_rectangle(
                    Point::new(sx + 12.0, sy + 44.0),
                    Size::new(vu_w * vu, 5.0),
                    vu_color,
                );
            }

            if n.pending {
                frame.fill_text(Text {
                    content: if n.absent {
                        "UNAVAILABLE — saved route".to_string()
                    } else {
                        "IDLE — drag port to capture".to_string()
                    },
                    position: Point::new(sx + 12.0, sy + 72.0),
                    color: theme::TEXT_MUTED,
                    size: 11.0.into(),
                    ..Default::default()
                });
            } else {
                // Mute button
                let m_rect = Path::rounded_rectangle(
                    Point::new(sx + 12.0, sy + 69.0),
                    Size::new(22.0, 22.0),
                    6.0.into(),
                );
                frame.fill(
                    &m_rect,
                    if n.muted { theme::DANGER_BG } else { theme::BG_CONTROL },
                );
                frame.stroke(
                    &m_rect,
                    Stroke::default()
                        .with_color(if n.muted {
                            theme::with_alpha(theme::DANGER_RED, 0.5)
                        } else {
                            theme::BORDER_CARD
                        })
                        .with_width(1.0),
                );
                frame.fill_text(Text {
                    content: "M".to_string(),
                    position: Point::new(sx + 18.5, sy + 74.0),
                    color: if n.muted { theme::DANGER_RED } else { theme::TEXT_SECONDARY },
                    size: 10.5.into(),
                    ..Default::default()
                });

                // Volume slider track + fill + thumb
                let bar_w = NODE_WIDTH - 88.0;
                let bar_x = sx + 42.0;
                let bar_y = sy + 78.0;
                let track = Path::rounded_rectangle(
                    Point::new(bar_x, bar_y),
                    Size::new(bar_w, 4.0),
                    2.0.into(),
                );
                frame.fill(&track, theme::BG_CONTROL);

                let ratio = n.volume.min(MAX_VOLUME) as f32 / MAX_VOLUME as f32;
                if ratio > 0.0 {
                    let fill = Path::rounded_rectangle(
                        Point::new(bar_x, bar_y),
                        Size::new(bar_w * ratio, 4.0),
                        2.0.into(),
                    );
                    frame.fill(&fill, theme::ACCENT_BLUE);
                }
                let thumb = Path::circle(Point::new(bar_x + bar_w * ratio, bar_y + 2.0), 5.5);
                frame.fill(&thumb, theme::ACCENT_BLUE_HOVER);

                // Percent readout
                frame.fill_text(Text {
                    content: if n.muted {
                        "OFF".to_string()
                    } else {
                        format!("{}%", n.volume)
                    },
                    position: Point::new(sx + NODE_WIDTH - 38.0, sy + 73.0),
                    color: theme::volume_color(n.volume, n.muted),
                    size: 10.5.into(),
                    ..Default::default()
                });
            }

            // Ports
            let draw_port = |frame: &mut Frame, px: f32, py: f32, pkind: PortKind| {
                let ps = Point::new(px + self.pan.x, py + self.pan.y);
                let is_compat = active_wire_from.is_some_and(|(fk, fid)| {
                    compatible_ports(fk, pkind)
                        && !(fid == n.id
                            && matches!(
                                (fk, pkind),
                                (PortKind::ChannelOut, PortKind::ChannelIn)
                                    | (PortKind::ChannelIn, PortKind::ChannelOut)
                            ))
                });
                if is_compat {
                    let halo = Path::circle(ps, PORT_RADIUS + 4.5);
                    frame.fill(&halo, theme::with_alpha(theme::ACCENT_BLUE, 0.25));
                }
                let p_circle = Path::circle(ps, PORT_RADIUS);
                let fill_c = if is_compat {
                    theme::ACCENT_BLUE_HOVER
                } else if active_wire_from.is_some() {
                    theme::with_alpha(n.tint, 0.35)
                } else {
                    n.tint
                };
                frame.fill(&p_circle, fill_c);
                frame.stroke(
                    &p_circle,
                    Stroke::default().with_color(theme::BG_WINDOW).with_width(2.0),
                );
            };

            let cy = n.y + NODE_HEIGHT * 0.5;
            match n.kind {
                NodeKind::Input => draw_port(&mut frame, n.x + NODE_WIDTH, cy, PortKind::Input),
                NodeKind::Channel => {
                    draw_port(&mut frame, n.x, cy, PortKind::ChannelIn);
                    draw_port(&mut frame, n.x + NODE_WIDTH, cy, PortKind::ChannelOut);
                }
                NodeKind::Output => draw_port(&mut frame, n.x, cy, PortKind::Output),
            }
        }

        vec![frame.into_geometry()]
    }
}

pub fn auto_layout_positions(
    input_keys: &[String],
    channel_keys: &[String],
    output_keys: &[String],
) -> HashMap<String, (f32, f32)> {
    let mut map = HashMap::new();
    for (i, k) in input_keys.iter().enumerate() {
        map.insert(k.clone(), default_position(0, i));
    }
    for (i, k) in channel_keys.iter().enumerate() {
        map.insert(k.clone(), default_position(1, i));
    }
    for (i, k) in output_keys.iter().enumerate() {
        map.insert(k.clone(), default_position(2, i));
    }
    map
}

pub fn view_patchbay<'a>(
    nodes: &'a [GraphNode],
    edges: &'a [GraphEdge],
    ports: &'a [GraphPort],
    pan: Point,
) -> Element<'a, GraphEvent> {
    Canvas::new(GraphPatchbay {
        nodes,
        edges,
        ports,
        pan,
    })
    .width(Length::Fill)
    .height(Length::Fill)
    .into()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_port_compatibility() {
        assert!(compatible_ports(PortKind::Input, PortKind::ChannelIn));
        assert!(compatible_ports(PortKind::ChannelIn, PortKind::Input));
        assert!(compatible_ports(PortKind::ChannelOut, PortKind::Output));
        assert!(compatible_ports(PortKind::Output, PortKind::ChannelOut));
        assert!(compatible_ports(PortKind::ChannelOut, PortKind::ChannelIn));
        assert!(compatible_ports(PortKind::ChannelIn, PortKind::ChannelOut));

        assert!(!compatible_ports(PortKind::Input, PortKind::Output));
        assert!(!compatible_ports(PortKind::Input, PortKind::Input));
        assert!(!compatible_ports(PortKind::ChannelOut, PortKind::ChannelOut));
        assert!(!compatible_ports(PortKind::Output, PortKind::Output));
    }

    #[test]
    fn test_hit_test_port_prefers_nearest_compatible() {
        let ports = vec![
            GraphPort {
                kind: PortKind::Input,
                id: 1,
                x: 100.0,
                y: 100.0,
            },
            GraphPort {
                kind: PortKind::ChannelIn,
                id: 2,
                x: 110.0,
                y: 100.0,
            },
        ];
        let hit = hit_test_port(&ports, Point::new(102.0, 100.0), Some((PortKind::Input, 1)))
            .expect("should match compatible ChannelIn within radius");
        assert_eq!(hit.kind, PortKind::ChannelIn);
        assert_eq!(hit.id, 2);
    }

    #[test]
    fn test_hit_test_port_rejects_self_channel() {
        let ports = vec![
            GraphPort {
                kind: PortKind::ChannelIn,
                id: 1,
                x: 100.0,
                y: 100.0,
            },
            GraphPort {
                kind: PortKind::ChannelIn,
                id: 2,
                x: 112.0,
                y: 100.0,
            },
        ];
        let hit = hit_test_port(&ports, Point::new(101.0, 100.0), Some((PortKind::ChannelOut, 1)))
            .expect("should skip self ChannelIn and match channel 2");
        assert_eq!(hit.id, 2);
    }

    #[test]
    fn test_volume_bar_reaches_200_and_finds_unity() {
        let (left, width) = (42.0, NODE_WIDTH - 88.0);
        assert_eq!(volume_from_world_x(0.0, left - 50.0), 0);
        assert_eq!(volume_from_world_x(0.0, left + width * 0.25), 50);
        for near in [-1.0, 0.0, 1.0] {
            assert_eq!(volume_from_world_x(0.0, left + width * 0.5 + near), 100);
        }
        assert_eq!(volume_from_world_x(0.0, left + width + 50.0), MAX_VOLUME);
    }

    #[test]
    fn test_bezier_midpoint_symmetry() {
        let m = bezier_midpoint(100.0, 200.0, 300.0, 400.0);
        assert!((m.x - 200.0).abs() < 0.01);
        assert!((m.y - 300.0).abs() < 0.01);
    }

    #[test]
    fn test_auto_layout_columns() {
        let pos = auto_layout_positions(
            &["input:1".into()],
            &["channel:1".into()],
            &["output:1".into()],
        );
        assert!(pos["input:1"].0 < pos["channel:1"].0);
        assert!(pos["channel:1"].0 < pos["output:1"].0);
    }
}
