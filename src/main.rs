#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

mod app;
mod ffi;
mod graph;
mod theme;
mod widgets;

use app::AudioRouterApp;
use iced::{window, Font, Size};

const INTER_FONT_BYTES: &[u8] = include_bytes!("../ui/fonts/Inter-Variable.ttf");

fn main() -> iced::Result {
    // Before anything reads the settings or touches the audio devices.
    if !ffi::ffi::acquire_instance_lock() {
        ffi::ffi::show_already_running();
        return Ok(());
    }

    iced::application(
        AudioRouterApp::boot,
        AudioRouterApp::update,
        AudioRouterApp::view,
    )
    .title("AudioRouter")
    .theme(AudioRouterApp::theme)
    .subscription(AudioRouterApp::subscription)
    .font(INTER_FONT_BYTES)
    .default_font(Font::with_name("Segoe UI Variable"))
    .window(window::Settings {
        size: Size::new(1120.0, 700.0),
        min_size: Some(Size::new(860.0, 540.0)),
        exit_on_close_request: false,
        ..Default::default()
    })
    .run()
}
