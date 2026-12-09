//! Speed dial, as the phone app has it: Home's Listen again as two rows of tiles filling
//! the width (YouTube Music lists the pinned ones first), keys 1–9 to play the first nine,
//! and Pin to speed dial in song and card menus. The pins are YouTube Music's own, so they're the phone's.

use std::sync::Arc;

use egui::{Color32, Rect, Sense, Ui, pos2, vec2};

use super::widgets::{self, named};
use super::{Action, App, arrive};
use crate::backend::Req;
use crate::model::{Card, Dial, DialKey, ShelfKind, Target};
use crate::theme::{self, icon};

const KEYS: [egui::Key; 9] = {
    use egui::Key::*;
    [Num1, Num2, Num3, Num4, Num5, Num6, Num7, Num8, Num9]
};

/// Every pin Home's feed offers, by what it's on; set each frame while signed in.
type Dials = Option<Arc<Vec<(String, Dial)>>>;

fn dials_id() -> egui::Id {
    egui::Id::unique("speed-dial")
}

pub(super) fn target_id(t: &Target) -> &str {
    match t {
        Target::Song(t) => &t.id,
        Target::Album(id) | Target::Playlist(id) | Target::Artist(id) => id,
    }
}

/// What playing `target` from a tile does: the song, or the whole album, playlist or radio.
fn play(target: &Target, active: bool) -> Action {
    match target {
        _ if active => Action::TogglePlay,
        Target::Song(t) => Action::Open(Target::Song(t.clone())),
        t => Action::PlayCollection(t.clone(), false),
    }
}

impl App {
    /// The tiles: Listen again's cards with their pins, explicit songs left out while
    /// those are hidden.
    fn speed_dial(&self) -> Vec<(&Card, Option<&Dial>)> {
        let Some(s) = self.home.as_ref().and_then(|h| h.shelves.iter().find(|s| s.own)) else { return vec![] };
        let ShelfKind::Cards(cards) = &s.kind else { return vec![] };
        cards
            .iter()
            .enumerate()
            .filter(|(_, c)| !matches!(&c.target, Target::Song(t) if self.hide_explicit && t.explicit))
            .map(|(i, c)| (c, s.dials.get(i).and_then(Option::as_ref)))
            .collect()
    }

    pub(super) fn publish_dials(&self, ctx: &egui::Context) {
        let dials: Dials = self.logged_in.then(|| {
            let shelves = self.home.iter().flat_map(|h| &h.shelves);
            Arc::new(
                shelves
                    .flat_map(|s| match &s.kind {
                        ShelfKind::Cards(cards) => cards.iter().zip(&s.dials).filter_map(|(c, d)| Some((target_id(&c.target).to_owned(), d.clone()?))).collect(),
                        ShelfKind::Songs { .. } => vec![],
                    })
                    .collect(),
            )
        });
        ctx.data_mut(|d| d.insert_temp(dials_id(), dials));
    }

    /// 1–9 play that tile, as `.`, H and C go to pages: once per press, never while typing.
    pub(super) fn speed_dial_keys(&mut self, ctx: &egui::Context) {
        if self.mini.busy() || ctx.egui_wants_keyboard_input() {
            return;
        }
        let n = ctx.input(|i| {
            KEYS.iter().position(|k| {
                i.events.iter().any(|e| matches!(e, egui::Event::Key { key, pressed: true, repeat: false, modifiers, .. } if key == k && !modifiers.ctrl && !modifiers.alt && !modifiers.command))
            })
        });
        let Some(target) = n.and_then(|n| self.speed_dial().get(n).map(|(c, _)| c.target.clone())) else { return };
        let active = ctx.data(|d| d.get_temp::<widgets::NowPlaying>(widgets::NowPlaying::id())).is_some_and(|np| match &target {
            Target::Song(t) => np.song.is(&t.id),
            t => np.source.as_ref() == Some(t),
        });
        self.actions.push(play(&target, active));
    }

    /// Shown pinned (or not) at once; Home is asked for again once YouTube Music answers,
    /// for its order, or to put it back if it refused.
    pub(super) fn set_speed_dial(&mut self, key: DialKey, pin: bool) {
        for s in self.home.iter_mut().flat_map(|h| &mut h.shelves) {
            for d in s.dials.iter_mut().flatten().filter(|d| d.key == key) {
                d.pinned = pin;
            }
        }
        self.backend.request(Req::SpeedDial { key, pin });
    }

    pub(super) fn on_speed_dial_set(&mut self, pin: bool, ok: bool) {
        self.toast(match (ok, pin) {
            (true, true) => crate::tr!("status-speed-dial-pinned"),
            (true, false) => crate::tr!("status-speed-dial-unpinned"),
            (false, _) => crate::tr!("status-speed-dial-failed"),
        });
        // A mood's feed has no Listen again; the plain one is asked for when it's back.
        if !self.home_mood && self.home.as_ref().is_some_and(|h| !h.chips.iter().any(|c| c.selected)) {
            self.request_home(None);
        }
    }
}

/// The menu's Pin to speed dial or Unpin from speed dial, signed in, for what `id` names:
/// as Home's feed offers it, or else `fallback`'s (a song's or a playlist's own).
pub(super) fn menu_item(ui: &mut Ui, id: &str, fallback: impl FnOnce() -> Option<DialKey>, acts: &mut Vec<Action>) {
    let Some(dials) = ui.ctx().data(|d| d.get_temp::<Dials>(dials_id())).flatten() else { return };
    let dial = match dials.iter().find(|(k, _)| k == id) {
        Some((_, d)) => d.clone(),
        None => {
            let Some(key) = fallback() else { return };
            let pinned = dials.iter().any(|(_, d)| d.pinned && d.key == key);
            Dial { key, pinned }
        }
    };
    let (glyph, label) = if dial.pinned { (icon::PIN_OFF, crate::tr!("widget-unpin-speed-dial")) } else { (icon::PIN, crate::tr!("widget-pin-speed-dial")) };
    if widgets::menu_action(ui, Some(glyph), label) {
        acts.push(Action::SpeedDial(dial.key, !dial.pinned));
    }
}

/// A playlist's pin key: its own id, not its page's (`VL…`).
pub(super) fn list_key(id: &str) -> DialKey {
    DialKey::List(id.strip_prefix("VL").unwrap_or(id).to_owned())
}

/// Home's Speed dial: two rows of square tiles filling the width, each its cover with its
/// name on it. It arrives as one, not tile by tile: a cascade over a grid read as slow.
pub(super) fn grid(app: &mut App, ui: &mut Ui, title: &str) {
    const ROWS: usize = 2;
    const GAP: f32 = 12.0;
    /// About this wide; the tiles stretch from there to fill the row.
    const AIM: f32 = 180.0;
    let tiles = app.speed_dial();
    if tiles.is_empty() {
        return;
    }
    let w = ui.available_width();
    let cols = (((w + GAP) / (AIM + GAP)).round() as usize).max(3);
    let side = (w - (cols - 1) as f32 * GAP) / cols as f32;
    let mut acts = Vec::new();
    let g = arrive::group(ui, "speed-dial");
    arrive::item(ui, g, 0, 10.0, |ui| widgets::shelf_header(ui, title, None, None, None));
    arrive::item(ui, g, 1, 12.0, |ui| {
        for (r, row) in tiles.chunks(cols).take(ROWS).enumerate() {
            ui.horizontal(|ui| {
                ui.spacing_mut().item_spacing.x = GAP;
                for (k, (c, dial)) in row.iter().enumerate() {
                    let liked = matches!(&c.target, Target::Song(t) if app.liked.contains(&t.id));
                    tile(ui, c, dial.is_some_and(|d| d.pinned), r * cols + k, side, liked, &mut acts);
                }
            });
            ui.add_space(GAP - ui.spacing().item_spacing.y);
        }
    });
    app.actions.extend(acts);
}

/// One tile, the `n`th: a click plays it, a right-click opens its card menu. Hovered, its
/// key (1–9) shows in the corner; pinned, a pin does in the other.
fn tile(ui: &mut Ui, c: &Card, pinned: bool, n: usize, side: f32, liked: bool, acts: &mut Vec<Action>) {
    let (rect, resp) = ui.allocate_exact_size(vec2(side, side), Sense::click());
    if !ui.is_rect_visible(rect) {
        return;
    }
    let resp = named(resp, &c.title).on_hover_text(c.subtitle.as_str()).on_hover_cursor(egui::CursorIcon::PointingHand);
    let h = theme::anim_bool(ui.ctx(), resp.id.with("h"), widgets::pointer_on(&resp), 0.18);
    let radius = theme::card_radius().min(side / 2.0);
    let active = widgets::active_state(ui, &c.target);
    widgets::paint_cover(ui, rect, &c.thumbs, radius, 1.0 + 0.04 * h);
    // The name sits on a shade rising from the bottom, so it reads on any cover.
    let fade = Rect::from_min_max(pos2(rect.left(), rect.top() + side * 0.4), rect.max);
    let mut mesh = egui::Mesh::default();
    let (clear, dark) = (Color32::TRANSPARENT, theme::shade(0.72));
    for (p, col) in [(fade.left_top(), clear), (fade.right_top(), clear), (fade.right_bottom(), dark), (fade.left_bottom(), dark)] {
        mesh.colored_vertex(p, col);
    }
    mesh.add_triangle(0, 1, 2);
    mesh.add_triangle(0, 2, 3);
    ui.painter().with_clip_rect(rect.shrink(0.5)).add(egui::Shape::mesh(mesh));
    let name = widgets::galley_wrapped(ui, &c.title, theme::semibold(13.0), Color32::WHITE, side - 20.0, 2);
    ui.painter().galley(pos2(rect.left() + 10.0, rect.bottom() - 10.0 - name.size().y), name, Color32::WHITE);
    if h > 0.0 || active.is_some() {
        let a = if active.is_some() { 1.0 } else { h };
        ui.painter().rect_filled(rect, radius, theme::shade(0.25 * h));
        ui.painter().circle_filled(rect.center(), 18.0, theme::shade(0.55 * a));
        widgets::play_pause_glyph(ui, rect.center(), 11.0, theme::with_alpha(Color32::WHITE, a), active == Some(true));
    }
    if h > 0.0 && n < KEYS.len() {
        let key = rect.left_top() + vec2(16.0, 16.0);
        ui.painter().circle_filled(key, 10.0, theme::shade(0.55 * h));
        ui.painter().text(key, egui::Align2::CENTER_CENTER, (n + 1).to_string(), theme::semibold(11.0), theme::with_alpha(Color32::WHITE, h));
    }
    if pinned {
        let at = rect.right_top() + vec2(-16.0, 16.0);
        ui.painter().circle_filled(at, 10.0, theme::shade(0.55));
        widgets::icon_at(ui, at, icon::PIN, 11.0, Color32::WHITE);
    }
    let behavior = if matches!(c.target, Target::Song(_)) { egui::PopupCloseBehavior::CloseOnClickOutside } else { egui::PopupCloseBehavior::CloseOnClick };
    widgets::right_click_menu(&resp).close_behavior(behavior).show(|ui| widgets::card_menu_contents(ui, c, liked, None, acts));
    if resp.clicked() {
        acts.push(play(&c.target, active.is_some()));
    }
}
