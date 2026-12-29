//! Huawei Mouse CD28S (HUAWEI Mouse CD28 / CD28S) manager for macOS
//!
//! Rust + Longbridge gpui-kit（GPUI + gpui-component）
//!
//! Design: dark, compact, single-screen layout with no scrolling, inspired by the Zed editor.
//!   - Top bar: device/mode (also shows operation results) + refresh
//!   - Overview: battery / polling rate / current stage / firmware; colored-dot single-selection toggle below for the active stage + screen-wake guard
//!   - Global polling rate selector (one rate per device profile; selecting 8000 Hz on the receiver automatically uses 4000 Hz)
//!   - DPI slider + input for the active stage (input follows the slider live; written on release)
//!
//! All HID communication is implemented in the bundled `hid_bridge.c` (called from Rust via FFI to IOKit),
//! and runs only on GPUI background executor threads so it never blocks or re-enters the UI main-thread run loop.

extern crate gpui_kit as gpui;

use gpui_kit::component::button::{Button, ButtonVariants as _, Toggle, ToggleGroup, ToggleVariants as _};
use gpui_kit::component::input::{Input, InputEvent, InputState};
use gpui_kit::component::slider::{Slider, SliderEvent, SliderState};
use gpui_kit::component::{ActiveTheme as _, IconName, Sizable as _, StyledExt as _, Theme, ThemeMode, TitleBar, h_flex, v_flex};
use gpui_kit::*;

use std::ffi::{c_char, c_int, CStr};
use std::io::{Read, Write};
use std::os::unix::net::UnixStream;
use std::process::Command;
use std::sync::Mutex;
use std::time::Duration;

const RATE_OPTIONS: [(u32, &str); 7] = [
    (125, "rate_125"),
    (250, "rate_250"),
    (500, "rate_500"),
    (1000, "rate_1000"),
    (2000, "rate_2000"),
    (4000, "rate_4000"),
    (8000, "rate_8000"),
];

const SEIZE_SOCKET: &str = "/var/run/huawei-mouse-seize.sock";
const GUARD_LABEL: &str = "com.local.huawei-mouse.guard";
const GUARD_PLIST_PATH: &str = "/Library/LaunchDaemons/com.local.huawei-mouse.guard.plist";

// ── Localization: system preferred language / per-app override, English by default ─────────────

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Lang {
    En = 0,
    ZhHans = 1,
    ZhHant = 2,
    Ja = 3,
    Ko = 4,
}

#[derive(Clone, Copy)]
struct Tr {
    refresh: &'static str,
    reading: &'static str,
    battery: &'static str,
    polling_rate: &'static str,
    current_stage: &'static str,
    firmware: &'static str,
    stage_n_tpl: &'static str,
    stage_n_dpi_tpl: &'static str,
    active_stage: &'static str,
    protect_off: &'static str,
    protect_on: &'static str,
    wired_only: &'static str,
    disconnected_tpl: &'static str,
    cancelled: &'static str,
    reason_auth_failed: &'static str,
    reason_auth_unavailable: &'static str,
    reason_protection_inactive: &'static str,
    reason_protection_off_failed: &'static str,
    reason_not_found: &'static str,
    reason_no_permission: &'static str,
    reason_timeout: &'static str,
    reason_bad_status: &'static str,
    reason_bad_data: &'static str,
    reason_io: &'static str,
    wired_mode: &'static str,
    nearlink_mode: &'static str,
}

impl Tr {
    fn stage_n(&self, n: usize) -> String {
        self.stage_n_tpl.replace("{n}", &n.to_string())
    }

    fn stage_n_dpi(&self, n: usize, dpi: u32) -> String {
        self.stage_n_dpi_tpl
            .replace("{n}", &n.to_string())
            .replace("{dpi}", &dpi.to_string())
    }

    /// Unified error format: Disconnected (reason), with the reason supplied by the caller as a short phrase.
    fn disconnected(&self, reason: &str) -> String {
        self.disconnected_tpl.replace("{reason}", reason)
    }
}

static EN: Tr = Tr {
    refresh: "Refresh",
    reading: "Reading…",
    battery: "Battery",
    polling_rate: "Polling Rate",
    current_stage: "Current Stage",
    firmware: "Firmware",
    stage_n_tpl: "Stage {n}",
    stage_n_dpi_tpl: "Stage {n} · {dpi} DPI",
    active_stage: "Active Stage",
    protect_off: "Prevent Phantom Events",
    protect_on: "Phantom Events Prevented",
    wired_only: "(wired only)",
    disconnected_tpl: "Disconnected ({reason})",
    cancelled: "Administrator authorization cancelled",
    reason_auth_failed: "Authorization failed",
    reason_auth_unavailable: "Cannot start authorization",
    reason_protection_inactive: "Protection not active",
    reason_protection_off_failed: "Couldn't turn off protection",
    reason_not_found: "Device not found",
    reason_no_permission: "Input Monitoring not granted",
    reason_timeout: "Device not responding",
    reason_bad_status: "Device error",
    reason_bad_data: "Invalid data",
    reason_io: "Communication failed",
    wired_mode: "USB Wired",
    nearlink_mode: "NearLink Dongle",
};

static ZH_HANS: Tr = Tr {
    refresh: "刷新",
    reading: "正在读取…",
    battery: "电量",
    polling_rate: "回报率",
    current_stage: "当前档位",
    firmware: "固件",
    stage_n_tpl: "档位 {n}",
    stage_n_dpi_tpl: "档位 {n} · {dpi} DPI",
    active_stage: "激活档位",
    protect_off: "开启防止幽灵事件",
    protect_on: "已开启防止幽灵事件",
    wired_only: "(仅有线)",
    disconnected_tpl: "已断开连接({reason})",
    cancelled: "已取消管理员授权",
    reason_auth_failed: "管理员授权失败",
    reason_auth_unavailable: "无法启动授权",
    reason_protection_inactive: "防护未生效",
    reason_protection_off_failed: "无法关闭防护",
    reason_not_found: "未找到设备",
    reason_no_permission: "输入监控未授权",
    reason_timeout: "设备无响应",
    reason_bad_status: "设备返回错误",
    reason_bad_data: "数据异常",
    reason_io: "通信失败",
    wired_mode: "USB 有线",
    nearlink_mode: "星闪接收器",
};

static ZH_HANT: Tr = Tr {
    refresh: "重新整理",
    reading: "正在讀取…",
    battery: "電量",
    polling_rate: "回報率",
    current_stage: "當前檔位",
    firmware: "韌體",
    stage_n_tpl: "檔位 {n}",
    stage_n_dpi_tpl: "檔位 {n} · {dpi} DPI",
    active_stage: "啟用檔位",
    protect_off: "開啟防止幽靈事件",
    protect_on: "已開啟防止幽靈事件",
    wired_only: "(僅有線)",
    disconnected_tpl: "已中斷連線({reason})",
    cancelled: "已取消管理員授權",
    reason_auth_failed: "管理員授權失敗",
    reason_auth_unavailable: "無法啟動授權",
    reason_protection_inactive: "防護未生效",
    reason_protection_off_failed: "無法關閉防護",
    reason_not_found: "找不到裝置",
    reason_no_permission: "輸入監控未授權",
    reason_timeout: "裝置無回應",
    reason_bad_status: "裝置回傳錯誤",
    reason_bad_data: "資料異常",
    reason_io: "通訊失敗",
    wired_mode: "USB 有線",
    nearlink_mode: "星閃接收器",
};

static JA: Tr = Tr {
    refresh: "更新",
    reading: "読み込み中…",
    battery: "バッテリー",
    polling_rate: "ポーリング",
    current_stage: "ステージ",
    firmware: "ファーム",
    stage_n_tpl: "ステージ {n}",
    stage_n_dpi_tpl: "ステージ {n} · {dpi} DPI",
    active_stage: "ステージ",
    protect_off: "ゴーストイベント防止を有効にする",
    protect_on: "ゴーストイベント防止 有効",
    wired_only: "(有線のみ)",
    disconnected_tpl: "切断されました（{reason}）",
    cancelled: "管理者認証がキャンセルされました",
    reason_auth_failed: "管理者認証失敗",
    reason_auth_unavailable: "認証を開始できません",
    reason_protection_inactive: "保護が無効",
    reason_protection_off_failed: "保護を解除できません",
    reason_not_found: "デバイス未検出",
    reason_no_permission: "入力監視が未許可",
    reason_timeout: "デバイス応答なし",
    reason_bad_status: "デバイスエラー",
    reason_bad_data: "データ異常",
    reason_io: "通信失敗",
    wired_mode: "USB 有線",
    nearlink_mode: "NearLink レシーバー",
};

static KO: Tr = Tr {
    refresh: "새로고침",
    reading: "읽는 중…",
    battery: "배터리",
    polling_rate: "폴링 레이트",
    current_stage: "현재 단계",
    firmware: "펌웨어",
    stage_n_tpl: "단계 {n}",
    stage_n_dpi_tpl: "단계 {n} · {dpi} DPI",
    active_stage: "활성 단계",
    protect_off: "고스트 이벤트 방지 켜기",
    protect_on: "고스트 이벤트 방지 켜짐",
    wired_only: "(유선 전용)",
    disconnected_tpl: "연결 끊김({reason})",
    cancelled: "관리자 인증이 취소되었습니다",
    reason_auth_failed: "관리자 인증 실패",
    reason_auth_unavailable: "인증을 시작할 수 없음",
    reason_protection_inactive: "보호 비활성",
    reason_protection_off_failed: "보호를 끌 수 없음",
    reason_not_found: "장치를 찾을 수 없음",
    reason_no_permission: "입력 모니터링 미승인",
    reason_timeout: "장치 응답 없음",
    reason_bad_status: "장치 오류",
    reason_bad_data: "데이터 오류",
    reason_io: "통신 실패",
    wired_mode: "USB 유선",
    nearlink_mode: "NearLink 동글",
};

impl Lang {
    fn from_code(code: c_int) -> Self {
        match code {
            1 => Lang::ZhHans,
            2 => Lang::ZhHant,
            3 => Lang::Ja,
            4 => Lang::Ko,
            _ => Lang::En,
        }
    }

    fn code(self) -> c_int {
        self as c_int
    }

    fn name(self) -> &'static str {
        match self {
            Lang::En => "en",
            Lang::ZhHans => "zh-Hans",
            Lang::ZhHant => "zh-Hant",
            Lang::Ja => "ja",
            Lang::Ko => "ko",
        }
    }

    fn detect() -> Self {
        Self::from_code(unsafe { hm_detect_language() })
    }

    fn tr(self) -> &'static Tr {
        match self {
            Lang::En => &EN,
            Lang::ZhHans => &ZH_HANS,
            Lang::ZhHant => &ZH_HANT,
            Lang::Ja => &JA,
            Lang::Ko => &KO,
        }
    }

    /// Shared label column width for the three rows (Active Stage / Polling Rate / DPI) so controls align left.
    fn label_width(self) -> f32 {
        match self {
            Lang::En => 80.0,
            Lang::ZhHans | Lang::ZhHant => 52.0,
            Lang::Ja => 66.0,
            Lang::Ko => 72.0,
        }
    }
}

// ── FFI definitions matching hid_bridge.c ──────────────────────────────

#[repr(C)]
struct HmStatus {
    rate_hz: c_int,
    supported_mask: c_int,
    active_stage: c_int,
    stage_count: c_int,
    stage_enabled: [c_int; 4],
    stage_dpi_x: [c_int; 4],
    stage_dpi_y: [c_int; 4],
    stage_xy_indep: [c_int; 4],
    battery_pct: c_int,
    power_state: c_int,
    firmware: [c_char; 32],
    mode: [c_char; 64],
    device: [c_char; 64],
}

impl Default for HmStatus {
    fn default() -> Self {
        unsafe { std::mem::zeroed() }
    }
}

#[link(name = "hid_bridge", kind = "static")]
extern "C" {
    fn hm_read_status(out: *mut HmStatus, err: *mut c_char, errlen: usize) -> c_int;
    fn hm_set_rate(hz: c_int, err: *mut c_char, errlen: usize) -> c_int;
    fn hm_set_dpi(dpi: c_int, err: *mut c_char, errlen: usize) -> c_int;
    fn hm_set_stage(stage: c_int, err: *mut c_char, errlen: usize) -> c_int;
    fn hm_seize_daemon_main() -> c_int;
    fn hm_set_lang(lang: c_int);
}

#[link(name = "locale", kind = "static")]
extern "C" {
    fn hm_detect_language() -> c_int;
}

fn c_buf_string<const N: usize>(buf: &[c_char; N]) -> String {
    unsafe { CStr::from_ptr(buf.as_ptr()) }.to_string_lossy().trim().to_string()
}

/// Unified error format: Disconnected (reason). The reason comes from the HID bridge return code and is short and localized.
fn hm_error_string(lang: Lang, rc: c_int) -> String {
    let tr = lang.tr();
    let reason = match rc {
        1 => tr.reason_not_found,
        2 => tr.reason_no_permission,
        3 => tr.reason_timeout,
        4 => tr.reason_bad_status,
        6 => tr.reason_bad_data,
        _ => tr.reason_io,
    };
    tr.disconnected(reason)
}

fn xml_escape(value: &str) -> String {
    value
        .replace('&', "&amp;")
        .replace('<', "&lt;")
        .replace('>', "&gt;")
        .replace('"', "&quot;")
        .replace('\'', "&apos;")
}

/// LaunchDaemon that starts this executable in --seize-daemon mode at boot.
fn launch_daemon_plist(executable: &str) -> String {
    format!(
        r#"<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>{GUARD_LABEL}</string>
    <key>ProgramArguments</key>
    <array>
        <string>{}</string>
        <string>--seize-daemon</string>
    </array>
    <key>RunAtLoad</key>
    <true/>
    <key>KeepAlive</key>
    <dict>
        <key>SuccessfulExit</key>
        <false/>
    </dict>
    <key>StandardOutPath</key>
    <string>/var/log/huawei-mouse-seize.log</string>
    <key>StandardErrorPath</key>
    <string>/var/log/huawei-mouse-seize.log</string>
</dict>
</plist>
"#,
        xml_escape(executable)
    )
}

fn normalize_dpi(dpi: i64) -> u32 {
    let clamped = dpi.clamp(100, 30000);
    let rounded = ((clamped + 25) / 50) * 50;
    rounded.clamp(100, 30000) as u32
}

// ── Blocking operations (must run on background threads only) ─────────────────────────────────

fn read_status(lang: Lang) -> Result<HmStatus, String> {
    let mut out = HmStatus::default();
    let mut err = [0 as c_char; 256];
    let rc = unsafe { hm_read_status(&mut out, err.as_mut_ptr(), err.len()) };
    if rc == 0 { Ok(out) } else { Err(hm_error_string(lang, rc)) }
}

fn write_rate(hz: u32, lang: Lang) -> Result<(), String> {
    let mut err = [0 as c_char; 256];
    let rc = unsafe { hm_set_rate(hz as c_int, err.as_mut_ptr(), err.len()) };
    if rc == 0 { Ok(()) } else { Err(hm_error_string(lang, rc)) }
}

fn write_dpi(dpi: u32, lang: Lang) -> Result<(), String> {
    let mut err = [0 as c_char; 256];
    let rc = unsafe { hm_set_dpi(dpi as c_int, err.as_mut_ptr(), err.len()) };
    if rc == 0 { Ok(()) } else { Err(hm_error_string(lang, rc)) }
}

fn write_stage(stage: usize, lang: Lang) -> Result<(), String> {
    let mut err = [0 as c_char; 256];
    let rc = unsafe { hm_set_stage(stage as c_int, err.as_mut_ptr(), err.len()) };
    if rc == 0 { Ok(()) } else { Err(hm_error_string(lang, rc)) }
}

/// Send a command (PAUSE/RESUME/STATUS) to the root daemon socket; returns None if it is not installed.
fn seize_command(cmd: &str) -> Option<String> {
    let mut stream = UnixStream::connect(SEIZE_SOCKET).ok()?;
    let _ = stream.set_read_timeout(Some(Duration::from_millis(800)));
    stream.write_all(format!("{cmd}\n").as_bytes()).ok()?;
    let mut reply = String::new();
    let _ = stream.read_to_string(&mut reply);
    Some(reply)
}

/// If the root daemon holds the composite interface, ask it to release the device first and re-acquire it afterwards.
/// HID_LOCK serializes concurrently triggered refreshes and configuration changes on background threads, preventing overlapping device access.
fn with_hid_access<T>(f: impl FnOnce() -> T) -> T {
    let _guard = HID_LOCK.lock().unwrap_or_else(|e| e.into_inner());
    // PAUSE is needed only while the daemon actually holds the device; in USB wired / unseized mode we access it directly,
    // avoiding a pointless PAUSE/RESUME every 2 seconds in USB mode.
    let paused = if probe_seize_status().seized {
        seize_command("PAUSE").map(|r| r.starts_with("OK")).unwrap_or(false)
    } else {
        false
    };
    if paused {
        std::thread::sleep(Duration::from_millis(150));
    }
    let out = f();
    if paused {
        let _ = seize_command("RESUME");
        std::thread::sleep(Duration::from_millis(80));
    }
    out
}

static HID_LOCK: Mutex<()> = Mutex::new(());

#[derive(Default, Clone, Copy)]
struct SeizeProbe {
    connected: bool,
    paused: bool,
    seized: bool,
    devices: u32,
    dirty: u64,
    /// The current daemon supports its own mouse profile polling (STATUS includes poll=3).
    has_poll: bool,
}

/// Read the root daemon STATUS: running, paused, seized, device count, and event counter.
fn probe_seize_status() -> SeizeProbe {
    let Ok(mut stream) = UnixStream::connect(SEIZE_SOCKET) else {
        return SeizeProbe::default();
    };
    let mut probe = SeizeProbe { connected: true, ..Default::default() };
    let _ = stream.set_read_timeout(Some(Duration::from_millis(800)));
    if stream.write_all(b"STATUS\n").is_err() {
        return probe;
    }
    let mut reply = String::new();
    let _ = stream.read_to_string(&mut reply);
    for part in reply.split_whitespace() {
        if let Some(v) = part.strip_prefix("paused=") {
            probe.paused = v == "1";
        } else if let Some(v) = part.strip_prefix("seized=") {
            probe.seized = v.parse::<u32>().unwrap_or(0) > 0;
        } else if let Some(v) = part.strip_prefix("devices=") {
            probe.devices = v.parse::<u32>().unwrap_or(0);
        } else if let Some(v) = part.strip_prefix("dirty=") {
            probe.dirty = v.parse::<u64>().unwrap_or(0);
        } else if let Some(v) = part.strip_prefix("poll=") {
            probe.has_poll = v.parse::<u32>().unwrap_or(0) >= 3;
        }
    }
    probe
}

/// Return whether the root daemon currently holds the composite HID interface (seized= in STATUS).
fn query_seize_status() -> bool {
    probe_seize_status().seized
}

// ── App state ─────────────────────────────────────────────────────

type Loaded = (bool, Result<HmStatus, String>);

struct MouseApp {
    lang: Lang,
    loaded: bool,
    rate_hz: Option<u32>,
    active_stage: Option<usize>,
    stage_dpi: [Option<u32>; 4],
    stage_enabled: [bool; 4],
    firmware: String,
    mode: String,
    is_wired: bool,
    device: String,
    battery_pct: Option<i32>,
    error: Option<String>,
    message: Option<String>,

    pending_dpi: u32,
    dpi_editing: bool,
    dpi_dragging: bool,

    dpi_input: Entity<InputState>,
    dpi_slider: Entity<SliderState>,
    _subscriptions: Vec<Subscription>,
    _tasks: Vec<Task<()>>,

    seize_active: bool,
    /// Upgrade a legacy daemon only once: send QUIT automatically, then prompt for admin authorization to start the new one.
    legacy_daemon_handled: bool,
}

impl MouseApp {
    fn new(window: &mut Window, cx: &mut Context<Self>) -> Self {
        let lang = Lang::detect();
        unsafe { hm_set_lang(lang.code()) };
        let dpi_input = cx.new(|cx| InputState::new(window, cx).placeholder("100-30000"));
        let dpi_slider = cx.new(|_| {
            SliderState::new()
                .min(100.0)
                .max(30000.0)
                .step(50.0)
                .default_value(1600.0)
        });

        let input_sub = cx.subscribe_in(&dpi_input, window, |this, _, ev: &InputEvent, window, cx| {
            match ev {
                InputEvent::Change => {
                    // Pause auto-refresh only while the user is actually editing the input; focusing the field without changing it does not pause.
                    this.dpi_editing = true;
                    let text = this.dpi_input.read(cx).value();
                    if let Ok(v) = text.trim().parse::<i64>() {
                        let dpi = normalize_dpi(v);
                        this.pending_dpi = dpi;
                        this.dpi_slider.update(cx, |state, cx| state.set_value(dpi as f32, window, cx));
                        cx.notify();
                    }
                }
                InputEvent::PressEnter { .. } | InputEvent::Blur => {
                    this.dpi_editing = false;
                    let text = this.dpi_input.read(cx).value();
                    if let Ok(v) = text.trim().parse::<i64>() {
                        let dpi = normalize_dpi(v);
                        this.pending_dpi = dpi;
                        this.spawn_dpi(dpi, window, cx);
                    } else {
                        let current = this.active_stage_dpi().unwrap_or(this.pending_dpi);
                        this.dpi_input.update(cx, |state, cx| state.set_value(current.to_string(), window, cx));
                    }
                }
                InputEvent::Focus => {
                    // Focusing without edits does not pause auto-refresh (typing emits Change and sets dpi_editing).
                }
            }
        });

        let slider_sub = cx.subscribe_in(&dpi_slider, window, |this, _, ev: &SliderEvent, window, cx| {
            match ev {
                SliderEvent::Change(v) => {
                    let dpi = normalize_dpi(v.start().round() as i64);
                    this.pending_dpi = dpi;
                    this.dpi_dragging = true;
                    // While dragging the slider, the input follows live; HID writes still happen only on Release.
                    this.dpi_input.update(cx, |state, cx| state.set_value(dpi.to_string(), window, cx));
                    cx.notify();
                }
                SliderEvent::Release(v) => {
                    let dpi = normalize_dpi(v.start().round() as i64);
                    this.pending_dpi = dpi;
                    this.dpi_dragging = false;
                    this.dpi_input.update(cx, |state, cx| state.set_value(dpi.to_string(), window, cx));
                    this.spawn_dpi(dpi, window, cx);
                }
            }
        });

        let mut app = Self {
            lang,
            loaded: false,
            rate_hz: None,
            active_stage: None,
            stage_dpi: [None; 4],
            stage_enabled: [false; 4],
            firmware: String::new(),
            mode: String::new(),
            is_wired: false,
            device: String::new(),
            battery_pct: None,
            error: None,
            message: None,
            pending_dpi: 1600,
            dpi_editing: false,
            dpi_dragging: false,
            dpi_input,
            dpi_slider,
            _subscriptions: vec![input_sub, slider_sub],
            _tasks: Vec::new(),
            seize_active: false,
            legacy_daemon_handled: false,
        };
        app.spawn_refresh(window, cx);
        app.spawn_auto_refresh(window, cx);
        app
    }

    /// DPI of the active stage (the mouse has only one active stage at a time).
    fn active_stage_dpi(&self) -> Option<u32> {
        self.active_stage
            .and_then(|n| self.stage_dpi.get(n - 1).copied().flatten())
    }

    fn sync_dpi_controls(&mut self, value: u32, window: &mut Window, cx: &mut Context<Self>) {
        let v = normalize_dpi(value as i64);
        self.pending_dpi = v;
        self.dpi_slider.update(cx, |state, cx| state.set_value(v as f32, window, cx));
        self.dpi_input.update(cx, |state, cx| state.set_value(v.to_string(), window, cx));
    }

    fn apply_loaded(&mut self, window: &mut Window, cx: &mut Context<Self>, seize_active: bool, result: Result<HmStatus, String>) {
        self.seize_active = seize_active;
        match result {
            Ok(st) => {
                self.rate_hz = if st.rate_hz >= 0 { Some(st.rate_hz as u32) } else { None };
                self.active_stage = if (1..=4).contains(&st.active_stage) { Some(st.active_stage as usize) } else { None };
                self.stage_enabled = [
                    st.stage_enabled[0] != 0,
                    st.stage_enabled[1] != 0,
                    st.stage_enabled[2] != 0,
                    st.stage_enabled[3] != 0,
                ];
                for i in 0..4 {
                    self.stage_dpi[i] = if st.stage_dpi_x[i] > 0 { Some(st.stage_dpi_x[i] as u32) } else { None };
                }
                self.firmware = c_buf_string(&st.firmware);
                // The C side returns a stable identifier ("USB" / "NearLink"); display it in the current language here.
                self.is_wired = c_buf_string(&st.mode).contains("USB");
                let tr = self.lang.tr();
                self.mode = if self.is_wired { tr.wired_mode } else { tr.nearlink_mode }.to_string();
                self.device = c_buf_string(&st.device);
                self.battery_pct = if st.battery_pct >= 0 { Some(st.battery_pct) } else { None };
                self.loaded = true;
                self.error = None;
                let dpi = self.active_stage_dpi().unwrap_or(1600);
                self.sync_dpi_controls(dpi, window, cx);
            }
            Err(e) => {
                self.loaded = false;
                self.error = Some(e);
            }
        }
        cx.notify();
    }

    fn push_task(&mut self, task: Task<()>) {
        self._tasks.push(task);
        if self._tasks.len() > 32 {
            let _ = self._tasks.remove(0);
        }
    }

    fn spawn_refresh(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let lang = self.lang;
        let task = cx.spawn_in(window, async move |this, cx| {
            let (seize, status): Loaded = cx
                .background_spawn(async move {
                    let seize = query_seize_status();
                    let status = with_hid_access(|| read_status(lang));
                    (seize, status)
                })
                .await;
            let _ = this.update_in(cx, |this, window, cx| {
                this.apply_loaded(window, cx, seize, status);
            });
        });
        self.push_task(task);
    }

    fn spawn_auto_refresh(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        // Auto-refresh:
        //  - Daemon running: check its STATUS every 2 seconds; read HID only when the event counter changes
        //    (device hotplug, daemon-polled stage/rate/DPI changes, link/power changes);
        //    otherwise leave the daemon's exclusive access undisturbed.
        //  - No daemon: read HID status directly every 2 seconds (nothing to pause).
        //  - Legacy daemon detected (no self-polling): quit it automatically and prompt once for admin authorization to start the new one;
        //    if the user cancels, the daemon is gone and we fall back to reading HID every 2 seconds.
        // Skip while the user is editing or dragging DPI so periodic refreshes do not overwrite the field/slider.
        let task = cx.spawn_in(window, async move |this, cx| {
            let mut last_dirty: Option<u64> = None;
            let mut first = true;
            loop {
                let delay_ms = if first { 800 } else { 2000 };
                first = false;
                let probe = cx
                    .background_spawn(async move {
                        std::thread::sleep(Duration::from_millis(delay_ms));
                        probe_seize_status()
                    })
                    .await;

                let update = this.update_in(cx, |this, window, cx| {
                    let editing = this.dpi_editing || this.dpi_dragging;
                    if probe.connected {
                        if !probe.has_poll {
                            // The legacy daemon has no self-polling; upgrade once (QUIT needs no password,
                            // and spawn_enable_protection shows the admin authorization dialog to start the new daemon).
                            last_dirty = None;
                            if !this.legacy_daemon_handled {
                                this.legacy_daemon_handled = true;
                                this.spawn_upgrade_daemon(window, cx);
                            }
                        } else {
                            if !probe.paused {
                                this.seize_active = probe.seized;
                            }
                            if !probe.seized {
                                // The daemon is running but does not hold any device (e.g. switched to USB wired,
                                // or the dongle was unplugged): poll HID directly so a USB mouse is discovered.
                                // Without a seizure, PAUSE is a no-op, so there is no protection gap.
                                last_dirty = None;
                                if !probe.paused && !editing {
                                    this.spawn_refresh(window, cx);
                                }
                            } else {
                                match last_dirty {
                                    Some(last) => {
                                        if probe.dirty != last && !probe.paused && !editing {
                                            this.spawn_refresh(window, cx);
                                            last_dirty = Some(probe.dirty);
                                        }
                                    }
                                    None => last_dirty = Some(probe.dirty),
                                }
                            }
                        }
                    } else {
                        this.seize_active = false;
                        last_dirty = None;
                        if !editing {
                            this.spawn_refresh(window, cx);
                        }
                    }
                    cx.notify();
                });
                if update.is_err() {
                    break;
                }
            }
        });
        task.detach();
    }

    fn spawn_upgrade_daemon(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let task = cx.spawn_in(window, async move |this, cx| {
            cx.background_spawn(async move {
                let _ = seize_command("QUIT");
                std::thread::sleep(Duration::from_millis(150));
            })
            .await;
            let _ = this.update_in(cx, |this, window, cx| {
                this.spawn_enable_protection(window, cx);
                cx.notify();
            });
        });
        self.push_task(task);
    }

    fn spawn_rate(&mut self, hz: u32, window: &mut Window, cx: &mut Context<Self>) {
        // Receiver (NearLink) mode does not support 8000 Hz: the UI allows selecting it, but 4000 Hz is written.
        let lang = self.lang;
        let effective = if hz == 8000 && !self.is_wired { 4000 } else { hz };
        let task = cx.spawn_in(window, async move |this, cx| {
            let (action, seize, status): (Result<(), String>, bool, Result<HmStatus, String>) = cx
                .background_spawn(async move {
                    let action = with_hid_access(|| write_rate(effective, lang));
                    let seize = query_seize_status();
                    let status = with_hid_access(|| read_status(lang));
                    (action, seize, status)
                })
                .await;
            let _ = this.update_in(cx, |this, window, cx| {
                this.apply_loaded(window, cx, seize, status);
                if let Err(e) = action {
                    this.error = Some(e);
                    this.message = None;
                }
                cx.notify();
            });
        });
        self.push_task(task);
    }

    fn spawn_dpi(&mut self, dpi: u32, window: &mut Window, cx: &mut Context<Self>) {
        let dpi = normalize_dpi(dpi as i64);
        let lang = self.lang;
        let task = cx.spawn_in(window, async move |this, cx| {
            let (action, seize, status): (Result<(), String>, bool, Result<HmStatus, String>) = cx
                .background_spawn(async move {
                    let action = with_hid_access(|| write_dpi(dpi, lang));
                    let seize = query_seize_status();
                    let status = with_hid_access(|| read_status(lang));
                    (action, seize, status)
                })
                .await;
            let _ = this.update_in(cx, |this, window, cx| {
                this.apply_loaded(window, cx, seize, status);
                if let Err(e) = action {
                    this.error = Some(e);
                    this.message = None;
                }
                cx.notify();
            });
        });
        self.push_task(task);
    }

    fn spawn_stage(&mut self, stage: usize, window: &mut Window, cx: &mut Context<Self>) {
        let lang = self.lang;
        let task = cx.spawn_in(window, async move |this, cx| {
            let (action, seize, status): (Result<(), String>, bool, Result<HmStatus, String>) = cx
                .background_spawn(async move {
                    let action = with_hid_access(|| write_stage(stage, lang));
                    let seize = query_seize_status();
                    let status = with_hid_access(|| read_status(lang));
                    (action, seize, status)
                })
                .await;
            let _ = this.update_in(cx, |this, window, cx| {
                this.apply_loaded(window, cx, seize, status);
                if let Err(e) = action {
                    this.error = Some(e);
                    this.message = None;
                }
                cx.notify();
            });
        });
        self.push_task(task);
    }

    fn spawn_enable_protection(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        // Seizing the HID interface requires root. Install a LaunchDaemon that runs this
        // executable with --seize-daemon as root at boot. The same executable (same code
        // identity) keeps the app's Input Monitoring grant, and the guard persists across
        // reboots until it is switched off.
        let exe = std::env::current_exe()
            .map(|p| p.to_string_lossy().into_owned())
            .unwrap_or_else(|_| "/Applications/Huawei Mouse CD28S.app/Contents/MacOS/huawei-mouse-app".to_string());
        let plist_xml = launch_daemon_plist(&exe);
        let plist_tmp = format!("/tmp/huawei-mouse-guard.{}.plist", std::process::id());
        let shell_tmp = format!("'{}'", plist_tmp.replace('\'', "'\\''"));
        let as_tmp = shell_tmp.replace('\\', "\\\\").replace('"', "\\\"");
        let lang = self.lang;
        // Replace any existing guard job, remove the obsolete helper and its launchd job,
        // then install and bootstrap the new LaunchDaemon.
        let script = format!(
            r#"do shell script "/bin/launchctl bootout system/{label} 2>/dev/null; /bin/launchctl bootout system/com.local.huawei-mouse-seize 2>/dev/null; /usr/bin/pgrep -f '^/usr/local/libexec/huawei-mouse-seize' | /usr/bin/xargs -n 1 /bin/kill -9 2>/dev/null; if [ -f /var/run/huawei-mouse-seize.pid ]; then /bin/kill -9 $(/bin/cat /var/run/huawei-mouse-seize.pid) 2>/dev/null; /bin/rm -f /var/run/huawei-mouse-seize.pid; fi; /bin/rm -f /Library/LaunchDaemons/com.local.huawei-mouse-seize.plist; /bin/sleep 0.3; /usr/bin/install -o root -g wheel -m 644 {tmp} {plist} || exit 1; /bin/launchctl bootstrap system {plist} || exit 1; /bin/sleep 1; echo started" with administrator privileges"#,
            label = GUARD_LABEL,
            tmp = as_tmp,
            plist = GUARD_PLIST_PATH
        );
        let task = cx.spawn_in(window, async move |this, cx| {
            let (action, seize, status): (Result<(), String>, bool, Result<HmStatus, String>) = cx
                .background_spawn(async move {
                    let action: Result<(), String> = if std::fs::write(&plist_tmp, &plist_xml).is_err() {
                        Err(lang.tr().disconnected(lang.tr().reason_auth_unavailable))
                    } else {
                        match Command::new("/usr/bin/osascript").arg("-e").arg(script).output() {
                            Ok(out) if out.status.success() => Ok(()),
                            Ok(out) => {
                                let stderr = String::from_utf8_lossy(&out.stderr).trim().to_string();
                                let stdout = String::from_utf8_lossy(&out.stdout).trim().to_string();
                                let text = if !stderr.is_empty() { stderr } else { stdout };
                                if text.contains("-128") || text.to_lowercase().contains("cancel") {
                                    Err("cancel".to_string())
                                } else {
                                    Err(lang.tr().disconnected(lang.tr().reason_auth_failed))
                                }
                            }
                            Err(_) => Err(lang.tr().disconnected(lang.tr().reason_auth_unavailable)),
                        }
                    };
                    let _ = std::fs::remove_file(&plist_tmp);
                    let seize = query_seize_status();
                    let status = with_hid_access(|| read_status(lang));
                    (action, seize, status)
                })
                .await;
            let _ = this.update_in(cx, |this, window, cx| {
                let seized = seize;
                this.apply_loaded(window, cx, seize, status);
                match action {
                    Ok(()) => {
                        if seized {
                            // The enabled state is shown directly by the toggle's appearance, so the title bar is not used.
                            this.message = None;
                            this.error = None;
                        } else {
                            this.error = Some(this.lang.tr().disconnected(this.lang.tr().reason_protection_inactive));
                            this.message = None;
                        }
                    }
                    Err(e) if e == "cancel" => {
                        this.message = Some(this.lang.tr().cancelled.to_string());
                        this.error = None;
                    }
                    Err(e) => {
                        this.error = Some(e);
                        this.message = None;
                    }
                }
                cx.notify();
            });
        });
        self.push_task(task);
    }

    fn spawn_disable_protection(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        // Prefer a socket QUIT: the root daemon removes its LaunchDaemon plist, exits, and releases
        // the HID seizure without an admin password.
        // Legacy daemons lack QUIT; if the daemon is still running after QUIT, fall back to admin-authorized cleanup by pid/path.
        let lang = self.lang;
        let task = cx.spawn_in(window, async move |this, cx| {
            let (seize, status): Loaded = cx
                .background_spawn(async move {
                    let _ = seize_command("QUIT");
                    std::thread::sleep(Duration::from_millis(200));
                    if query_seize_status() {
                        let script = format!(
                            r#"do shell script "/bin/launchctl bootout system/{label} 2>/dev/null; /bin/rm -f {plist}; /bin/launchctl bootout system/com.local.huawei-mouse-seize 2>/dev/null; /usr/bin/pgrep -f '^/usr/local/libexec/huawei-mouse-seize' | /usr/bin/xargs -n 1 /bin/kill -9 2>/dev/null; if [ -f /var/run/huawei-mouse-seize.pid ]; then /bin/kill -9 $(/bin/cat /var/run/huawei-mouse-seize.pid) 2>/dev/null; /bin/rm -f /var/run/huawei-mouse-seize.pid; fi; echo stopped" with administrator privileges"#,
                            label = GUARD_LABEL,
                            plist = GUARD_PLIST_PATH
                        );
                        let _ = Command::new("/usr/bin/osascript").arg("-e").arg(script).output();
                        std::thread::sleep(Duration::from_millis(250));
                    }
                    let seize = query_seize_status();
                    let status = with_hid_access(|| read_status(lang));
                    (seize, status)
                })
                .await;
            let _ = this.update_in(cx, |this, window, cx| {
                let still_active = seize;
                this.apply_loaded(window, cx, seize, status);
                this.message = None;
                this.error = if still_active {
                    Some(this.lang.tr().disconnected(this.lang.tr().reason_protection_off_failed))
                } else {
                    None
                };
                cx.notify();
            });
        });
        self.push_task(task);
    }
}

fn stage_tones() -> [Hsla; 4] {
    [
        hsla(0.022, 0.72, 0.52, 1.0), // Stage 1 red #E53D24
        hsla(0.453, 1.0, 0.40, 1.0),  // Stage 2 green #00CC92
        hsla(0.556, 0.68, 0.57, 1.0), // Stage 3 blue #48ADDD
        hsla(0.0, 0.0, 0.97, 1.0),    // Stage 4 white #FFFFFF
    ]
}

impl Render for MouseApp {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let bg = cx.theme().background;
        let fg = cx.theme().foreground;
        let muted = cx.theme().muted_foreground;
        let success = cx.theme().success;
        let danger = cx.theme().danger;
        let tones = stage_tones();
        let tr = self.lang.tr();
        let label_w = self.lang.label_width();

        let (subtitle_text, subtitle_color) = if let Some(err) = &self.error {
            (err.clone(), danger)
        } else if let Some(msg) = &self.message {
            (msg.clone(), success)
        } else if self.loaded {
            (format!("{} · {}", self.device, self.mode), muted)
        } else {
            (tr.reading.to_string(), muted)
        };

        let mut page = v_flex().size_full().bg(bg).text_color(fg);

        // ── Custom title bar (hides the native title bar, places traffic lights at top-left, shifts the title right) ──
        page = page.child(
            TitleBar::new().bg(bg).border_color(bg).child(
                h_flex()
                    .size_full()
                    .items_center()
                    .justify_between()
                    .gap_2()
                    .px_1()
                    .pr_2()
                    .child(
                        h_flex()
                            .flex_1()
                            .min_w_0()
                            .items_center()
                            .gap_2()
                            // Truncate status/error text on one line with an ellipsis (…), always leaving room for the refresh button on the right.
                            .child(
                                div()
                                    .flex_1()
                                    .min_w_0()
                                    .truncate()
                                    .text_xs()
                                    .text_color(subtitle_color)
                                    .child(SharedString::from(subtitle_text)),
                            ),
                    )
                    .child(
                        Button::new("refresh")
                            .flex_none()
                            .ghost()
                            .xsmall()
                            .icon(IconName::RefreshCw)
                            .tooltip(tr.refresh)
                            .on_click(cx.listener(|this, _, window, cx| this.spawn_refresh(window, cx))),
                    ),
            ),
        );

        let mut body = v_flex().flex_1().min_h_0().w_full().gap_2().px_4().pt_2().pb_3();

        // ── Overview: stats + active-stage ToggleGroup + screen-wake guard Toggle ──
        let rate_text = self.rate_hz.map(|hz| format!("{hz} Hz")).unwrap_or_else(|| "—".into());
        let battery_text = match (self.loaded, self.battery_pct) {
            (true, Some(p)) => format!("{p}%"),
            _ => "—".to_string(),
        };
        let active_dpi: Option<u32> = self
            .active_stage
            .and_then(|n| self.stage_dpi.get(n - 1).copied().flatten());
        let stage_text = if self.loaded {
            match (self.active_stage, active_dpi) {
                (Some(n), Some(dpi)) => tr.stage_n_dpi(n, dpi),
                (Some(n), None) => tr.stage_n(n),
                _ => "—".to_string(),
            }
        } else {
            "—".to_string()
        };
        let firmware_text = if self.loaded {
            self.firmware.trim_start_matches("CD28S ").to_string()
        } else {
            "—".to_string()
        };

        // Label lengths vary by language: use tighter spacing and shorter labels where needed to keep each row on one line.
        let mut stats = h_flex().items_center().gap_2();
        for (label, value) in [
            (tr.battery, battery_text),
            (tr.polling_rate, rate_text),
            (tr.current_stage, stage_text),
            (tr.firmware, firmware_text),
        ] {
            stats = stats.child(
                h_flex()
                    .items_center()
                    .gap_1()
                    .child(div().text_xs().text_color(muted).child(label))
                    .child(div().text_sm().font_medium().child(SharedString::from(value))),
            );
        }

        let active_toggle = ToggleGroup::new("active-stage")
            .single()
            .segmented()
            .outline()
            .small()
            .children((1..=4usize).map(|n| {
                Toggle::new(n)
                    .child(div().size(px(6.)).rounded_full().bg(tones[n - 1]))
                    .checked(self.active_stage == Some(n))
            }))
            .on_click(cx.listener(|this, states: &Vec<bool>, window, cx| {
                if let Some(pos) = states.iter().position(|b| *b) {
                    let stage = pos + 1;
                    if this.active_stage != Some(stage) {
                        this.spawn_stage(stage, window, cx);
                    }
                }
            }));

        // The toggle itself shows the state: off is the normal outline look; on turns green and shows "…On".
        // Clicking toggles between on and off (no title-bar success message).
        let protect_toggle = if self.seize_active {
            Toggle::new("protection")
                .outline()
                .small()
                .label(tr.protect_on)
                .checked(true)
                .bg(success.opacity(0.16))
                .text_color(success)
                .border_color(success.opacity(0.55))
                .on_click(cx.listener(|this, checked, window, cx| {
                    if !*checked && this.seize_active {
                        this.spawn_disable_protection(window, cx);
                    }
                }))
        } else {
            Toggle::new("protection")
                .outline()
                .small()
                .label(tr.protect_off)
                .checked(false)
                .on_click(cx.listener(|this, checked, window, cx| {
                    if *checked && !this.seize_active {
                        this.spawn_enable_protection(window, cx);
                    }
                }))
        };

        body = body.child(
            v_flex()
                .w_full()
                .gap_2()
                .child(stats)
                .child(
                    h_flex()
                        .w_full()
                        .items_center()
                        .justify_between()
                        .gap_2()
                        .child(
                            h_flex()
                                .items_center()
                                .gap_2()
                                .child(div().w(px(label_w)).text_xs().text_color(muted).child(tr.active_stage))
                                .child(active_toggle),
                        )
                        .child(protect_toggle),
                ),
        );

        // ── Global polling rate + active-stage DPI ──────────────────────────────
        let mut rate_group = ToggleGroup::new("rate-group")
            .single()
            .segmented()
            .outline()
            // The longer "8000 Hz (wired only)" label must fit with the other options, so use xsmall for compactness.
            .xsmall();
        for (idx, (hz, _)) in RATE_OPTIONS.iter().enumerate() {
            let label = if *hz == 8000 {
                format!("{hz} Hz {}", tr.wired_only)
            } else {
                format!("{hz} Hz")
            };
            rate_group = rate_group.child(
                Toggle::new(idx)
                    .label(SharedString::from(label))
                    .checked(self.rate_hz == Some(*hz)),
            );
        }
        let rate_group = rate_group.on_click(cx.listener(|this, states: &Vec<bool>, window, cx| {
            if let Some(pos) = states.iter().position(|b| *b) {
                let hz = RATE_OPTIONS[pos].0;
                this.spawn_rate(hz, window, cx);
            }
        }));

        body = body.child(
            v_flex()
                .w_full()
                .gap_2()
                .child(
                    h_flex()
                        .w_full()
                        .items_center()
                        .gap_2()
                        .child(div().w(px(label_w)).text_xs().text_color(muted).child(tr.polling_rate))
                        .child(rate_group),
                )
                .child(
                    h_flex()
                        .w_full()
                        .items_center()
                        .gap_2()
                        .child(div().w(px(label_w)).text_xs().text_color(muted).child("DPI"))
                        .child(div().flex_1().child(Slider::new(&self.dpi_slider)))
                        .child(div().w(px(82.)).child(Input::new(&self.dpi_input).small())),
                ),
        );

        page = page.child(body);
        page
    }
}

fn main() {
    // Debug/verification: print the selected UI language (system preferred + per-app override) without opening the UI.
    if std::env::args().nth(1).as_deref() == Some("--print-language") {
        println!("{}", Lang::detect().name());
        return;
    }

    // root daemon mode: the app re-executes itself with --seize-daemon after administrator authorization.
    if std::env::args().nth(1).as_deref() == Some("--seize-daemon") {
        let code = unsafe { hm_seize_daemon_main() };
        std::process::exit(code);
    }

    gpui_kit::application()
        .with_assets(gpui_kit::assets::Assets)
        // macOS keeps the process alive after the last window closes by default, leaving the Dock icon.
        // This app has only one window: closing it exits the process and removes the Dock icon.
        .with_quit_mode(gpui_kit::QuitMode::LastWindowClosed)
        .run(move |cx| {
            gpui_kit::init(cx);
            let options = WindowOptions {
                window_bounds: Some(WindowBounds::centered(None, size(px(580.), px(180.)), cx)),
                window_min_size: Some(size(px(560.), px(174.))),
                ..TitleBar::window_options()
            };
            gpui_kit::open_window(options, cx, |window, cx| {
                Theme::change(ThemeMode::Dark, Some(window), cx);
                // Improve contrast in dark mode: blend the title bar into the black background; make borders clearer.
                Theme::update(cx, |theme| {
                    let bg = theme.colors.background;
                    theme.colors.title_bar = bg;
                    theme.colors.title_bar_border = bg;
                    theme.colors.border = hsla(0.0, 0.0, 0.24, 1.0);
                });
                cx.new(|cx| MouseApp::new(window, cx))
            })
            .detach_and_log_err(cx);
            cx.activate(true);
        });
}
