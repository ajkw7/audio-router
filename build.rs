fn main() {
    let cpp_sources = [
        "bridge/audio_bridge.cpp",
        "audio_engine.cpp",
        "audio_inputs.cpp",
        "audio_mixer.cpp",
        "audio_network_server.cpp",
        "audio_platform.cpp",
        "network_sender.cpp",
        "source_watcher.cpp",
        "config_store.cpp",
    ];

    let mut build = cxx_build::bridge("src/ffi.rs");
    build.include(".");
    for src in &cpp_sources {
        build.file(src);
        println!("cargo:rerun-if-changed={src}");
    }

    let target_os = std::env::var("CARGO_CFG_TARGET_OS").unwrap_or_default();
    let target_env = std::env::var("CARGO_CFG_TARGET_ENV").unwrap_or_default();
    if target_os == "windows" && target_env != "msvc" {
        panic!(
            "AudioRouter on Windows requires the MSVC-ABI Rust toolchain (stable-x86_64-pc-windows-msvc) \
and MSVC + Windows SDK headers (audioclientactivationparams.h, wrl/client.h). \
Run `rustup override set stable-x86_64-pc-windows-msvc` or `.\\setup.ps1`."
        );
    }
    if target_os == "windows" {
        build
            .define("NOMINMAX", None)
            .define("WIN32_LEAN_AND_MEAN", None);
    }
    if target_env == "msvc" {
        build.flag("/std:c++20").flag("/EHsc");
    } else {
        build.flag("-std=c++20");
    }

    build.compile("audio_router_core");

    for header in [
        "src/ffi.rs",
        "bridge/audio_bridge.h",
        "audio_dsp.h",
        "audio_engine.h",
        "audio_internal.h",
        "config_store.h",
        "net_auth.h",
        "net_protocol.h",
        "net_sockets.h",
        "pending_routes.h",
        "network_sender.h",
        "default_devices.h",
        "source_watcher.h",
        "miniaudio.h",
    ] {
        println!("cargo:rerun-if-changed={header}");
    }

    let target_os = std::env::var("CARGO_CFG_TARGET_OS").unwrap_or_default();
    match target_os.as_str() {
        "windows" => {
            for lib in [
                "ole32", "winmm", "mmdevapi", "shell32", "ws2_32", "dwmapi", "avrt", "user32",
                "gdi32",
            ] {
                println!("cargo:rustc-link-lib={lib}");
            }
        }
        "macos" => {
            for fw in ["CoreAudio", "AudioToolbox", "CoreFoundation"] {
                println!("cargo:rustc-link-lib=framework={fw}");
            }
        }
        "linux" => {
            for lib in ["pthread", "dl", "m"] {
                println!("cargo:rustc-link-lib={lib}");
            }
        }
        _ => {}
    }
}
