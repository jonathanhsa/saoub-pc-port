use crate::calendar::ensure_bridge_running;
use crate::ui_kit::*;
use eframe::egui::{
    self, Color32, CursorIcon, FontId, Pos2, Rect, RichText, Rounding, Sense, Stroke, Vec2,
};
use serde::Deserialize;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::Duration;

#[derive(Debug, Clone, Deserialize)]
struct PresetsResp {
    #[serde(default)]
    presets: Vec<CodePreset>,
}

#[derive(Debug, Clone, Deserialize)]
pub struct CodePreset {
    pub id: i32,
    pub label: String,
    pub category: String,
    #[serde(default)]
    pub amount: i64,
    #[allow(dead_code)]
    #[serde(rename = "rewardId", default)]
    pub reward_id: i64,
}

#[derive(Debug, Clone, Deserialize)]
struct GenResp {
    #[serde(default)]
    ok: bool,
    #[serde(default)]
    codes: Vec<String>,
}

#[derive(Debug, Clone)]
pub struct CodesState {
    pub presets: Vec<CodePreset>,
    pub loading: bool,
    pub busy: bool,
    pub generated_codes: Vec<String>,
    pub status: String,
    pub is_error: bool,
}

impl Default for CodesState {
    fn default() -> Self {
        Self {
            presets: Vec::new(),
            loading: false,
            busy: false,
            generated_codes: Vec::new(),
            status: "Synchronizing Cardinal Gift Code catalog...".to_string(),
            is_error: false,
        }
    }
}

const CAT_ORDER: [&str; 15] = [
    "Diamond Cubes",
    "Forge Points",
    "Tickets & Items",
    "Value packs",
    "Characters",
    "Weapons",
    "Armor",
    "Rings",
    "Ring abilities",
    "Limit-break materials",
    "Enhancement materials",
    "Vigil and elemental keys",
    "General Imaginariums",
    "Home outfits",
    "Customization songs",
];

fn with_alpha(c: Color32, a: u8) -> Color32 {
    Color32::from_rgba_unmultiplied(c.r(), c.g(), c.b(), a)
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

pub fn paint_sao_panel(p: &egui::Painter, r: Rect, accent: Color32) {
    p.rect_filled(r.expand(6.0), Rounding::same(14.0), Color32::from_rgba_unmultiplied(0, 0, 0, 150));
    p.rect_filled(r, Rounding::same(12.0), Color32::from_rgba_unmultiplied(8, 12, 24, 248));
    paint_grad_v(
        p,
        Rect::from_min_max(r.min, Pos2::new(r.right(), r.top() + 80.0)),
        with_alpha(accent, 34),
        Color32::TRANSPARENT,
    );
    paint_grad_v(
        p,
        Rect::from_min_max(Pos2::new(r.left(), r.bottom() - 64.0), r.max),
        Color32::TRANSPARENT,
        Color32::from_rgba_unmultiplied(110, 65, 220, 26),
    );
    let grid = with_alpha(CYAN, 11);
    let mut y = r.top() + 14.0;
    while y < r.top() + 64.0 {
        p.line_segment([Pos2::new(r.left() + 12.0, y), Pos2::new(r.right() - 12.0, y)], Stroke::new(1.0_f32, grid));
        y += 8.0;
    }
    p.rect_stroke(r, Rounding::same(12.0), Stroke::new(1.2_f32, with_alpha(accent, 115)));
    let br = 18.0;
    let st_a = Stroke::new(2.2_f32, accent);
    let st_b = Stroke::new(2.2_f32, if accent == GOLD { CYAN } else { GOLD });
    p.line_segment([Pos2::new(r.left() + 2.0, r.top() + br), Pos2::new(r.left() + 2.0, r.top() + 2.0)], st_a);
    p.line_segment([Pos2::new(r.left() + 2.0, r.top() + 2.0), Pos2::new(r.left() + br, r.top() + 2.0)], st_a);
    p.line_segment([Pos2::new(r.right() - br, r.top() + 2.0), Pos2::new(r.right() - 2.0, r.top() + 2.0)], st_a);
    p.line_segment([Pos2::new(r.right() - 2.0, r.top() + 2.0), Pos2::new(r.right() - 2.0, r.top() + br)], st_a);
    p.line_segment([Pos2::new(r.left() + 2.0, r.bottom() - br), Pos2::new(r.left() + 2.0, r.bottom() - 2.0)], st_b);
    p.line_segment([Pos2::new(r.left() + 2.0, r.bottom() - 2.0), Pos2::new(r.left() + br, r.bottom() - 2.0)], st_b);
    p.line_segment([Pos2::new(r.right() - br, r.bottom() - 2.0), Pos2::new(r.right() - 2.0, r.bottom() - 2.0)], st_b);
    p.line_segment([Pos2::new(r.right() - 2.0, r.bottom() - br), Pos2::new(r.right() - 2.0, r.bottom() - 2.0)], st_b);
    p.line_segment(
        [Pos2::new(r.left() + 16.0, r.top() + 66.0), Pos2::new(r.right() - 16.0, r.top() + 66.0)],
        Stroke::new(1.0_f32, with_alpha(accent, 65)),
    );
}

pub fn load_presets_async(
    root: PathBuf,
    apk_path: String,
    state: Arc<Mutex<CodesState>>,
    ctx: egui::Context,
) {
    {
        let mut st = state.lock().unwrap();
        if st.loading {
            return;
        }
        st.loading = true;
        st.is_error = false;
        st.status = "Connecting to local ForgeBridgeServer...".to_string();
    }
    thread::spawn(move || {
        if !ensure_bridge_running(&root, &apk_path) {
            let mut st = state.lock().unwrap();
            st.loading = false;
            st.is_error = true;
            st.status = "ForgeBridgeServer could not start.".to_string();
            ctx.request_repaint();
            return;
        }
        let res = ureq::get("http://127.0.0.1:28080/forge/codes/presets")
            .timeout(Duration::from_secs(10))
            .call();
        let mut st = state.lock().unwrap();
        st.loading = false;
        match res {
            Ok(resp) => match resp.into_json::<PresetsResp>() {
                Ok(parsed) => {
                    st.is_error = false;
                    st.status = format!("CARDINAL GENERATOR READY  •  {} OFFICIAL PRESETS LOADED", parsed.presets.len());
                    st.presets = parsed.presets;
                }
                Err(e) => {
                    st.is_error = true;
                    st.status = format!("Preset parse error: {e}");
                }
            },
            Err(e) => {
                st.is_error = true;
                st.status = format!("Bridge error: {e}");
            }
        }
        ctx.request_repaint();
    });
}

pub fn execute_code_async(
    root: PathBuf,
    apk_path: String,
    preset_id: i32,
    label: String,
    count: u32,
    redeem_now: bool,
    state: Arc<Mutex<CodesState>>,
    ctx: egui::Context,
) {
    {
        let mut st = state.lock().unwrap();
        if st.busy {
            return;
        }
        st.busy = true;
        st.is_error = false;
        st.status = if redeem_now {
            format!("DELIVERING  {} x{}  TO YOUR SAVE...", label, count)
        } else {
            format!("GENERATING  {}  CODE(S) FOR  {}...", count, label)
        };
    }
    ctx.request_repaint();
    thread::spawn(move || {
        if !ensure_bridge_running(&root, &apk_path) {
            let mut st = state.lock().unwrap();
            st.busy = false;
            st.is_error = true;
            st.status = "ForgeBridgeServer could not start.".to_string();
            ctx.request_repaint();
            return;
        }
        let endpoint = if redeem_now {
            "http://127.0.0.1:28080/forge/codes/redeem"
        } else {
            "http://127.0.0.1:28080/forge/codes/generate"
        };
        let payload = format!("{{\"presetId\":{},\"count\":{}}}", preset_id, count);
        let res = ureq::post(endpoint)
            .set("Content-Type", "application/json")
            .timeout(Duration::from_secs(12))
            .send_string(&payload);

        let mut st = state.lock().unwrap();
        st.busy = false;
        match res {
            Ok(resp) => match resp.into_json::<GenResp>() {
                Ok(g) if g.ok => {
                    let n = g.codes.len();
                    st.generated_codes = g.codes;
                    st.is_error = false;
                    st.status = if redeem_now {
                        format!("SENT!  {} x{}  redeemed to your save ({n} code(s)) — check Gift Box in-game!", label, count)
                    } else {
                        format!("GENERATED {n} VALID FRG-CODE(S) FOR  {}  — click COPY to redeem manually!", label)
                    };
                }
                _ => {
                    st.is_error = true;
                    st.status = "Generator returned an error. Ensure your save slot exists.".to_string();
                }
            },
            Err(e) => {
                st.is_error = true;
                st.status = format!("Request failed: {e}");
            }
        }
        ctx.request_repaint();
    });
}

#[allow(clippy::too_many_arguments)]
pub fn draw_codes_modal(
    ctx: &egui::Context,
    rect: Rect,
    root: &Path,
    apk_path: &str,
    state: &Arc<Mutex<CodesState>>,
    active_cat: &mut String,
    search: &mut String,
    selected_id: &mut i32,
    qty: &mut u32,
    show_codes: &mut bool,
    t: f32,
    font_bold: fn(f32) -> FontId,
    font_semi: fn(f32) -> FontId,
) {
    egui::Area::new(egui::Id::new("codes_modal_overlay"))
        .order(egui::Order::Foreground)
        .fixed_pos(rect.min)
        .interactable(true)
        .show(ctx, |ui| {
            ui.set_min_size(rect.size());
            let painter = ui.painter().clone();
            painter.rect_filled(rect, Rounding::same(18.0), Color32::from_rgba_unmultiplied(3, 6, 14, 214));

            let modal = Rect::from_center_size(rect.center(), Vec2::new(980.0, 588.0));
            let outside = [
                Rect::from_min_max(rect.min, Pos2::new(rect.right(), modal.top())),
                Rect::from_min_max(Pos2::new(rect.left(), modal.bottom()), rect.max),
                Rect::from_min_max(Pos2::new(rect.left(), modal.top()), Pos2::new(modal.left(), modal.bottom())),
                Rect::from_min_max(Pos2::new(modal.right(), modal.top()), Pos2::new(rect.right(), modal.bottom())),
            ];
            for (i, sr) in outside.iter().enumerate() {
                if ui.interact(*sr, egui::Id::new(("code_out", i)), Sense::click()).clicked() {
                    *show_codes = false;
                }
            }

            paint_sao_panel(&painter, modal, CYAN);

            // Header
            draw_sao_emblem(&painter, Pos2::new(modal.left() + 34.0, modal.top() + 34.0), t);
            painter.text(
                Pos2::new(modal.left() + 60.0, modal.top() + 21.0),
                egui::Align2::LEFT_CENTER,
                "SYSTEM CALL  //  GENERATE RESOURCE ELEMENT",
                font_semi(10.0),
                CYAN,
            );
            painter.text(
                Pos2::new(modal.left() + 60.0, modal.top() + 41.0),
                egui::Align2::LEFT_CENTER,
                "CURRENCY & GIFT CODE GENERATOR",
                font_bold(19.0),
                TEXT_PRIMARY,
            );

            let mc = Rect::from_center_size(Pos2::new(modal.right() - 30.0, modal.top() + 34.0), Vec2::splat(28.0));
            if icon_button(ui, mc, "codes_close", "Close", true, draw_icon_close) {
                *show_codes = false;
            }

            let snap = state.lock().unwrap().clone();

            // Quick-Grant Bar (1-click Cubes, Forge Points, Skip Tickets)
            let qbar = Rect::from_min_max(
                Pos2::new(modal.left() + 20.0, modal.top() + 76.0),
                Pos2::new(modal.right() - 20.0, modal.top() + 112.0),
            );
            ui.allocate_new_ui(egui::UiBuilder::new().max_rect(qbar), |ui| {
                ui.horizontal(|ui| {
                    ui.label(RichText::new("QUICK GRANT:").font(font_bold(11.0)).color(TEXT_MUTED));
                    ui.add_space(4.0);
                    let quicks: [(i32, &str, &str, u32); 3] = [
                        (7, "+10,000 CUBES", "10,000 Cubes", 1),
                        (101, "+1,500 FORGE PTS", "Beta Thanks", 1),
                        (4, "+50 SKIP TICKETS", "50 Skip Tickets", 1),
                    ];
                    for (pid, btn_txt, lbl, cnt) in quicks {
                        let br = ui.allocate_exact_size(Vec2::new(152.0, 28.0), Sense::click());
                        let (r, resp) = br;
                        if resp.hovered() && !snap.busy {
                            ctx.set_cursor_icon(CursorIcon::PointingHand);
                        }
                        let accent = if pid == 7 { CYAN } else if pid == 101 { GOLD } else { VIOLET };
                        ui.painter().rect_filled(r, Rounding::same(6.0), with_alpha(accent, if resp.hovered() { 48 } else { 24 }));
                        ui.painter().rect_stroke(r, Rounding::same(6.0), Stroke::new(1.0_f32, with_alpha(accent, if resp.hovered() { 220 } else { 140 })));
                        draw_diamond(ui.painter(), Pos2::new(r.left() + 13.0, r.center().y), 3.8, accent, Stroke::NONE);
                        ui.painter().text(Pos2::new(r.center().x + 6.0, r.center().y), egui::Align2::CENTER_CENTER, btn_txt, font_bold(10.5), TEXT_PRIMARY);
                        if resp.clicked() && !snap.busy {
                            execute_code_async(root.to_path_buf(), apk_path.to_string(), pid, lbl.to_string(), cnt, true, Arc::clone(state), ctx.clone());
                        }
                        ui.add_space(6.0);
                    }
                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        let sr = ui.allocate_space(Vec2::new(280.0, 28.0)).1;
                        ui.painter().rect_filled(sr, Rounding::same(6.0), Color32::from_rgba_unmultiplied(14, 21, 38, 240));
                        ui.painter().rect_stroke(sr, Rounding::same(6.0), Stroke::new(1.0_f32, with_alpha(CYAN, 90)));
                        ui.allocate_new_ui(egui::UiBuilder::new().max_rect(sr.shrink2(Vec2::new(10.0, 2.0))), |ui| {
                            ui.add(
                                egui::TextEdit::singleline(search)
                                    .frame(false)
                                    .desired_width(f32::INFINITY)
                                    .hint_text("Search cubes, weapons, chars..."),
                            );
                        });
                    });
                });
            });

            // 3-column SAO Layout: Categories (185px) | Presets List (410px) | Output & Actions
            let top_y = modal.top() + 118.0;
            let bot_y = modal.bottom() - 34.0;
            let cat_rect = Rect::from_min_max(Pos2::new(modal.left() + 20.0, top_y), Pos2::new(modal.left() + 206.0, bot_y));
            let list_rect = Rect::from_min_max(Pos2::new(cat_rect.right() + 12.0, top_y), Pos2::new(cat_rect.right() + 422.0, bot_y));
            let act_rect = Rect::from_min_max(Pos2::new(list_rect.right() + 12.0, top_y), Pos2::new(modal.right() - 20.0, bot_y));

            for r in [cat_rect, list_rect, act_rect] {
                painter.rect_filled(r, Rounding::same(8.0), Color32::from_rgba_unmultiplied(11, 16, 30, 215));
                painter.rect_stroke(r, Rounding::same(8.0), Stroke::new(1.0_f32, with_alpha(CYAN, 42)));
            }

            // Column 1: Categories
            ui.allocate_new_ui(egui::UiBuilder::new().max_rect(cat_rect.shrink(6.0)), |ui| {
                egui::ScrollArea::vertical()
                    .id_salt("codes_cat_scroll")
                    .auto_shrink([false, false])
                    .show(ui, |ui| {
                        for cat in CAT_ORDER {
                            let is_sel = active_cat.as_str() == cat;
                            let cnt = snap.presets.iter().filter(|p| p.category == cat).count();
                            let (rr, resp) = ui.allocate_exact_size(Vec2::new(cat_rect.width() - 20.0, 29.0), Sense::click());
                            if resp.hovered() { ctx.set_cursor_icon(CursorIcon::PointingHand); }
                            if resp.clicked() { *active_cat = cat.to_string(); }
                            let bg = if is_sel {
                                Color32::from_rgba_unmultiplied(24, 54, 78, 235)
                            } else if resp.hovered() {
                                Color32::from_rgba_unmultiplied(20, 32, 54, 190)
                            } else {
                                Color32::TRANSPARENT
                            };
                            ui.painter().rect_filled(rr, Rounding::same(5.0), bg);
                            if is_sel {
                                ui.painter().rect_filled(Rect::from_min_size(rr.min + Vec2::new(0.0, 5.0), Vec2::new(3.0, 19.0)), Rounding::same(1.5), CYAN_BRIGHT);
                            }
                            ui.painter().text(
                                Pos2::new(rr.left() + 10.0, rr.center().y),
                                egui::Align2::LEFT_CENTER,
                                cat,
                                font_semi(11.0),
                                if is_sel { TEXT_PRIMARY } else { Color32::from_rgb(185, 200, 224) },
                            );
                            ui.painter().text(
                                Pos2::new(rr.right() - 6.0, rr.center().y),
                                egui::Align2::RIGHT_CENTER,
                                format!("{cnt}"),
                                font_semi(9.5),
                                if is_sel { CYAN } else { TEXT_MUTED },
                            );
                            ui.add_space(2.0);
                        }
                    });
            });

            // Column 2: Filtered Preset Items
            let q = search.trim().to_lowercase();
            let filtered: Vec<&CodePreset> = snap
                .presets
                .iter()
                .filter(|p| {
                    if !q.is_empty() {
                        p.label.to_lowercase().contains(&q) || p.category.to_lowercase().contains(&q) || format!("{}", p.id).contains(&q)
                    } else {
                        p.category == active_cat.as_str()
                    }
                })
                .collect();

            if !filtered.is_empty() && !filtered.iter().any(|p| p.id == *selected_id) {
                *selected_id = filtered[0].id;
            }
            let chosen = snap.presets.iter().find(|p| p.id == *selected_id).cloned();

            ui.allocate_new_ui(egui::UiBuilder::new().max_rect(list_rect.shrink(6.0)), |ui| {
                egui::ScrollArea::vertical()
                    .id_salt(("codes_list_scroll", active_cat.as_str()))
                    .auto_shrink([false, false])
                    .show(ui, |ui| {
                        let rw = list_rect.width() - 24.0;
                        for p in &filtered {
                            let is_sel = p.id == *selected_id;
                            let (rr, resp) = ui.allocate_exact_size(Vec2::new(rw, 34.0), Sense::click());
                            if !ui.is_rect_visible(rr) { continue; }
                            if resp.hovered() { ctx.set_cursor_icon(CursorIcon::PointingHand); }
                            if resp.clicked() { *selected_id = p.id; }
                            ui.painter().rect_filled(
                                rr,
                                Rounding::same(6.0),
                                if is_sel { Color32::from_rgba_unmultiplied(24, 54, 78, 235) } else if resp.hovered() { Color32::from_rgba_unmultiplied(18, 28, 48, 210) } else { Color32::from_rgba_unmultiplied(14, 20, 36, 150) },
                            );
                            ui.painter().rect_stroke(
                                rr,
                                Rounding::same(6.0),
                                Stroke::new(1.0_f32, if is_sel { CYAN } else { with_alpha(CYAN, 25) }),
                            );
                            draw_diamond(ui.painter(), Pos2::new(rr.left() + 13.0, rr.center().y), 3.4, if is_sel { GOLD } else { Color32::from_rgb(72, 92, 128) }, Stroke::NONE);
                            let short_lbl = if p.label.chars().count() > 38 {
                                format!("{}...", p.label.chars().take(36).collect::<String>())
                            } else {
                                p.label.clone()
                            };
                            ui.painter().text(
                                Pos2::new(rr.left() + 26.0, rr.center().y),
                                egui::Align2::LEFT_CENTER,
                                short_lbl,
                                font_semi(11.5),
                                if is_sel { TEXT_PRIMARY } else { Color32::from_rgb(206, 218, 236) },
                            );
                            ui.painter().text(
                                Pos2::new(rr.right() - 8.0, rr.center().y),
                                egui::Align2::RIGHT_CENTER,
                                format!("#{}", p.id),
                                font_semi(9.5),
                                TEXT_MUTED,
                            );
                            ui.add_space(3.0);
                        }
                        if filtered.is_empty() {
                            ui.label(RichText::new(if snap.loading { "Loading presets..." } else { "No items match search." }).size(12.0).color(TEXT_MUTED));
                        }
                    });
            });

            // Column 3: Chosen Item Details, Quantity, Generate & Redeem
            ui.allocate_new_ui(egui::UiBuilder::new().max_rect(act_rect.shrink(14.0)), |ui| {
                if let Some(p) = chosen {
                    ui.label(RichText::new(p.category.to_uppercase()).font(font_bold(10.0)).color(CYAN));
                    ui.add_space(2.0);
                    ui.label(RichText::new(&p.label).font(font_bold(16.0)).color(TEXT_PRIMARY));
                    ui.add_space(2.0);
                    ui.label(RichText::new(format!("Preset ID #{}   •   Unit Amount: {}", p.id, p.amount)).font(font_semi(11.0)).color(GOLD));
                    ui.add_space(12.0);

                    ui.label(RichText::new("BATCH QUANTITY").font(font_semi(10.5)).color(TEXT_MUTED));
                    ui.add_space(4.0);
                    ui.horizontal(|ui| {
                        for n in [1u32, 3, 5, 10] {
                            if seg_pill(ui, &format!("x{n}"), *qty == n, 60.0) {
                                *qty = n;
                            }
                        }
                    });
                    ui.add_space(14.0);

                    let (send_r, _) = ui.allocate_exact_size(Vec2::new(act_rect.width() - 28.0, 38.0), Sense::hover());
                    if hero_cta_button(ui, send_r, "code_redeem_cta", if snap.busy { "DELIVERING..." } else { "SEND TO SAVE NOW" }, font_bold(12.5), t, false, snap.busy, 2) {
                        execute_code_async(root.to_path_buf(), apk_path.to_string(), p.id, p.label.clone(), *qty, true, Arc::clone(state), ctx.clone());
                    }
                    ui.add_space(8.0);
                    if seg_pill(ui, "GENERATE FRG-CODE ONLY", false, act_rect.width() - 28.0) && !snap.busy {
                        execute_code_async(root.to_path_buf(), apk_path.to_string(), p.id, p.label.clone(), *qty, false, Arc::clone(state), ctx.clone());
                    }
                } else {
                    ui.label(RichText::new("Select an item from the list.").size(12.5).color(TEXT_MUTED));
                }

                ui.add_space(14.0);
                ui.label(RichText::new("GENERATED FRG-CODE PLATE").font(font_bold(10.0)).color(TEXT_MUTED));
                ui.add_space(4.0);
                let plate_text = if snap.generated_codes.is_empty() {
                    "FRG-XXXXX-XXXXX-XXXXX-XXXXX".to_string()
                } else {
                    snap.generated_codes.join("\n")
                };
                egui::Frame::none()
                    .fill(Color32::from_rgba_unmultiplied(15, 22, 38, 240))
                    .rounding(Rounding::same(6.0))
                    .stroke(Stroke::new(1.0_f32, with_alpha(GOLD, 110)))
                    .inner_margin(egui::Margin::symmetric(10.0, 8.0))
                    .show(ui, |ui| {
                        ui.set_min_width(act_rect.width() - 48.0);
                        egui::ScrollArea::vertical().id_salt("gen_code_scroll").max_height(110.0).show(ui, |ui| {
                            ui.label(RichText::new(&plate_text).font(font_bold(11.5)).color(if snap.generated_codes.is_empty() { TEXT_MUTED } else { GOLD }));
                        });
                    });
                if !snap.generated_codes.is_empty() {
                    ui.add_space(6.0);
                    if seg_pill(ui, "COPY CODE(S)", true, 120.0) {
                        ctx.copy_text(plate_text);
                    }
                }
            });

            // Footer status bar
            painter.line_segment(
                [Pos2::new(modal.left() + 16.0, modal.bottom() - 28.0), Pos2::new(modal.right() - 16.0, modal.bottom() - 28.0)],
                Stroke::new(1.0_f32, with_alpha(CYAN, 40)),
            );
            painter.text(
                Pos2::new(modal.left() + 24.0, modal.bottom() - 14.0),
                egui::Align2::LEFT_CENTER,
                &snap.status,
                font_semi(10.5),
                if snap.is_error { Color32::from_rgb(255, 118, 118) } else { CYAN },
            );
        });
}
