use iced::widget::{button, container, pick_list, scrollable, slider, text_input};
use iced::{Background, Border, Color, Shadow, Theme, Vector};

// Windows 11 dark appearance (design-lab-iced "Windows 11"): Mica greys, hairline separators, teal-blue accent.
pub const BG_WINDOW: Color = Color::from_rgb(0x20 as f32 / 255.0, 0x20 as f32 / 255.0, 0x20 as f32 / 255.0);
pub const BG_BAR: Color = Color::from_rgb(0x1c as f32 / 255.0, 0x1c as f32 / 255.0, 0x1c as f32 / 255.0);
pub const BG_CARD: Color = Color::from_rgb(0x2b as f32 / 255.0, 0x2b as f32 / 255.0, 0x2b as f32 / 255.0);
pub const BG_WELL: Color = Color::from_rgb(0x1f as f32 / 255.0, 0x1f as f32 / 255.0, 0x1f as f32 / 255.0);
pub const BG_CONTROL: Color = Color::from_rgb(0x32 as f32 / 255.0, 0x32 as f32 / 255.0, 0x32 as f32 / 255.0);
pub const BG_CONTROL_HOVER: Color = Color::from_rgb(0x3d as f32 / 255.0, 0x3d as f32 / 255.0, 0x3d as f32 / 255.0);
pub const BG_CONTROL_PRESSED: Color = Color::from_rgb(0x2a as f32 / 255.0, 0x2a as f32 / 255.0, 0x2a as f32 / 255.0);

pub const BORDER_SUBTLE: Color = Color::from_rgb(0x33 as f32 / 255.0, 0x33 as f32 / 255.0, 0x33 as f32 / 255.0);
pub const BORDER_CARD: Color = Color::from_rgb(0x3f as f32 / 255.0, 0x3f as f32 / 255.0, 0x3f as f32 / 255.0);
pub const BORDER_STRONG: Color = Color::from_rgb(0x5c as f32 / 255.0, 0x5c as f32 / 255.0, 0x5c as f32 / 255.0);

pub const ACCENT_BLUE: Color = Color::from_rgb(0x1b as f32 / 255.0, 0x6a as f32 / 255.0, 0x82 as f32 / 255.0);
pub const ACCENT_BLUE_HOVER: Color = Color::from_rgb(0x2a as f32 / 255.0, 0x7f as f32 / 255.0, 0x99 as f32 / 255.0);
pub const ACCENT_BLUE_PRESSED: Color = Color::from_rgb(0x14 as f32 / 255.0, 0x56 as f32 / 255.0, 0x6a as f32 / 255.0);

pub const SIGNAL_GREEN: Color = Color::from_rgb(0x6c as f32 / 255.0, 0xcb as f32 / 255.0, 0x5f as f32 / 255.0);
pub const METER_AMBER: Color = Color::from_rgb(0xfc as f32 / 255.0, 0xe1 as f32 / 255.0, 0x00 as f32 / 255.0);
pub const DANGER_RED: Color = Color::from_rgb(0xff as f32 / 255.0, 0x99 as f32 / 255.0, 0xa4 as f32 / 255.0);
pub const DANGER_BG: Color = Color::from_rgb(0x3a as f32 / 255.0, 0x1d as f32 / 255.0, 0x21 as f32 / 255.0);
pub const DANGER_BG_HOVER: Color = Color::from_rgb(0x4a as f32 / 255.0, 0x24 as f32 / 255.0, 0x29 as f32 / 255.0);
pub const CONNECTING_VIOLET: Color = Color::from_rgb(0xA7 as f32 / 255.0, 0x8B as f32 / 255.0, 0xFA as f32 / 255.0);

pub const TEXT_PRIMARY: Color = Color::from_rgb(0xff as f32 / 255.0, 0xff as f32 / 255.0, 0xff as f32 / 255.0);
pub const TEXT_SECONDARY: Color = Color::from_rgb(0xc5 as f32 / 255.0, 0xc5 as f32 / 255.0, 0xc5 as f32 / 255.0);
pub const TEXT_MUTED: Color = Color::from_rgb(0x9d as f32 / 255.0, 0x9d as f32 / 255.0, 0x9d as f32 / 255.0);

pub const TINT_SPEAKER: Color = Color::from_rgb(0xA7 as f32 / 255.0, 0x8B as f32 / 255.0, 0xFA as f32 / 255.0);
pub const TINT_WIRED: Color = Color::from_rgb(0x2D as f32 / 255.0, 0xD4 as f32 / 255.0, 0xBF as f32 / 255.0);
pub const TINT_BLUETOOTH: Color = Color::from_rgb(0x38 as f32 / 255.0, 0xBD as f32 / 255.0, 0xF8 as f32 / 255.0);
pub const TINT_APP: Color = Color::from_rgb(0xFB as f32 / 255.0, 0xBF as f32 / 255.0, 0x24 as f32 / 255.0);
pub const TINT_NETWORK: Color = Color::from_rgb(0xF4 as f32 / 255.0, 0x72 as f32 / 255.0, 0xB6 as f32 / 255.0);
pub const TINT_UNKNOWN: Color = Color::from_rgb(0x7D as f32 / 255.0, 0x88 as f32 / 255.0, 0x9E as f32 / 255.0);

pub fn with_alpha(color: Color, alpha: f32) -> Color {
    Color { a: alpha, ..color }
}

pub fn source_badge_and_tint(kind: &str, device_type: &str) -> (&'static str, Color) {
    match kind {
        "system" => ("SYS", ACCENT_BLUE),
        "app" => ("APP", TINT_APP),
        "network" => ("NET", TINT_NETWORK),
        _ => match device_type {
            "wired" => ("MIC", TINT_WIRED),
            "bluetooth" => ("BT", TINT_BLUETOOTH),
            "speaker" => ("SPK", TINT_SPEAKER),
            _ => ("IN", TINT_WIRED),
        },
    }
}

pub fn output_badge_and_tint(device_type: &str) -> (&'static str, Color) {
    match device_type {
        "speaker" => ("SPK", TINT_SPEAKER),
        "wired" => ("USB", TINT_WIRED),
        "bluetooth" => ("BT", TINT_BLUETOOTH),
        _ => ("OUT", TINT_UNKNOWN),
    }
}

pub fn send_state_color(state: &str) -> Color {
    match state {
        "streaming" => SIGNAL_GREEN,
        "connecting" => CONNECTING_VIOLET,
        "unconfirmed" => METER_AMBER,
        "offline" | "error" => DANGER_RED,
        _ => BORDER_CARD,
    }
}

pub fn studio_theme() -> Theme {
    Theme::custom(
        "Windows 11 Dark".to_string(),
        iced::theme::Palette {
            background: BG_WINDOW,
            text: TEXT_PRIMARY,
            primary: ACCENT_BLUE,
            success: SIGNAL_GREEN,
            warning: METER_AMBER,
            danger: DANGER_RED,
        },
    )
}

pub fn bar_style(_theme: &Theme) -> container::Style {
    container::Style {
        background: Some(Background::Color(BG_BAR)),
        border: Border {
            color: BORDER_SUBTLE,
            width: 1.0,
            radius: 0.0.into(),
        },
        text_color: Some(TEXT_PRIMARY),
        ..Default::default()
    }
}

pub fn card_style(border_color: Color, border_width: f32) -> impl Fn(&Theme) -> container::Style {
    move |_theme: &Theme| container::Style {
        background: Some(Background::Color(BG_CARD)),
        border: Border {
            color: border_color,
            width: border_width,
            radius: 8.0.into(),
        },
        shadow: Shadow {
            color: Color::from_rgba(0.0, 0.0, 0.0, 0.25),
            offset: Vector::new(0.0, 4.0),
            blur_radius: 14.0,
        },
        text_color: Some(TEXT_PRIMARY),
        ..Default::default()
    }
}

pub fn modal_style(_theme: &Theme) -> container::Style {
    container::Style {
        background: Some(Background::Color(BG_CARD)),
        border: Border {
            color: BORDER_STRONG,
            width: 1.0,
            radius: 8.0.into(),
        },
        shadow: Shadow {
            color: Color::from_rgba(0.0, 0.0, 0.0, 0.55),
            offset: Vector::new(0.0, 12.0),
            blur_radius: 32.0,
        },
        text_color: Some(TEXT_PRIMARY),
        ..Default::default()
    }
}

pub fn well_style(_theme: &Theme) -> container::Style {
    container::Style {
        background: Some(Background::Color(BG_WELL)),
        border: Border {
            color: BORDER_SUBTLE,
            width: 1.0,
            radius: 8.0.into(),
        },
        text_color: Some(TEXT_PRIMARY),
        ..Default::default()
    }
}

pub fn chip_style(tint: Color) -> impl Fn(&Theme) -> container::Style {
    move |_theme: &Theme| container::Style {
        background: Some(Background::Color(with_alpha(tint, 0.12))),
        border: Border {
            color: with_alpha(tint, 0.35),
            width: 1.0,
            radius: 8.0.into(),
        },
        text_color: Some(TEXT_PRIMARY),
        ..Default::default()
    }
}

pub fn badge_style(tint: Color) -> impl Fn(&Theme) -> container::Style {
    move |_theme: &Theme| container::Style {
        background: Some(Background::Color(with_alpha(tint, 0.16))),
        border: Border {
            color: with_alpha(tint, 0.40),
            width: 1.0,
            radius: 4.0.into(),
        },
        text_color: Some(tint),
        ..Default::default()
    }
}

pub fn scrim_style(_theme: &Theme) -> container::Style {
    container::Style {
        background: Some(Background::Color(Color::from_rgba(0.02, 0.03, 0.05, 0.72))),
        ..Default::default()
    }
}

pub fn pill_primary(_theme: &Theme, status: button::Status) -> button::Style {
    let bg = match status {
        button::Status::Pressed => ACCENT_BLUE_PRESSED,
        button::Status::Hovered => ACCENT_BLUE_HOVER,
        button::Status::Disabled => with_alpha(ACCENT_BLUE, 0.35),
        button::Status::Active => ACCENT_BLUE,
    };
    button::Style {
        background: Some(Background::Color(bg)),
        text_color: Color::WHITE,
        border: Border {
            color: Color::TRANSPARENT,
            width: 0.0,
            radius: 4.0.into(),
        },
        ..Default::default()
    }
}

pub fn pill_secondary(_theme: &Theme, status: button::Status) -> button::Style {
    let bg = match status {
        button::Status::Pressed => BG_CONTROL_PRESSED,
        button::Status::Hovered => BG_CONTROL_HOVER,
        button::Status::Disabled => with_alpha(BG_CONTROL, 0.4),
        button::Status::Active => BG_CONTROL,
    };
    button::Style {
        background: Some(Background::Color(bg)),
        text_color: TEXT_PRIMARY,
        border: Border {
            color: BORDER_CARD,
            width: 1.0,
            radius: 4.0.into(),
        },
        ..Default::default()
    }
}

pub fn pill_danger(_theme: &Theme, status: button::Status) -> button::Style {
    let bg = match status {
        button::Status::Pressed => BG_CONTROL_PRESSED,
        button::Status::Hovered => DANGER_BG_HOVER,
        _ => DANGER_BG,
    };
    button::Style {
        background: Some(Background::Color(bg)),
        text_color: DANGER_RED,
        border: Border {
            color: with_alpha(DANGER_RED, 0.35),
            width: 1.0,
            radius: 4.0.into(),
        },
        ..Default::default()
    }
}

pub fn icon_remove_button(_theme: &Theme, status: button::Status) -> button::Style {
    let (bg, fg) = match status {
        button::Status::Hovered | button::Status::Pressed => (DANGER_BG_HOVER, DANGER_RED),
        _ => (Color::TRANSPARENT, TEXT_MUTED),
    };
    button::Style {
        background: Some(Background::Color(bg)),
        text_color: fg,
        border: Border {
            color: Color::TRANSPARENT,
            width: 0.0,
            radius: 4.0.into(),
        },
        ..Default::default()
    }
}

pub fn segmented_button(active: bool) -> impl Fn(&Theme, button::Status) -> button::Style {
    move |_theme: &Theme, status: button::Status| {
        let (bg, fg, border_c) = if active {
            (BG_CONTROL_HOVER, TEXT_PRIMARY, BORDER_STRONG)
        } else {
            let bg = match status {
                button::Status::Hovered => with_alpha(BG_CONTROL, 0.55),
                _ => Color::TRANSPARENT,
            };
            (bg, TEXT_SECONDARY, Color::TRANSPARENT)
        };
        button::Style {
            background: Some(Background::Color(bg)),
            text_color: fg,
            border: Border {
                color: border_c,
                width: if active { 1.0 } else { 0.0 },
                radius: 4.0.into(),
            },
            ..Default::default()
        }
    }
}

/// Red while muted, amber above 100%.
pub fn volume_color(volume: u32, muted: bool) -> Color {
    if muted {
        DANGER_RED
    } else if volume > 100 {
        METER_AMBER
    } else {
        TEXT_SECONDARY
    }
}

pub fn solo_button(solo: bool) -> impl Fn(&Theme, button::Status) -> button::Style {
    move |theme: &Theme, status: button::Status| {
        let mut style = mute_button(false)(theme, status);
        if solo {
            style.background = Some(Background::Color(with_alpha(METER_AMBER, 0.18)));
            style.text_color = METER_AMBER;
            style.border.color = with_alpha(METER_AMBER, 0.5);
        }
        style
    }
}

pub fn mute_button(muted: bool) -> impl Fn(&Theme, button::Status) -> button::Style {
    move |_theme: &Theme, status: button::Status| {
        let (bg, fg, border_c) = if muted {
            let bg = match status {
                button::Status::Hovered => DANGER_BG_HOVER,
                _ => DANGER_BG,
            };
            (bg, DANGER_RED, with_alpha(DANGER_RED, 0.5))
        } else {
            let bg = match status {
                button::Status::Hovered => BG_CONTROL_HOVER,
                _ => BG_CONTROL,
            };
            (bg, TEXT_SECONDARY, BORDER_CARD)
        };
        button::Style {
            background: Some(Background::Color(bg)),
            text_color: fg,
            border: Border {
                color: border_c,
                width: 1.0,
                radius: 4.0.into(),
            },
            ..Default::default()
        }
    }
}

pub fn ghost_text_button(_theme: &Theme, status: button::Status) -> button::Style {
    let bg = match status {
        button::Status::Hovered => with_alpha(BG_CONTROL, 0.6),
        _ => Color::TRANSPARENT,
    };
    button::Style {
        background: Some(Background::Color(bg)),
        text_color: TEXT_PRIMARY,
        border: Border {
            color: Color::TRANSPARENT,
            width: 0.0,
            radius: 4.0.into(),
        },
        ..Default::default()
    }
}

pub fn studio_slider(_theme: &Theme, status: slider::Status) -> slider::Style {
    let handle_color = match status {
        slider::Status::Hovered | slider::Status::Dragged => ACCENT_BLUE_HOVER,
        slider::Status::Active => ACCENT_BLUE,
    };
    slider::Style {
        rail: slider::Rail {
            backgrounds: (
                Background::Color(ACCENT_BLUE),
                Background::Color(BG_CONTROL),
            ),
            width: 4.0,
            border: Border {
                radius: 2.0.into(),
                ..Default::default()
            },
        },
        handle: slider::Handle {
            shape: slider::HandleShape::Circle { radius: 6.5 },
            background: Background::Color(handle_color),
            border_width: 2.0,
            border_color: BG_WINDOW,
        },
    }
}

pub fn studio_pick_list(_theme: &Theme, status: pick_list::Status) -> pick_list::Style {
    let (bg, border) = match status {
        pick_list::Status::Hovered | pick_list::Status::Opened { .. } => {
            (BG_CONTROL_HOVER, BORDER_STRONG)
        }
        pick_list::Status::Active => (BG_CONTROL, BORDER_CARD),
    };
    pick_list::Style {
        text_color: TEXT_PRIMARY,
        placeholder_color: TEXT_MUTED,
        handle_color: TEXT_SECONDARY,
        background: Background::Color(bg),
        border: Border {
            color: border,
            width: 1.0,
            radius: 8.0.into(),
        },
    }
}

pub fn studio_pick_list_menu(_theme: &Theme) -> iced::overlay::menu::Style {
    iced::overlay::menu::Style {
        background: Background::Color(BG_CARD),
        border: Border {
            color: BORDER_STRONG,
            width: 1.0,
            radius: 8.0.into(),
        },
        text_color: TEXT_PRIMARY,
        selected_text_color: Color::WHITE,
        selected_background: Background::Color(ACCENT_BLUE),
        shadow: Shadow {
            color: Color::from_rgba(0.0, 0.0, 0.0, 0.45),
            offset: Vector::new(0.0, 6.0),
            blur_radius: 16.0,
        },
    }
}

pub fn studio_text_input(_theme: &Theme, status: text_input::Status) -> text_input::Style {
    let border_color = match status {
        text_input::Status::Focused { .. } => ACCENT_BLUE,
        text_input::Status::Hovered => BORDER_STRONG,
        text_input::Status::Active | text_input::Status::Disabled => BORDER_CARD,
    };
    text_input::Style {
        background: Background::Color(BG_WELL),
        border: Border {
            color: border_color,
            width: 1.0,
            radius: 4.0.into(),
        },
        icon: TEXT_SECONDARY,
        placeholder: TEXT_MUTED,
        value: TEXT_PRIMARY,
        selection: with_alpha(ACCENT_BLUE, 0.35),
    }
}

pub fn studio_scrollable(_theme: &Theme, status: scrollable::Status) -> scrollable::Style {
    let scroller_color = match status {
        scrollable::Status::Hovered { .. } | scrollable::Status::Dragged { .. } => BORDER_STRONG,
        scrollable::Status::Active { .. } => BORDER_CARD,
    };
    let rail = scrollable::Rail {
        background: None,
        border: Border::default(),
        scroller: scrollable::Scroller {
            background: Background::Color(scroller_color),
            border: Border {
                radius: 4.0.into(),
                ..Default::default()
            },
        },
    };
    scrollable::Style {
        container: container::Style::default(),
        vertical_rail: rail,
        horizontal_rail: rail,
        gap: None,
        auto_scroll: scrollable::AutoScroll {
            background: Background::Color(BG_CARD),
            border: Border::default(),
            shadow: Shadow::default(),
            icon: TEXT_SECONDARY,
        },
    }
}
