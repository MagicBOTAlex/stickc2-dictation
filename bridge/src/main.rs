use std::env;
use std::error::Error;
use std::fs;
use std::io;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::thread;
use std::time::Duration;

use evdev::uinput::{ VirtualDevice, VirtualDeviceBuilder };
use evdev::{
    AttributeSet, Device, EventType, InputEvent, KeyCode, SynchronizationCode,
};
use signal_hook::consts::{SIGINT, SIGTERM};
use signal_hook::flag;

const DEVICE_NAME: &str = "StickC2 Dictate";
const VIRTUAL_NAME: &str = "StickC2 Dictate Keys";
const VOCALINUX_BUS: &str = "com.vocalinux.Vocalinux";
const VOCALINUX_PATH: &str = "/com/vocalinux/Vocalinux";
const VOCALINUX_INTERFACE: &str = "com.vocalinux.Vocalinux";

fn log(message: &str) {
    println!("stickc2-bridge: {message}");
}

fn vocalinux(method: &str) -> bool {
    let mut command = Command::new("gdbus");
    command.args([
        "call",
        "--session",
        "--dest",
        VOCALINUX_BUS,
        "--object-path",
        VOCALINUX_PATH,
        "--method",
        &format!("{VOCALINUX_INTERFACE}.{method}"),
    ]);

    // A system service has no login environment; derive the session bus path
    // from the uid it runs as.
    if env::var_os("DBUS_SESSION_BUS_ADDRESS").is_none() {
        let uid = unsafe { libc::getuid() };
        command.env(
            "DBUS_SESSION_BUS_ADDRESS",
            format!("unix:path=/run/user/{uid}/bus"),
        );
    }

    match command.output() {
        Ok(output) if output.status.success() => {
            log(&format!("Vocalinux {method}"));
            true
        }
        Ok(output) => {
            let stderr = String::from_utf8_lossy(&output.stderr);
            log(&format!("Vocalinux {method} failed: {}", stderr.trim()));
            false
        }
        Err(error) => {
            log(&format!("Vocalinux {method} could not run gdbus: {error}"));
            false
        }
    }
}

fn find_device() -> Option<(PathBuf, Device)> {
    let entries = fs::read_dir("/dev/input").ok()?;
    for entry in entries.flatten() {
        let file_name = entry.file_name();
        if !file_name.to_string_lossy().starts_with("event") {
            continue;
        }
        let path = entry.path();
        if let Ok(device) = Device::open(&path) {
            if device.name() == Some(DEVICE_NAME) {
                return Some((path, device));
            }
        }
    }
    None
}

fn ensure_review_window(review: &mut Option<Child>) {
    if let Some(child) = review.as_mut() {
        match child.try_wait() {
            Ok(None) => {
                // Already open: ask the GTK window to present itself again.
                unsafe {
                    libc::kill(child.id() as i32, libc::SIGUSR1);
                }
                return;
            }
            _ => {
                *review = None;
            }
        }
    }

    let binary = env::var("STICKC2_REVIEW_BIN")
        .unwrap_or_else(|_| "stickc2-review".to_string());
    match Command::new(&binary)
        .stdin(Stdio::null())
        .stdout(Stdio::inherit())
        .stderr(Stdio::inherit())
        .spawn()
    {
        Ok(child) => {
            log(&format!("opened review window (pid {})", child.id()));
            *review = Some(child);
        }
        Err(error) => {
            log(&format!(
                "could not open review window '{binary}': {error}"
            ));
        }
    }
}

fn build_virtual_keyboard(device: &Device) -> io::Result<VirtualDevice> {
    let mut keys = match device.supported_keys() {
        Some(keys) => keys.iter().collect::<AttributeSet<KeyCode>>(),
        None => AttributeSet::<KeyCode>::new(),
    };
    // F13 belongs to the dictation bridge, not to applications.
    keys.remove(KeyCode::KEY_F13);
    keys.insert(KeyCode::KEY_ENTER);

    let builder: VirtualDeviceBuilder<'_> = VirtualDevice::builder()?;
    builder.name(VIRTUAL_NAME).with_keys(&keys)?.build()
}

fn run_device(
    path: &Path,
    mut device: Device,
    terminate: &Arc<AtomicBool>,
) -> io::Result<()> {
    log(&format!("found '{DEVICE_NAME}' at {}", path.display()));
    device.grab()?;

    let mut keyboard = match build_virtual_keyboard(&device) {
        Ok(keyboard) => keyboard,
        Err(error) => {
            let _ = device.ungrab();
            return Err(error);
        }
    };

    device.set_nonblocking(true)?;
    log("forwarding non-F13 keys via virtual keyboard");

    let mut held = device
        .get_key_state()
        .map(|keys| keys.contains(KeyCode::KEY_F13))
        .unwrap_or(false);
    if held {
        log("F13 already held when device attached");
        vocalinux("Start");
    }

    let f13 = KeyCode::KEY_F13.code();
    let syn_report = SynchronizationCode::SYN_REPORT.0;
    let mut pending: Vec<InputEvent> = Vec::new();
    let mut result = Ok(());
    let mut review: Option<Child> = None;

    while !terminate.load(Ordering::Relaxed) {
        match device.fetch_events() {
            Ok(events) => {
                for event in events {
                    if event.event_type() == EventType::KEY {
                        if event.code() == f13 {
                            match event.value() {
                                1 if !held => {
                                    held = true;
                                    // Focus the review window first so
                                    // Vocalinux's paste lands there instead of
                                    // in the user's application.
                                    ensure_review_window(&mut review);
                                    thread::sleep(Duration::from_millis(200));
                                    vocalinux("Start");
                                }
                                0 if held => {
                                    held = false;
                                    vocalinux("Stop");
                                }
                                _ => {}
                            }
                        } else {
                            // e.g. button B's Enter: forward to the desktop.
                            pending.push(event);
                        }
                    } else if event.event_type() == EventType::SYNCHRONIZATION
                        && event.code() == syn_report
                        && !pending.is_empty()
                    {
                        if let Err(error) = keyboard.emit(&pending) {
                            result = Err(error);
                            break;
                        }
                        pending.clear();
                    }
                }
                if result.is_err() {
                    break;
                }
            }
            Err(error) if error.kind() == io::ErrorKind::WouldBlock => {
                thread::sleep(Duration::from_millis(5));
            }
            Err(error) => {
                result = Err(error);
                break;
            }
        }
    }

    if held {
        vocalinux("Stop");
    }
    if let Some(mut child) = review.take() {
        unsafe {
            libc::kill(child.id() as i32, libc::SIGTERM);
        }
        let _ = child.wait();
    }
    let _ = device.ungrab();
    log("device released");
    result
}

fn main() -> Result<(), Box<dyn Error>> {
    let terminate = Arc::new(AtomicBool::new(false));
    flag::register(SIGTERM, Arc::clone(&terminate))?;
    flag::register(SIGINT, Arc::clone(&terminate))?;

    log(&format!(
        "waiting for keyboard '{DEVICE_NAME}' (F13 -> review window + Vocalinux Start/Stop, other keys forwarded)"
    ));

    while !terminate.load(Ordering::Relaxed) {
        match find_device() {
            Some((path, device)) => {
                if let Err(error) = run_device(&path, device, &terminate) {
                    if !terminate.load(Ordering::Relaxed) {
                        log(&format!("device error: {error}"));
                    }
                }
                if !terminate.load(Ordering::Relaxed) {
                    thread::sleep(Duration::from_millis(500));
                }
            }
            None => thread::sleep(Duration::from_millis(500)),
        }
    }

    log("stopped");
    Ok(())
}
