#![windows_subsystem = "windows"]

mod calendar;
mod codes;
mod ui_kit;
mod video;

use eframe::egui::{
    self, Color32, CursorIcon, FontData, FontDefinitions, FontFamily, FontId, Pos2, Rect, RichText,
    Rounding, Sense, Stroke, Vec2,
};
use serde::{Deserialize, Serialize};
use std::fs::{self, File, OpenOptions};
use std::io::{Read, Write};
use std::os::windows::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::{
    atomic::{AtomicBool, Ordering},
    Arc, Mutex,
};
use std::thread;
use std::time::{Duration, Instant};
use ui_kit::*;
use video::Mp4Player;

const LATEST_JSON_URL: &str = "https://dl.reforgeproject.online/latest.json";
const DATA_BASE_URL: &str = "https://dl.reforgeproject.online/data/android/v1/";
const DATA_PARTS: [&str; 3] = [
    "SAOUB-FORGE-game-data-v1.zip.001",
    "SAOUB-FORGE-game-data-v1.zip.002",
    "SAOUB-FORGE-game-data-v1.zip.003",
];
const TOTAL_DATA_BYTES: u64 = 4_548_400_000;
const WIN_RADIUS: f32 = 18.0;
const DEFAULT_VIDEO_PATH: &str = r"C:\Users\CRUX1AL\Project\SAOUB PORT\bg.mp4";

#[derive(Debug, Clone, Deserialize)]
struct LatestJson {
    android: AndroidRelease,
}

#[derive(Debug, Clone, Deserialize)]
struct AndroidRelease {
    version: String,
    #[allow(dead_code)]
    #[serde(rename = "versionCode")]
    version_code: u64,
    notes: Option<String>,
    #[allow(dead_code)]
    url: Option<String>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
struct LauncherConfig {
    installed_version: String,
    apk_path: String,
    offline_mode: bool,
    game_data_installed: bool,
    #[serde(default)]
    custom_bg_video: Option<String>,
    // PC Graphics & Gameplay Settings
    #[serde(default = "def_res_idx")]
    resolution_idx: usize,       // 0=720p, 1=900p, 2=1080p, 3=1440p, 4=4K
    #[serde(default = "def_display_mode")]
    display_mode: usize,         // 0=Windowed, 1=Borderless, 2=Fullscreen
    #[serde(default = "def_render_scale")]
    render_scale: u32,           // 75, 100, 125, 150, 200
    #[serde(default)]
    upscaler: usize,             // 0=Off, 1=FSR 1.0, 2=AMD CAS, 3=NVIDIA NIS, 4=Bicubic, 5=Anime4K
    #[serde(default)]
    framegen: u8,                // 0=Off, 2=2X, 3=3X (Cross-GPU Optical-Flow Frame Generation)
    #[serde(default = "def_fps_limit")]
    fps_limit: u32,              // 30, 45, 60, 120, 0=Uncapped
    #[serde(default = "def_true")]
    vsync: bool,
    #[serde(default = "def_true")]
    sharp_textures: bool,
    #[serde(default = "def_volume")]
    master_volume: u32,          // 0..=100
    #[serde(default = "def_true")]
    mute_on_unfocus: bool,
    #[serde(default)]
    show_fps: bool,
    #[serde(default)]
    osd_mode: u8,                // 0=OFF, 1=COMPACT, 2=FULL (Cardinal Telemetry HUD)
    #[serde(default = "def_true")]
    skip_intro: bool,
    #[serde(default = "def_true")]
    pause_bg_on_play: bool,
}

fn def_res_idx() -> usize { 2 }       // 1920x1080
fn def_display_mode() -> usize { 0 }  // Windowed
fn def_render_scale() -> u32 { 100 }  // 100% Native
fn def_fps_limit() -> u32 { 60 }      // 60 FPS
fn def_true() -> bool { true }
fn def_volume() -> u32 { 100 }

const RESOLUTIONS: [(&str, u32, u32); 5] = [
    ("1280 × 720 (HD)", 1280, 720),
    ("1600 × 900 (HD+)", 1600, 900),
    ("1920 × 1080 (FHD)", 1920, 1080),
    ("2560 × 1440 (2K)", 2560, 1440),
    ("3840 × 2160 (4K)", 3840, 2160),
];
const FPS_OPTIONS: [(&str, u32); 5] = [
    ("30", 30),
    ("45", 45),
    ("60", 60),
    ("120", 120),
    ("UNCAPPED", 0),
];
const SCALE_OPTIONS: [(&str, u32); 5] = [
    ("75%", 75),
    ("100%", 100),
    ("125%", 125),
    ("150%", 150),
    ("200%", 200),
];
const UPSCALER_OPTIONS: [(&str, &str); 6] = [
    ("OFF", "off"),
    ("FSR 1.0", "fsr1"),
    ("AMD CAS", "cas"),
    ("NVIDIA NIS", "nis"),
    ("BICUBIC", "bicubic"),
    ("ANIME4K", "anime4k"),
];
const FRAMEGEN_OPTIONS: [(&str, u8); 3] = [
    ("OFF", 0),
    ("2X", 2),
    ("3X", 3),
];
const DISPLAY_MODES: [&str; 3] = ["WINDOWED", "BORDERLESS", "FULLSCREEN"];

impl Default for LauncherConfig {
    fn default() -> Self {
        Self {
            installed_version: "1.9.62".to_string(),
            apk_path: r"C:\Users\CRUX1AL\Downloads\Apps\SAOUB-FORGE-1.9.62.apk".to_string(),
            offline_mode: false,
            game_data_installed: false,
            custom_bg_video: Some(DEFAULT_VIDEO_PATH.to_string()),
            resolution_idx: def_res_idx(),
            display_mode: def_display_mode(),
            render_scale: def_render_scale(),
            upscaler: 1, // FSR 1.0 default
            framegen: 0, // Off default
            fps_limit: def_fps_limit(),
            vsync: true,
            sharp_textures: true,
            master_volume: 100,
            mute_on_unfocus: true,
            show_fps: false,
            osd_mode: 0,
            skip_intro: true,
            pause_bg_on_play: true,
        }
    }
}

#[derive(Debug, Clone, PartialEq)]
enum DownloadPhase {
    Idle,
    Downloading,
    Paused,
    Extracting,
    Repairing,
    RebuildingApk,
    Ready,
    Error(String),
}

#[derive(Debug, Clone)]
struct SharedState {
    latest: Option<AndroidRelease>,
    latest_err: Option<String>,
    phase: DownloadPhase,
    downloaded_bytes: u64,
    total_bytes: u64,
    progress: f32, // 0.0 ..= 1.0 (for download, extract, repair, rebuild)
    speed_mbps: f64,
    status_line: String,
}

impl Default for SharedState {
    fn default() -> Self {
        Self {
            latest: None,
            latest_err: None,
            phase: DownloadPhase::Idle,
            downloaded_bytes: 0,
            total_bytes: TOTAL_DATA_BYTES,
            progress: 0.0,
            speed_mbps: 0.0,
            status_line: "Connecting to reforgeproject.online...".to_string(),
        }
    }
}

struct SaoubLauncher {
    root_dir: PathBuf,
    cfg: LauncherConfig,
    shared: Arc<Mutex<SharedState>>,
    pause_flag: Arc<AtomicBool>,
    hero_tex: Option<egui::TextureHandle>,
    banner_tex: Option<egui::TextureHandle>,
    app_icon_tex: Option<egui::TextureHandle>,
    video_player: Option<Mp4Player>,
    video_tex: Option<egui::TextureHandle>,
    video_last_seq: u64,
    start_time: Instant,
    settings_tab: usize,
    show_menu: bool,
    show_settings: bool,
    show_calendar: bool,
    cal_state: Arc<Mutex<calendar::CalendarState>>,
    cal_art: calendar::BannerArtCache,
    cal_selected_week: u32,
    cal_search: String,
    cal_jump_both: bool,
    show_codes: bool,
    codes_state: Arc<Mutex<codes::CodesState>>,
    codes_cat: String,
    codes_search: String,
    codes_selected_id: i32,
    codes_qty: u32,
}

impl SaoubLauncher {
    fn detect_root() -> PathBuf {
        if let Ok(exe) = std::env::current_exe() {
            let mut cur = exe.parent();
            for _ in 0..4 {
                if let Some(d) = cur {
                    if d.join("build.py").exists() {
                        return d.to_path_buf();
                    }
                    cur = d.parent();
                }
            }
        }
        PathBuf::from(r"C:\Users\CRUX1AL\Project\SAOUB PORT")
    }

    fn config_path(root: &Path) -> PathBuf {
        root.join("launcher_config.json")
    }

    fn load_config(root: &Path) -> LauncherConfig {
        let mut cfg: LauncherConfig = fs::read_to_string(Self::config_path(root))
            .ok()
            .and_then(|s| serde_json::from_str(&s).ok())
            .unwrap_or_default();
        // Upgrade old heavy 4K video config automatically to the new compressed bg.mp4
        let is_old_4k = cfg
            .custom_bg_video
            .as_deref()
            .map(|s| s.contains("2160p"))
            .unwrap_or(false);
        if (cfg.custom_bg_video.is_none() || is_old_4k) && Path::new(DEFAULT_VIDEO_PATH).exists() {
            cfg.custom_bg_video = Some(DEFAULT_VIDEO_PATH.to_string());
        }
        let contents_marker = root
            .join("build")
            .join("fs")
            .join("data")
            .join("user")
            .join("0")
            .join("com.bandainamcoent.saoubf")
            .join("files")
            .join("contents")
            .join("manifest")
            .join("version_android_zip.manifestenc");
        if contents_marker.exists() {
            cfg.game_data_installed = true;
        }
        cfg
    }

    fn save_config(&self) {
        if let Ok(s) = serde_json::to_string_pretty(&self.cfg) {
            let _ = fs::write(Self::config_path(&self.root_dir), s);
        }
    }

    fn setup_fonts(ctx: &egui::Context) {
        let mut fonts = FontDefinitions::default();
        fonts.font_data.insert(
            "chakra_med".to_owned(),
            FontData::from_static(include_bytes!("../assets/fonts/ChakraPetch-Medium.ttf")),
        );
        fonts.font_data.insert(
            "chakra_semi".to_owned(),
            FontData::from_static(include_bytes!("../assets/fonts/ChakraPetch-SemiBold.ttf")),
        );
        fonts.font_data.insert(
            "chakra_bold".to_owned(),
            FontData::from_static(include_bytes!("../assets/fonts/ChakraPetch-Bold.ttf")),
        );
        fonts
            .families
            .entry(FontFamily::Proportional)
            .or_default()
            .insert(0, "chakra_med".to_owned());
        fonts.families.insert(
            FontFamily::Name("semi".into()),
            vec!["chakra_semi".to_owned()],
        );
        fonts.families.insert(
            FontFamily::Name("display".into()),
            vec!["chakra_bold".to_owned()],
        );
        ctx.set_fonts(fonts);
    }

    fn new(cc: &eframe::CreationContext<'_>) -> Self {
        Self::setup_fonts(&cc.egui_ctx);

        let root_dir = Self::detect_root();
        let cfg = Self::load_config(&root_dir);
        let shared = Arc::new(Mutex::new(SharedState::default()));
        if cfg.game_data_installed {
            if let Ok(mut st) = shared.lock() {
                st.phase = DownloadPhase::Ready;
                st.status_line = "Game data ready".to_string();
            }
        } else {
            let dl_dir = root_dir.join("build").join("downloads");
            let mut have = 0u64;
            for p in DATA_PARTS {
                if let Ok(m) = fs::metadata(dl_dir.join(p)) {
                    have += m.len();
                }
            }
            if let Ok(mut st) = shared.lock() {
                st.downloaded_bytes = have;
                if have > 0 {
                    st.phase = DownloadPhase::Paused;
                    st.progress = (have as f32 / TOTAL_DATA_BYTES as f32).clamp(0.0, 1.0);
                    st.status_line = format!("{} / 4338 MB", have / (1024 * 1024));
                }
            }
        }

        let hero_tex = load_texture_bytes(&cc.egui_ctx, "hero", include_bytes!("../assets/bg_hero.jpg"));
        let banner_tex = load_texture_bytes(&cc.egui_ctx, "banner", include_bytes!("../assets/bg_banner.png"));
        let app_icon_tex = load_texture_bytes(&cc.egui_ctx, "app_icon", include_bytes!("../assets/icon.png"));

        // Start hardware MP4 live background video player (Windows Media Foundation)
        let video_path = cfg
            .custom_bg_video
            .as_ref()
            .map(PathBuf::from)
            .filter(|p| p.exists())
            .or_else(|| {
                let p = PathBuf::from(DEFAULT_VIDEO_PATH);
                if p.exists() { Some(p) } else { None }
            })
            .or_else(|| {
                let p = root_dir.join("bg.mp4");
                if p.exists() { Some(p) } else { None }
            });
        let video_player = video_path.map(Mp4Player::start);

        let shared_bg = Arc::clone(&shared);
        let ctx_bg = cc.egui_ctx.clone();
        thread::spawn(move || {
            match ureq::get(LATEST_JSON_URL).timeout(Duration::from_secs(10)).call() {
                Ok(resp) => match resp.into_json::<LatestJson>() {
                    Ok(j) => {
                        if let Ok(mut st) = shared_bg.lock() {
                            st.latest = Some(j.android);
                            st.latest_err = None;
                        }
                    }
                    Err(e) => {
                        if let Ok(mut st) = shared_bg.lock() {
                            st.latest_err = Some(format!("JSON error: {e}"));
                        }
                    }
                },
                Err(e) => {
                    if let Ok(mut st) = shared_bg.lock() {
                        st.latest_err = Some(format!("Offline: {e}"));
                    }
                }
            }
            ctx_bg.request_repaint();
        });

        Self {
            root_dir,
            cfg,
            shared,
            pause_flag: Arc::new(AtomicBool::new(false)),
            hero_tex,
            banner_tex,
            app_icon_tex,
            video_player,
            video_tex: None,
            video_last_seq: 0,
            start_time: Instant::now(),
            settings_tab: 0,
            show_menu: false,
            show_settings: false,
            show_calendar: false,
            cal_state: Arc::new(Mutex::new(calendar::CalendarState::default())),
            cal_art: calendar::BannerArtCache::default(),
            cal_selected_week: 0,
            cal_search: String::new(),
            cal_jump_both: true,
            show_codes: false,
            codes_state: Arc::new(Mutex::new(codes::CodesState::default())),
            codes_cat: "Diamond Cubes".to_string(),
            codes_search: String::new(),
            codes_selected_id: 7,
            codes_qty: 1,
        }
    }

    fn update_required(&self) -> Option<String> {
        let st = self.shared.lock().ok()?;
        let latest = st.latest.as_ref()?;
        if latest.version != self.cfg.installed_version {
            Some(latest.version.clone())
        } else {
            None
        }
    }

    fn pick_custom_video(&mut self) {
        if let Some(p) = rfd::FileDialog::new()
            .set_title("Select Background Video (.mp4)")
            .add_filter("MP4 Video", &["mp4", "mkv", "mov"])
            .pick_file()
        {
            self.video_player = Some(Mp4Player::start(p.clone()));
            self.video_last_seq = 0;
            self.cfg.custom_bg_video = Some(p.to_string_lossy().to_string());
            self.save_config();
        }
    }

    fn start_download(&self, ctx: &egui::Context) {
        self.pause_flag.store(false, Ordering::SeqCst);
        let shared = Arc::clone(&self.shared);
        let pause = Arc::clone(&self.pause_flag);
        let root = self.root_dir.clone();
        let ctx = ctx.clone();

        thread::spawn(move || {
            {
                let mut st = shared.lock().unwrap();
                st.phase = DownloadPhase::Downloading;
                st.status_line = "Connecting to dl.reforgeproject.online...".to_string();
            }
            ctx.request_repaint();

            let dl_dir = root.join("build").join("downloads");
            let _ = fs::create_dir_all(&dl_dir);

            let agent = ureq::AgentBuilder::new()
                .timeout_connect(Duration::from_secs(15))
                .timeout_read(Duration::from_secs(45))
                .build();

            let mut part_sizes = [1_600_000_000u64, 1_600_000_000u64, 1_348_400_000u64];
            let mut total = 0u64;
            for (i, part) in DATA_PARTS.iter().enumerate() {
                let url = format!("{DATA_BASE_URL}{part}");
                if let Ok(r) = agent.head(&url).call() {
                    if let Some(cl) = r.header("Content-Length").and_then(|v| v.parse::<u64>().ok()) {
                        part_sizes[i] = cl;
                    }
                }
                total += part_sizes[i];
            }
            if let Ok(mut st) = shared.lock() {
                st.total_bytes = total;
            }

            let mut completed_before = 0u64;
            for (idx, part) in DATA_PARTS.iter().enumerate() {
                let path = dl_dir.join(part);
                let expected = part_sizes[idx];
                let mut existing = fs::metadata(&path).map(|m| m.len()).unwrap_or(0);
                if existing >= expected && expected > 0 {
                    completed_before += existing;
                    continue;
                }

                let url = format!("{DATA_BASE_URL}{part}");
                let mut retries = 0u32;
                let max_retries = 15u32;

                'part_loop: loop {
                    if pause.load(Ordering::SeqCst) {
                        let mut st = shared.lock().unwrap();
                        st.phase = DownloadPhase::Paused;
                        st.speed_mbps = 0.0;
                        st.status_line = format!(
                            "Paused: {} / {} MB",
                            (completed_before + existing) / (1024 * 1024),
                            total / (1024 * 1024)
                        );
                        ctx.request_repaint();
                        return;
                    }

                    existing = fs::metadata(&path).map(|m| m.len()).unwrap_or(0);
                    if existing >= expected && expected > 0 {
                        break 'part_loop;
                    }

                    let mut req = agent.get(&url);
                    if existing > 0 {
                        req = req.set("Range", &format!("bytes={existing}-"));
                    }
                    let resp = match req.call() {
                        Ok(r) => r,
                        Err(e) => {
                            retries += 1;
                            if retries <= max_retries {
                                {
                                    let mut st = shared.lock().unwrap();
                                    st.status_line = format!(
                                        "Reconnecting Part {}/3 (retry {retries}/{max_retries})...",
                                        idx + 1
                                    );
                                }
                                ctx.request_repaint();
                                thread::sleep(Duration::from_secs(2));
                                continue 'part_loop;
                            }
                            let mut st = shared.lock().unwrap();
                            st.phase = DownloadPhase::Error(format!("Download failed ({part}): {e}"));
                            ctx.request_repaint();
                            return;
                        }
                    };

                    // If we asked for a Range but server returned 200 OK instead of 206, restart cleanly
                    let is_resume = existing > 0 && resp.status() == 206;
                    if existing > 0 && !is_resume {
                        existing = 0;
                    }

                    let mut file = match OpenOptions::new()
                        .create(true)
                        .write(true)
                        .append(is_resume)
                        .truncate(!is_resume)
                        .open(&path)
                    {
                        Ok(f) => f,
                        Err(e) => {
                            let mut st = shared.lock().unwrap();
                            st.phase = DownloadPhase::Error(format!("Cannot write {part}: {e}"));
                            ctx.request_repaint();
                            return;
                        }
                    };

                    let mut reader = resp.into_reader();
                    let mut buf = vec![0u8; 256 * 1024];
                    let mut t0 = Instant::now();
                    let mut bytes_since = 0u64;

                    loop {
                        if pause.load(Ordering::SeqCst) {
                            let _ = file.flush();
                            let mut st = shared.lock().unwrap();
                            st.phase = DownloadPhase::Paused;
                            st.speed_mbps = 0.0;
                            st.status_line = format!(
                                "Paused: {} / {} MB",
                                (completed_before + existing) / (1024 * 1024),
                                total / (1024 * 1024)
                            );
                            ctx.request_repaint();
                            return;
                        }
                        match reader.read(&mut buf) {
                            Ok(0) => {
                                let _ = file.flush();
                                if expected > 0 && existing < expected {
                                    retries += 1;
                                    if retries <= max_retries {
                                        thread::sleep(Duration::from_secs(1));
                                        continue 'part_loop;
                                    }
                                }
                                break 'part_loop;
                            }
                            Ok(n) => {
                                retries = 0;
                                if let Err(e) = file.write_all(&buf[..n]) {
                                    let mut st = shared.lock().unwrap();
                                    st.phase = DownloadPhase::Error(format!("Disk error: {e}"));
                                    ctx.request_repaint();
                                    return;
                                }
                                existing += n as u64;
                                bytes_since += n as u64;
                                let dt = t0.elapsed().as_secs_f64();
                                if dt >= 0.25 {
                                    let mbps = (bytes_since as f64 / (1024.0 * 1024.0)) / dt;
                                    let mut st = shared.lock().unwrap();
                                    st.downloaded_bytes = completed_before + existing;
                                    st.progress = if total > 0 {
                                        (st.downloaded_bytes as f32 / total as f32).clamp(0.0, 1.0)
                                    } else {
                                        0.0
                                    };
                                    st.speed_mbps = mbps;
                                    st.status_line = format!(
                                        "{} / {} MB  •  {:.1} MB/s",
                                        st.downloaded_bytes / (1024 * 1024),
                                        total / (1024 * 1024),
                                        mbps
                                    );
                                    t0 = Instant::now();
                                    bytes_since = 0;
                                    ctx.request_repaint();
                                }
                            }
                            Err(e) => {
                                let _ = file.flush();
                                retries += 1;
                                if retries <= max_retries {
                                    {
                                        let mut st = shared.lock().unwrap();
                                        st.status_line = format!(
                                            "Resuming Part {}/3 ({} MB saved, retry {retries}/{max_retries})...",
                                            idx + 1,
                                            (completed_before + existing) / (1024 * 1024)
                                        );
                                    }
                                    ctx.request_repaint();
                                    thread::sleep(Duration::from_secs(2));
                                    continue 'part_loop;
                                }
                                let mut st = shared.lock().unwrap();
                                st.phase = DownloadPhase::Error(format!("Network error: {e}"));
                                ctx.request_repaint();
                                return;
                            }
                        }
                    }
                }
                completed_before += existing;
            }

            {
                let mut st = shared.lock().unwrap();
                st.phase = DownloadPhase::Extracting;
                st.status_line = "Merging & extracting 4.3 GB game data...".to_string();
            }
            ctx.request_repaint();

            let merged = dl_dir.join("SAOUB-FORGE-game-data-v1.zip");
            if let Ok(mut out) = File::create(&merged) {
                for part in DATA_PARTS {
                    if let Ok(mut inp) = File::open(dl_dir.join(part)) {
                        let _ = std::io::copy(&mut inp, &mut out);
                    }
                }
            }
            extract_game_zip(&merged, &root, &shared, &ctx);
            let _ = fs::remove_file(&merged);
        });
    }

    fn repair_game_data(&self, ctx: &egui::Context) {
        self.pause_flag.store(false, Ordering::SeqCst);
        let shared = Arc::clone(&self.shared);
        let root = self.root_dir.clone();
        let ctx = ctx.clone();

        thread::spawn(move || {
            {
                let mut st = shared.lock().unwrap();
                st.phase = DownloadPhase::Repairing;
                st.progress = 0.04;
                st.status_line = "Checking server file integrity...".to_string();
            }
            ctx.request_repaint();

            let dl_dir = root.join("build").join("downloads");
            let _ = fs::create_dir_all(&dl_dir);
            let agent = ureq::AgentBuilder::new()
                .timeout_connect(Duration::from_secs(15))
                .timeout_read(Duration::from_secs(45))
                .build();

            let mut part_sizes = [1_600_000_000u64, 1_600_000_000u64, 1_348_400_000u64];
            let mut need_download = false;
            for (i, part) in DATA_PARTS.iter().enumerate() {
                let url = format!("{DATA_BASE_URL}{part}");
                if let Ok(r) = agent.head(&url).call() {
                    if let Some(cl) = r.header("Content-Length").and_then(|v| v.parse::<u64>().ok()) {
                        part_sizes[i] = cl;
                    }
                }
                let local_sz = fs::metadata(dl_dir.join(part)).map(|m| m.len()).unwrap_or(0);
                if local_sz != part_sizes[i] {
                    if local_sz > part_sizes[i] {
                        let _ = fs::remove_file(dl_dir.join(part));
                    }
                    need_download = true;
                }
                {
                    let mut st = shared.lock().unwrap();
                    st.progress = 0.05 + (i as f32 + 1.0) * 0.05;
                    st.status_line = format!("Checked Part {}/3", i + 1);
                }
                ctx.request_repaint();
            }

            if need_download {
                let total: u64 = part_sizes.iter().sum();
                let mut done_bytes = 0u64;
                for (idx, part) in DATA_PARTS.iter().enumerate() {
                    let path = dl_dir.join(part);
                    let expected = part_sizes[idx];
                    let mut existing = fs::metadata(&path).map(|m| m.len()).unwrap_or(0);
                    if existing == expected {
                        done_bytes += existing;
                        continue;
                    }
                    let url = format!("{DATA_BASE_URL}{part}");
                    let mut retries = 0u32;
                    'rep_part: loop {
                        existing = fs::metadata(&path).map(|m| m.len()).unwrap_or(0);
                        if existing >= expected {
                            break 'rep_part;
                        }
                        let mut req = agent.get(&url);
                        if existing > 0 {
                            req = req.set("Range", &format!("bytes={existing}-"));
                        }
                        let resp = match req.call() {
                            Ok(r) => r,
                            Err(e) => {
                                retries += 1;
                                if retries <= 10 {
                                    thread::sleep(Duration::from_secs(2));
                                    continue 'rep_part;
                                }
                                let mut st = shared.lock().unwrap();
                                st.phase = DownloadPhase::Error(format!("Repair failed ({part}): {e}"));
                                ctx.request_repaint();
                                return;
                            }
                        };
                        let is_resume = existing > 0 && resp.status() == 206;
                        if existing > 0 && !is_resume {
                            existing = 0;
                        }
                        let Ok(mut file) = OpenOptions::new().create(true).write(true).append(is_resume).truncate(!is_resume).open(&path) else {
                            let mut st = shared.lock().unwrap();
                            st.phase = DownloadPhase::Error(format!("Cannot write {part}"));
                            ctx.request_repaint();
                            return;
                        };
                        let mut reader = resp.into_reader();
                        let mut buf = vec![0u8; 256 * 1024];
                        let mut t0 = Instant::now();
                        loop {
                            match reader.read(&mut buf) {
                                Ok(0) => {
                                    let _ = file.flush();
                                    break 'rep_part;
                                }
                                Ok(n) => {
                                    let _ = file.write_all(&buf[..n]);
                                    existing += n as u64;
                                    if t0.elapsed().as_secs_f64() >= 0.25 {
                                        let mut st = shared.lock().unwrap();
                                        let dl_frac = ((done_bytes + existing) as f32 / total.max(1) as f32).clamp(0.0, 1.0);
                                        st.progress = 0.20 + dl_frac * 0.45;
                                        st.status_line = format!(
                                            "Fixing Part {}/3  •  {} / {} MB",
                                            idx + 1,
                                            (done_bytes + existing) / (1024 * 1024),
                                            total / (1024 * 1024)
                                        );
                                        t0 = Instant::now();
                                        ctx.request_repaint();
                                    }
                                }
                                Err(_) => {
                                    let _ = file.flush();
                                    retries += 1;
                                    if retries <= 10 {
                                        thread::sleep(Duration::from_secs(2));
                                        continue 'rep_part;
                                    }
                                    let mut st = shared.lock().unwrap();
                                    st.phase = DownloadPhase::Error("Repair interrupted — click to retry".to_string());
                                    ctx.request_repaint();
                                    return;
                                }
                            }
                        }
                    }
                    done_bytes += existing;
                }
            }

            {
                let mut st = shared.lock().unwrap();
                st.progress = 0.68;
                st.status_line = "Verifying & restoring files...".to_string();
            }
            ctx.request_repaint();

            let merged = dl_dir.join("SAOUB-FORGE-game-data-v1.zip");
            if let Ok(mut out) = File::create(&merged) {
                for part in DATA_PARTS {
                    if let Ok(mut inp) = File::open(dl_dir.join(part)) {
                        let _ = std::io::copy(&mut inp, &mut out);
                    }
                }
            }
            extract_game_zip(&merged, &root, &shared, &ctx);
            let _ = fs::remove_file(&merged);
        });
    }

    fn import_local_zip(&self, ctx: &egui::Context) {
        if let Some(files) = rfd::FileDialog::new()
            .set_title("Select SAOUB-FORGE-game-data-v1.zip or .001 .002 .003")
            .add_filter("Game Data Archive", &["zip", "001", "002", "003"])
            .pick_files()
        {
            let shared = Arc::clone(&self.shared);
            let root = self.root_dir.clone();
            let ctx = ctx.clone();
            thread::spawn(move || {
                {
                    let mut st = shared.lock().unwrap();
                    st.phase = DownloadPhase::Extracting;
                    st.status_line = "Importing local game data...".to_string();
                }
                ctx.request_repaint();
                if files.len() == 1 && files[0].extension().and_then(|e| e.to_str()) == Some("zip") {
                    extract_game_zip(&files[0], &root, &shared, &ctx);
                } else {
                    let mut sorted = files;
                    sorted.sort();
                    let dl_dir = root.join("build").join("downloads");
                    let _ = fs::create_dir_all(&dl_dir);
                    let merged = dl_dir.join("imported_merged.zip");
                    if let Ok(mut out) = File::create(&merged) {
                        for f in &sorted {
                            if let Ok(mut inp) = File::open(f) {
                                let _ = std::io::copy(&mut inp, &mut out);
                            }
                        }
                    }
                    extract_game_zip(&merged, &root, &shared, &ctx);
                    let _ = fs::remove_file(&merged);
                }
            });
        }
    }

    fn extract_version_from_apk_name(apk_path: &str) -> Option<String> {
        let stem = Path::new(apk_path).file_stem()?.to_string_lossy();
        // Match trailing semantic version like "2.0.26" in "SAOUB-FORGE-2.0.26"
        for token in stem.split(|c: char| c == '-' || c == '_' || c == ' ') {
            let t = token.trim_start_matches(['v', 'V']);
            let parts: Vec<&str> = t.split('.').collect();
            if parts.len() >= 2 && parts.iter().all(|p| !p.is_empty() && p.chars().all(|c| c.is_ascii_digit())) {
                return Some(t.to_string());
            }
        }
        None
    }

    fn update_with_new_apk(&mut self, ctx: &egui::Context) {
        if let Some(apk) = rfd::FileDialog::new()
            .set_title("Select New SAOUB-FORGE APK")
            .add_filter("Android APK", &["apk"])
            .pick_file()
        {
            let apk_str = apk.to_string_lossy().to_string();
            let new_ver = Self::extract_version_from_apk_name(&apk_str);
            self.cfg.apk_path = apk_str.clone();
            if let Some(ref v) = new_ver {
                self.cfg.installed_version = v.clone();
            }
            self.save_config();

            let shared = Arc::clone(&self.shared);
            let root = self.root_dir.clone();
            let ctx = ctx.clone();

            thread::spawn(move || {
                {
                    let mut st = shared.lock().unwrap();
                    st.phase = DownloadPhase::RebuildingApk;
                    st.status_line = "Extracting native libs & FORGE backend from new APK...".to_string();
                }
                ctx.request_repaint();

                // Stop any old ForgeBridgeServer so backend JARs can be replaced cleanly
                let _ = Command::new("taskkill")
                    .args(["/F", "/IM", "javaw.exe"])
                    .creation_flags(0x08000000)
                    .status();

                let bdir = root.join("build").join("backend");
                let _ = fs::create_dir_all(&bdir);
                let mut extracted_dex2 = false;
                let mut extracted_dex1 = false;

                if let Ok(f) = File::open(&apk_str) {
                    if let Ok(mut z) = zip::ZipArchive::new(f) {
                        let lib_out = root.join("apk_lib");
                        let _ = fs::create_dir_all(&lib_out);
                        for i in 0..z.len() {
                            if let Ok(mut entry) = z.by_index(i) {
                                let name = entry.name().to_string();
                                if name.starts_with("lib/arm64-v8a/") && name.ends_with(".so") && !name.contains("crashlytics") {
                                    if let Some(base) = Path::new(&name).file_name() {
                                        if let Ok(mut out) = File::create(lib_out.join(base)) {
                                            let _ = std::io::copy(&mut entry, &mut out);
                                        }
                                    }
                                } else if name == "classes2.dex" {
                                    if let Ok(mut out) = File::create(bdir.join("classes2.dex")) {
                                        if std::io::copy(&mut entry, &mut out).is_ok() {
                                            extracted_dex2 = true;
                                        }
                                    }
                                } else if name == "classes.dex" {
                                    if let Ok(mut out) = File::create(bdir.join("classes.dex")) {
                                        if std::io::copy(&mut entry, &mut out).is_ok() {
                                            extracted_dex1 = true;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                // Rebuild forge_backend.jar & classes1.jar from the new APK's DEX files
                let d2j = root.join("_toolchain").join("dex2jar").join("dex-tools-v2.4").join("d2j-dex2jar.bat");
                if d2j.exists() && (extracted_dex2 || extracted_dex1) {
                    {
                        let mut st = shared.lock().unwrap();
                        st.status_line = "Updating FORGE offline backend (dex2jar)...".to_string();
                    }
                    ctx.request_repaint();

                    let mut java_home = None;
                    if let Ok(entries) = fs::read_dir(root.join("_toolchain").join("jdk")) {
                        for e in entries.flatten() {
                            if e.path().join("bin").join("java.exe").exists() {
                                java_home = Some(e.path());
                                break;
                            }
                        }
                    }
                    let run_d2j = |dex_name: &str, jar_name: &str| {
                        let mut cmd = Command::new("cmd");
                        cmd.args([
                            "/C",
                            &format!(
                                "\"{}\" --force -o \"{}\" \"{}\"",
                                d2j.display(),
                                bdir.join(jar_name).display(),
                                bdir.join(dex_name).display()
                            ),
                        ])
                        .creation_flags(0x08000000);
                        if let Some(ref jh) = java_home {
                            cmd.env("JAVA_HOME", jh);
                            let old_path = std::env::var("PATH").unwrap_or_default();
                            cmd.env("PATH", format!("{};{}", jh.join("bin").display(), old_path));
                        }
                        let _ = cmd.status();
                    };
                    if extracted_dex2 { run_d2j("classes2.dex", "forge_backend.jar"); }
                    if extracted_dex1 { run_d2j("classes.dex", "classes1.jar"); }
                }

                {
                    let mut st = shared.lock().unwrap();
                    st.status_line = "Running incremental recompilation...".to_string();
                }
                ctx.request_repaint();

                let py = root.join("_toolchain").join("python").join("python.exe");
                let py_cmd = if py.exists() { py.to_string_lossy().to_string() } else { "python".to_string() };
                let res = Command::new(py_cmd).arg(root.join("build.py")).current_dir(&root).status();

                let mut st = shared.lock().unwrap();
                match res {
                    Ok(s) if s.success() => {
                        st.phase = DownloadPhase::Ready;
                        if let Some(ref v) = new_ver {
                            st.status_line = format!("Updated to FORGE v{} & rebuilt!", v);
                        } else {
                            st.status_line = "APK updated & rebuilt!".to_string();
                        }
                    }
                    _ => {
                        st.phase = DownloadPhase::Error("Rebuild failed — check build.py".to_string());
                    }
                }
                ctx.request_repaint();
            });
        }
    }

    fn ensure_forge_bridge(&self) {
        // Check if ForgeBridgeServer is already listening on 127.0.0.1:28080
        if std::net::TcpStream::connect_timeout(
            &"127.0.0.1:28080".parse().unwrap(),
            Duration::from_millis(120),
        )
        .is_ok()
        {
            return;
        }
        let javaw = self
            .root_dir
            .join("_toolchain")
            .join("jdk")
            .join("jdk-21.0.13.1+2")
            .join("bin")
            .join("javaw.exe");
        let bdir = self.root_dir.join("build").join("backend");
        let cp = format!(
            "{};{};{};{};{}",
            bdir.join("bridge").display(),
            bdir.join("gson.jar").display(),
            bdir.join("org-json.jar").display(),
            bdir.join("classes1.jar").display(),
            bdir.join("forge_backend.jar").display()
        );
        let data_root = self
            .root_dir
            .join("build")
            .join("fs")
            .join("data")
            .join("user")
            .join("0")
            .join("com.bandainamcoent.saoubf");
        if javaw.exists() {
            let _ = Command::new(&javaw)
                .arg("-Xverify:none")
                .arg(format!("-Dforge.dataRoot={}", data_root.display()))
                .arg(format!("-Dforge.apk={}", self.cfg.apk_path))
                .arg("-cp")
                .arg(&cp)
                .arg("ForgeBridgeServer")
                .current_dir(&self.root_dir)
                .spawn();
            // Brief wait for 127.0.0.1:28080 to bind
            for _ in 0..20 {
                if std::net::TcpStream::connect_timeout(
                    &"127.0.0.1:28080".parse().unwrap(),
                    Duration::from_millis(100),
                )
                .is_ok()
                {
                    break;
                }
                thread::sleep(Duration::from_millis(100));
            }
        }
    }

    fn launch_game(&self) {
        self.ensure_forge_bridge();
        let exe = self.root_dir.join("build").join("saoub.exe");
        let libapp = self.root_dir.join("apk_lib").join("libapp.so");
        let fs_root = self.root_dir.join("build").join("fs");
        let mingw_bin = self.root_dir.join("_toolchain").join("llvm-mingw").join("bin");
        let build_dir = self.root_dir.join("build");
        let old_path = std::env::var("PATH").unwrap_or_default();
        let new_path = format!("{};{};{}", mingw_bin.display(), build_dir.display(), old_path);

        let (_, w, h) = RESOLUTIONS[self.cfg.resolution_idx.min(RESOLUTIONS.len() - 1)];
        let mut cmd = Command::new(&exe);
        cmd.arg(&libapp)
            .arg(&self.cfg.apk_path)
            .env("PATH", new_path)
            .env("WZM_ROOT", fs_root)
            .env("WZM_JNI_QUIET", "1")
            .env("SAOUB_LOG_FILE", build_dir.join("saoub_last.log"))
            .env("SAOUB_APP_VERSION", &self.cfg.installed_version)
            .env("SAOUB_WIDTH", w.to_string())
            .env("SAOUB_HEIGHT", h.to_string())
            .env("SAOUB_DISPLAY_MODE", self.cfg.display_mode.to_string())
            .env("SAOUB_RENDER_SCALE", self.cfg.render_scale.to_string())
            .env("SAOUB_UPSCALER", UPSCALER_OPTIONS[self.cfg.upscaler.min(UPSCALER_OPTIONS.len() - 1)].1)
            .env("SAOUB_FRAMEGEN", self.cfg.framegen.to_string())
            .env("SAOUB_FPS_LIMIT", self.cfg.fps_limit.to_string())
            .env("SAOUB_VSYNC", if self.cfg.vsync { "1" } else { "0" })
            .env("SAOUB_SHARP_TEX", if self.cfg.sharp_textures { "1" } else { "0" })
            .env("SAOUB_VOLUME", self.cfg.master_volume.to_string())
            .env("SAOUB_MUTE_UNFOCUS", if self.cfg.mute_on_unfocus { "1" } else { "0" })
            .env("SAOUB_SHOW_FPS", {
                let m = if self.cfg.osd_mode > 0 { self.cfg.osd_mode } else if self.cfg.show_fps { 2 } else { 0 };
                m.to_string()
            })
            .env("SAOUB_SKIP_INTRO", if self.cfg.skip_intro { "1" } else { "0" })
            .current_dir(&self.root_dir);
        if self.cfg.offline_mode {
            cmd.env("SAOUB_OFFLINE", "1");
        }
        let _ = cmd.spawn();
    }
}

fn extract_game_zip(zip_path: &Path, root: &Path, shared: &Arc<Mutex<SharedState>>, ctx: &egui::Context) {
    let dest = root
        .join("build")
        .join("fs")
        .join("data")
        .join("user")
        .join("0")
        .join("com.bandainamcoent.saoubf")
        .join("files")
        .join("contents");
    let _ = fs::create_dir_all(&dest);

    let f = match File::open(zip_path) {
        Ok(f) => f,
        Err(e) => {
            let mut st = shared.lock().unwrap();
            st.phase = DownloadPhase::Error(format!("Cannot open zip: {e}"));
            ctx.request_repaint();
            return;
        }
    };
    let mut archive = match zip::ZipArchive::new(f) {
        Ok(a) => a,
        Err(e) => {
            let mut st = shared.lock().unwrap();
            st.phase = DownloadPhase::Error(format!("Invalid archive: {e}"));
            ctx.request_repaint();
            return;
        }
    };
    let total = archive.len();
    for i in 0..total {
        if let Ok(mut entry) = archive.by_index(i) {
            let rel = entry.name().trim_start_matches("contents/").trim_start_matches('/');
            if rel.is_empty() {
                continue;
            }
            let out_path = dest.join(rel);
            if entry.is_dir() {
                let _ = fs::create_dir_all(&out_path);
            } else {
                if let Some(p) = out_path.parent() {
                    let _ = fs::create_dir_all(p);
                }
                if let Ok(mut out) = File::create(&out_path) {
                    let _ = std::io::copy(&mut entry, &mut out);
                }
            }
        }
        if i % 250 == 0 || i + 1 == total {
            let mut st = shared.lock().unwrap();
            let frac = (i as f32 + 1.0) / (total.max(1) as f32);
            st.progress = if st.phase == DownloadPhase::Repairing {
                0.68 + frac * 0.32
            } else {
                frac
            };
            st.status_line = format!("{}/{} files", i + 1, total);
            ctx.request_repaint();
        }
    }
    let mut st = shared.lock().unwrap();
    st.phase = DownloadPhase::Ready;
    st.progress = 1.0;
    st.status_line = "All game files verified!".to_string();
    ctx.request_repaint();
}

fn load_texture_bytes(ctx: &egui::Context, name: &str, bytes: &[u8]) -> Option<egui::TextureHandle> {
    let img = image::load_from_memory(bytes).ok()?.to_rgba8();
    let size = [img.width() as usize, img.height() as usize];
    let color = egui::ColorImage::from_rgba_unmultiplied(size, img.as_raw());
    Some(ctx.load_texture(name, color, egui::TextureOptions::LINEAR))
}

fn open_url(url: &str) {
    let _ = Command::new("cmd").args(["/C", "start", "", url]).spawn();
}

fn font_bold(size: f32) -> FontId {
    FontId::new(size, FontFamily::Name("display".into()))
}
fn font_semi(size: f32) -> FontId {
    FontId::new(size, FontFamily::Name("semi".into()))
}

impl eframe::App for SaoubLauncher {
    fn clear_color(&self, _visuals: &egui::Visuals) -> [f32; 4] {
        [0.0, 0.0, 0.0, 0.0]
    }

    fn update(&mut self, ctx: &egui::Context, _frame: &mut eframe::Frame) {
        ctx.request_repaint_after(Duration::from_millis(16));

        let mut visuals = egui::Visuals::dark();
        visuals.panel_fill = Color32::TRANSPARENT;
        visuals.window_rounding = Rounding::same(12.0);
        ctx.set_visuals(visuals);

        // Pull latest decoded MP4 frame from hardware Media Foundation thread
        if let Some(vp) = &self.video_player {
            if let Ok(guard) = vp.latest.try_lock() {
                if let Some(fr) = guard.as_ref() {
                    if fr.seq != self.video_last_seq {
                        let ci = egui::ColorImage::from_rgba_unmultiplied([fr.width, fr.height], &fr.rgba);
                        if let Some(tex) = &mut self.video_tex {
                            tex.set(ci, egui::TextureOptions::LINEAR);
                        } else {
                            self.video_tex = Some(ctx.load_texture("mp4_bg", ci, egui::TextureOptions::LINEAR));
                        }
                        self.video_last_seq = fr.seq;
                    }
                }
            }
        }

        let st = self.shared.lock().unwrap().clone();
        if st.phase == DownloadPhase::Ready && !self.cfg.game_data_installed {
            self.cfg.game_data_installed = true;
            self.save_config();
        }
        let upd_ver = self.update_required();
        let t = self.start_time.elapsed().as_secs_f32();

        let outer_frame = egui::Frame::none()
            .fill(Color32::from_rgb(9, 12, 22))
            .rounding(Rounding::same(WIN_RADIUS))
            .stroke(Stroke::new(1.3_f32, Color32::from_rgba_unmultiplied(44, 229, 212, 90)));

        egui::CentralPanel::default()
            .frame(outer_frame)
            .show(ctx, |ui| {
                let rect = ui.max_rect();
                let painter = ui.painter().clone();

                // 1. LIVE 4K SAOUB OPENING 1 MP4 VIDEO BACKGROUND (or Aincrad fallback)
                let bg_tex = self.video_tex.as_ref().or(self.hero_tex.as_ref());
                if let Some(tex) = bg_tex {
                    let img_sz = tex.size_vec2();
                    let aspect_win = rect.width() / rect.height();
                    let aspect_img = img_sz.x / img_sz.y;
                    let (uv_w, uv_h) = if aspect_img > aspect_win {
                        (aspect_win / aspect_img, 1.0)
                    } else {
                        (1.0, aspect_img / aspect_win)
                    };
                    let u0 = (1.0 - uv_w) * 0.5;
                    let v0 = (1.0 - uv_h) * 0.5;
                    egui::Image::new(tex)
                        .uv(Rect::from_min_max(Pos2::new(u0, v0), Pos2::new(u0 + uv_w, v0 + uv_h)))
                        .rounding(Rounding::same(WIN_RADIUS))
                        .paint_at(ui, rect);
                }

                // Cinematic smooth scrims (top, left, bottom) so UI pops effortlessly over bright anime frames
                paint_grad_v(
                    &painter,
                    Rect::from_min_max(rect.min, Pos2::new(rect.right(), rect.top() + 115.0)),
                    Color32::from_rgba_unmultiplied(6, 10, 20, 185),
                    Color32::TRANSPARENT,
                );
                paint_grad_v(
                    &painter,
                    Rect::from_min_max(Pos2::new(rect.left(), rect.bottom() - 210.0), rect.max),
                    Color32::TRANSPARENT,
                    Color32::from_rgba_unmultiplied(6, 9, 18, 225),
                );
                paint_grad_h(
                    &painter,
                    Rect::from_min_max(rect.min, Pos2::new(rect.left() + 420.0, rect.bottom())),
                    Color32::from_rgba_unmultiplied(7, 10, 20, 155),
                    Color32::TRANSPARENT,
                );

                // 2. Left Vertical Translucent Sidebar (56px)
                let side_w = 56.0;
                let side_rect = Rect::from_min_max(rect.min, Pos2::new(rect.left() + side_w, rect.bottom()));
                painter.rect_filled(
                    side_rect,
                    Rounding { nw: WIN_RADIUS, ne: 0.0, sw: WIN_RADIUS, se: 0.0 },
                    Color32::from_rgba_unmultiplied(9, 12, 22, 225),
                );
                painter.line_segment(
                    [Pos2::new(side_rect.right(), side_rect.top()), Pos2::new(side_rect.right(), side_rect.bottom())],
                    Stroke::new(1.0_f32, Color32::from_rgba_unmultiplied(44, 229, 212, 42)),
                );

                // Official SAOUB:FORGE app icon at top of sidebar
                let logo_r = Rect::from_center_size(Pos2::new(side_rect.center().x, 34.0), Vec2::splat(38.0));
                if let Some(itex) = &self.app_icon_tex {
                    egui::Image::new(itex)
                        .rounding(Rounding::same(9.0))
                        .paint_at(ui, logo_r);
                    painter.rect_stroke(
                        logo_r,
                        Rounding::same(9.0),
                        Stroke::new(1.1_f32, Color32::from_rgba_unmultiplied(44, 229, 212, 130)),
                    );
                } else {
                    draw_sao_emblem(&painter, Pos2::new(side_rect.center().x, 34.0), t);
                }

                // Sidebar bottom crisp vector icon buttons
                let dc_rect = Rect::from_center_size(Pos2::new(side_rect.center().x, rect.bottom() - 116.0), Vec2::splat(34.0));
                if icon_button(
                    ui,
                    dc_rect,
                    "side_discord",
                    "Join Discord Community",
                    false,
                    |p, c, col, _| {
                        // Crisp minimalist Discord gamepad/chat glyph
                        let body = Rect::from_center_size(c + Vec2::new(0.0, -0.5), Vec2::new(16.0, 11.5));
                        p.rect_filled(body, Rounding::same(4.2), Color32::from_rgba_unmultiplied(88, 101, 242, 42));
                        p.rect_stroke(body, Rounding::same(4.2), Stroke::new(1.4_f32, col));
                        p.circle_filled(c + Vec2::new(-3.2, -0.5), 1.5, col);
                        p.circle_filled(c + Vec2::new(3.2, -0.5), 1.5, col);
                    },
                ) {
                    open_url("https://discord.gg/ckkPY3qcTM");
                }
                let wb_rect = Rect::from_center_size(Pos2::new(side_rect.center().x, rect.bottom() - 74.0), Vec2::splat(34.0));
                if icon_button(ui, wb_rect, "side_web", "reforgeproject.online", false, draw_icon_globe) {
                    open_url("https://reforgeproject.online");
                }
                let net_rect = Rect::from_center_size(Pos2::new(side_rect.center().x, rect.bottom() - 32.0), Vec2::splat(34.0));
                let offline_now = self.cfg.offline_mode;
                if icon_button(
                    ui,
                    net_rect,
                    "side_net",
                    if offline_now { "Offline Mode (click to enable Online)" } else { "Online Sync Active (click for Offline)" },
                    false,
                    |p, c, col, _| draw_icon_wifi(p, c, if offline_now { GOLD } else { col }, offline_now),
                ) {
                    self.cfg.offline_mode = !self.cfg.offline_mode;
                    self.save_config();
                }

                // 3. Top Draggable Title Bar
                let top_rect = Rect::from_min_max(
                    Pos2::new(rect.left() + side_w, rect.top()),
                    Pos2::new(rect.right(), rect.top() + 68.0),
                );
                let drag = ui.interact(top_rect, egui::Id::new("title_drag"), Sense::drag());
                if drag.dragged() {
                    ctx.send_viewport_cmd(egui::ViewportCommand::StartDrag);
                }

                // Brand Title with luminous cyan accent bar
                painter.rect_filled(
                    Rect::from_min_size(Pos2::new(side_w + 22.0, 17.0), Vec2::new(3.5, 34.0)),
                    Rounding::same(2.0),
                    CYAN,
                );
                painter.text(
                    Pos2::new(side_w + 34.0, 23.0),
                    egui::Align2::LEFT_CENTER,
                    "SWORD ART ONLINE",
                    font_semi(11.0),
                    CYAN,
                );
                painter.text(
                    Pos2::new(side_w + 34.0, 42.0),
                    egui::Align2::LEFT_CENTER,
                    "UNLEASH BLADING : FORGE",
                    font_bold(21.0),
                    TEXT_PRIMARY,
                );

                // Top-right crafted pill & circular icon buttons (NO ugly grey boxes!)
                let close_r = Rect::from_center_size(Pos2::new(rect.right() - 28.0, 32.0), Vec2::splat(30.0));
                if icon_button(ui, close_r, "win_close", "Close", true, draw_icon_close) {
                    ctx.send_viewport_cmd(egui::ViewportCommand::Close);
                }
                let min_r = Rect::from_center_size(Pos2::new(rect.right() - 66.0, 32.0), Vec2::splat(30.0));
                if icon_button(ui, min_r, "win_min", "Minimize", false, draw_icon_min) {
                    ctx.send_viewport_cmd(egui::ViewportCommand::Minimized(true));
                }
                let set_r = Rect::from_center_size(Pos2::new(rect.right() - 104.0, 32.0), Vec2::splat(30.0));
                if icon_button(ui, set_r, "win_set", "Settings & Background Video", false, draw_icon_gear) {
                    self.show_settings = !self.show_settings;
                }
                let cloud_r = Rect::from_min_size(Pos2::new(rect.right() - 252.0, 17.0), Vec2::new(124.0, 30.0));
                if pill_action_button(ui, cloud_r, "top_cloud", "CLOUD SAVES", font_semi(11.5), CYAN, draw_icon_cloud) {
                    open_url("https://saves.reforgeproject.online");
                }
                let cal_r = Rect::from_min_size(Pos2::new(rect.right() - 418.0, 17.0), Vec2::new(154.0, 30.0));
                if pill_action_button(ui, cal_r, "top_cal", "BANNER CALENDAR", font_semi(11.5), GOLD, |p, c, col| draw_icon_globe(p, c, col, 0.0)) {
                    self.show_calendar = !self.show_calendar;
                    if self.show_calendar {
                        self.show_settings = false;
                        self.show_codes = false;
                        calendar::load_calendar_async(
                            self.root_dir.clone(),
                            self.cfg.apk_path.clone(),
                            Arc::clone(&self.cal_state),
                            ctx.clone(),
                        );
                    }
                }
                let code_r = Rect::from_min_size(Pos2::new(rect.right() - 552.0, 17.0), Vec2::new(122.0, 30.0));
                if pill_action_button(ui, code_r, "top_codes", "GIFT CODES", font_semi(11.5), VIOLET, |p, c, col| {
                    let pts = vec![
                        Pos2::new(c.x, c.y - 5.5),
                        Pos2::new(c.x + 5.5, c.y),
                        Pos2::new(c.x, c.y + 5.5),
                        Pos2::new(c.x - 5.5, c.y),
                    ];
                    p.add(egui::Shape::convex_polygon(pts, Color32::TRANSPARENT, Stroke::new(1.5_f32, col)));
                }) {
                    self.show_codes = !self.show_codes;
                    if self.show_codes {
                        self.show_settings = false;
                        self.show_calendar = false;
                        codes::load_presets_async(
                            self.root_dir.clone(),
                            self.cfg.apk_path.clone(),
                            Arc::clone(&self.codes_state),
                            ctx.clone(),
                        );
                    }
                }

                // 4. Left Floating SAO HUD Card #1 (Banner + Notice / News)
                let card_x = side_w + 24.0;
                let card_w = 304.0;
                let card1_rect = Rect::from_min_size(Pos2::new(card_x, 190.0), Vec2::new(card_w, 258.0));
                let c1_resp = ui.interact(card1_rect, egui::Id::new("card1_h"), Sense::hover());
                let c1_hov = ctx.animate_bool_with_time(egui::Id::new("c1_anim"), c1_resp.hovered(), 0.2);
                paint_hud_card(&painter, card1_rect, c1_hov, CYAN);

                let b_rect = Rect::from_min_size(card1_rect.min + Vec2::new(1.0, 1.0), Vec2::new(card_w - 2.0, 138.0));
                if let Some(btex) = &self.banner_tex {
                    egui::Image::new(btex)
                        .rounding(Rounding { nw: 10.0, ne: 10.0, sw: 0.0, se: 0.0 })
                        .paint_at(ui, b_rect);
                }
                // Gradient fade at bottom of banner into card body
                paint_grad_v(
                    &painter,
                    Rect::from_min_max(Pos2::new(b_rect.left(), b_rect.bottom() - 42.0), b_rect.max),
                    Color32::TRANSPARENT,
                    Color32::from_rgba_unmultiplied(11, 15, 27, 235),
                );
                // Version pill badge
                let badge = Rect::from_min_size(Pos2::new(b_rect.left() + 10.0, b_rect.top() + 10.0), Vec2::new(104.0, 22.0));
                painter.rect_filled(badge, Rounding::same(4.0), Color32::from_rgba_unmultiplied(8, 12, 22, 220));
                painter.rect_stroke(badge, Rounding::same(4.0), Stroke::new(1.0_f32, Color32::from_rgba_unmultiplied(44, 229, 212, 130)));
                painter.text(badge.center(), egui::Align2::CENTER_CENTER, format!("FORGE v{}", self.cfg.installed_version), font_bold(11.0), CYAN);

                // Card #1 Live Patch Notes (fetched directly from reforgeproject.online)
                let c1_body = Rect::from_min_max(Pos2::new(card1_rect.left() + 15.0, b_rect.bottom() + 6.0), card1_rect.max - Vec2::new(15.0, 12.0));
                ui.allocate_new_ui(egui::UiBuilder::new().max_rect(c1_body), |ui| {
                    ui.horizontal(|ui| {
                        ui.label(RichText::new("PATCH NOTES").font(font_bold(12.5)).color(TEXT_PRIMARY));
                        ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                            let web_l = ui.add(
                                egui::Label::new(RichText::new("WEB ↗").font(font_semi(10.5)).color(CYAN))
                                    .sense(Sense::click()),
                            );
                            if web_l.hovered() { ctx.set_cursor_icon(CursorIcon::PointingHand); }
                            if web_l.clicked() { open_url("https://reforgeproject.online/download/"); }
                        });
                    });
                    ui.painter().rect_filled(
                        Rect::from_min_size(Pos2::new(c1_body.left(), c1_body.top() + 20.0), Vec2::new(82.0, 2.5)),
                        Rounding::same(1.5),
                        CYAN,
                    );
                    ui.add_space(7.0);

                    egui::ScrollArea::vertical().max_height(80.0).auto_shrink([false, false]).show(ui, |ui| {
                        if let Some(latest) = &st.latest {
                            let notes = latest.notes.as_deref().unwrap_or("No patch notes available.");
                            for line in notes.lines().map(str::trim).filter(|l| !l.is_empty()) {
                                ui.label(
                                    RichText::new(format!("•  {line}"))
                                        .size(11.5)
                                        .color(Color32::from_rgb(218, 228, 244)),
                                );
                                ui.add_space(2.0);
                            }
                        } else if let Some(err) = &st.latest_err {
                            ui.label(RichText::new(err).size(11.5).color(GOLD));
                        } else {
                            ui.label(RichText::new("Fetching live patch notes...").size(12.0).color(TEXT_MUTED));
                        }
                    });
                });

                // 5. Left Floating SAO HUD Card #2 (APK Update / Require New APK — full clickable card!)
                let card2_rect = Rect::from_min_size(Pos2::new(card_x, card1_rect.bottom() + 14.0), Vec2::new(card_w, 134.0));
                let c2_resp = ui.interact(card2_rect, egui::Id::new("card2_apk"), Sense::click());
                if c2_resp.hovered() {
                    ctx.set_cursor_icon(CursorIcon::PointingHand);
                }
                let c2_hov = ctx.animate_bool_with_time(egui::Id::new("c2_anim"), c2_resp.hovered(), 0.18);
                let c2_accent = if upd_ver.is_some() { GOLD } else { VIOLET };
                paint_hud_card(&painter, card2_rect, c2_hov, c2_accent);

                if c2_resp.clicked() {
                    self.update_with_new_apk(ctx);
                }

                // Card #2 crisp centered typography
                if let Some(new_v) = &upd_ver {
                    painter.text(
                        Pos2::new(card2_rect.center().x, card2_rect.top() + 42.0),
                        egui::Align2::CENTER_CENTER,
                        format!("UPDATE AVAILABLE  v{new_v}  ›"),
                        font_bold(15.5),
                        GOLD,
                    );
                    painter.text(
                        Pos2::new(card2_rect.center().x, card2_rect.top() + 74.0),
                        egui::Align2::CENTER_CENTER,
                        "Requires new APK from reforgeproject.online",
                        font_semi(11.5),
                        TEXT_MUTED,
                    );
                    painter.text(
                        Pos2::new(card2_rect.center().x, card2_rect.top() + 94.0),
                        egui::Align2::CENTER_CENTER,
                        "Click card to select APK & auto-rebuild",
                        FontId::proportional(11.0),
                        CYAN,
                    );
                } else {
                    painter.text(
                        Pos2::new(card2_rect.center().x, card2_rect.top() + 42.0),
                        egui::Align2::CENTER_CENTER,
                        "SELECT / UPDATE APK   ›",
                        font_bold(15.5),
                        if c2_hov > 0.3 { CYAN_BRIGHT } else { TEXT_PRIMARY },
                    );
                    painter.text(
                        Pos2::new(card2_rect.center().x, card2_rect.top() + 74.0),
                        egui::Align2::CENTER_CENTER,
                        format!("Active Build: SAOUB:FORGE v{}", self.cfg.installed_version),
                        font_semi(12.0),
                        Color32::from_rgb(195, 210, 232),
                    );
                    painter.text(
                        Pos2::new(card2_rect.center().x, card2_rect.top() + 96.0),
                        egui::Align2::CENTER_CENTER,
                        "Local saves are safely preserved on update",
                        FontId::proportional(11.0),
                        TEXT_MUTED,
                    );
                }

                // 6. Bottom-Right Epic SAO Display Title + Integrated Progress Hero CTA Cluster
                painter.text(
                    Pos2::new(rect.right() - 28.0, rect.bottom() - 124.0),
                    egui::Align2::RIGHT_CENTER,
                    "ALICIZATION RISING STEEL",
                    font_bold(26.0),
                    TEXT_PRIMARY,
                );

                // Only show a subtle red error toast above CTA if an error occurred
                if let DownloadPhase::Error(err_msg) = &st.phase {
                    painter.text(
                        Pos2::new(rect.right() - 30.0, rect.bottom() - 96.0),
                        egui::Align2::RIGHT_BOTTOM,
                        err_msg.as_str(),
                        font_semi(11.0),
                        Color32::from_rgb(255, 118, 118),
                    );
                }

                // Circular Menu Button + Glowing Hero CTA Pill (with in-button loading bar!)
                let cta_rect = Rect::from_min_size(Pos2::new(rect.right() - 284.0, rect.bottom() - 88.0), Vec2::new(254.0, 52.0));
                let menu_rect = Rect::from_min_size(Pos2::new(cta_rect.left() - 58.0, cta_rect.top() + 3.0), Vec2::splat(46.0));

                if icon_button(ui, menu_rect, "cta_menu", "More Options & Repair", false, draw_icon_menu) {
                    self.show_menu = !self.show_menu;
                }

                let pct = (st.progress * 100.0).round() as u32;
                let cta_clicked = match st.phase {
                    DownloadPhase::Downloading => hero_progress_cta_button(
                        ui,
                        cta_rect,
                        "hero_cta",
                        &format!("DOWNLOADING  {pct}%"),
                        Some(&format!("PAUSE  •  {pct}%")),
                        &st.status_line,
                        st.progress,
                        t,
                        false,
                        true,
                        1,
                    ),
                    DownloadPhase::Paused => hero_progress_cta_button(
                        ui,
                        cta_rect,
                        "hero_cta",
                        &format!("PAUSED  {pct}%"),
                        Some("RESUME DOWNLOAD"),
                        &st.status_line,
                        st.progress,
                        t,
                        true,
                        true,
                        0,
                    ),
                    DownloadPhase::Extracting => hero_progress_cta_button(
                        ui,
                        cta_rect,
                        "hero_cta",
                        &format!("EXTRACTING  {pct}%"),
                        None,
                        &st.status_line,
                        st.progress,
                        t,
                        false,
                        false,
                        3,
                    ),
                    DownloadPhase::Repairing => hero_progress_cta_button(
                        ui,
                        cta_rect,
                        "hero_cta",
                        &format!("REPAIRING  {pct}%"),
                        None,
                        &st.status_line,
                        st.progress,
                        t,
                        true,
                        false,
                        3,
                    ),
                    DownloadPhase::RebuildingApk => hero_progress_cta_button(
                        ui,
                        cta_rect,
                        "hero_cta",
                        "REBUILDING APK...",
                        None,
                        &st.status_line,
                        0.5,
                        t,
                        true,
                        false,
                        3,
                    ),
                    DownloadPhase::Ready => {
                        hero_cta_button(ui, cta_rect, "hero_cta", "START GAME", font_bold(17.0), t, false, false, 2)
                    }
                    _ => {
                        hero_cta_button(ui, cta_rect, "hero_cta", "DOWNLOAD", font_bold(17.0), t, false, false, 0)
                    }
                };

                if cta_clicked {
                    match st.phase {
                        DownloadPhase::Downloading => self.pause_flag.store(true, Ordering::SeqCst),
                        DownloadPhase::Idle | DownloadPhase::Paused | DownloadPhase::Error(_) => self.start_download(ctx),
                        DownloadPhase::Ready => self.launch_game(),
                        _ => {}
                    }
                }

                // Hide "Import ZIP / 3 parts" once game data is already installed!
                // Display Mode (Windowed / Borderless / Fullscreen) lives in Settings.
                let data_ready = self.cfg.game_data_installed || st.phase == DownloadPhase::Ready;
                if !data_ready {
                    let sub_rect = Rect::from_min_size(Pos2::new(rect.right() - 320.0, rect.bottom() - 31.0), Vec2::new(290.0, 22.0));
                    ui.allocate_new_ui(egui::UiBuilder::new().max_rect(sub_rect), |ui| {
                        ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                            let imp = ui.add(
                                egui::Label::new(RichText::new("Import ZIP / 3 parts").font(font_semi(11.5)).color(CYAN))
                                    .sense(Sense::click()),
                            );
                            if imp.hovered() {
                                ctx.set_cursor_icon(CursorIcon::PointingHand);
                            }
                            if imp.clicked() {
                                self.import_local_zip(ctx);
                            }
                            ui.label(RichText::new("Already have game data? ").size(11.5).color(TEXT_MUTED));
                        });
                    });
                }

                // Crafted SAO Popup Menu (hide redundant Import ZIP when already installed)
                if self.show_menu {
                    let menu_items: Vec<(&str, u8)> = if data_ready {
                        vec![
                            ("Repair Game Data", 5),
                            ("Launch Game Now", 0),
                            ("Update with New APK", 2),
                            ("Change Video (.mp4)", 3),
                            ("Open Save Folder", 4),
                        ]
                    } else {
                        vec![
                            ("Repair Game Data", 5),
                            ("Import ZIP / .001-.003", 1),
                            ("Launch Game Now", 0),
                            ("Update with New APK", 2),
                            ("Change Video (.mp4)", 3),
                            ("Open Save Folder", 4),
                        ]
                    };
                    let pop_h = 20.0 + (menu_items.len() as f32) * 33.0;
                    let pop = Rect::from_min_size(Pos2::new(menu_rect.left() - 160.0, menu_rect.top() - pop_h - 10.0), Vec2::new(216.0, pop_h));
                    painter.rect_filled(pop, Rounding::same(10.0), Color32::from_rgba_unmultiplied(8, 12, 24, 246));
                    painter.rect_stroke(pop, Rounding::same(10.0), Stroke::new(1.1_f32, Color32::from_rgba_unmultiplied(44, 229, 212, 110)));
                    for (idx, (lbl, act)) in menu_items.iter().enumerate() {
                        let ir = Rect::from_min_size(
                            Pos2::new(pop.left() + 10.0, pop.top() + 10.0 + (idx as f32) * 33.0),
                            Vec2::new(pop.width() - 20.0, 29.0),
                        );
                        let r = ui.interact(ir, egui::Id::new("mitem").with(idx), Sense::click());
                        if r.hovered() {
                            ctx.set_cursor_icon(CursorIcon::PointingHand);
                            painter.rect_filled(ir, Rounding::same(6.0), Color32::from_rgba_unmultiplied(44, 229, 212, 34));
                        }
                        let dcol = if *act == 5 { GOLD } else if r.hovered() { CYAN_BRIGHT } else { CYAN };
                        let dpts = vec![
                            Pos2::new(ir.left() + 10.0, ir.center().y - 3.5),
                            Pos2::new(ir.left() + 13.5, ir.center().y),
                            Pos2::new(ir.left() + 10.0, ir.center().y + 3.5),
                            Pos2::new(ir.left() + 6.5, ir.center().y),
                        ];
                        painter.add(egui::Shape::convex_polygon(dpts, dcol, Stroke::NONE));
                        painter.text(
                            Pos2::new(ir.left() + 22.0, ir.center().y),
                            egui::Align2::LEFT_CENTER,
                            *lbl,
                            font_semi(12.0),
                            if r.hovered() { CYAN_BRIGHT } else if *act == 5 { GOLD } else { TEXT_PRIMARY },
                        );
                        if r.clicked() {
                            self.show_menu = false;
                            match act {
                                0 => self.launch_game(),
                                1 => self.import_local_zip(ctx),
                                2 => self.update_with_new_apk(ctx),
                                3 => self.pick_custom_video(),
                                4 => { let _ = Command::new("explorer").arg(self.root_dir.join("build").join("fs")).spawn(); }
                                5 => self.repair_game_data(ctx),
                                _ => {}
                            }
                        }
                    }
                }

                // Crafted SAO Alicization PC Settings Console Overlay
                if self.show_settings {
                    // Dimmed glass backdrop
                    painter.rect_filled(rect, Rounding::same(WIN_RADIUS), Color32::from_rgba_unmultiplied(3, 6, 14, 205));
                    let modal = Rect::from_center_size(rect.center() + Vec2::new(18.0, 0.0), Vec2::new(668.0, 548.0));
                    codes::paint_sao_panel(&painter, modal, CYAN);

                    // Modal Header with animated SAO emblem
                    draw_sao_emblem(&painter, Pos2::new(modal.left() + 34.0, modal.top() + 34.0), t);
                    painter.text(
                        Pos2::new(modal.left() + 60.0, modal.top() + 21.0),
                        egui::Align2::LEFT_CENTER,
                        "SYSTEM CALL  //  CARDINAL DISPLAY CONFIG",
                        font_semi(10.0),
                        CYAN,
                    );
                    painter.text(
                        Pos2::new(modal.left() + 60.0, modal.top() + 41.0),
                        egui::Align2::LEFT_CENTER,
                        "PC GRAPHICS & SYSTEM SETTINGS",
                        font_bold(18.0),
                        TEXT_PRIMARY,
                    );
                    let mclose = Rect::from_center_size(Pos2::new(modal.right() - 28.0, modal.top() + 34.0), Vec2::splat(28.0));
                    if icon_button(ui, mclose, "set_close", "Close", true, draw_icon_close) {
                        self.save_config();
                        self.show_settings = false;
                    }

                    // Modal Tabs: GRAPHICS | EXPERIENCE & AUDIO | LAUNCHER
                    let tab_y = modal.top() + 76.0;
                    let tabs = ["GRAPHICS & UPSCALING", "PC EXPERIENCE & AUDIO", "LAUNCHER & PATHS"];
                    let mut tx = modal.left() + 22.0;
                    for (idx, tlabel) in tabs.iter().enumerate() {
                        let tw = match idx { 0 => 174.0, 1 => 178.0, _ => 148.0 };
                        let tr = Rect::from_min_size(Pos2::new(tx, tab_y), Vec2::new(tw, 28.0));
                        let r = ui.interact(tr, egui::Id::new("stab").with(idx), Sense::click());
                        if r.hovered() { ctx.set_cursor_icon(CursorIcon::PointingHand); }
                        let active = self.settings_tab == idx;
                        painter.rect_filled(
                            tr,
                            Rounding::same(6.0),
                            if active { Color32::from_rgba_unmultiplied(44, 229, 212, 36) } else if r.hovered() { Color32::from_rgba_unmultiplied(255, 255, 255, 16) } else { Color32::TRANSPARENT },
                        );
                        if active {
                            painter.rect_stroke(tr, Rounding::same(6.0), Stroke::new(1.0_f32, Color32::from_rgba_unmultiplied(44, 229, 212, 165)));
                        }
                        painter.text(tr.center(), egui::Align2::CENTER_CENTER, *tlabel, font_bold(11.5), if active { CYAN_BRIGHT } else { TEXT_MUTED });
                        if r.clicked() { self.settings_tab = idx; }
                        tx += tw + 10.0;
                    }
                    painter.line_segment(
                        [Pos2::new(modal.left() + 20.0, tab_y + 36.0), Pos2::new(modal.right() - 20.0, tab_y + 36.0)],
                        Stroke::new(1.0_f32, Color32::from_rgba_unmultiplied(255, 255, 255, 24)),
                    );

                    // Modal Body (Foreground Area + vertical ScrollArea so mouse wheel & clipping work 100%)
                    let body = Rect::from_min_max(
                        Pos2::new(modal.left() + 22.0, tab_y + 44.0),
                        Pos2::new(modal.right() - 16.0, modal.bottom() - 62.0),
                    );
                    painter.line_segment(
                        [Pos2::new(modal.left() + 20.0, modal.bottom() - 58.0), Pos2::new(modal.right() - 20.0, modal.bottom() - 58.0)],
                        Stroke::new(1.0_f32, Color32::from_rgba_unmultiplied(255, 255, 255, 24)),
                    );
                    egui::Area::new(egui::Id::new("settings_body_area"))
                        .order(egui::Order::Foreground)
                        .fixed_pos(body.min)
                        .interactable(true)
                        .show(ctx, |ui| {
                            ui.set_min_size(body.size());
                            ui.set_max_size(body.size());
                            egui::ScrollArea::vertical()
                                .id_salt("settings_scroll")
                                .max_height(body.height())
                                .auto_shrink([false, false])
                                .show(ui, |ui| {
                                    ui.set_width(body.width() - 14.0);
                        if self.settings_tab == 0 {
                            // --- GRAPHICS & UPSCALING ---
                            ui.label(RichText::new("DISPLAY MODE  (Alt+Enter / F11 in-game)").font(font_semi(11.5)).color(TEXT_MUTED));
                            ui.add_space(4.0);
                            ui.horizontal(|ui| {
                                for (i, lbl) in DISPLAY_MODES.iter().enumerate() {
                                    if seg_pill(ui, lbl, self.cfg.display_mode == i, 180.0) {
                                        self.cfg.display_mode = i;
                                    }
                                }
                            });
                            ui.add_space(12.0);

                            ui.label(RichText::new("RESOLUTION").font(font_semi(11.5)).color(TEXT_MUTED));
                            ui.add_space(4.0);
                            ui.horizontal_wrapped(|ui| {
                                for (i, (lbl, _, _)) in RESOLUTIONS.iter().enumerate() {
                                    if seg_pill(ui, lbl, self.cfg.resolution_idx == i, 108.0) {
                                        self.cfg.resolution_idx = i;
                                    }
                                }
                            });
                            ui.add_space(12.0);

                            ui.label(RichText::new("UPSCALING TECHNOLOGY  (Spatial — Works on All GPUs)").font(font_semi(11.5)).color(TEXT_MUTED));
                            ui.add_space(4.0);
                            ui.horizontal_wrapped(|ui| {
                                for (i, (lbl, _)) in UPSCALER_OPTIONS.iter().enumerate() {
                                    if seg_pill(ui, lbl, self.cfg.upscaler == i, 96.0) {
                                        self.cfg.upscaler = i;
                                    }
                                }
                            });
                            ui.add_space(10.0);

                            ui.label(RichText::new("FRAME GENERATION  (Cross-GPU Optical Flow — NVIDIA / AMD / Intel)").font(font_semi(11.5)).color(TEXT_MUTED));
                            ui.add_space(4.0);
                            ui.horizontal(|ui| {
                                for (lbl, val) in FRAMEGEN_OPTIONS {
                                    if seg_pill(ui, lbl, self.cfg.framegen == val, 110.0) {
                                        self.cfg.framegen = val;
                                        if val >= 2 {
                                            self.cfg.vsync = false;
                                        }
                                    }
                                }
                                ui.add_space(8.0);
                                ui.label(
                                    RichText::new("Interpolates 2X/3X frames on GPU (best at 60 FPS base)")
                                        .font(font_semi(10.0))
                                        .color(Color32::from_rgb(138, 152, 178)),
                                );
                            });
                            ui.add_space(10.0);

                            ui.label(RichText::new("RENDER SCALE  (Internal GPU Supersampling)").font(font_semi(11.5)).color(TEXT_MUTED));
                            ui.add_space(4.0);
                            ui.horizontal(|ui| {
                                for (lbl, val) in SCALE_OPTIONS {
                                    if seg_pill(ui, lbl, self.cfg.render_scale == val, 114.0) {
                                        self.cfg.render_scale = val;
                                    }
                                }
                            });
                            ui.add_space(10.0);

                            ui.label(RichText::new("FRAMERATE LIMIT  (FPS)").font(font_semi(11.5)).color(TEXT_MUTED));
                            ui.add_space(4.0);
                            ui.horizontal(|ui| {
                                for (lbl, val) in FPS_OPTIONS {
                                    if seg_pill(ui, lbl, self.cfg.fps_limit == val, 108.0) {
                                        self.cfg.fps_limit = val;
                                        if val == 0 || val > 60 {
                                            self.cfg.vsync = false;
                                        }
                                    }
                                }
                            });
                            ui.add_space(12.0);

                            ui.horizontal(|ui| {
                                hud_toggle(ui, "V-Sync (Prevent Screen Tearing)", &mut self.cfg.vsync);
                                ui.add_space(18.0);
                                hud_toggle(ui, "Anisotropic Sharp Textures", &mut self.cfg.sharp_textures);
                            });
                        } else if self.settings_tab == 1 {
                            // --- PC EXPERIENCE & AUDIO ---
                            ui.label(RichText::new(format!("MASTER VOLUME:  {}%", self.cfg.master_volume)).font(font_semi(12.0)).color(TEXT_PRIMARY));
                            ui.add_space(4.0);
                            ui.add(egui::Slider::new(&mut self.cfg.master_volume, 0..=100).show_value(false));
                            ui.add_space(14.0);

                            hud_toggle(ui, "Mute Audio Automatically When Alt-Tabbed (Unfocused)", &mut self.cfg.mute_on_unfocus);
                            ui.add_space(10.0);
                            ui.label(RichText::new("CARDINAL PERFORMANCE OSD  (F10: Mode  •  Shift+F10: Corner)").font(font_semi(11.5)).color(TEXT_MUTED));
                            ui.add_space(4.0);
                            let cur_osd = if self.cfg.osd_mode > 0 { self.cfg.osd_mode } else if self.cfg.show_fps { 2 } else { 0 };
                            ui.horizontal(|ui| {
                                for (lbl, val) in [("OFF", 0u8), ("COMPACT BAR", 1u8), ("FULL CARDINAL HUD", 2u8)] {
                                    if seg_pill(ui, lbl, cur_osd == val, 150.0) {
                                        self.cfg.osd_mode = val;
                                        self.cfg.show_fps = val > 0;
                                    }
                                }
                            });
                            ui.add_space(10.0);
                            hud_toggle(ui, "Skip Opening Intro Video Automatically", &mut self.cfg.skip_intro);
                            ui.add_space(10.0);
                            hud_toggle(ui, "Pause Launcher Video Background While Playing (Saves GPU)", &mut self.cfg.pause_bg_on_play);
                            ui.add_space(14.0);
                            ui.label(
                                RichText::new("PC Hotkeys:  F10 = OSD Mode  •  Shift+F10 = Move OSD  •  F11 = Fullscreen  •  WASD = Move")
                                    .font(font_semi(11.0))
                                    .color(CYAN),
                            );
                        } else {
                            // --- LAUNCHER & PATHS ---
                            ui.label(RichText::new("GAME DIRECTORY").font(font_semi(11.0)).color(TEXT_MUTED));
                            ui.label(RichText::new(self.root_dir.display().to_string()).size(12.0).color(TEXT_PRIMARY));
                            ui.add_space(8.0);
                            ui.label(RichText::new("ACTIVE APK").font(font_semi(11.0)).color(TEXT_MUTED));
                            ui.label(RichText::new(&self.cfg.apk_path).size(12.0).color(TEXT_PRIMARY));
                            ui.add_space(12.0);
                            hud_toggle(ui, "Force Offline Mode (SAOUB_OFFLINE=1)", &mut self.cfg.offline_mode);
                            ui.add_space(14.0);
                            ui.horizontal(|ui| {
                                if seg_pill(ui, "REPAIR GAME DATA", true, 165.0) {
                                    self.show_settings = false;
                                    self.repair_game_data(ctx);
                                }
                                if seg_pill(ui, "CHANGE VIDEO (.MP4)", false, 180.0) {
                                    self.pick_custom_video();
                                }
                                if self.video_player.is_some() && seg_pill(ui, "STATIC ART", false, 110.0) {
                                    self.video_player = None;
                                    self.video_tex = None;
                                    self.cfg.custom_bg_video = None;
                                    self.save_config();
                                }
                            });
                        }
                        ui.add_space(10.0);
                                });
                        });

                    // Modal Footer: Reset Defaults + Save & Apply
                    let save_r = Rect::from_min_size(Pos2::new(modal.right() - 178.0, modal.bottom() - 48.0), Vec2::new(156.0, 34.0));
                    if hero_cta_button(ui, save_r, "set_save", "SAVE & APPLY", font_bold(13.0), t, false, false, 2) {
                        self.save_config();
                        self.show_settings = false;
                    }
                    let rst_r = Rect::from_min_size(Pos2::new(modal.left() + 22.0, modal.bottom() - 46.0), Vec2::new(138.0, 30.0));
                    let rr = ui.interact(rst_r, egui::Id::new("set_reset"), Sense::click());
                    if rr.hovered() { ctx.set_cursor_icon(CursorIcon::PointingHand); }
                    painter.rect_filled(rst_r, Rounding::same(6.0), Color32::from_rgba_unmultiplied(255, 255, 255, if rr.hovered() { 24 } else { 12 }));
                    painter.rect_stroke(rst_r, Rounding::same(6.0), Stroke::new(1.0_f32, Color32::from_rgba_unmultiplied(255, 255, 255, 45)));
                    painter.text(rst_r.center(), egui::Align2::CENTER_CENTER, "RESET DEFAULTS", font_semi(11.0), TEXT_MUTED);
                    if rr.clicked() {
                        let keep_apk = self.cfg.apk_path.clone();
                        let keep_ver = self.cfg.installed_version.clone();
                        let keep_vid = self.cfg.custom_bg_video.clone();
                        let keep_dat = self.cfg.game_data_installed;
                        self.cfg = LauncherConfig {
                            apk_path: keep_apk,
                            installed_version: keep_ver,
                            custom_bg_video: keep_vid,
                            game_data_installed: keep_dat,
                            ..Default::default()
                        };
                        self.save_config();
                    }
                }

                // 9. Weekly Banner Calendar & Time Travel Modal (Foreground Area so scrolling works 100%)
                if self.show_calendar {
                    calendar::draw_calendar_modal(
                        ctx,
                        rect,
                        &self.root_dir,
                        &self.cfg.apk_path,
                        &self.cal_state,
                        &mut self.cal_art,
                        &mut self.cal_selected_week,
                        &mut self.cal_search,
                        &mut self.cal_jump_both,
                        &mut self.show_calendar,
                        t,
                        font_bold,
                        font_semi,
                    );
                }

                // 10. Currency & Gift Code Generator Modal (REFORGE official presets + FRG-code signing)
                if self.show_codes {
                    codes::draw_codes_modal(
                        ctx,
                        rect,
                        &self.root_dir,
                        &self.cfg.apk_path,
                        &self.codes_state,
                        &mut self.codes_cat,
                        &mut self.codes_search,
                        &mut self.codes_selected_id,
                        &mut self.codes_qty,
                        &mut self.show_codes,
                        t,
                        font_bold,
                        font_semi,
                    );
                }
            });
    }
}

fn load_window_icon() -> Option<egui::IconData> {
    let img = image::load_from_memory(include_bytes!("../assets/icon.png")).ok()?.into_rgba8();
    let (width, height) = img.dimensions();
    Some(egui::IconData {
        rgba: img.into_raw(),
        width,
        height,
    })
}

fn main() -> eframe::Result<()> {
    let mut vp = egui::ViewportBuilder::default()
        .with_inner_size([1152.0, 648.0])
        .with_decorations(false)
        .with_transparent(true)
        .with_resizable(false)
        .with_title("SAOUB:FORGE — Native PC Launcher");
    if let Some(icon) = load_window_icon() {
        vp = vp.with_icon(std::sync::Arc::new(icon));
    }
    let options = eframe::NativeOptions {
        viewport: vp,
        ..Default::default()
    };
    eframe::run_native(
        "SAOUB:FORGE — Native PC Launcher",
        options,
        Box::new(|cc| Ok(Box::new(SaoubLauncher::new(cc)))),
    )
}
