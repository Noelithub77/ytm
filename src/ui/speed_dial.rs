//! Speed dial, as the phone app has it: Home's Listen again as two rows of tiles filling
//! the width (YouTube Music lists the pinned ones first), keys 1–9 to play the first nine,
//! Pin/Unpin directly on each tile (and in menus), and drag-and-drop to reorder tiles.
//! The pins are YouTube Music's own, so they stay in sync with the phone app.

use std::sync::Arc;

use egui::{Color32, CornerRadius, Id, Order, Rect, Sense, Stroke, StrokeKind, Ui, pos2, vec2};

use super::widgets::{self, named};
use super::{Action, App, arrive};
use crate::backend::Req;
use crate::model::{Card, Dial, DialKey, ShelfKind, Target};
use crate::theme::{self, icon};

const KEYS: [egui::Key; 9] = {
    use egui::Key::*;
    [Num1, Num2, Num3, Num4, Num5, Num6, Num7, Num8, Num9]
};

/// Maximum custom-ordered IDs remembered so items that cycle out and return keep their place.
const MAX_SAVED_ORDER: usize = 64;

/// Every pin Home's feed offers, by what it's on; published to egui temp data when changed.
pub(super) type Dials = Option<Arc<Vec<(String, Dial)>>>;

fn dials_id() -> Id {
    Id::unique("speed-dial")
}

fn drag_id() -> Id {
    Id::unique("speed-dial-drag")
}

#[derive(Clone)]
struct DialDrag {
    id: String,
    from: usize,
    card: Card,
}

pub(super) fn target_id(t: &Target) -> &str {
    match t {
        Target::Song(t) => &t.id,
        Target::Album(id) | Target::Playlist(id) | Target::Artist(id) => id,
    }
}

/// Fallback pin key when Home didn't supply a token (songs and playlists can construct one).
fn fallback_key(t: &Target) -> Option<DialKey> {
    match t {
        Target::Song(s) => Some(DialKey::Song(s.id.clone())),
        Target::Playlist(id) => Some(list_key(id)),
        Target::Album(_) | Target::Artist(_) => None,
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

/// Apply custom user drag order `order` to Listen again tiles.
fn apply_order<'a>(mut items: Vec<(&'a Card, Option<&'a Dial>)>, order: &[String]) -> Vec<(&'a Card, Option<&'a Dial>)> {
    if order.is_empty() {
        return items;
    }
    items.sort_by_key(|(c, d)| {
        let id = target_id(&c.target);
        match order.iter().position(|x| x == id) {
            Some(pos) => (0usize, pos),
            None if d.is_some_and(|d| d.pinned) => (1, 0),
            None => (2, 0),
        }
    });
    items
}

/// Move slot `from` to slot `to` within `current_ids`, keeping older remembered IDs after.
fn reorder_ids(current_ids: &[String], saved: &[String], from: usize, to: usize) -> Vec<String> {
    if from >= current_ids.len() || to >= current_ids.len() || from == to {
        return saved.to_vec();
    }
    let mut next: Vec<String> = current_ids.to_vec();
    let moved = next.remove(from);
    next.insert(to, moved);
    for old in saved {
        if next.len() >= MAX_SAVED_ORDER {
            break;
        }
        if !next.iter().any(|x| x == old) {
            next.push(old.clone());
        }
    }
    next
}

impl App {
    /// The tiles: Listen again's cards with their pins (in custom drag order if set),
    /// explicit songs left out while those are hidden.
    pub(super) fn speed_dial(&self) -> Vec<(&Card, Option<&Dial>)> {
        let Some(s) = self.home.as_ref().and_then(|h| h.shelves.iter().find(|s| s.own)) else { return vec![] };
        let ShelfKind::Cards(cards) = &s.kind else { return vec![] };
        let items: Vec<_> = cards
            .iter()
            .enumerate()
            .filter(|(_, c)| !matches!(&c.target, Target::Song(t) if self.hide_explicit && t.explicit))
            .map(|(i, c)| (c, s.dials.get(i).and_then(Option::as_ref)))
            .collect();
        apply_order(items, &self.speed_dial_order)
    }

    /// Mark cached dials dirty so `publish_dials` rebuilds once on the next frame.
    pub(super) fn invalidate_dials(&mut self) {
        self.dials_dirty = true;
    }

    pub(super) fn publish_dials(&mut self, ctx: &egui::Context) {
        if self.dials_dirty {
            self.dials_dirty = false;
            self.dials_cache = self.logged_in.then(|| {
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
            ctx.data_mut(|d| d.insert_temp(dials_id(), self.dials_cache.clone()));
        }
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

    /// Shown pinned (or not) at once; Home is revalidated quietly once YouTube Music answers,
    /// for its order, or to put it back if it refused.
    pub(super) fn set_speed_dial(&mut self, key: DialKey, pin: bool) {
        self.dial_pending.retain(|d| d.key != key);
        self.dial_pending.push(Dial { key: key.clone(), pinned: pin });
        for s in self.home.iter_mut().flat_map(|h| &mut h.shelves) {
            for d in s.dials.iter_mut().flatten().filter(|d| d.key == key) {
                d.pinned = pin;
            }
        }
        self.invalidate_dials();
        self.backend.request(Req::SpeedDial { key, pin });
    }

    /// The pin of the song that's heard, signed in: as just asked for, else as Home's feed
    /// has it, else its own key, unpinned.
    pub(super) fn playing_dial(&self) -> Option<Dial> {
        let id = self.playing_id().filter(|_| self.logged_in)?;
        let key = DialKey::Song(id.to_owned());
        if let Some(d) = self.dial_pending.iter().find(|d| d.key == key) {
            return Some(d.clone());
        }
        let mut home = self.home.iter().flat_map(|h| &h.shelves).flat_map(|s| match &s.kind {
            ShelfKind::Cards(cards) => cards.iter().zip(&s.dials).filter_map(|(c, d)| Some((c, d.as_ref()?))).collect(),
            ShelfKind::Songs { .. } => vec![],
        });
        let pinned = home.find(|(c, d)| target_id(&c.target) == id || d.key == key).is_some_and(|(_, d)| d.pinned);
        Some(Dial { key, pinned })
    }

    /// Pin or unpin what's playing (`None` toggles): the player bar's pin and the `pin` command.
    pub(super) fn pin_playing(&mut self, pin: Option<bool>) {
        if let Some(d) = self.playing_dial() {
            self.set_speed_dial(d.key, pin.unwrap_or(!d.pinned));
        }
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

/// Cancel an active speed-dial drag (on Escape). Returns true if one was active.
pub(super) fn cancel_drag(ctx: &egui::Context) -> bool {
    ctx.data_mut(|d| {
        let had = d.get_temp::<Option<DialDrag>>(drag_id()).flatten().is_some();
        if had {
            d.insert_temp::<Option<DialDrag>>(drag_id(), None);
        }
        had
    })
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
/// name on it. Click plays, click pin toggles pin/unpin, drag reorders.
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
    let max_shown = ROWS * cols;
    let shown_count = tiles.len().min(max_shown);
    let mut acts = Vec::new();
    let logged_in = app.logged_in;
    let accent = app.accent_color();
    let mut drag = ui.ctx().data(|d| d.get_temp::<Option<DialDrag>>(drag_id())).flatten();
    let mut tile_rects: Vec<(usize, Rect)> = Vec::with_capacity(shown_count);
    let mut started_drag: Option<DialDrag> = None;

    let g = arrive::group(ui, "speed-dial");
    arrive::item(ui, g, 0, 10.0, |ui| widgets::shelf_header(ui, title, None, None, None));
    arrive::item(ui, g, 1, 12.0, |ui| {
        for (r, row) in tiles.chunks(cols).take(ROWS).enumerate() {
            ui.horizontal(|ui| {
                ui.spacing_mut().item_spacing.x = GAP;
                for (k, (c, dial)) in row.iter().enumerate() {
                    let idx = r * cols + k;
                    let liked = matches!(&c.target, Target::Song(t) if app.liked.contains(&t.id));
                    let resolved_dial = dial.cloned().or_else(|| {
                        logged_in.then(|| fallback_key(&c.target).map(|key| Dial { key, pinned: false })).flatten()
                    });
                    let is_dragged = drag.as_ref().is_some_and(|d| d.from == idx && d.id == target_id(&c.target));
                    let (rect, new_drag) = tile(ui, c, resolved_dial.as_ref(), idx, side, liked, is_dragged, drag.is_some(), &mut acts);
                    tile_rects.push((idx, rect));
                    if new_drag.is_some() {
                        started_drag = new_drag;
                    }
                }
            });
            ui.add_space(GAP - ui.spacing().item_spacing.y);
        }
    });

    if let Some(d) = started_drag {
        drag = Some(d);
    }

    let mut reorder: Option<(usize, usize)> = None;
    if let Some(d) = &drag {
        let ptr = ui.input(|i| i.pointer.latest_pos());
        let target = ptr.and_then(|p| {
            tile_rects
                .iter()
                .find(|(_, r)| r.expand(GAP / 2.0).contains(p))
                .or_else(|| {
                    // Outside a tile slightly: snap to nearest tile if within the grid's band.
                    let bounds = tile_rects.iter().fold(Rect::NOTHING, |acc, (_, r)| acc.union(*r));
                    bounds.expand(36.0).contains(p).then(|| {
                        tile_rects.iter().min_by(|(_, a), (_, b)| a.center().distance_sq(p).total_cmp(&b.center().distance_sq(p)))
                    }).flatten()
                })
                .map(|(idx, r)| (*idx, *r))
        });

        let radius = theme::card_radius().min(side / 2.0);
        if let Some((to, rect)) = target
            && to != d.from
        {
            ui.painter().rect_stroke(rect.expand(2.0), radius + 2.0, Stroke::new(2.5, accent), StrokeKind::Outside);
        }

        // Floating dragged tile preview under the pointer.
        if let Some(p) = ptr {
            let ghost_side = (side * 0.85).clamp(96.0, 160.0);
            let ghost_r = theme::card_radius().min(ghost_side / 2.0);
            let ghost_rect = Rect::from_center_size(p, vec2(ghost_side, ghost_side));
            egui::Area::new(Id::unique("speed-dial-ghost"))
                .order(Order::Tooltip)
                .interactable(false)
                .fixed_pos(ghost_rect.min)
                .show(ui.ctx(), |ui| {
                    let (r, _) = ui.allocate_exact_size(vec2(ghost_side, ghost_side), Sense::hover());
                    widgets::soft_shadow(ui, r.translate(vec2(0.0, 6.0)), ghost_r, 18.0, 0.45);
                    widgets::paint_cover(ui, r, &d.card.thumbs, ghost_r, 1.0);
                    super::shell::picture_wash(
                        ui.painter(),
                        r,
                        CornerRadius::same(ghost_r as u8),
                        ghost_r,
                        egui::Rangef::new(r.top() + ghost_side * 0.4, r.bottom()),
                        0.0,
                        0.72,
                    );
                    let name = widgets::galley_wrapped(ui, &d.card.title, theme::semibold(12.0), Color32::WHITE, ghost_side - 16.0, 2);
                    ui.painter().galley(pos2(r.left() + 8.0, r.bottom() - 8.0 - name.size().y), name, Color32::WHITE);
                    ui.painter().rect_stroke(r, ghost_r, Stroke::new(1.5, theme::with_alpha(accent, 0.85)), StrokeKind::Inside);
                });
            ui.ctx().set_cursor_icon(egui::CursorIcon::Grabbing);
            ui.ctx().request_repaint();
        }

        let released = !ui.input(|i| i.pointer.primary_down());
        let escaped = ui.input(|i| i.key_pressed(egui::Key::Escape));
        if escaped {
            drag = None;
        } else if released {
            if let Some((to, _)) = target
                && to != d.from
            {
                reorder = Some((d.from, to));
            }
            drag = None;
        }
    }

    ui.ctx().data_mut(|d| {
        d.insert_temp::<Option<DialDrag>>(drag_id(), drag);
    });

    if let Some((from, to)) = reorder {
        let current_ids: Vec<String> = tiles.iter().map(|(c, _)| target_id(&c.target).to_owned()).collect();
        app.speed_dial_order = reorder_ids(&current_ids, &app.speed_dial_order, from, to);
    }

    app.actions.extend(acts);
}

/// One tile, the `n`th: a click plays it, a drag reorders it, clicking the pin badge toggles
/// pin/unpin, and a right-click opens its card menu. Hovered, its key (1–9) shows top-left.
#[allow(clippy::too_many_arguments)]
fn tile(
    ui: &mut Ui,
    c: &Card,
    dial: Option<&Dial>,
    n: usize,
    side: f32,
    liked: bool,
    is_dragged: bool,
    any_dragging: bool,
    acts: &mut Vec<Action>,
) -> (Rect, Option<DialDrag>) {
    let (rect, resp) = ui.allocate_exact_size(vec2(side, side), Sense::click_and_drag());
    if !ui.is_rect_visible(rect) {
        return (rect, None);
    }
    let radius = theme::card_radius().min(side / 2.0);
    let pinned = dial.is_some_and(|d| d.pinned);
    let pin_at = rect.right_top() + vec2(-16.0, 16.0);
    let pin_rect = Rect::from_center_size(pin_at, vec2(26.0, 26.0));
    let ptr_on_tile = !any_dragging && widgets::pointer_on(&resp);
    let h = theme::anim_bool(ui.ctx(), resp.id.with("h"), ptr_on_tile, 0.16);
    let show_pin = dial.is_some() && (pinned || h > 0.01);

    // Pin button interacts before tile play/drag so clicking it toggles pin without playing.
    let mut pin_clicked = false;
    let mut pin_hovered = false;
    let mut pin_h = 0.0f32;
    if show_pin && !any_dragging {
        let tip = if pinned { crate::tr!("widget-unpin-speed-dial") } else { crate::tr!("widget-pin-speed-dial") };
        let pr = named(ui.interact(pin_rect, resp.id.with("pin"), Sense::click()), tip)
            .on_hover_text(tip)
            .on_hover_cursor(egui::CursorIcon::PointingHand);
        pin_hovered = pr.hovered();
        pin_clicked = pr.clicked();
        pin_h = theme::anim_bool(ui.ctx(), pr.id.with("h"), pin_hovered, 0.12);
    }

    let resp = named(resp, &c.title).on_hover_text(c.subtitle.as_str()).on_hover_cursor(if any_dragging { egui::CursorIcon::Grabbing } else { egui::CursorIcon::PointingHand });

    let prev_opacity = ui.opacity();
    if is_dragged {
        ui.multiply_opacity(0.28);
    }

    let active = widgets::active_state(ui, &c.target);
    // Stable fetch size across sidebar open/close so tile covers never re-download on resize.
    let fetch_px = (200.0 * ui.ctx().pixels_per_point()) as u32;
    widgets::paint_cover_px(ui, rect, &c.thumbs, radius, 1.0 + 0.04 * h, fetch_px);
    // The name sits on a shade rising from the bottom, drawn with the cover's exact rounded
    // corners / squircle so it stays edge-to-edge with no border sliver or corner bleed.
    super::shell::picture_wash(
        ui.painter(),
        rect,
        CornerRadius::same(radius as u8),
        radius,
        egui::Rangef::new(rect.top() + side * 0.4, rect.bottom()),
        0.0,
        0.72,
    );
    let name = widgets::galley_wrapped(ui, &c.title, theme::semibold(13.0), Color32::WHITE, side - 20.0, 2);
    ui.painter().galley(pos2(rect.left() + 10.0, rect.bottom() - 10.0 - name.size().y), name, Color32::WHITE);
    if (h > 0.0 || active.is_some()) && !is_dragged {
        let a = if active.is_some() { 1.0 } else { h };
        if h > 0.0 {
            widgets::fill_rounded(ui, rect, radius, theme::shade(0.25 * h));
        }
        ui.painter().circle_filled(rect.center(), 18.0, theme::shade(0.55 * a));
        widgets::play_pause_glyph(ui, rect.center(), 11.0, theme::with_alpha(Color32::WHITE, a), active == Some(true));
    }
    if h > 0.0 && n < KEYS.len() && !is_dragged {
        let key = rect.left_top() + vec2(16.0, 16.0);
        ui.painter().circle_filled(key, 10.0, theme::shade(0.55 * h));
        ui.painter().text(key, egui::Align2::CENTER_CENTER, (n + 1).to_string(), theme::semibold(11.0), theme::with_alpha(Color32::WHITE, h));
    }
    if show_pin {
        let alpha = if pinned { 1.0 } else { h };
        let bg_a = (if pinned { 0.55 } else { 0.42 } + 0.22 * pin_h) * alpha;
        let r = 10.5 + 1.5 * pin_h;
        ui.painter().circle_filled(pin_at, r, theme::shade(bg_a));
        if pin_h > 0.01 {
            ui.painter().circle_stroke(pin_at, r, Stroke::new(1.0, theme::with_alpha(Color32::WHITE, 0.35 * pin_h * alpha)));
        }
        let glyph = if pinned && pin_hovered { icon::PIN_OFF } else { icon::PIN };
        let fg_a = if pinned { 1.0 } else { (0.78 + 0.22 * pin_h) * alpha };
        widgets::icon_at(ui, pin_at, glyph, 11.0 + 0.5 * pin_h, theme::with_alpha(Color32::WHITE, fg_a));
    }

    if is_dragged {
        ui.set_opacity(prev_opacity);
        ui.painter().rect_stroke(rect, radius, Stroke::new(1.5, theme::glass(0.28)), StrokeKind::Inside);
    }

    let behavior = if matches!(c.target, Target::Song(_)) { egui::PopupCloseBehavior::CloseOnClickOutside } else { egui::PopupCloseBehavior::CloseOnClick };
    widgets::right_click_menu(&resp).close_behavior(behavior).show(|ui| widgets::card_menu_contents(ui, c, liked, None, acts));

    let mut started = None;
    if pin_clicked && let Some(d) = dial {
        acts.push(Action::SpeedDial(d.key.clone(), !d.pinned));
    } else if !any_dragging && !pin_hovered && resp.dragged_by(egui::PointerButton::Primary) && ui.input(|i| i.pointer.is_decidedly_dragging()) {
        started = Some(DialDrag { id: target_id(&c.target).to_owned(), from: n, card: c.clone() });
    } else if resp.clicked() && !any_dragging {
        acts.push(play(&c.target, active.is_some()));
    }

    (rect, started)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::model::{Card, Dial, DialKey, Target, Track};

    fn song_card(id: &str) -> Card {
        Card {
            title: id.into(),
            subtitle: String::new(),
            thumbs: vec![],
            target: Target::Song(Track { id: id.into(), title: id.into(), ..Default::default() }),
            round: false,
            links: vec![],
            album: None,
        }
    }

    #[test]
    fn drag_reorder_moves_item_and_preserves_older_ids() {
        let current = vec!["a".into(), "b".into(), "c".into(), "d".into()];
        let saved = vec!["old1".into(), "a".into(), "old2".into()];
        let next = reorder_ids(&current, &saved, 0, 2);
        assert_eq!(next, vec!["b", "c", "a", "d", "old1", "old2"]);
    }

    #[test]
    fn custom_order_sorts_tiles_and_places_new_pins_before_unpinned() {
        let cards = [song_card("a"), song_card("b"), song_card("c"), song_card("d")];
        let pin_c = Dial { key: DialKey::Song("c".into()), pinned: true };
        let items = vec![(&cards[0], None), (&cards[1], None), (&cards[2], Some(&pin_c)), (&cards[3], None)];
        let ordered = apply_order(items, &["d".into(), "a".into()]);
        let ids: Vec<&str> = ordered.iter().map(|(c, _)| target_id(&c.target)).collect();
        assert_eq!(ids, vec!["d", "a", "c", "b"]);
    }
}
