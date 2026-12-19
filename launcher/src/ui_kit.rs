use eframe::egui::{
    self, Color32, CursorIcon, FontId, Mesh, Painter, Pos2, Rect, Rounding, Sense, Shape, Stroke,
    Ui, Vec2,
};

// SAO Alicization + UI/UX Pro Max Palette
pub const CYAN: Color32 = Color32::from_rgb(44, 229, 212);
pub const CYAN_BRIGHT: Color32 = Color32::from_rgb(120, 248, 240);
pub const SKY: Color32 = Color32::from_rgb(24, 168, 232);
pub const VIOLET: Color32 = Color32::from_rgb(124, 58, 237);
pub const GOLD: Color32 = Color32::from_rgb(245, 196, 81);
pub const TEXT_PRIMARY: Color32 = Color32::from_rgb(242, 247, 255);
pub const TEXT_MUTED: Color32 = Color32::from_rgb(156, 174, 202);

/// Smooth horizontal or vertical gradient quad via GPU vertex colors (zero harsh bands)
pub fn paint_grad_h(painter: &Painter, rect: Rect, left: Color32, right: Color32) {
    let mut mesh = Mesh::default();
    let i0 = mesh.vertices.len() as u32;
    mesh.colored_vertex(rect.left_top(), left);
    mesh.colored_vertex(rect.right_top(), right);
    mesh.colored_vertex(rect.right_bottom(), right);
    mesh.colored_vertex(rect.left_bottom(), left);
    mesh.add_triangle(i0, i0 + 1, i0 + 2);
    mesh.add_triangle(i0, i0 + 2, i0 + 3);
    painter.add(Shape::mesh(mesh));
}

pub fn paint_grad_v(painter: &Painter, rect: Rect, top: Color32, bottom: Color32) {
    let mut mesh = Mesh::default();
    let i0 = mesh.vertices.len() as u32;
    mesh.colored_vertex(rect.left_top(), top);
    mesh.colored_vertex(rect.right_top(), top);
    mesh.colored_vertex(rect.right_bottom(), bottom);
    mesh.colored_vertex(rect.left_bottom(), bottom);
    mesh.add_triangle(i0, i0 + 1, i0 + 2);
    mesh.add_triangle(i0, i0 + 2, i0 + 3);
    painter.add(Shape::mesh(mesh));
}

/// Signature SAO Alicization glassmorphic HUD card with luminous L-bracket corners & hover glow
pub fn paint_hud_card(painter: &Painter, rect: Rect, hover: f32, accent: Color32) {
    // Soft drop shadow
    painter.rect_filled(
        rect.expand(2.0).translate(Vec2::new(0.0, 4.0)),
        Rounding::same(13.0),
        Color32::from_rgba_unmultiplied(0, 0, 0, 95),
    );
    // Frosted obsidian body
    painter.rect_filled(
        rect,
        Rounding::same(11.0),
        Color32::from_rgba_unmultiplied(11, 15, 27, 212),
    );
    // Subtle top specular sheen
    let sheen = Rect::from_min_max(rect.min, Pos2::new(rect.right(), rect.top() + 34.0));
    paint_grad_v(
        painter,
        sheen,
        Color32::from_rgba_unmultiplied(255, 255, 255, (14.0 + hover * 14.0) as u8),
        Color32::TRANSPARENT,
    );
    // Base hairline border
    let border_a = (36.0 + hover * 85.0) as u8;
    painter.rect_stroke(
        rect,
        Rounding::same(11.0),
        Stroke::new(1.0_f32, Color32::from_rgba_unmultiplied(accent.r(), accent.g(), accent.b(), border_a)),
    );

    // Signature SAO Alicization L-bracket corner accents
    let blen = 12.0;
    let brk_col = Color32::from_rgba_unmultiplied(accent.r(), accent.g(), accent.b(), (140.0 + hover * 115.0) as u8);
    let st = Stroke::new(1.8_f32, brk_col);
    // Top-left
    painter.line_segment([Pos2::new(rect.left() + 1.0, rect.top() + blen), Pos2::new(rect.left() + 1.0, rect.top() + 3.0)], st);
    painter.line_segment([Pos2::new(rect.left() + 3.0, rect.top() + 1.0), Pos2::new(rect.left() + blen, rect.top() + 1.0)], st);
    // Bottom-right
    painter.line_segment([Pos2::new(rect.right() - 1.0, rect.bottom() - blen), Pos2::new(rect.right() - 1.0, rect.bottom() - 3.0)], st);
    painter.line_segment([Pos2::new(rect.right() - 3.0, rect.bottom() - 1.0), Pos2::new(rect.right() - blen, rect.bottom() - 1.0)], st);
}

/// Custom circular/pill icon button with smooth hover animation & crisp vector icon
pub fn icon_button(
    ui: &mut Ui,
    rect: Rect,
    id: &str,
    tooltip: &str,
    danger: bool,
    draw_icon: impl FnOnce(&Painter, Pos2, Color32, f32),
) -> bool {
    let resp = ui.interact(rect, egui::Id::new(id), Sense::click());
    if resp.hovered() {
        ui.ctx().set_cursor_icon(CursorIcon::PointingHand);
    }
    let hov = ui.ctx().animate_bool_with_time(egui::Id::new(id).with("h"), resp.hovered(), 0.16);
    let p = ui.painter();

    let bg = if danger {
        Color32::from_rgba_unmultiplied(
            (22.0 + hov * 195.0) as u8,
            (26.0 + hov * 24.0) as u8,
            (40.0 + hov * 30.0) as u8,
            (130.0 + hov * 110.0) as u8,
        )
    } else {
        Color32::from_rgba_unmultiplied(
            (18.0 + hov * 26.0) as u8,
            (24.0 + hov * 36.0) as u8,
            (42.0 + hov * 48.0) as u8,
            (145.0 + hov * 95.0) as u8,
        )
    };
    let radius = rect.height() * 0.5;
    p.rect_filled(rect, Rounding::same(radius), bg);
    let ring = if danger && hov > 0.1 {
        Color32::from_rgba_unmultiplied(255, 110, 120, (hov * 180.0) as u8)
    } else {
        Color32::from_rgba_unmultiplied(44, 229, 212, (35.0 + hov * 155.0) as u8)
    };
    p.rect_stroke(rect, Rounding::same(radius), Stroke::new(1.0_f32, ring));

    let icon_col = if hov > 0.2 && !danger { CYAN_BRIGHT } else { TEXT_PRIMARY };
    draw_icon(p, rect.center(), icon_col, hov);

    if !tooltip.is_empty() {
        resp.clone().on_hover_text(tooltip);
    }
    resp.clicked()
}

/// Custom pill button with icon + label (for Top Bar Cloud Saves / Menu items)
pub fn pill_action_button(
    ui: &mut Ui,
    rect: Rect,
    id: &str,
    label: &str,
    font: FontId,
    accent: Color32,
    draw_icon: impl FnOnce(&Painter, Pos2, Color32),
) -> bool {
    let resp = ui.interact(rect, egui::Id::new(id), Sense::click());
    if resp.hovered() {
        ui.ctx().set_cursor_icon(CursorIcon::PointingHand);
    }
    let hov = ui.ctx().animate_bool_with_time(egui::Id::new(id).with("h"), resp.hovered(), 0.16);
    let p = ui.painter();
    let r = rect.height() * 0.5;
    p.rect_filled(
        rect,
        Rounding::same(r),
        Color32::from_rgba_unmultiplied(14, 20, 36, (165.0 + hov * 65.0) as u8),
    );
    p.rect_stroke(
        rect,
        Rounding::same(r),
        Stroke::new(1.0_f32, Color32::from_rgba_unmultiplied(accent.r(), accent.g(), accent.b(), (65.0 + hov * 165.0) as u8)),
    );
    let col = if hov > 0.3 { CYAN_BRIGHT } else { TEXT_PRIMARY };
    draw_icon(p, Pos2::new(rect.left() + 18.0, rect.center().y), col);
    p.text(
        Pos2::new(rect.left() + 33.0, rect.center().y),
        egui::Align2::LEFT_CENTER,
        label,
        font,
        col,
    );
    resp.clicked()
}

/// Hero glowing CTA button (Download / Pause / Start Game) with bloom, specular highlight, shimmer & icon
pub fn hero_cta_button(
    ui: &mut Ui,
    rect: Rect,
    id: &str,
    label: &str,
    font: FontId,
    time_s: f32,
    is_amber: bool,
    is_disabled: bool,
    icon_kind: u8, // 0 = download arrow, 1 = pause bars, 2 = play triangle, 3 = spinner
) -> bool {
    let resp = ui.interact(rect, egui::Id::new(id), Sense::click());
    if resp.hovered() && !is_disabled {
        ui.ctx().set_cursor_icon(CursorIcon::PointingHand);
    }
    let hov = ui.ctx().animate_bool_with_time(egui::Id::new(id).with("h"), resp.hovered() && !is_disabled, 0.18);
    let p = ui.painter();
    let r = rect.height() * 0.5;

    let (c_left, c_right, glow_col) = if is_disabled {
        (Color32::from_rgb(72, 92, 112), Color32::from_rgb(54, 72, 92), Color32::TRANSPARENT)
    } else if is_amber {
        (Color32::from_rgb(252, 206, 86), Color32::from_rgb(238, 146, 52), GOLD)
    } else {
        (CYAN, SKY, CYAN)
    };

    // Multi-layer outer bloom glow
    if !is_disabled {
        let bloom_a = (26.0 + hov * 38.0) as u8;
        p.rect_filled(rect.expand(5.0 + hov * 3.0), Rounding::same(r + 5.0), Color32::from_rgba_unmultiplied(glow_col.r(), glow_col.g(), glow_col.b(), bloom_a));
        p.rect_filled(rect.expand(2.0), Rounding::same(r + 2.0), Color32::from_rgba_unmultiplied(glow_col.r(), glow_col.g(), glow_col.b(), bloom_a + 18));
    }

    // Main pill body (brightens on hover)
    let mix = |a: Color32, b: Color32, k: f32| {
        Color32::from_rgb(
            (a.r() as f32 + (b.r() as f32 - a.r() as f32) * k) as u8,
            (a.g() as f32 + (b.g() as f32 - a.g() as f32) * k) as u8,
            (a.b() as f32 + (b.b() as f32 - a.b() as f32) * k) as u8,
        )
    };
    let fill = mix(c_left, Color32::WHITE, hov * 0.16);
    p.rect_filled(rect, Rounding::same(r), fill);

    // Subtle right-side gradient accent overlay inside the pill
    let right_half = Rect::from_min_max(Pos2::new(rect.center().x - 20.0, rect.top() + 2.0), Pos2::new(rect.right() - 16.0, rect.bottom() - 2.0));
    paint_grad_h(p, right_half, Color32::TRANSPARENT, Color32::from_rgba_unmultiplied(c_right.r(), c_right.g(), c_right.b(), 140));

    // Top inner glass specular highlight
    let top_hi = Rect::from_min_max(
        Pos2::new(rect.left() + 18.0, rect.top() + 2.0),
        Pos2::new(rect.right() - 18.0, rect.top() + 14.0),
    );
    paint_grad_v(p, top_hi, Color32::from_rgba_unmultiplied(255, 255, 255, 110), Color32::TRANSPARENT);

    // Periodic sheen sweep across the CTA button
    if !is_disabled {
        let cycle = (time_s * 0.45) % 3.2;
        if cycle < 1.0 {
            let sx = rect.left() + cycle * rect.width();
            let sweep = Rect::from_center_size(Pos2::new(sx, rect.center().y), Vec2::new(36.0, rect.height() - 6.0));
            let clipped = sweep.intersect(rect.shrink(6.0));
            if clipped.width() > 2.0 {
                p.rect_filled(clipped, Rounding::same(8.0), Color32::from_rgba_unmultiplied(255, 255, 255, 55));
            }
        }
    }

    // Crisp rim stroke
    p.rect_stroke(rect, Rounding::same(r), Stroke::new(1.2_f32, Color32::from_rgba_unmultiplied(255, 255, 255, 130)));

    // Dark high-contrast icon + text
    let fg = Color32::from_rgb(9, 15, 26);
    let ic_pos = Pos2::new(rect.left() + 34.0, rect.center().y);
    match icon_kind {
        0 => draw_icon_download(p, ic_pos, fg),
        1 => draw_icon_pause(p, ic_pos, fg),
        2 => draw_icon_play(p, ic_pos, fg),
        _ => draw_icon_spinner(p, ic_pos, fg, time_s),
    }
    p.text(
        Pos2::new(rect.center().x + 10.0, rect.center().y),
        egui::Align2::CENTER_CENTER,
        label,
        font,
        fg,
    );

    resp.clicked() && !is_disabled
}

/// Hero CTA Button with integrated live progress bar fill (for Download / Pause / Repair / Extract)
#[allow(clippy::too_many_arguments)]
pub fn hero_progress_cta_button(
    ui: &mut egui::Ui,
    rect: Rect,
    id: &str,
    label: &str,
    hover_label: Option<&str>,
    sub_label: &str,
    progress: f32, // 0.0 ..= 1.0
    time_s: f32,
    is_amber: bool,
    is_clickable: bool,
    icon_kind: u8, // 0 = download, 1 = pause, 2 = play, 3 = spinner
) -> bool {
    let resp = ui.interact(rect, egui::Id::new(id), Sense::click());
    if resp.hovered() && is_clickable {
        ui.ctx().set_cursor_icon(CursorIcon::PointingHand);
    }
    let hov = ui.ctx().animate_bool_with_time(egui::Id::new(id).with("ph"), resp.hovered() && is_clickable, 0.16);
    let p = ui.painter();
    let r = rect.height() * 0.5;
    let frac = progress.clamp(0.0, 1.0);

    let (fill_l, fill_r, glow_col) = if is_amber {
        (Color32::from_rgb(245, 168, 42), Color32::from_rgb(252, 206, 86), GOLD)
    } else {
        (Color32::from_rgb(22, 168, 178), CYAN, CYAN)
    };

    // Subtle outer neon halo
    let halo_a = (20.0 + hov * 26.0) as u8;
    p.rect_filled(
        rect.expand(4.0 + hov * 2.0),
        Rounding::same(r + 4.0),
        Color32::from_rgba_unmultiplied(glow_col.r(), glow_col.g(), glow_col.b(), halo_a),
    );

    // Dark frosted glass track inside pill
    p.rect_filled(rect, Rounding::same(r), Color32::from_rgba_unmultiplied(10, 15, 28, 240));

    // Clipped progress fill bar inside the rounded pill
    let fill_w = (rect.width() * frac).max(if frac > 0.001 { 18.0 } else { 0.0 });
    if fill_w > 1.0 {
        let clip_rect = Rect::from_min_size(rect.min, Vec2::new(fill_w, rect.height()));
        let cp = p.with_clip_rect(clip_rect);
        cp.rect_filled(rect, Rounding::same(r), fill_l);
        paint_grad_h(&cp, clip_rect, Color32::TRANSPARENT, Color32::from_rgba_unmultiplied(fill_r.r(), fill_r.g(), fill_r.b(), 210));
        // Top glass specular inside filled region
        let hi = Rect::from_min_max(
            Pos2::new(rect.left() + 14.0, rect.top() + 2.0),
            Pos2::new(rect.right() - 14.0, rect.top() + 14.0),
        );
        paint_grad_v(&cp, hi, Color32::from_rgba_unmultiplied(255, 255, 255, 85), Color32::TRANSPARENT);
        // Animated sheen sweep along the filled bar
        let sweep_t = (time_s * 0.65) % 1.8;
        if sweep_t < 1.0 {
            let sx = rect.left() + sweep_t * fill_w;
            let sw = Rect::from_center_size(Pos2::new(sx, rect.center().y), Vec2::new(34.0, rect.height()));
            cp.rect_filled(sw, Rounding::same(6.0), Color32::from_rgba_unmultiplied(255, 255, 255, 55));
        }
        // Luminous leading edge line
        if frac > 0.02 && frac < 0.99 {
            let edge_x = rect.left() + fill_w;
            cp.line_segment(
                [Pos2::new(edge_x - 1.0, rect.top() + 3.0), Pos2::new(edge_x - 1.0, rect.bottom() - 3.0)],
                Stroke::new(2.2_f32, Color32::from_rgba_unmultiplied(235, 255, 255, 210)),
            );
        }
    }

    // Crisp luminous pill border
    let stroke_a = (135.0 + hov * 95.0) as u8;
    p.rect_stroke(
        rect,
        Rounding::same(r),
        Stroke::new(1.3_f32, Color32::from_rgba_unmultiplied(glow_col.r(), glow_col.g(), glow_col.b(), stroke_a)),
    );

    // High-contrast icon + two-line centered text with subtle dark drop-shadow so it's readable at any % fill
    let show_lbl = if resp.hovered() && is_clickable {
        hover_label.unwrap_or(label)
    } else {
        label
    };
    let ic_pos = Pos2::new(rect.left() + 28.0, rect.center().y);
    let fg = Color32::WHITE;
    let shadow = Color32::from_rgba_unmultiplied(5, 9, 18, 210);

    // Icon
    match icon_kind {
        0 => draw_icon_download(p, ic_pos, fg),
        1 => draw_icon_pause(p, ic_pos, fg),
        2 => draw_icon_play(p, ic_pos, fg),
        _ => draw_icon_spinner(p, ic_pos, fg, time_s),
    }

    // Main title inside button
    let tx = rect.center().x + 10.0;
    let main_pos = Pos2::new(tx, rect.center().y - 7.5);
    p.text(main_pos + Vec2::new(0.0, 1.2), egui::Align2::CENTER_CENTER, show_lbl, FontId::new(13.5, egui::FontFamily::Name("display".into())), shadow);
    p.text(main_pos, egui::Align2::CENTER_CENTER, show_lbl, FontId::new(13.5, egui::FontFamily::Name("display".into())), fg);

    // Sub-status line inside button (MB / Speed / Files)
    let sub_pos = Pos2::new(tx, rect.center().y + 10.5);
    p.text(sub_pos + Vec2::new(0.0, 1.0), egui::Align2::CENTER_CENTER, sub_label, FontId::new(10.0, egui::FontFamily::Name("semi".into())), shadow);
    p.text(sub_pos, egui::Align2::CENTER_CENTER, sub_label, FontId::new(10.0, egui::FontFamily::Name("semi".into())), Color32::from_rgb(228, 240, 255));

    resp.clicked() && is_clickable
}

// ============================================================
// CRISP VECTOR ICONS (Zero broken emojis, zero ASCII labels)
// ============================================================

pub fn draw_sao_emblem(p: &Painter, c: Pos2, t: f32) {
    let r1 = 14.0;
    let pts = vec![
        Pos2::new(c.x, c.y - r1),
        Pos2::new(c.x + r1 * 0.85, c.y),
        Pos2::new(c.x, c.y + r1),
        Pos2::new(c.x - r1 * 0.85, c.y),
    ];
    p.add(Shape::convex_polygon(pts, Color32::from_rgba_unmultiplied(44, 229, 212, 32), Stroke::new(1.6_f32, CYAN)));
    let r2 = 6.0 + (t * 2.0).sin() * 0.8;
    let inner = vec![
        Pos2::new(c.x, c.y - r2),
        Pos2::new(c.x + r2 * 0.85, c.y),
        Pos2::new(c.x, c.y + r2),
        Pos2::new(c.x - r2 * 0.85, c.y),
    ];
    p.add(Shape::convex_polygon(inner, GOLD, Stroke::NONE));
}

pub fn draw_icon_close(p: &Painter, c: Pos2, col: Color32, _h: f32) {
    let s = 4.8;
    let st = Stroke::new(1.8_f32, col);
    p.line_segment([Pos2::new(c.x - s, c.y - s), Pos2::new(c.x + s, c.y + s)], st);
    p.line_segment([Pos2::new(c.x + s, c.y - s), Pos2::new(c.x - s, c.y + s)], st);
}

pub fn draw_icon_min(p: &Painter, c: Pos2, col: Color32, _h: f32) {
    p.line_segment([Pos2::new(c.x - 5.5, c.y + 1.0), Pos2::new(c.x + 5.5, c.y + 1.0)], Stroke::new(1.8_f32, col));
}

pub fn draw_icon_gear(p: &Painter, c: Pos2, col: Color32, _h: f32) {
    p.circle_stroke(c, 5.2, Stroke::new(1.7_f32, col));
    p.circle_filled(c, 2.0, col);
    for i in 0..8 {
        let ang = (i as f32) * std::f32::consts::FRAC_PI_4;
        let p0 = Pos2::new(c.x + ang.cos() * 5.8, c.y + ang.sin() * 5.8);
        let p1 = Pos2::new(c.x + ang.cos() * 8.0, c.y + ang.sin() * 8.0);
        p.line_segment([p0, p1], Stroke::new(1.8_f32, col));
    }
}

pub fn draw_icon_cloud(p: &Painter, c: Pos2, col: Color32) {
    p.circle_filled(Pos2::new(c.x - 3.5, c.y + 1.0), 3.6, col);
    p.circle_filled(Pos2::new(c.x + 0.5, c.y - 1.5), 4.6, col);
    p.circle_filled(Pos2::new(c.x + 4.8, c.y + 1.2), 3.3, col);
    p.rect_filled(Rect::from_min_max(Pos2::new(c.x - 3.5, c.y + 0.5), Pos2::new(c.x + 4.8, c.y + 4.5)), Rounding::same(1.5), col);
}

pub fn draw_icon_globe(p: &Painter, c: Pos2, col: Color32, _h: f32) {
    let st = Stroke::new(1.5_f32, col);
    p.circle_stroke(c, 7.5, st);
    p.line_segment([Pos2::new(c.x - 7.5, c.y), Pos2::new(c.x + 7.5, c.y)], st);
    p.line_segment([Pos2::new(c.x, c.y - 7.5), Pos2::new(c.x, c.y + 7.5)], st);
    p.circle_stroke(c, 3.6, Stroke::new(1.1_f32, col));
}

pub fn draw_icon_wifi(p: &Painter, c: Pos2, col: Color32, offline: bool) {
    p.circle_filled(Pos2::new(c.x, c.y + 4.5), 1.8, col);
    let st = Stroke::new(1.6_f32, col);
    p.line_segment([Pos2::new(c.x - 4.0, c.y + 1.0), Pos2::new(c.x, c.y - 1.2)], st);
    p.line_segment([Pos2::new(c.x, c.y - 1.2), Pos2::new(c.x + 4.0, c.y + 1.0)], st);
    p.line_segment([Pos2::new(c.x - 7.0, c.y - 2.2), Pos2::new(c.x, c.y - 5.5)], st);
    p.line_segment([Pos2::new(c.x, c.y - 5.5), Pos2::new(c.x + 7.0, c.y - 2.2)], st);
    if offline {
        p.line_segment([Pos2::new(c.x - 7.0, c.y + 6.0), Pos2::new(c.x + 7.0, c.y - 6.0)], Stroke::new(2.0_f32, Color32::from_rgb(255, 95, 95)));
    }
}

pub fn draw_icon_menu(p: &Painter, c: Pos2, col: Color32, hov: f32) {
    let st = Stroke::new(2.0_f32, col);
    let w = 7.5;
    p.line_segment([Pos2::new(c.x - w, c.y - 5.0), Pos2::new(c.x + w, c.y - 5.0)], st);
    p.line_segment([Pos2::new(c.x - w + hov * 2.0, c.y), Pos2::new(c.x + w, c.y)], st);
    p.line_segment([Pos2::new(c.x - w, c.y + 5.0), Pos2::new(c.x + w - hov * 2.0, c.y + 5.0)], st);
}

pub fn draw_icon_play(p: &Painter, c: Pos2, col: Color32) {
    let pts = vec![
        Pos2::new(c.x - 5.0, c.y - 7.0),
        Pos2::new(c.x + 8.0, c.y),
        Pos2::new(c.x - 5.0, c.y + 7.0),
    ];
    p.add(Shape::convex_polygon(pts, col, Stroke::NONE));
}

pub fn draw_icon_download(p: &Painter, c: Pos2, col: Color32) {
    let st = Stroke::new(2.2_f32, col);
    p.line_segment([Pos2::new(c.x, c.y - 7.0), Pos2::new(c.x, c.y + 3.5)], st);
    p.line_segment([Pos2::new(c.x - 5.0, c.y - 1.0), Pos2::new(c.x, c.y + 4.0)], st);
    p.line_segment([Pos2::new(c.x + 5.0, c.y - 1.0), Pos2::new(c.x, c.y + 4.0)], st);
    p.line_segment([Pos2::new(c.x - 6.5, c.y + 7.0), Pos2::new(c.x + 6.5, c.y + 7.0)], st);
}

pub fn draw_icon_pause(p: &Painter, c: Pos2, col: Color32) {
    p.rect_filled(Rect::from_center_size(Pos2::new(c.x - 3.5, c.y), Vec2::new(3.2, 12.0)), Rounding::same(1.0), col);
    p.rect_filled(Rect::from_center_size(Pos2::new(c.x + 3.5, c.y), Vec2::new(3.2, 12.0)), Rounding::same(1.0), col);
}

pub fn draw_icon_spinner(p: &Painter, c: Pos2, col: Color32, t: f32) {
    for i in 0..6 {
        let ang = t * 5.0 + (i as f32) * 1.047;
        let pos = Pos2::new(c.x + ang.cos() * 6.5, c.y + ang.sin() * 6.5);
        p.circle_filled(pos, 1.8, Color32::from_rgba_unmultiplied(col.r(), col.g(), col.b(), 80 + i * 28));
    }
}

/// Luminous SAO Alicization segmented selector pill (for FPS, Upscaling, Resolution, Display Mode)
pub fn seg_pill(ui: &mut egui::Ui, label: &str, selected: bool, width: f32) -> bool {
    let (rect, resp) = ui.allocate_exact_size(Vec2::new(width, 30.0), Sense::click());
    if resp.hovered() {
        ui.ctx().set_cursor_icon(CursorIcon::PointingHand);
    }
    let p = ui.painter();
    let r = Rounding::same(6.0);
    if selected {
        paint_grad_h(
            p,
            rect,
            Color32::from_rgba_unmultiplied(44, 229, 212, 62),
            Color32::from_rgba_unmultiplied(124, 58, 237, 56),
        );
        p.rect_stroke(rect, r, Stroke::new(1.3_f32, CYAN));
    } else {
        let fill = if resp.hovered() {
            Color32::from_rgba_unmultiplied(255, 255, 255, 22)
        } else {
            Color32::from_rgba_unmultiplied(15, 21, 38, 190)
        };
        p.rect_filled(rect, r, fill);
        p.rect_stroke(
            rect,
            r,
            Stroke::new(
                1.0_f32,
                if resp.hovered() {
                    Color32::from_rgba_unmultiplied(44, 229, 212, 110)
                } else {
                    Color32::from_rgba_unmultiplied(255, 255, 255, 32)
                },
            ),
        );
    }
    p.text(
        rect.center(),
        egui::Align2::CENTER_CENTER,
        label,
        FontId::new(11.5, egui::FontFamily::Name("semi".into())),
        if selected { CYAN_BRIGHT } else if resp.hovered() { TEXT_PRIMARY } else { Color32::from_rgb(190, 204, 226) },
    );
    resp.clicked()
}

/// Custom glowing SAO HUD toggle switch (replaces ugly default checkbox)
pub fn hud_toggle(ui: &mut egui::Ui, label: &str, value: &mut bool) -> bool {
    let mut changed = false;
    ui.horizontal(|ui| {
        let (rect, resp) = ui.allocate_exact_size(Vec2::new(38.0, 20.0), Sense::click());
        if resp.hovered() {
            ui.ctx().set_cursor_icon(CursorIcon::PointingHand);
        }
        if resp.clicked() {
            *value = !*value;
            changed = true;
        }
        let p = ui.painter();
        let bg = if *value {
            Color32::from_rgba_unmultiplied(44, 229, 212, 75)
        } else {
            Color32::from_rgba_unmultiplied(255, 255, 255, 22)
        };
        let border = if *value {
            CYAN
        } else {
            Color32::from_rgba_unmultiplied(255, 255, 255, 55)
        };
        p.rect_filled(rect, Rounding::same(10.0), bg);
        p.rect_stroke(rect, Rounding::same(10.0), Stroke::new(1.1_f32, border));
        let knob_x = if *value { rect.right() - 10.0 } else { rect.left() + 10.0 };
        p.circle_filled(
            Pos2::new(knob_x, rect.center().y),
            6.5,
            if *value { CYAN_BRIGHT } else { TEXT_MUTED },
        );
        ui.add_space(6.0);
        let lbl_resp = ui.add(
            egui::Label::new(
                egui::RichText::new(label)
                    .size(12.0)
                    .color(if *value { TEXT_PRIMARY } else { TEXT_MUTED }),
            )
            .sense(Sense::click()),
        );
        if lbl_resp.hovered() {
            ui.ctx().set_cursor_icon(CursorIcon::PointingHand);
        }
        if lbl_resp.clicked() {
            *value = !*value;
            changed = true;
        }
    });
    changed
}
