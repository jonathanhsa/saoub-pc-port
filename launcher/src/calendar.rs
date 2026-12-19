use crate::ui_kit::*;
use eframe::egui::{
    self, Color32, CursorIcon, FontId, Pos2, Rect, RichText, Rounding, Sense, Stroke, Vec2,
};
use serde::Deserialize;
use std::collections::{HashMap, HashSet};
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::Duration;

const CALENDAR_JSON_URL: &str = "https://reforgeproject.online/calendar/calendar-data.json";
const BANNER_ART_BASE: &str = "https://reforgeproject.online/calendar/art/";

#[derive(Debug, Clone, Deserialize)]
pub struct CalendarData {
    #[serde(default = "def_weeks")]
    pub weeks: u32,
    #[serde(default)]
    pub banners: Vec<CalendarBanner>,
    #[serde(default)]
    pub events: Vec<CalendarEvent>,
}

fn def_weeks() -> u32 {
    50
}

#[derive(Debug, Clone, Deserialize)]
pub struct CalendarBanner {
    #[allow(dead_code)]
    #[serde(default)]
    pub id: u64,
    #[serde(default)]
    pub kind: Option<String>,
    #[serde(default)]
    pub role: Option<String>,
    #[serde(default)]
    pub week: u32,
    #[serde(default)]
    pub title: Option<String>,
    #[serde(default)]
    pub featured: Option<Vec<String>>,
    #[serde(default)]
    pub art: Option<String>,
}

impl CalendarBanner {
    fn kind_str(&self) -> &str {
        self.kind.as_deref().unwrap_or("")
    }
    fn role_str(&self) -> &str {
        self.role.as_deref().unwrap_or("pickup")
    }
    fn title_str(&self) -> &str {
        self.title.as_deref().unwrap_or("Untitled Scout")
    }
    fn featured_slice(&self) -> &[String] {
        self.featured.as_deref().unwrap_or(&[])
    }
    fn art_str(&self) -> &str {
        self.art.as_deref().unwrap_or("")
    }
}

#[derive(Debug, Clone, Deserialize)]
pub struct CalendarEvent {
    #[allow(dead_code)]
    #[serde(default)]
    pub id: u64,
    #[serde(default)]
    pub name: Option<String>,
    #[serde(default)]
    pub label: Option<String>,
    #[serde(default)]
    pub week: u32,
}

impl CalendarEvent {
    fn name_str(&self) -> &str {
        self.name.as_deref().unwrap_or("Event")
    }
    fn label_str(&self) -> &str {
        self.label.as_deref().unwrap_or("Event")
    }
}

#[derive(Debug, Clone, Deserialize)]
struct BridgeCalSnap {
    access: Option<BridgeCalAccess>,
}

#[derive(Debug, Clone, Deserialize)]
struct BridgeCalAccess {
    week: Option<u32>,
    #[serde(rename = "bannerWeek")]
    banner_week: Option<u32>,
}

#[derive(Debug, Clone)]
pub struct CalendarState {
    pub data: Option<CalendarData>,
    pub loading: bool,
    pub busy: bool,
    pub active_banner_week: u32,
    pub active_event_week: u32,
    pub status: String,
}

impl Default for CalendarState {
    fn default() -> Self {
        Self {
            data: None,
            loading: false,
            busy: false,
            active_banner_week: 1,
            active_event_week: 1,
            status: "Synchronizing Cardinal Chronicle...".to_string(),
        }
    }
}

pub struct BannerArtCache {
    textures: HashMap<String, egui::TextureHandle>,
    in_flight: HashSet<String>,
    ready: Arc<Mutex<Vec<(String, egui::ColorImage)>>>,
    failed: Arc<Mutex<HashSet<String>>>,
}

impl Default for BannerArtCache {
    fn default() -> Self {
        Self {
            textures: HashMap::new(),
            in_flight: HashSet::new(),
            ready: Arc::new(Mutex::new(Vec::new())),
            failed: Arc::new(Mutex::new(HashSet::new())),
        }
    }
}

impl BannerArtCache {
    pub fn pump_uploads(&mut self, ctx: &egui::Context) {
        let items: Vec<(String, egui::ColorImage)> = {
            if let Ok(mut q) = self.ready.try_lock() {
                std::mem::take(&mut *q)
            } else {
                Vec::new()
            }
        };
        for (art, ci) in items {
            let tex = ctx.load_texture(format!("cal_art_{art}"), ci, egui::TextureOptions::LINEAR);
            self.in_flight.remove(&art);
            self.textures.insert(art, tex);
        }
    }

    pub fn get_or_request(
        &mut self,
        art: &str,
        root: &Path,
        ctx: &egui::Context,
    ) -> Option<&egui::TextureHandle> {
        if art.is_empty() {
            return None;
        }
        if self.textures.contains_key(art) {
            return self.textures.get(art);
        }
        if self.in_flight.contains(art) {
            return None;
        }
        if let Ok(f) = self.failed.try_lock() {
            if f.contains(art) {
                return None;
            }
        }
        if self.in_flight.len() >= 10 {
            return None;
        }
        self.in_flight.insert(art.to_string());

        let art_key = art.to_string();
        let cache_dir = root.join("build").join("banner_cache");
        let ready = Arc::clone(&self.ready);
        let failed = Arc::clone(&self.failed);
        let ctx = ctx.clone();

        thread::spawn(move || {
            let _ = fs::create_dir_all(&cache_dir);
            let cache_file = cache_dir.join(format!("{art_key}.webp"));
            let cached = fs::read(&cache_file).ok().filter(|b| !b.is_empty());

            let bytes = cached.or_else(|| {
                let url = format!("{BANNER_ART_BASE}{art_key}.webp");
                let resp = ureq::get(&url).timeout(Duration::from_secs(10)).call().ok()?;
                let mut reader = resp.into_reader();
                let mut buf = Vec::with_capacity(32 * 1024);
                std::io::Read::read_to_end(&mut reader, &mut buf).ok()?;
                if !buf.is_empty() {
                    let _ = fs::write(&cache_file, &buf);
                    Some(buf)
                } else {
                    None
                }
            });

            if let Some(raw) = bytes {
                if let Ok(img) = image::load_from_memory(&raw) {
                    let rgba = img.to_rgba8();
                    let size = [rgba.width() as usize, rgba.height() as usize];
                    let ci = egui::ColorImage::from_rgba_unmultiplied(size, rgba.as_raw());
                    if let Ok(mut q) = ready.lock() {
                        q.push((art_key, ci));
                    }
                    ctx.request_repaint();
                    return;
                }
            }
            if let Ok(mut f) = failed.lock() {
                f.insert(art_key);
            }
        });

        None
    }
}

pub fn ensure_bridge_running(root: &Path, apk_path: &str) -> bool {
    if std::net::TcpStream::connect_timeout(
        &"127.0.0.1:28080".parse().unwrap(),
        Duration::from_millis(120),
    )
    .is_ok()
    {
        return true;
    }
    let javaw = root
        .join("_toolchain")
        .join("jdk")
        .join("jdk-21.0.13.1+2")
        .join("bin")
        .join("javaw.exe");
    let bdir = root.join("build").join("backend");
    let cp = format!(
        "{};{};{};{};{}",
        bdir.join("bridge").display(),
        bdir.join("gson.jar").display(),
        bdir.join("org-json.jar").display(),
        bdir.join("classes1.jar").display(),
        bdir.join("forge_backend.jar").display()
    );
    let data_root = root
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
            .arg(format!("-Dforge.apk={}", apk_path))
            .arg("-cp")
            .arg(&cp)
            .arg("ForgeBridgeServer")
            .current_dir(root)
            .spawn();
        for _ in 0..30 {
            if std::net::TcpStream::connect_timeout(
                &"127.0.0.1:28080".parse().unwrap(),
                Duration::from_millis(100),
            )
            .is_ok()
            {
                return true;
            }
            thread::sleep(Duration::from_millis(100));
        }
    }
    false
}

fn read_active_weeks_from_bridge() -> Option<(u32, u32)> {
    let resp = ureq::get("http://127.0.0.1:28080/forge/calendar")
        .timeout(Duration::from_secs(4))
        .call()
        .ok()?;
    let snap: BridgeCalSnap = resp.into_json().ok()?;
    let acc = snap.access?;
    let ew = acc.week.unwrap_or(1);
    let bw = acc.banner_week.unwrap_or(ew);
    Some((bw, ew))
}

pub fn load_calendar_async(
    root: PathBuf,
    apk_path: String,
    state: Arc<Mutex<CalendarState>>,
    ctx: egui::Context,
) {
    {
        let mut st = state.lock().unwrap();
        if st.loading {
            return;
        }
        st.loading = true;
    }
    thread::spawn(move || {
        let cache_path = root.join("build").join("calendar-data.json");
        let mut loaded: Option<CalendarData> = None;

        // Instant load from local cache first if present
        if let Ok(text) = fs::read_to_string(&cache_path) {
            if let Ok(parsed) = serde_json::from_str::<CalendarData>(&text) {
                loaded = Some(parsed.clone());
                if let Ok(mut st) = state.lock() {
                    st.data = Some(parsed);
                    st.status = "Loaded local cache • Syncing with reforgeproject.online...".to_string();
                }
                ctx.request_repaint();
            }
        }

        // Refresh from live reforgeproject.online
        if let Ok(resp) = ureq::get(CALENDAR_JSON_URL)
            .timeout(Duration::from_secs(12))
            .call()
        {
            if let Ok(text) = resp.into_string() {
                if let Ok(parsed) = serde_json::from_str::<CalendarData>(&text) {
                    let _ = fs::create_dir_all(root.join("build"));
                    let _ = fs::write(&cache_path, &text);
                    loaded = Some(parsed);
                }
            }
        }

        let bridge_ok = ensure_bridge_running(&root, &apk_path);
        let active = if bridge_ok {
            read_active_weeks_from_bridge()
        } else {
            None
        };

        let mut st = state.lock().unwrap();
        st.loading = false;
        if let Some((bw, ew)) = active {
            st.active_banner_week = bw;
            st.active_event_week = ew;
        }
        if let Some(d) = loaded {
            st.status = format!(
                "CARDINAL ARCHIVE READY  •  {} WEEKS  •  {} BANNERS  •  {} EVENTS",
                d.weeks,
                d.banners.len(),
                d.events.len()
            );
            st.data = Some(d);
        } else {
            st.status = "Unable to load calendar-data.json — check internet connection.".to_string();
        }
        ctx.request_repaint();
    });
}

pub fn jump_week_async(
    root: PathBuf,
    apk_path: String,
    lane: &'static str,
    week: u32,
    state: Arc<Mutex<CalendarState>>,
    ctx: egui::Context,
) {
    {
        let mut st = state.lock().unwrap();
        if st.busy {
            return;
        }
        st.busy = true;
        st.status = format!("SYSTEM CALL :: SHIFTING {} TIMELINE TO WEEK {:02}...", lane.to_uppercase(), week);
    }
    ctx.request_repaint();

    thread::spawn(move || {
        if !ensure_bridge_running(&root, &apk_path) {
            let mut st = state.lock().unwrap();
            st.busy = false;
            st.status = "Error: ForgeBridgeServer could not start.".to_string();
            ctx.request_repaint();
            return;
        }
        let payload = format!("{{\"lane\":\"{}\",\"week\":{}}}", lane, week);
        let res = ureq::post("http://127.0.0.1:28080/forge/calendar/move")
            .set("Content-Type", "application/json")
            .timeout(Duration::from_secs(8))
            .send_string(&payload);

        let mut st = state.lock().unwrap();
        st.busy = false;
        match res {
            Ok(resp) => {
                if let Ok(snap) = resp.into_json::<BridgeCalSnap>() {
                    if let Some(acc) = snap.access {
                        let ew = acc.week.unwrap_or(st.active_event_week);
                        let bw = acc.banner_week.unwrap_or(ew);
                        st.active_banner_week = bw;
                        st.active_event_week = ew;
                    }
                } else {
                    if lane == "banner" || lane == "both" {
                        st.active_banner_week = week;
                    }
                    if lane == "event" || lane == "both" {
                        st.active_event_week = week;
                    }
                }
                st.status = format!(
                    "TIMELINE SHIFTED TO WEEK {:02}!  (BANNER: W{:02} • EVENT: W{:02})  —  START GAME TO PULL!",
                    week, st.active_banner_week, st.active_event_week
                );
            }
            Err(e) => {
                st.status = format!("Time jump failed: {e}");
            }
        }
        ctx.request_repaint();
    });
}

/// Paint an authentic SAO Alicization / Aincrad holographic console frame
fn paint_sao_console_frame(p: &egui::Painter, r: Rect) {
    // Deep drop shadow
    p.rect_filled(
        r.expand(6.0),
        Rounding::same(14.0),
        Color32::from_rgba_unmultiplied(0, 0, 0, 140),
    );
    // Obsidian glass base
    p.rect_filled(r, Rounding::same(12.0), Color32::from_rgba_unmultiplied(8, 12, 24, 246));

    // Top subtle cyan atmospheric glow
    paint_grad_v(
        p,
        Rect::from_min_max(r.min, Pos2::new(r.right(), r.top() + 86.0)),
        Color32::from_rgba_unmultiplied(24, 150, 175, 38),
        Color32::TRANSPARENT,
    );
    // Subtle violet bottom-right glow
    paint_grad_v(
        p,
        Rect::from_min_max(Pos2::new(r.left(), r.bottom() - 70.0), r.max),
        Color32::TRANSPARENT,
        Color32::from_rgba_unmultiplied(110, 65, 220, 28),
    );

    // Subtle holographic grid lines inside header
    let grid_col = Color32::from_rgba_unmultiplied(44, 229, 212, 12);
    let mut y = r.top() + 14.0;
    while y < r.top() + 68.0 {
        p.line_segment([Pos2::new(r.left() + 12.0, y), Pos2::new(r.right() - 12.0, y)], Stroke::new(1.0_f32, grid_col));
        y += 8.0;
    }

    // Main outer border
    p.rect_stroke(
        r,
        Rounding::same(12.0),
        Stroke::new(1.2_f32, Color32::from_rgba_unmultiplied(44, 229, 212, 110)),
    );

    // SAO Tech L-brackets on all 4 corners
    let br = 18.0;
    let st_c = Stroke::new(2.2_f32, CYAN);
    let st_g = Stroke::new(2.2_f32, GOLD);
    // Top-left (cyan)
    p.line_segment([Pos2::new(r.left() + 2.0, r.top() + br), Pos2::new(r.left() + 2.0, r.top() + 2.0)], st_c);
    p.line_segment([Pos2::new(r.left() + 2.0, r.top() + 2.0), Pos2::new(r.left() + br, r.top() + 2.0)], st_c);
    // Top-right (cyan)
    p.line_segment([Pos2::new(r.right() - br, r.top() + 2.0), Pos2::new(r.right() - 2.0, r.top() + 2.0)], st_c);
    p.line_segment([Pos2::new(r.right() - 2.0, r.top() + 2.0), Pos2::new(r.right() - 2.0, r.top() + br)], st_c);
    // Bottom-left (gold)
    p.line_segment([Pos2::new(r.left() + 2.0, r.bottom() - br), Pos2::new(r.left() + 2.0, r.bottom() - 2.0)], st_g);
    p.line_segment([Pos2::new(r.left() + 2.0, r.bottom() - 2.0), Pos2::new(r.left() + br, r.bottom() - 2.0)], st_g);
    // Bottom-right (gold)
    p.line_segment([Pos2::new(r.right() - br, r.bottom() - 2.0), Pos2::new(r.right() - 2.0, r.bottom() - 2.0)], st_g);
    p.line_segment([Pos2::new(r.right() - 2.0, r.bottom() - br), Pos2::new(r.right() - 2.0, r.bottom() - 2.0)], st_g);

    // Header separator conduit line
    p.line_segment(
        [Pos2::new(r.left() + 16.0, r.top() + 66.0), Pos2::new(r.right() - 16.0, r.top() + 66.0)],
        Stroke::new(1.0_f32, Color32::from_rgba_unmultiplied(44, 229, 212, 65)),
    );
}

fn draw_diamond(p: &egui::Painter, c: Pos2, rad: f32, fill: Color32, stroke: Stroke) {
    let pts = vec![
        Pos2::new(c.x, c.y - rad),
        Pos2::new(c.x + rad, c.y),
        Pos2::new(c.x, c.y + rad),
        Pos2::new(c.x - rad, c.y),
    ];
    p.add(egui::Shape::convex_polygon(pts, fill, stroke));
}

fn with_alpha(c: Color32, a: u8) -> Color32 {
    Color32::from_rgba_unmultiplied(c.r(), c.g(), c.b(), a)
}

fn draw_section_header(ui: &mut egui::Ui, title: &str, w: f32, font_bold: fn(f32) -> FontId) {
    ui.add_space(4.0);
    let (r, _) = ui.allocate_exact_size(Vec2::new(w, 24.0), Sense::hover());
    let p = ui.painter();
    draw_diamond(p, Pos2::new(r.left() + 6.0, r.center().y), 4.0, CYAN, Stroke::NONE);
    let g = p.layout_no_wrap(title.to_string(), font_bold(11.5), CYAN);
    let gw = g.size().x;
    p.galley(Pos2::new(r.left() + 18.0, r.center().y - g.size().y / 2.0), g, CYAN);
    p.line_segment(
        [Pos2::new(r.left() + 28.0 + gw, r.center().y), Pos2::new(r.right(), r.center().y)],
        Stroke::new(1.0_f32, with_alpha(CYAN, 55)),
    );
    ui.add_space(4.0);
}

#[allow(clippy::too_many_arguments)]
fn draw_banner_card(
    ui: &mut egui::Ui,
    ctx: &egui::Context,
    b: &CalendarBanner,
    card_w: f32,
    root: &Path,
    art_cache: &mut BannerArtCache,
    font_bold: fn(f32) -> FontId,
    font_semi: fn(f32) -> FontId,
) {
    let is_main = b.role_str() == "main";
    let accent = if is_main { CYAN } else { VIOLET };
    let pad = 10.0;
    let art_w = (card_w * 0.47).clamp(220.0, 330.0);
    let art_h = (art_w * 240.0 / 680.0).round();
    let text_x0 = pad + 3.0 + art_w + 16.0;
    let text_w = (card_w - text_x0 - pad).max(120.0);

    let painter = ui.painter().clone();
    let tag_txt = if is_main { "MAIN SCOUT" } else { "PICK-UP SCOUT" };
    let tag_g = painter.layout_no_wrap(tag_txt.to_string(), font_bold(9.5), accent);
    let tag_sz = tag_g.size() + Vec2::new(14.0, 6.0);
    let title_g = painter.layout(b.title_str().to_string(), font_semi(14.5), TEXT_PRIMARY, text_w);
    let title_h = title_g.size().y;

    let chip_col = Color32::from_rgb(252, 224, 152);
    let chip_pad = Vec2::new(8.0, 3.0);
    let gap = 5.0;
    let mut chips = Vec::new();
    let (mut cx, mut cy, mut line_h) = (0.0f32, 0.0f32, 0.0f32);
    for ch in b.featured_slice() {
        let g = painter.layout(ch.clone(), FontId::proportional(11.5), chip_col, text_w - chip_pad.x * 2.0);
        let sz = g.size() + chip_pad * 2.0;
        if cx > 0.0 && cx + sz.x > text_w {
            cx = 0.0;
            cy += line_h + gap;
            line_h = 0.0;
        }
        chips.push((g, Vec2::new(cx, cy), sz));
        cx += sz.x + gap;
        line_h = line_h.max(sz.y);
    }
    let chips_h = if chips.is_empty() { 0.0 } else { cy + line_h };
    let text_h = tag_sz.y + 7.0 + title_h + if chips_h > 0.0 { 9.0 + chips_h } else { 0.0 };
    let card_h = art_h.max(text_h) + pad * 2.0;

    let (cr, resp) = ui.allocate_exact_size(Vec2::new(card_w, card_h), Sense::hover());
    if !ui.is_rect_visible(cr) {
        return;
    }
    let hov = ctx.animate_bool_with_time(egui::Id::new(("sao_bcard", b.id, b.week)), resp.hovered(), 0.15);

    // Card plate
    painter.rect_filled(cr, Rounding::same(8.0), Color32::from_rgba_unmultiplied(13, 20, 36, 240));
    paint_grad_h(
        &painter,
        Rect::from_min_max(cr.min, Pos2::new(cr.left() + card_w * 0.6, cr.bottom())),
        with_alpha(accent, (14.0 + hov * 22.0) as u8),
        Color32::TRANSPARENT,
    );
    painter.rect_filled(
        Rect::from_min_size(cr.min + Vec2::new(0.0, 8.0), Vec2::new(3.0, card_h - 16.0)),
        Rounding::same(1.5),
        accent,
    );
    painter.rect_stroke(
        cr,
        Rounding::same(8.0),
        Stroke::new(1.0_f32, with_alpha(accent, (60.0 + hov * 130.0) as u8)),
    );
    // Tiny tech corner ticks
    let tk = 9.0;
    let ts = Stroke::new(1.6_f32, with_alpha(accent, 200));
    painter.line_segment([Pos2::new(cr.right() - tk, cr.top() + 1.0), Pos2::new(cr.right() - 1.0, cr.top() + 1.0)], ts);
    painter.line_segment([Pos2::new(cr.right() - 1.0, cr.top() + 1.0), Pos2::new(cr.right() - 1.0, cr.top() + tk)], ts);

    // Banner art (680x240)
    let art_r = Rect::from_min_size(
        Pos2::new(cr.left() + pad + 3.0, cr.top() + (card_h - art_h) / 2.0),
        Vec2::new(art_w, art_h),
    );
    let art_key = b.art_str();
    if let Some(tex) = art_cache.get_or_request(art_key, root, ctx) {
        egui::Image::new(tex).rounding(Rounding::same(6.0)).paint_at(ui, art_r);
    } else {
        painter.rect_filled(art_r, Rounding::same(6.0), Color32::from_rgba_unmultiplied(20, 30, 52, 240));
        draw_diamond(&painter, art_r.center() - Vec2::new(0.0, 8.0), 7.0, Color32::TRANSPARENT, Stroke::new(1.2_f32, with_alpha(CYAN, 140)));
        painter.text(
            art_r.center() + Vec2::new(0.0, 10.0),
            egui::Align2::CENTER_CENTER,
            if art_key.is_empty() { "NO ARTWORK" } else { "LOADING ARTWORK" },
            font_semi(9.5),
            TEXT_MUTED,
        );
    }
    painter.rect_stroke(art_r, Rounding::same(6.0), Stroke::new(1.0_f32, with_alpha(accent, 90)));

    // Text column
    let tx = cr.left() + text_x0;
    let mut ty = cr.top() + pad + ((card_h - pad * 2.0 - text_h) / 2.0).max(0.0);
    let tag_r = Rect::from_min_size(Pos2::new(tx, ty), tag_sz);
    painter.rect_filled(tag_r, Rounding::same(3.0), with_alpha(accent, 30));
    painter.rect_stroke(tag_r, Rounding::same(3.0), Stroke::new(1.0_f32, with_alpha(accent, 180)));
    painter.galley(tag_r.min + Vec2::new(7.0, 3.0), tag_g, accent);
    ty += tag_sz.y + 7.0;

    painter.galley(Pos2::new(tx, ty), title_g, TEXT_PRIMARY);
    ty += title_h + 9.0;

    for (g, off, sz) in chips {
        let r = Rect::from_min_size(Pos2::new(tx, ty) + off, sz);
        painter.rect_filled(r, Rounding::same(4.0), Color32::from_rgba_unmultiplied(245, 197, 86, 22));
        painter.rect_stroke(r, Rounding::same(4.0), Stroke::new(0.8_f32, Color32::from_rgba_unmultiplied(245, 197, 86, 120)));
        painter.galley(r.min + chip_pad, g, chip_col);
    }
}

fn draw_event_row(
    ui: &mut egui::Ui,
    ev: &CalendarEvent,
    w: f32,
    font_bold: fn(f32) -> FontId,
    font_semi: fn(f32) -> FontId,
) {
    let painter = ui.painter().clone();
    let lbl_g = painter.layout_no_wrap(ev.label_str().to_uppercase(), font_bold(9.0), GOLD);
    let lbl_sz = lbl_g.size() + Vec2::new(12.0, 6.0);
    let name_x = 28.0 + lbl_sz.x + 10.0;
    let name_g = painter.layout(ev.name_str().to_string(), font_semi(12.5), TEXT_PRIMARY, (w - name_x - 12.0).max(80.0));
    let h = name_g.size().y.max(lbl_sz.y) + 14.0;
    let (r, resp) = ui.allocate_exact_size(Vec2::new(w, h), Sense::hover());
    if !ui.is_rect_visible(r) {
        return;
    }
    let bg_a = if resp.hovered() { 225 } else { 190 };
    painter.rect_filled(r, Rounding::same(6.0), Color32::from_rgba_unmultiplied(15, 24, 42, bg_a));
    painter.rect_stroke(r, Rounding::same(6.0), Stroke::new(1.0_f32, with_alpha(CYAN, if resp.hovered() { 90 } else { 40 })));
    draw_diamond(&painter, Pos2::new(r.left() + 14.0, r.center().y), 3.5, GOLD, Stroke::NONE);
    let lr = Rect::from_min_size(Pos2::new(r.left() + 28.0, r.center().y - lbl_sz.y / 2.0), lbl_sz);
    painter.rect_filled(lr, Rounding::same(3.0), Color32::from_rgba_unmultiplied(245, 197, 86, 24));
    painter.rect_stroke(lr, Rounding::same(3.0), Stroke::new(0.8_f32, Color32::from_rgba_unmultiplied(245, 197, 86, 130)));
    painter.galley(lr.min + Vec2::new(6.0, 3.0), lbl_g, GOLD);
    painter.galley(Pos2::new(r.left() + name_x, r.center().y - name_g.size().y / 2.0), name_g, TEXT_PRIMARY);
}

#[allow(clippy::too_many_arguments)]
pub fn draw_calendar_modal(
    ctx: &egui::Context,
    rect: Rect,
    root: &Path,
    apk_path: &str,
    cal_state: &Arc<Mutex<CalendarState>>,
    art_cache: &mut BannerArtCache,
    selected_week: &mut u32,
    search: &mut String,
    jump_both: &mut bool,
    show_calendar: &mut bool,
    t: f32,
    font_bold: fn(f32) -> FontId,
    font_semi: fn(f32) -> FontId,
) {
    art_cache.pump_uploads(ctx);

    egui::Area::new(egui::Id::new("cal_modal_overlay"))
        .order(egui::Order::Foreground)
        .fixed_pos(rect.min)
        .interactable(true)
        .show(ctx, |ui| {
            ui.set_min_size(rect.size());
            let painter = ui.painter().clone();

            // Dim backdrop
            painter.rect_filled(
                rect,
                Rounding::same(18.0),
                Color32::from_rgba_unmultiplied(3, 6, 14, 212),
            );

            let modal = Rect::from_center_size(rect.center(), Vec2::new(980.0, 588.0));

            // Click outside modal to close (4 strips around modal so modal itself is 100% unobstructed for scrolling!)
            let outside_strips = [
                Rect::from_min_max(rect.min, Pos2::new(rect.right(), modal.top())),
                Rect::from_min_max(Pos2::new(rect.left(), modal.bottom()), rect.max),
                Rect::from_min_max(Pos2::new(rect.left(), modal.top()), Pos2::new(modal.left(), modal.bottom())),
                Rect::from_min_max(Pos2::new(modal.right(), modal.top()), Pos2::new(rect.right(), modal.bottom())),
            ];
            for (i, strip) in outside_strips.iter().enumerate() {
                if ui.interact(*strip, egui::Id::new(("cal_out", i)), Sense::click()).clicked() {
                    *show_calendar = false;
                }
            }

            paint_sao_console_frame(&painter, modal);

            // Animated SAO Diamond Emblem in header
            draw_sao_emblem(&painter, Pos2::new(modal.left() + 34.0, modal.top() + 34.0), t);
            painter.text(
                Pos2::new(modal.left() + 60.0, modal.top() + 21.0),
                egui::Align2::LEFT_CENTER,
                "SYSTEM CALL  //  CARDINAL CHRONICLE ARCHIVE",
                font_semi(10.0),
                CYAN,
            );
            painter.text(
                Pos2::new(modal.left() + 60.0, modal.top() + 41.0),
                egui::Align2::LEFT_CENTER,
                "ALICIZATION BANNER & TIME TRAVEL",
                font_bold(19.0),
                TEXT_PRIMARY,
            );

            let snap = cal_state.lock().unwrap().clone();
            if *selected_week == 0 {
                *selected_week = snap.active_banner_week.max(1);
            }

            // Active timeline telemetry pill
            let badge_r = Rect::from_min_size(Pos2::new(modal.right() - 356.0, modal.top() + 20.0), Vec2::new(294.0, 28.0));
            painter.rect_filled(badge_r, Rounding::same(6.0), Color32::from_rgba_unmultiplied(12, 24, 42, 235));
            painter.rect_stroke(badge_r, Rounding::same(6.0), Stroke::new(1.0_f32, Color32::from_rgba_unmultiplied(44, 229, 212, 130)));
            draw_diamond(&painter, Pos2::new(badge_r.left() + 14.0, badge_r.center().y), 4.5, CYAN, Stroke::NONE);
            painter.text(
                Pos2::new(badge_r.left() + 26.0, badge_r.center().y),
                egui::Align2::LEFT_CENTER,
                format!(
                    "ACTIVE:  BANNER W{:02}  •  EVENT W{:02}",
                    snap.active_banner_week, snap.active_event_week
                ),
                font_bold(11.5),
                CYAN_BRIGHT,
            );

            let mc = Rect::from_center_size(Pos2::new(modal.right() - 30.0, modal.top() + 34.0), Vec2::splat(28.0));
            if icon_button(ui, mc, "cal_close", "Close", true, draw_icon_close) {
                *show_calendar = false;
            }

            // Top Toolbar inside console (Search + Jump Mode + Sync)
            let toolbar = Rect::from_min_max(
                Pos2::new(modal.left() + 20.0, modal.top() + 76.0),
                Pos2::new(modal.right() - 20.0, modal.top() + 112.0),
            );
            ui.allocate_new_ui(egui::UiBuilder::new().max_rect(toolbar), |ui| {
                ui.horizontal(|ui| {
                    // Styled SAO Search Box
                    let sr = ui.allocate_space(Vec2::new(430.0, 30.0)).1;
                    ui.painter().rect_filled(sr, Rounding::same(6.0), Color32::from_rgba_unmultiplied(14, 21, 38, 240));
                    ui.painter().rect_stroke(sr, Rounding::same(6.0), Stroke::new(1.0_f32, Color32::from_rgba_unmultiplied(44, 229, 212, 95)));
                    ui.allocate_new_ui(
                        egui::UiBuilder::new().max_rect(sr.shrink2(Vec2::new(10.0, 3.0))),
                        |ui| {
                            ui.add(
                                egui::TextEdit::singleline(search)
                                    .frame(false)
                                    .desired_width(f32::INFINITY)
                                    .hint_text("Search character or banner (Asuna, Kirito, Alice, Eugeo, Yuuki)..."),
                            );
                        },
                    );
                    if !search.is_empty() && seg_pill(ui, "CLEAR", false, 64.0) {
                        search.clear();
                    }

                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        if seg_pill(ui, "SYNC", false, 72.0) {
                            load_calendar_async(
                                root.to_path_buf(),
                                apk_path.to_string(),
                                Arc::clone(cal_state),
                                ctx.clone(),
                            );
                        }
                        if seg_pill(ui, "BANNER + EVENT", *jump_both, 134.0) {
                            *jump_both = true;
                        }
                        if seg_pill(ui, "BANNER ONLY", !*jump_both, 118.0) {
                            *jump_both = false;
                        }
                    });
                });
            });

            // Main Split Content Area: Left Chrono Rail (220px) + Right Visual Banner Showcase
            let content_top = modal.top() + 118.0;
            let content_bot = modal.bottom() - 34.0;
            let rail_w = 228.0;
            let rail_rect = Rect::from_min_max(
                Pos2::new(modal.left() + 20.0, content_top),
                Pos2::new(modal.left() + 20.0 + rail_w, content_bot),
            );
            let stage_rect = Rect::from_min_max(
                Pos2::new(rail_rect.right() + 14.0, content_top),
                Pos2::new(modal.right() - 20.0, content_bot),
            );

            // Rail subtle panel background
            painter.rect_filled(rail_rect, Rounding::same(8.0), Color32::from_rgba_unmultiplied(11, 16, 30, 210));
            painter.rect_stroke(rail_rect, Rounding::same(8.0), Stroke::new(1.0_f32, Color32::from_rgba_unmultiplied(44, 229, 212, 42)));

            // Stage subtle panel background
            painter.rect_filled(stage_rect, Rounding::same(8.0), Color32::from_rgba_unmultiplied(10, 15, 28, 200));
            painter.rect_stroke(stage_rect, Rounding::same(8.0), Stroke::new(1.0_f32, Color32::from_rgba_unmultiplied(120, 150, 200, 42)));

            if let Some(data) = &snap.data {
                let q = search.trim().to_lowercase();
                let mut matching_weeks: Vec<u32> = Vec::new();
                for w in 1..=data.weeks {
                    if q.is_empty() {
                        matching_weeks.push(w);
                    } else {
                        let wk_hit = format!("week {w}").contains(&q) || format!("w{w}") == q || format!("w{:02}", w) == q;
                        let b_hit = data.banners.iter().any(|b| {
                            b.week == w
                                && b.kind_str() == "character"
                                && (b.title_str().to_lowercase().contains(&q)
                                    || b.featured_slice().iter().any(|f| f.to_lowercase().contains(&q)))
                        });
                        let e_hit = data.events.iter().any(|e| e.week == w && e.name_str().to_lowercase().contains(&q));
                        if wk_hit || b_hit || e_hit {
                            matching_weeks.push(w);
                        }
                    }
                }
                if !matching_weeks.is_empty() && !matching_weeks.contains(selected_week) {
                    *selected_week = matching_weeks[0];
                }

                // ---- LEFT CHRONO RAIL (50-Week Timeline) ----
                ui.allocate_new_ui(egui::UiBuilder::new().max_rect(rail_rect.shrink(6.0)), |ui| {
                    egui::ScrollArea::vertical()
                        .id_salt("sao_cal_rail_scroll")
                        .auto_shrink([false, false])
                        .scroll_bar_visibility(egui::scroll_area::ScrollBarVisibility::AlwaysVisible)
                        .show(ui, |ui| {
                            for &w in &matching_weeks {
                                let is_sel = w == *selected_week;
                                let is_act = w == snap.active_banner_week;
                                let cnt = data.banners.iter().filter(|b| b.week == w && b.kind_str() == "character").count();
                                let preview = data
                                    .banners
                                    .iter()
                                    .filter(|b| b.week == w && b.kind_str() == "character")
                                    .flat_map(|b| b.featured_slice().iter())
                                    .map(|s| s.split(']').last().unwrap_or(s).trim())
                                    .take(3)
                                    .collect::<Vec<_>>()
                                    .join(", ");

                                let row_h = 44.0;
                                let (rr, resp) = ui.allocate_exact_size(Vec2::new(rail_w - 22.0, row_h), Sense::click());
                                if resp.hovered() {
                                    ctx.set_cursor_icon(CursorIcon::PointingHand);
                                }
                                if resp.clicked() {
                                    *selected_week = w;
                                }

                                let bg = if is_sel {
                                    Color32::from_rgba_unmultiplied(24, 54, 78, 235)
                                } else if resp.hovered() {
                                    Color32::from_rgba_unmultiplied(20, 32, 54, 200)
                                } else {
                                    Color32::from_rgba_unmultiplied(14, 20, 36, 140)
                                };
                                let brd = if is_sel {
                                    CYAN
                                } else if is_act {
                                    Color32::from_rgba_unmultiplied(245, 197, 86, 150)
                                } else {
                                    Color32::from_rgba_unmultiplied(120, 150, 195, 28)
                                };
                                ui.painter().rect_filled(rr, Rounding::same(6.0), bg);
                                ui.painter().rect_stroke(rr, Rounding::same(6.0), Stroke::new(if is_sel { 1.4_f32 } else { 1.0_f32 }, brd));

                                // Left accent bar + diamond node
                                if is_sel {
                                    ui.painter().rect_filled(
                                        Rect::from_min_size(rr.min + Vec2::new(0.0, 6.0), Vec2::new(3.0, row_h - 12.0)),
                                        Rounding::same(1.5),
                                        CYAN_BRIGHT,
                                    );
                                }
                                let node_col = if is_act { GOLD } else if is_sel { CYAN_BRIGHT } else { Color32::from_rgb(70, 92, 128) };
                                draw_diamond(ui.painter(), Pos2::new(rr.left() + 14.0, rr.center().y), 4.2, node_col, Stroke::NONE);

                                ui.painter().text(
                                    Pos2::new(rr.left() + 26.0, rr.top() + 14.0),
                                    egui::Align2::LEFT_CENTER,
                                    format!("WEEK {:02}", w),
                                    font_bold(12.5),
                                    if is_sel { TEXT_PRIMARY } else if is_act { GOLD } else { Color32::from_rgb(198, 214, 236) },
                                );
                                if is_act {
                                    let np = Rect::from_min_size(Pos2::new(rr.left() + 92.0, rr.top() + 7.0), Vec2::new(34.0, 14.0));
                                    ui.painter().rect_filled(np, Rounding::same(3.0), GOLD);
                                    ui.painter().text(np.center(), egui::Align2::CENTER_CENTER, "NOW", font_bold(8.5), Color32::from_rgb(20, 14, 4));
                                }
                                ui.painter().text(
                                    Pos2::new(rr.right() - 8.0, rr.top() + 14.0),
                                    egui::Align2::RIGHT_CENTER,
                                    format!("{cnt} SCOUT"),
                                    font_semi(9.5),
                                    if is_sel { CYAN } else { TEXT_MUTED },
                                );
                                let clip_prev = if preview.is_empty() {
                                    "Standard / Rerun".to_string()
                                } else if preview.chars().count() > 24 {
                                    format!("{}...", preview.chars().take(22).collect::<String>())
                                } else {
                                    preview
                                };
                                ui.painter().text(
                                    Pos2::new(rr.left() + 26.0, rr.top() + 31.0),
                                    egui::Align2::LEFT_CENTER,
                                    clip_prev,
                                    FontId::proportional(10.5),
                                    TEXT_MUTED,
                                );
                                ui.add_space(4.0);
                            }
                            if matching_weeks.is_empty() {
                                ui.label(RichText::new("No matching weeks").size(12.0).color(TEXT_MUTED));
                            }
                        });
                });

                // ---- RIGHT SHOWCASE STAGE (Selected Week Hero + 2-Col Visual Banner Cards) ----
                let sel_w = *selected_week;
                let is_active = sel_w == snap.active_banner_week;
                let char_banners: Vec<&CalendarBanner> = data
                    .banners
                    .iter()
                    .filter(|b| b.week == sel_w && b.kind_str() == "character")
                    .collect();
                let wk_events: Vec<&CalendarEvent> = data
                    .events
                    .iter()
                    .filter(|e| e.week == sel_w)
                    .collect();

                // Hero Week Header inside stage
                let hero_r = Rect::from_min_max(
                    stage_rect.min + Vec2::new(14.0, 12.0),
                    Pos2::new(stage_rect.right() - 14.0, stage_rect.top() + 66.0),
                );
                painter.rect_filled(hero_r, Rounding::same(8.0), Color32::from_rgba_unmultiplied(16, 28, 48, 215));
                painter.rect_stroke(
                    hero_r,
                    Rounding::same(8.0),
                    Stroke::new(1.0_f32, if is_active { CYAN } else { Color32::from_rgba_unmultiplied(245, 197, 86, 90) }),
                );
                painter.rect_filled(
                    Rect::from_min_size(hero_r.min + Vec2::new(0.0, 8.0), Vec2::new(4.0, hero_r.height() - 16.0)),
                    Rounding::same(2.0),
                    if is_active { CYAN } else { GOLD },
                );
                painter.text(
                    Pos2::new(hero_r.left() + 18.0, hero_r.top() + 20.0),
                    egui::Align2::LEFT_CENTER,
                    format!("WEEK {:02}  SHOWCASE", sel_w),
                    font_bold(18.0),
                    if is_active { CYAN_BRIGHT } else { TEXT_PRIMARY },
                );
                painter.text(
                    Pos2::new(hero_r.left() + 18.0, hero_r.top() + 40.0),
                    egui::Align2::LEFT_CENTER,
                    format!(
                        "{} Character Scout(s)   •   {} Event(s)   •   {}",
                        char_banners.len(),
                        wk_events.len(),
                        if is_active { "CURRENTLY ACTIVE IN YOUR SAVE" } else { "READY FOR TIME JUMP" }
                    ),
                    font_semi(11.0),
                    if is_active { CYAN } else { TEXT_MUTED },
                );

                // Glowing SAO Jump CTA Button (or crisp Active badge when already on this week)
                let cta_r = Rect::from_min_size(Pos2::new(hero_r.right() - 196.0, hero_r.center().y - 18.0), Vec2::new(182.0, 36.0));
                let lane: &'static str = if *jump_both { "both" } else { "banner" };
                if is_active {
                    painter.rect_filled(cta_r, Rounding::same(18.0), Color32::from_rgba_unmultiplied(18, 42, 54, 220));
                    painter.rect_stroke(cta_r, Rounding::same(18.0), Stroke::new(1.2_f32, CYAN));
                    draw_diamond(&painter, Pos2::new(cta_r.left() + 26.0, cta_r.center().y), 4.5, CYAN_BRIGHT, Stroke::NONE);
                    painter.text(
                        Pos2::new(cta_r.center().x + 8.0, cta_r.center().y),
                        egui::Align2::CENTER_CENTER,
                        format!("ACTIVE  WEEK {:02}", sel_w),
                        font_bold(12.5),
                        CYAN_BRIGHT,
                    );
                } else {
                    let cta_lbl = if snap.busy {
                        "SHIFTING...".to_string()
                    } else {
                        format!("JUMP TO WEEK {:02}", sel_w)
                    };
                    if hero_cta_button(ui, cta_r, "cal_jump_cta", &cta_lbl, font_bold(12.5), t, snap.busy, false, if snap.busy { 3 } else { 2 }) {
                        if !snap.busy {
                            jump_week_async(
                                root.to_path_buf(),
                                apk_path.to_string(),
                                lane,
                                sel_w,
                                Arc::clone(cal_state),
                                ctx.clone(),
                            );
                        }
                    }
                }

                // Scrollable Banner Cards + Events (painter-driven layout: pixel-perfect, never overflows)
                let cards_rect = Rect::from_min_max(
                    Pos2::new(stage_rect.left() + 12.0, hero_r.bottom() + 10.0),
                    stage_rect.max - Vec2::new(6.0, 8.0),
                );
                ui.allocate_new_ui(egui::UiBuilder::new().max_rect(cards_rect), |ui| {
                    egui::ScrollArea::vertical()
                        .id_salt(("sao_cal_stage_scroll", sel_w))
                        .auto_shrink([false, false])
                        .show(ui, |ui| {
                            let card_w = cards_rect.width() - 18.0;
                            ui.set_width(card_w);
                            if char_banners.is_empty() {
                                ui.add_space(6.0);
                                ui.label(
                                    RichText::new("No new character scouts debut this week. Previous banners stay available.")
                                        .font(font_semi(12.0))
                                        .color(TEXT_MUTED),
                                );
                                ui.add_space(8.0);
                            }
                            for b in &char_banners {
                                draw_banner_card(ui, ctx, b, card_w, root, art_cache, font_bold, font_semi);
                                ui.add_space(8.0);
                            }
                            if !wk_events.is_empty() {
                                draw_section_header(ui, &format!("WEEK {:02}  //  EVENTS & QUESTS", sel_w), card_w, font_bold);
                                for ev in &wk_events {
                                    draw_event_row(ui, ev, card_w, font_bold, font_semi);
                                    ui.add_space(5.0);
                                }
                            }
                            ui.add_space(6.0);
                        });
                });
            } else {
                ui.allocate_new_ui(egui::UiBuilder::new().max_rect(stage_rect.shrink(20.0)), |ui| {
                    ui.label(RichText::new(&snap.status).font(font_semi(13.5)).color(CYAN));
                });
            }

            // Bottom telemetry status bar
            painter.line_segment(
                [Pos2::new(modal.left() + 16.0, modal.bottom() - 28.0), Pos2::new(modal.right() - 16.0, modal.bottom() - 28.0)],
                Stroke::new(1.0_f32, Color32::from_rgba_unmultiplied(44, 229, 212, 40)),
            );
            painter.text(
                Pos2::new(modal.left() + 24.0, modal.bottom() - 14.0),
                egui::Align2::LEFT_CENTER,
                &snap.status,
                font_semi(10.5),
                CYAN,
            );
        });
}
