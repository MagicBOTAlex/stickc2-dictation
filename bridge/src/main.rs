use std::env;
use std::error::Error;
use std::fs;
use std::io::{self, Write};
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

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
const BLUETOOTH_ADDRESS: &str = "E8:6B:EA:2F:24:36";
const BATTERY_POLL_SECS: u64 = 30;

fn log(message: &str) {
    println!("stickc2-bridge: {message}");
}

fn epoch_secs() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_secs()
}

fn local_timestamp() -> String {
    Command::new("date")
        .arg("+%Y-%m-%dT%H:%M:%S%z")
        .output()
        .ok()
        .filter(|output| output.status.success())
        .map(|output| String::from_utf8_lossy(&output.stdout).trim().to_string())
        .filter(|text| !text.is_empty())
        .unwrap_or_else(|| epoch_secs().to_string())
}

fn battery_log_path() -> PathBuf {
    let base = env::var_os("XDG_STATE_HOME")
        .map(PathBuf::from)
        .or_else(|| env::var_os("HOME").map(|home| PathBuf::from(home).join(".local/state")))
        .unwrap_or_else(|| PathBuf::from("/tmp"));
    base.join("stickc2-dictation").join("battery.csv")
}

fn append_battery_csv(
    timestamp: &str,
    event: &str,
    percent: Option<u8>,
    delta: Option<i32>,
    elapsed: Option<u64>,
    note: &str,
) {
    let path = battery_log_path();
    if let Some(parent) = path.parent() {
        let _ = fs::create_dir_all(parent);
    }
    let new_file = !path.exists();
    let Ok(mut file) = fs::OpenOptions::new().create(true).append(true).open(&path) else {
        return;
    };
    if new_file {
        let _ = writeln!(
            file,
            "timestamp,event,battery_percent,delta_percent,seconds_since_previous,note"
        );
    }
    let _ = writeln!(
        file,
        "{timestamp},{event},{},{},{},{note}",
        percent.map(|p| p.to_string()).unwrap_or_default(),
        delta.map(|d| d.to_string()).unwrap_or_default(),
        elapsed.map(|e| e.to_string()).unwrap_or_default(),
    );
}

fn read_battery_percent() -> Option<u8> {
    let output = Command::new("bluetoothctl")
        .args(["info", BLUETOOTH_ADDRESS])
        .output()
        .ok()?;
    if !output.status.success() {
        return None;
    }
    let text = String::from_utf8_lossy(&output.stdout);
    for line in text.lines() {
        let Some(rest) = line.trim().strip_prefix("Battery Percentage:") else {
            continue;
        };
        if let Some(start) = rest.rfind('(') {
            let inner = &rest[start + 1..];
            if let Some(end) = inner.find(')') {
                return inner[..end].trim().parse::<u8>().ok();
            }
        }
        return rest.trim().parse::<u8>().ok();
    }
    None
}

struct BatteryTracker {
    last_percent: Option<u8>,
    last_reported: Option<u8>,
    last_event_epoch: Option<u64>,
    next_poll: Instant,
}

impl BatteryTracker {
    fn new() -> Self {
        Self {
            last_percent: None,
            last_reported: None,
            last_event_epoch: None,
            next_poll: Instant::now(),
        }
    }

    fn record(&mut self, event: &str, percent: Option<u8>, note: &str) {
        let now = epoch_secs();
        let delta = if event == "disconnected" {
            None
        } else {
            match (percent, self.last_percent) {
                (Some(current), Some(previous)) => Some(current as i32 - previous as i32),
                _ => None,
            }
        };
        let elapsed = self.last_event_epoch.map(|previous| now.saturating_sub(previous));
        let timestamp = local_timestamp();

        match percent {
            Some(value) => log(&format!(
                "battery log [{event}]: {value}%{}{}",
                delta.map(|d| format!(" ({d:+}%)")).unwrap_or_default(),
                elapsed.map(|e| format!(" after {e}s")).unwrap_or_default(),
            )),
            None => log(&format!("battery log [{event}]: unknown charge")),
        }
        append_battery_csv(&timestamp, event, percent, delta, elapsed, note);

        if let Some(value) = percent {
            self.last_percent = Some(value);
        }
        self.last_event_epoch = Some(now);
    }

    fn connected(&mut self) {
        let percent = read_battery_percent();
        self.record("connected", percent, "device attached (awake or woke)");
        // If BlueZ has not populated Battery1 yet, make the first poll report
        // it even when the percentage equals the pre-sleep value.
        self.last_reported = percent;
        self.next_poll = Instant::now() + Duration::from_secs(BATTERY_POLL_SECS);
    }

    fn disconnected(&mut self) {
        self.record(
            "disconnected",
            self.last_percent,
            "device lost (idle deep sleep or power off)",
        );
    }

    fn poll(&mut self) {
        let now = Instant::now();
        if now < self.next_poll {
            return;
        }
        self.next_poll = now + Duration::from_secs(BATTERY_POLL_SECS);
        if let Some(percent) = read_battery_percent() {
            if Some(percent) != self.last_reported {
                self.record("battery", Some(percent), "charge changed while connected");
                self.last_reported = Some(percent);
            }
        }
    }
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
    battery: &mut BatteryTracker,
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
    battery.connected();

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

    while !terminate.load(Ordering::Relaxed) {
        battery.poll();
        match device.fetch_events() {
            Ok(events) => {
                for event in events {
                    if event.event_type() == EventType::KEY {
                        if event.code() == f13 {
                            match event.value() {
                                1 if !held => {
                                    held = true;
                                    // Direct dictation into the focused app.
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
    if !terminate.load(Ordering::Relaxed) {
        battery.disconnected();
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
        "waiting for keyboard '{DEVICE_NAME}' (F13 -> Vocalinux Start/Stop, other keys forwarded)"
    ));

    let mut battery = BatteryTracker::new();
    while !terminate.load(Ordering::Relaxed) {
        match find_device() {
            Some((path, device)) => {
                if let Err(error) = run_device(&path, device, &terminate, &mut battery) {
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
