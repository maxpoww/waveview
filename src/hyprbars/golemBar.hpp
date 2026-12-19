#pragma once

// Golem's titlebar for floating windows.
//
// A stripped fork of hyprbars (BSD-3-Clause, Copyright (c) 2023 Hypr
// Development) — see PROVENANCE.md for the upstream tag and every change.

#ifndef WLR_USE_UNSTABLE
#define WLR_USE_UNSTABLE
#endif

#include <hyprland/src/render/decorations/IHyprWindowDecoration.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/gl/GLTexture.hpp>
#include <hyprland/src/devices/IPointer.hpp>
#include <hyprland/src/helpers/AnimatedVariable.hpp>
#include <hyprland/src/helpers/time/Time.hpp>
#include <hyprland/src/helpers/signal/Signal.hpp>
#include <hyprland/src/config/shared/complex/ComplexDataTypes.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopManager.hpp>

#include "barsGlobals.hpp"

// Upstream reaches into the input manager's privates; we inherit the hack. It
// is contained to this header and fails loudly (at compile time) if it ever
// stops being true.
#define private public
#include <hyprland/src/managers/input/InputManager.hpp>
#undef private

namespace Event {
    struct SCallbackInfo;
}

// ─────────────────────────────── The look ───────────────────────────────
//
// Constants, not config. Golem has one titlebar; a knob here would be a knob
// nobody turns, and the values want to be read next to each other anyway.

/// Bar height in logical px. Started at the OPTIONS banner's height (Max,
/// 2026-09-15: *"match the title bar size (height) with the banner one"* —
/// waverunner's `config.options.height` = 28), then stepped down by eye with
/// the buttons: 28 → 26 → 24 → 25 → **26** (*"bar 26 buttons 17"*).
/// (Earlier: 2026-09-13 *"make the bar a little smaller"*, 2026-09-15 *"make
/// the bar thinner"* down to 22, then the banner match.)
///
/// ⚠️ The buttons are centred in the bar PLUS the window's top border
/// (`golemButtonY`), so 25 + 3 leaves 6px of air above and below a 16px
/// disc. Shrinking the bar means shrinking [`GOLEM_BUTTON_SIZE`] with it, or
/// the discs start touching the window.
///
/// ✗ Tried and rolled back the same day (2026-09-26): an 18px strip = button + one
/// pixel of air above and below, centred in the strip alone — Max: *"i dont like
/// it"*, then *"smaller buttons but the bar not as small as it was."* Then one
/// step down by eye: 26 → **25** (*"make the bar slightly smaller"*), 16px discs.
inline constexpr int GOLEM_BAR_HEIGHT = 25;
/// Air at each end of the bar.
inline constexpr int GOLEM_BAR_PADDING = 10;
/// Air between the buttons.
inline constexpr int GOLEM_BUTTON_PADDING = 7;
/// Button diameter. Started from the OPTIONS bar's control circles (Max,
/// 2026-09-15: *"match the button size on the title bar with the OPTIONS
/// ones"* — a glyph pill there is a perfect circle of pill height = bar 28 −
/// 2 × 2.5 margin = 23, waverunner's `options_pill_h`), then stepped down by
/// eye: 23 read too big on the strip (*"that is too big, make them little
/// smaller"*) → 21 → 20 → 19 → 16 → **17** (*"bar 25 buttons 17"*, settling
/// back up half a step). Earlier history: 14 → 16 → 18 → 15 → 17.
/// → **16** (2026-09-26: *"make the buttons slightly smaller"*, then after a
/// round trip through 17: *"i like it as it was, smaller buttons but the bar not
/// as small"*).
inline constexpr float GOLEM_BUTTON_SIZE = 16;
/// How far the button row starts from the bar's left edge — its OWN inset, not
/// the bar's end padding, so the buttons can sit in from the corner without
/// moving the air at the bar's ends (Max, 2026-09-13: *"move them a little to
/// the right"*, and again 2026-09-15 once the title was gone and the row stood
/// alone).
inline constexpr int GOLEM_BUTTONS_LEFT = 7;

/// How much of its opacity a window's frame keeps while it FLOATS (Max,
/// 2026-09-15: *"make the border and the bar more transparent only on
/// floating"*). Tiled windows are untouched.
///
/// A FACTOR rather than a fixed alpha, so the difference the compositor
/// animates between the focused and unfocused border survives the tint —
/// Golem's inactive border is already translucent, and flattening both to one
/// value would throw that away. The bar wears the border's colour, so tinting
/// the border is all it takes: the strip and its corner fill follow for free.
///
/// The BUTTONS are deliberately outside this: they carry their own colours at
/// full strength (`renderBarButtons`), because they are what the hand aims at.
///
/// .78 → **.80**: the standard's `glass-surface` (design standard 0.1, D9 —
/// three glass materials by function; .80 is the lowest opacity at which
/// secondary text keeps 4.5:1 over a white wallpaper).
inline constexpr float GOLEM_FLOAT_ALPHA = 0.80F;

// ──────────────── The bar's colour: the window's own ────────────────
//
// The bar takes the colour of the content it sits on, the way the OPTIONS bar
// takes a flush window's (Max, 2026-09-26: *"i want the title bars to sample
// the color of the window as the option bar does (same color / one thing)"*).
// Same recipe as the daemon's `Backdrop::surface`: the sampled colour with the
// resting wash composited over it — a faint white wash on a dark window, a
// faint black one on a bright window — so the strip is "the window grown", and
// the ink measured against that same result. The numbers are the daemon's,
// copied so the two surfaces can never disagree.

/// How many logical px of the window's top edge the sample averages: the rows
/// right under the seam, which are what the strip has to continue. A toolbar
/// or tab strip there is exactly what the bar should match.
inline constexpr double GOLEM_SAMPLE_ROWS = 12.0;
/// Least time between two samples of one window (a busy terminal commits at
/// the refresh rate; the strip's colour does not need to).
inline constexpr int GOLEM_SAMPLE_MIN_MS = 120;
/// A sample whose alpha is below this is a failed read, not a colour. On the
/// laptops (2026-09-30) the first readback after a resume from suspend came back
/// all but clear ("0 0 0 a=0.012"); the bar took it, went invisible, and a static
/// page (Gemini) never committed again to fix it. A rejected sample keeps the
/// bar's last colour and retries every GOLEM_SAMPLE_MIN_MS, at most
/// GOLEM_SAMPLE_RETRIES times (~6 s), then waits for the window's next commit.
/// A translucent window (a terminal at 0.9) is nowhere near it.
inline constexpr float GOLEM_SAMPLE_MIN_ALPHA = 0.25F;
inline constexpr int   GOLEM_SAMPLE_RETRIES   = 50;
/// Resting washes, as the daemon's `rest_wash` (white 0.11 / black 0.10,
/// asymmetric because a white wash reads stronger than a black one at equal
/// alpha). **Both ZERO here**: the first cut carried the OPTIONS bar's lift and
/// on a near-black terminal that read as a lighter grey strip — Max,
/// 2026-09-26: *"it is not the same color."* The strip is the sampled colour,
/// exactly; the recipe stays so a lift is one number away if ever wanted.
inline constexpr float GOLEM_WASH_WHITE_A = 0.0F;
inline constexpr float GOLEM_WASH_BLACK_A = 0.0F;
/// The daemon's bright/dark flip point (WCAG: black and white contrast equally).
inline constexpr float GOLEM_BRIGHT_LUMA = 0.179F;
/// The strip's opacity is the content's own sampled alpha and nothing else:
/// the WINDOW's opacity (`decoration:active_opacity`, opacity rules, the fade)
/// arrives through the decoration's `a` — the compositor hands every
/// decoration the window's full alpha — and the strip multiplies by it once,
/// exactly as the content is. (A first cut also multiplied by a 0.95
/// constant and drew the strip at 0.95², a shade darker over any backdrop:
/// Max, 2026-09-26, *"its not the same color. is super close but its not"* —
/// 119 on screen for a grey the content showed at 125.)
/// How much an unfocused window is dimmed: the strip dims by the same amount,
/// so it stays one thing with the content when the focus leaves. READ from
/// Hyprland — `decoration:dim_strength` while `decoration:dim_inactive` is on,
/// else 0 — so there is ONE value, the compositor's (design standard 0.1,
/// D10: `dim-unfocused`, 0 by default; the system sets the dimming off). It
/// was a copy, 0.30, while the config said 0.25. Defined in main.cpp, next to
/// `borderGradient`: the guarded config read needs that file's privates hack.
float golemDimInactive();

/// How far the `i`th button's left edge sits from the bar's left edge, at
/// `scale`. **The buttons live at the LEFT** (Max, 2026-09-13: *"move the
/// buttons of the bars to the left"*).
///
/// The one place the row's geometry is worked out. It used to be re-derived
/// from the right edge at four call sites — the rect, the icon, the icon's
/// hover box and the hit-test — which is how a button ends up drawn in one
/// place and clicked in another.
inline float golemButtonX(size_t i, float scale) {
    return (GOLEM_BUTTONS_LEFT + i * (GOLEM_BUTTON_SIZE + GOLEM_BUTTON_PADDING)) * scale;
}

/// THE SIDE THE DISCS ARE ON (Max, 2026-11-18: *"botones: izquierda/derecha
/// (esto cambia los botones de cerrar, min, max, de lado con los de pin y
/// card)"*). Every spot on the bar is laid out as made — the discs from the
/// left, the card and the pin from the right — and turned into the bar's own
/// x HERE: the same place, or its mirror image (`g_barOptions.right`). The
/// boxes drawn go through this and `golemBarZone` mirrors the pointer, so a
/// button cannot be drawn on one side and pressed on the other. `x`, `w` and
/// `barWidth` in one space (scaled for the draw, logical for the hit-test).
inline double golemSideX(double x, double w, double barWidth) {
    return g_barOptions.right ? barWidth - x - w : x;
}

/// Which spot of the row the `i`th disc takes. At the left, as made: close,
/// minimize, back into the layout (macOS's order). At the right the row reads
/// – □ ×, the order every desktop with its buttons there has taught the hand,
/// close still in the corner. Its own inverse: the disc in spot `s` is
/// `golemButtonSlot(s, count)`.
inline size_t golemButtonSlot(size_t i, size_t count) {
    return g_barOptions.right && count == 3 && i > 0 ? 3 - i : i;
}

/// Which button's COLUMN a bar-local logical point falls in, or -1.
///
/// The button end of the bar is ONE exclusive zone (Max, 2026-09-26: *"i want
/// the buttons to be easier to aim… the whole spots where they are should be
/// exclusive… only index on their part of the bar, not grab"*): each button
/// owns a full-height column — its disc plus half the gap on either side, the
/// first one starting at the bar's very edge — so a pointer heading for the
/// row never drops between two discs into the strip and flips the hand from
/// index to grab and back. The hover hint, the hover lift and the press all
/// read this same test, so they can never disagree about whose spot it is.
inline int golemButtonColumn(const Vector2D& p, size_t count, double barHeight) {
    if (count == 0 || p.y < 0 || p.y >= barHeight)
        return -1;
    const double half = GOLEM_BUTTON_PADDING / 2.0;
    for (size_t i = 0; i < count; ++i) {
        const double x0 = i == 0 ? 0.0 : golemButtonX(i, 1.F) - half;
        const double x1 = golemButtonX(i, 1.F) + GOLEM_BUTTON_SIZE + half;
        if (p.x >= x0 && p.x < x1)
            return static_cast<int>(i);
    }
    return -1;
}


/// How far below the bar's top edge a button sits.
///
/// Centred in the bar **plus the window's top border**, not in the bar alone:
/// the bar wears the border's own colour (see `barColor`), so the two are one
/// unbroken strip to the eye, and a button centred in the bar reads as sitting
/// high. Measured before this: 4.4px of air above, 7.5px below (Max,
/// 2026-09-13: *"move the buttons down (same padding on top than on the
/// button)"*).
///
/// All three arguments must be in the SAME space — scaled for the render path,
/// logical for the hit-test.
inline float golemButtonY(float barHeight, float border, float buttonSize) {
    return (barHeight + border - buttonSize) / 2.F;
}

/// The family the title and the button glyphs are set in — the shell's own
/// font rather than the compositor's default. **Inter** (design standard 0.1,
/// D2); a Pango family LIST, so a system without Inter falls back to the
/// generic sans instead of whatever fontconfig guesses.
inline constexpr const char* GOLEM_BAR_FONT = "Inter, Sans";

/// Title text size in PIXELS at scale 1 — Hyprland's `renderText` sets it with
/// `pango_font_description_set_absolute_size(size * PANGO_SCALE)` on a device-
/// pixel surface, so the old "Sans 15" was 15 px, not 15 pt. The title is back
/// on the bar and CENTRED (Max, 2026-09-15: *"put the title on the title bar,
/// on the center"*) after a spell away earlier the same day — and its old seat
/// was the LEFT, so the centring is new, not restored. 14 → 16 (*"bigger
/// text"*) → 15 → **13**: the standard's `body-strong` (13 px, weight 600 —
/// design standard 0.1, D3: "the title of a window"). Still centred in the
/// bar: the title box is placed from the texture's own size.
inline constexpr int GOLEM_TITLE_SIZE = 13;
/// The title's weight (Pango: 600 = semibold) — `body-strong`. The standard's
/// only emphasis is this weight (D2: 400 and 600, no bold, no italics).
inline constexpr int GOLEM_TITLE_WEIGHT = 600;

/// A FONT glyph's point size as a fraction of the disc (the ×): 0.62 read
/// small once the discs settled at 16 (Max, 2026-09-26: *"make the icon on
/// the buttons bigger"*) → 0.8 → **1.02** (from the browser mockup,
/// `~/titlebar-mockup/buttons.html`, 2026-09-26 late).
inline constexpr double GOLEM_BUTTON_GLYPH = 1.02;
/// A DRAWN glyph's span as a fraction of the disc (the square's side, the
/// dash's length), its stroke in logical px, and the square's corner radius
/// in logical px. Snapped to the disc's parity at draw time so the margins
/// come out whole and equal; the stroke and the radius round to whole device
/// pixels (at Golem's 1.6×, a stroke of 1 or 1.5 both land on 2px). Values
/// from the mockup: span 0.5 → **0.6**, stroke 1.5 → **1**, corner **1.5**.
inline constexpr double GOLEM_GLYPH_SPAN     = 0.6;
inline constexpr double GOLEM_GLYPH_STROKE   = 1.0;
inline constexpr double GOLEM_GLYPH_SQUARE_R = 1.5;

/// The glyph's ink is its own disc's colour, shifted in lightness: a pale red
/// × on red, a pale orange – on orange, a pale green □ on green. Positive =
/// LIFTED toward white by this fraction (Max, 2026-09-26: *"lets see the
/// icons lighter than the buttons"*); negative = darkened, each channel
/// scaled by (1 + value). The ink was one near-black for all three before;
/// −0.55 read fine, +0.55 (*"lighter"*) *"looks like shit"* — settled in the
/// browser mockup: −0.22 → −0.04 → −0.11 → **−0.16** (the glyph rests a little
/// darker than its disc, #d62727 on #ff2e2e, and comes forward as the disc lifts).
inline constexpr float GOLEM_GLYPH_TONE = -0.16F;

/// The bar's top corners are resize grips: this many logical px in from each
/// side, full bar height (the left one minus the red disc — see
/// `golemBarZone`). Floats wear no border, so their whole top edge is the bar
/// and every press there used to move — the frame's corners had nowhere to be
/// grabbed (Max, 2026-09-26: *"can we change the resizing to the top corner
/// of the title bars?"*, then *"i want to resize also on the buttons
/// corner"*). A drag from a grip starts the compositor's own resize, which
/// takes the corner from the pointer's quadrant.
inline constexpr int GOLEM_BAR_CORNER_GRAB = 20;

/// THE CARD BUTTON: the card (waverunner's shelf that rides the windows) is
/// turned on and off per window from its title bar, at the RIGHT end (Max,
/// 2026-10-08: *"i want the toggle per windows on the title bars only for now.
/// at the right of the title bar"*). The red disc's mirror: the same disc, the
/// same inset from the other corner, sharing that corner with the resize grip
/// the same way — its circle is the button, the corner around it resizes.
/// Off it is only its glyph, in the bar's ink; on, an orange disc (the card's
/// own accent). A bar narrower than GOLEM_CARD_MIN_BAR has no card button.
/// THE SIZE OF THE THREE DISCS (Max, 2026-10-12: *"make it the same size of
/// the traffic lights"* — it was 21, as big as the bar let it be), its
/// centre where it was (further in than the discs are from their corner:
/// Max, 2026-10-08, *"move it a little to the left"*). NO DISC is drawn any
/// more (Max, 2026-10-12, later the same day): the glyph alone, grey off and
/// the bar's full ink on — see `renderBarButtons`. The circle is still its
/// hit zone.
/// AS FAR FROM ITS CORNER AS THE RED DISC IS FROM ITS OWN (Max, 2026-10-13:
/// *"quiero los botones de la barra de título a la derecha, a la misma
/// distancia de la esquina que los de la izquierda (semáforos)"*). It was 15,
/// further in. The pin and the arrows are placed from this one.
inline constexpr int      GOLEM_CARD_RIGHT    = GOLEM_BUTTONS_LEFT;
inline constexpr float    GOLEM_CARD_SIZE     = GOLEM_BUTTON_SIZE;
inline constexpr int      GOLEM_CARD_MIN_BAR  = 150;
inline constexpr float    GOLEM_CARD_OFF_INK  = 0.45F; // the glyph while the card is off: this much of the bar's ink (the arrows' grey); on, it is the whole ink
/// The card button's left edge from the bar's left edge, at `scale` —
/// `barWidth` in that SAME space (scaled for the draw, logical for the
/// hit-test). Handing the draw a logical width put the button ~40% of the way
/// in from the right at Golem's 1.6× (2026-10-08), away from its own hit zone.
inline float golemCardX(double barWidth, float scale) {
    return static_cast<float>(barWidth) - (GOLEM_CARD_RIGHT + GOLEM_CARD_SIZE) * scale;
}

/// THE PIN BUTTON, left of the card button (Max, 2026-10-12: *"a new button.
/// to the left of the card button, it "pin" the window, that means, the window
/// stays alwaysontop, and always on the same position (follows me trought the
/// Worspaces) it stays where it is and always ontop unless i move it manually
/// or monimize it"*). It is the compositor's own pin: a pinned float is drawn
/// above every other window and belongs to whichever workspace is showing.
/// Minimizing a pinned window unpins it first (a pinned window cannot be
/// parked on the special workspace the minimize uses), and it comes back
/// unpinned. Drawn as the card button is: a glyph alone, grey off, the bar's
/// full ink under the hand and while pinned. One button gap from the card
/// button; a bar narrower than GOLEM_PIN_MIN_BAR has none.
inline constexpr int GOLEM_PIN_MIN_BAR = 190;
inline float golemPinX(double barWidth, float scale) {
    return golemCardX(barWidth, scale) - (GOLEM_CARD_SIZE + GOLEM_BUTTON_PADDING) * scale;
}

/// BACK AND FORWARD, on the webapps only (Max, 2026-10-12: *"i want a back and
/// a foward buttons on the titlebars only on the webapps"*). A webapp is a
/// page with no browser around it (`webapp-<slug>`, Seam's Taskbar Tabs
/// window), so the bar is the one place its history can be reached by hand.
/// Two more spots after the three discs, GOLEM_NAV_LEAD further in so they
/// read as their own pair. The chevron alone, big, and NOTHING behind it:
/// grey at rest, the bar's full ink — black on a light bar, white on a dark
/// one — under the hand (Max, 2026-10-12, after always-there discs and then
/// hover discs: *"i dont like it, lets get rid of the hover circles, make
/// the arrows grey and hover turn them on black or white depending on the
/// title bar color"*). A press sends the window the browser's own keys
/// (Alt+Left / Alt+Right). A bar narrower than GOLEM_NAV_MIN_BAR has none.
///
/// SEAM'S OWN BUTTONS (Max, 2026-10-14: *"los quiero fijos, que estén grises
/// cuando no se pueden usar, y el icono que sea el mismo que usa SEAM… idénticos
/// en look and feel a los botones de atrás y adelante de SEAM"*), replacing the
/// chevrons that came and went with the history. Both are ALWAYS there; one
/// with nowhere to go is Seam's disabled button — its arrow at 0.4 of the ink,
/// no hover, a press does nothing. The arrow is Firefox's Proton back.svg
/// (`golemNavArrow`), 16 px as in Seam's toolbar; under the hand the square of
/// Seam's toolbar buttons comes up behind it — the ink at 17 %, 30 % while
/// pressed — and the button acts on the RELEASE, over itself, as Seam's does.
/// Seam's square is 28 px with 8 px corners on a 40 px toolbar; the bar is 25,
/// so the square is GOLEM_NAV_BOX with the same share of corner.
inline constexpr int    GOLEM_NAV_MIN_BAR       = 240;
inline constexpr float  GOLEM_NAV_ICON          = 16.F;  // Seam's toolbar icon
inline constexpr float  GOLEM_NAV_BOX           = 22.F;  // the hover square
inline constexpr float  GOLEM_NAV_RADIUS        = 6.F;   // 8 of 28, at 22
inline constexpr float  GOLEM_NAV_SPACE         = 3.F;   // between the two squares
inline constexpr float  GOLEM_NAV_LEAD          = 10.F;  // from the last disc's edge to the first square
inline constexpr float  GOLEM_NAV_DISABLED      = 0.4F;  // --toolbarbutton-opacity-disabled
inline constexpr float  GOLEM_NAV_HOVER_FILL    = 0.17F; // --toolbarbutton-background-color-hover
inline constexpr float  GOLEM_NAV_ACTIVE_FILL   = 0.30F; // --toolbarbutton-background-color-active
/// `navMask` bit saying the window HAS the pair (bits 0 and 1 say which of
/// them can be used).
inline constexpr int    GOLEM_NAV_SHOWN = 4;
/// THE TRANSLATE BUTTON (Max, 2026-10-29: *"i want it, maybe on the title bar?"*): a
/// third square after forward, on a webapp's bar only while its page can be translated —
/// Seam's fourth number in `seam/nav`: 1, the page is in a language other than the
/// owner's (GOLEM_NAV_TRANSLATE); 2, it is translated (GOLEM_NAV_TRANSLATED). The icon is
/// Firefox's own translations.svg (`golemTranslateIcon`), Seam's button in its address
/// bar, which a webapp hides; a press sends Ctrl+Alt+Shift+T, Seam's key for it (translate
/// into the owner's language, or back as it was). While translated its square stays up
/// (the hover's ink), a button that is on.
inline constexpr int    GOLEM_NAV_TRANSLATE  = 8;
inline constexpr int    GOLEM_NAV_TRANSLATED = 16;
/// How many nav squares a window's bar has: the pair, and the translate one when its page
/// can be translated or is.
inline int golemNavCount(int navMask) {
    return (navMask & (GOLEM_NAV_TRANSLATE | GOLEM_NAV_TRANSLATED)) ? 3 : 2;
}
/// Whether the `i`th nav square can be pressed (0 back, 1 forward: Seam's history; 2
/// translate: there only when it can).
inline bool golemNavCan(int navMask, int i) {
    return i < 2 ? ((navMask >> i) & 1) != 0 : (navMask & (GOLEM_NAV_TRANSLATE | GOLEM_NAV_TRANSLATED)) != 0;
}
/// The `i`th nav square's left edge (0 = back, 1 = forward; 2 = one past the
/// pair, which is where the title's room starts), after `count` discs.
inline float golemNavX(size_t count, int i, float scale) {
    return (golemButtonX(count, 1.F) - GOLEM_BUTTON_PADDING + GOLEM_NAV_LEAD + i * (GOLEM_NAV_BOX + GOLEM_NAV_SPACE)) * scale;
}
/// Which spot back and forward take. They go with the discs; at the right of
/// the bar the spots run from the discs LEFTWARD, so the two swap — back stays
/// left of forward, where its arrow points. Translate keeps the far spot. Its
/// own inverse.
inline int golemNavSlot(int i) {
    return g_barOptions.right && i < 2 ? 1 - i : i;
}

/// What a bar-local logical point is ON: a button (by index), one of the two
/// corner resize grips, the strip, or nothing. THE one map for the hand, the
/// hover lift and the press. Order matters and is the design:
///  · the right grip is the last GOLEM_BAR_CORNER_GRAB px, full height;
///  · the LEFT grip shares the corner with the red button (Max, 2026-09-27:
///    *"i want to resize also on the buttons corner"*): within the first
///    GOLEM_BAR_CORNER_GRAB px, the red DISC itself (its circle, one px
///    generous) is the button and everything around it — the rounded corner,
///    the column to its left, the air above and below it — is the grip. A
///    near miss on close therefore resizes instead of closing, which is the
///    safer miss;
///  · otherwise the button columns (`golemButtonColumn`), then the strip.
struct SGolemBarZone {
    enum eKind : uint8_t { NONE = 0, STRIP, BUTTON, CORNER_LEFT, CORNER_RIGHT, CARD, NAV, PIN } kind = NONE;
    int button = -1; // for BUTTON; for NAV, 0 = back, 1 = forward, 2 = translate
};
/// `pin`: the window can be pinned (a floating one) — a window in the layout
/// has no pin button. With the discs at the RIGHT (`g_barOptions.right`) the
/// map is the same one, read on the pointer's mirror image (`golemSideX`);
/// only the two corner grips are then named for the side they really are on.
inline SGolemBarZone golemBarZoneAsMade(const Vector2D& p, size_t count, double barWidth, double barHeight, float border, int navMask, bool pin);
inline SGolemBarZone golemBarZone(const Vector2D& p, size_t count, double barWidth, double barHeight, float border, int navMask = 0, bool pin = true) {
    if (p.x < 0 || p.y < 0 || p.x >= barWidth || p.y >= barHeight)
        return {};
    if (!g_barOptions.right)
        return golemBarZoneAsMade(p, count, barWidth, barHeight, border, navMask, pin);
    auto zone = golemBarZoneAsMade({std::clamp(barWidth - p.x, 0.0, std::nextafter(barWidth, 0.0)), p.y}, count, barWidth, barHeight, border, navMask, pin);
    if (zone.kind == SGolemBarZone::CORNER_LEFT)
        zone.kind = SGolemBarZone::CORNER_RIGHT;
    else if (zone.kind == SGolemBarZone::CORNER_RIGHT)
        zone.kind = SGolemBarZone::CORNER_LEFT;
    return zone;
}
inline SGolemBarZone golemBarZoneAsMade(const Vector2D& p, size_t count, double barWidth, double barHeight, float border, int navMask, bool pin) {
    // The card button's disc (one px generous), ahead of the grip it shares
    // the corner with.
    if (barWidth >= GOLEM_CARD_MIN_BAR) {
        const double cx = golemCardX(barWidth, 1.F) + GOLEM_CARD_SIZE / 2.0, cy = golemButtonY(barHeight, border, GOLEM_CARD_SIZE) + GOLEM_CARD_SIZE / 2.0;
        const double r  = GOLEM_CARD_SIZE / 2.0 + 1.0;
        if ((p.x - cx) * (p.x - cx) + (p.y - cy) * (p.y - cy) <= r * r)
            return {SGolemBarZone::CARD, -1};
    }
    if (p.x >= barWidth - GOLEM_BAR_CORNER_GRAB)
        return {SGolemBarZone::CORNER_RIGHT, -1};
    // The pin button: a full-height column, its glyph plus half the gap on
    // either side.
    if (pin && barWidth >= GOLEM_PIN_MIN_BAR) {
        const double x0 = golemPinX(barWidth, 1.F) - GOLEM_BUTTON_PADDING / 2.0;
        if (p.x >= x0 && p.x < x0 + GOLEM_CARD_SIZE + GOLEM_BUTTON_PADDING)
            return {SGolemBarZone::PIN, -1};
    }
    const int col = golemButtonColumn(p, count, barHeight);
    if (col == 0 && p.x < GOLEM_BAR_CORNER_GRAB) {
        const double cx = golemButtonX(0, 1.F) + GOLEM_BUTTON_SIZE / 2.0, cy = golemButtonY(barHeight, border, GOLEM_BUTTON_SIZE) + GOLEM_BUTTON_SIZE / 2.0;
        const double r  = GOLEM_BUTTON_SIZE / 2.0 + 1.0;
        if ((p.x - cx) * (p.x - cx) + (p.y - cy) * (p.y - cy) > r * r)
            return {SGolemBarZone::CORNER_LEFT, -1};
    }
    if (col >= 0)
        return {SGolemBarZone::BUTTON, static_cast<int>(golemButtonSlot(static_cast<size_t>(col), count))};
    // Back and forward: full-height columns, the square plus half the space
    // on either side — BOTH whenever the window has them (`GOLEM_NAV_SHOWN`),
    // a disabled one included: its spot is a dead button, not the strip.
    if ((navMask & GOLEM_NAV_SHOWN) && barWidth >= GOLEM_NAV_MIN_BAR) {
        const double half = GOLEM_NAV_SPACE / 2.0;
        for (int i = 0; i < golemNavCount(navMask); ++i) {
            const double x0 = golemNavX(count, i, 1.F) - half;
            if (p.x >= x0 && p.x < x0 + GOLEM_NAV_BOX + GOLEM_NAV_SPACE)
                return {SGolemBarZone::NAV, golemNavSlot(i)};
        }
    }
    return {SGolemBarZone::STRIP, -1};
}

/// THE BROWSER'S CORNER GRIPS (Max, 2026-10-04: *"make the resize also work on seam, as
/// any other window"*). Seam floats BARE — no bar, its own traffic lights in its
/// toolbar — so the top corners every other float is resized by were plain browser
/// chrome there. (Hyprland ignores a client's own xdg resize request, and its mouse
/// resize can only be started from inside the compositor: Seam cannot do this itself.)
/// The same grips, on the window's OWN top strip (the bar's height, measured from the
/// window's surface): the left one is the first GOLEM_BAR_CORNER_GRAB px around the red
/// disc — whose circle, one px generous, stays the browser's; its centre is where
/// golem-chrome.js draws it (6 + 8, 7 + 8 from the surface) — and the right one only
/// the last GOLEM_BARE_RIGHT_GRAB px: Seam's tab-overview button ends 6px from the edge
/// and must stay whole. Everything else in the strip is the browser's (NONE).
inline constexpr double GOLEM_BARE_DISC_CX    = 14.0;
inline constexpr double GOLEM_BARE_DISC_CY    = 15.0;
inline constexpr int    GOLEM_BARE_RIGHT_GRAB = 6;
inline SGolemBarZone golemBareZone(const Vector2D& p, double winWidth) {
    if (p.x < 0 || p.y < 0 || p.x >= winWidth || p.y >= GOLEM_BAR_HEIGHT)
        return {};
    if (p.x >= winWidth - GOLEM_BARE_RIGHT_GRAB)
        return {SGolemBarZone::CORNER_RIGHT, -1};
    if (p.x < GOLEM_BAR_CORNER_GRAB - 1) { // 20 from the OUTER corner; the browser wears a 1px border
        const double r = GOLEM_BUTTON_SIZE / 2.0 + 1.0;
        if ((p.x - GOLEM_BARE_DISC_CX) * (p.x - GOLEM_BARE_DISC_CX) + (p.y - GOLEM_BARE_DISC_CY) * (p.y - GOLEM_BARE_DISC_CY) > r * r)
            return {SGolemBarZone::CORNER_LEFT, -1};
    }
    return {};
}

/// THE HAIRLINE: a faint border around the whole card — bar and content as
/// one rounded shape (Max, 2026-09-27: *"i want a border around the floating
/// windows (the same border that beam (the browser) have"*). 1 logical px (2
/// device px at Golem's 1.6×). Drawn by the bar with the compositor's own
/// border shader around the card box, because a Hyprland border wraps only
/// the content and would cut a line across the seam.
///
/// Its colour is the standard's `line` (design standard 0.1, D5 + D12): the
/// bar's ink at 12 % — white on a dark strip, black on a light one, by the
/// strip's own light/dark judgement (`inkOn`) — and the same with or without
/// focus. It was Beam's fixed white, ~9 % focused / ~4 % unfocused, which
/// vanished on a light window.
inline constexpr float GOLEM_CARD_HAIRLINE_A  = 0.12F;
inline constexpr int   GOLEM_CARD_HAIRLINE_PX = 1;

/// How far a hovered button's disc lifts toward white, 0..1. Strong enough to
/// answer the hand at a glance, weak enough that the disc keeps its identity —
/// the red stays red, the peach stays peach.
inline constexpr float GOLEM_BUTTON_HOVER_LIFT = 0.44F; // 0.22 → 0.24 → 0.44, from the mockup
/// How much a hovered disc grows, about its centre (Max, 2026-09-26: *"scale
/// the disk at hover at 1.03"*). The glyph keeps its whole-pixel geometry on
/// the same centre; only the disc breathes.
inline constexpr double GOLEM_BUTTON_HOVER_SCALE = 1.03;
/// THE ROW WITHOUT COLOURS (Max, 2026-11-18: *"colores (semáforo) = on/off"*,
/// `g_barOptions.colors` off): the three discs in the bar's own ink — dark on
/// a light bar, light on a dark one, as the arrows and the pin are — at this
/// much of it, deeper under the hand; their glyphs in the ink itself.
inline constexpr float GOLEM_BUTTON_MONO_FILL  = 0.14F;
inline constexpr float GOLEM_BUTTON_MONO_HOVER = 0.28F;
inline constexpr float GOLEM_BUTTON_MONO_INK   = 0.85F;

/// Whether `w` wears a bar now (the bar's own decision, `barWanted`, asked
/// without waiting for its next frame): floats and/or tiles as the owner
/// chose, never the browser nor the window on the stage.
bool golemBarWanted(PHLWINDOW w);

/// The cursor-hint settle timer's lifecycle — called from `Bars::init` and
/// `Bars::shutdown`. Defined in golemBar.cpp beside the state it re-asserts.
void golemBarCursorTimerInit();
void golemBarCursorTimerDrop();

/// The colour sampler's tick — same lifecycle. Every 100ms it re-samples the
/// windows whose surfaces committed since their bar last looked.
void golemBarSampleTimerInit();
void golemBarSampleTimerDrop();
void golemNavWatchInit();
void golemNavWatchDrop();
void golemNavForget(PHLWINDOW w);
void golemUnpin(PHLWINDOW w); // the minimize unpins first (main.cpp)
void golemPin(PHLWINDOW w);   // …and the map pins back what it unpinned (main.cpp)

/// The resize hand: while ANY resize drag runs — from the bar's corner grip
/// or from a window edge — the pointer is the closed hand, held by the same
/// three-layer machinery the bar's own shapes use (Max, 2026-09-27: *"i like
/// the close hand on resizing. make it happen everywhere else when i
/// resize"*). Hyprland's own edge resize keeps its directional arrow; this
/// outranks it for the length of the drag and lets go on release.
void golemResizeHandInit();
void golemResizeHandDrop();

/// Free the strip's solid-colour texture (the blurred draw's source) — a GL
/// resource that must not outlive the plugin. Called from `Bars::shutdown`.
void golemBarSolidTexDrop();

class CGolemBar : public IHyprWindowDecoration {
  public:
    CGolemBar(PHLWINDOW);
    virtual ~CGolemBar();

    /// The browser's border, set again once the bar knows itself (bars.cpp,
    /// right after `m_self`): its own definition is with the private ones.
    void     syncFirefoxBorderNow() {
        syncFirefoxBorder();
    }

    virtual SDecorationPositioningInfo getPositioningInfo();
    virtual void                       onPositioningReply(const SDecorationPositioningReply& reply);
    virtual void                       draw(PHLMONITOR, float const& a);
    virtual eDecorationType            getDecorationType();
    virtual void                       updateWindow(PHLWINDOW);
    virtual void                       damageEntire();
    virtual eDecorationLayer           getDecorationLayer();
    virtual uint64_t                   getDecorationFlags();
    virtual std::string                getDisplayName();


    /// How far below the strip the notch fill reaches (logical px). Public
    /// because the pass element's occlusion box must cover the fill too.
    double       notchDepth();

    /// The whole CARD — bar plus window content — in global logical px: what
    /// the hairline wraps, so the pass element's box and `damageEntire` cover
    /// its outline on every side, not only the strip.
    CBox         cardBoxGlobal();

    /// Jump the bar's colour to where the window's focus state says it is
    /// going (no fade) — the overview settles a clicked window's look under
    /// its cover so the landing shows it already focused.
    void         settleColor();

    /// The bar's sticky input flags, or "" when none is set (see Bars::debugState).
    std::string  debugLine() const;

    /// Re-sample the window if its surface committed since the last look
    /// (event loop only — it renders; the sampler's timer calls this). Applies
    /// the result through `syncFloatTint` when the colour actually moved.
    void         syncSample();

    /// The card is on (or off) for this window: the button's look. Told by
    /// waverunner, which owns the answer (`Bars::setCard`).
    void         setCard(bool on);
    /// Seam said a webapp's history changed (see `navMask`).
    void         navChanged();
    /// The owner's choice of bars changed (`g_barOptions`): shown or not on
    /// this window, and the row drawn again on its side, in its colours.
    void         optionsChanged();
    PHLWINDOW    window() { return m_pWindow.lock(); }

    WP<CGolemBar> m_self;

  private:
    PHLWINDOWREF         m_pWindow;
    CBox                 m_bAssignedBox;

    /// Hidden unless the window wears a bar (`barWanted`: as made, the floating
    /// windows; the owner's choice, `g_barOptions`). Upstream drove this from a
    /// `hyprbars:no_bar` window rule; Golem asks the window itself.
    bool                 m_hidden         = true;

    /// The centred title texture, and the state it was rendered from: the
    /// title, the ink it was set in, and the bar width that capped it. Any of
    /// the three changing re-renders it; nothing else does. `m_lastInk` is
    /// the bar's ink (the glyphs, the arrows, the pin use it); the title is
    /// set in `m_lastTitleInk` — the same ink, or `ink-secondary` while the
    /// window has no focus (D10).
    SP<Render::ITexture> m_pTextTex;
    std::string          m_szLastTitle;
    CHyprColor           m_lastInk      = CHyprColor{0ULL};
    CHyprColor           m_lastTitleInk = CHyprColor{0ULL};
    int                  m_lastBarW = -1;
    int                  m_lastNavCount = 2; // the nav squares the title made room for (the translate one comes and goes)

    PHLANIMVAR<CHyprColor> m_cRealBarColor;

    /// True while this window carries our translucent-frame override.
    bool                       m_tinted = false;

    /// The window's sampled top-edge colour (sRGB 0..1), once one has landed.
    /// Until then the bar wears the daemon's border gradient, as before.
    bool                       m_hasSample   = false;
    float                      m_sample[4]   = {0.F, 0.F, 0.F, 1.F}; // sRGB + the content's mean alpha
    /// Set by the surface's commit listener; cleared when the sampler looks.
    bool                       m_sampleDirty = true;
    int                        m_sampleRetries = 0;
    std::chrono::steady_clock::time_point m_lastSample{};
    CHyprSignalListener        m_commitListener;
    /// The window's SUBSURFACES commit too, and a browser paints the page (what
    /// sits under the seam) into one of its own: those commits never reach the
    /// main surface's signal. One listener per subsurface, re-walked when the
    /// tree grows (on the sampler's tick, never inside a signal's emission).
    std::vector<CHyprSignalListener> m_subCommitListeners;
    CHyprSignalListener        m_newSubListener;
    bool                       m_resubscribe = false;
    void                       listenSubsurfaces();

    /// The tinted gradients as last applied. Kept so the tint is re-pushed
    /// ONLY when the colours actually change — the daemon's screen-following
    /// pass rewrites the config gradients, and re-applying every frame would
    /// restart the border's colour animation every frame and never settle.
    Config::CGradientValueData m_tintActive, m_tintInactive;

    /// Give a FLOATING window a translucent frame, or hand its own colours
    /// back. Reads the live `general:col.*_border` gradients — the very ones
    /// the desktop draws from, including whatever waverunner pushed a moment
    /// ago — scales their alpha by [`GOLEM_FLOAT_ALPHA`] and sets the result
    /// as a per-window override, so the tint follows the colour pass instead
    /// of freezing a snapshot of it.
    void     syncFloatTint();

    /// Firefox floats with a real (thin, config-set 1px) border rather than the
    /// bar-as-frame the other floats get. Mute that border to a faint fixed
    /// hairline so it reads subtle (Max, 2026-09-17: "subtler") — a FIXED
    /// low-alpha colour, not the shell's dynamic border, so it stays quiet
    /// whatever screen-matched colour the borders take. Touches colour only; the
    /// 1px size is the `firefox-subtle-border` window rule's. Set once at map;
    /// unset by the same `m_tinted` teardown as the float tint.
    void     syncFirefoxBorder();

    /// The pending deferred `updateDecorationValues()`, as a cancellable lock:
    /// destroyed with the bar, so the callback can never outlive it (or the
    /// plugin). Also the coalescing — while it exists, no second one queues.
    UP<SEventLoopDoLaterLock> m_refreshLock;

    /// Apply the overrides on the event loop, never inline — see the note on
    /// the definition. Public-ish only to the class; the lambda re-locks
    /// `m_self`, so a bar destroyed before it runs is a no-op.
    void     refreshDecorationsLater();

    /// Re-read whether this window is floating, and tell the positioner when
    /// the answer changes — a bar that appears or disappears changes how much
    /// space the window has.
    void     syncHidden();

    /// Keep the compositor's `square-top` tag in step with the bar: on while
    /// the bar shows, off the moment it hides (see `windowSquareTop`).
    void     syncSquareTop();

    Vector2D cursorRelativeToBar();

    void     renderPass(PHLMONITOR, float const& a);
    void     renderBarTitle(const Vector2D& bufferSize, const float scale);
    void     renderBarButtons(CBox* barBox, const float scale, const float a);
    void     renderBarButtonsText(CBox* barBox, const float scale, const float a);
    void     damageOnButtonHover();
    /// The window's top border in logical px (see `golemButtonY`).
    float    borderBelow();

    /// Where the pointer stands on this bar. Feeds the cursor hint: the strip
    /// is draggable (open hand), a button is pressable (index finger).
    enum eBarHover : uint8_t {
        HOVER_NONE = 0,
        HOVER_STRIP,
        HOVER_BUTTON,
        HOVER_CORNER_LEFT,  // the top-left resize grip (GOLEM_BAR_CORNER_GRAB, minus the red disc)
        HOVER_CORNER_RIGHT, // the top-right resize grip
        HOVER_DEAD,         // a back/forward with nowhere to go: the plain arrow, as on Seam's disabled button
    };
    eBarHover hoverZone();

    /// Give the pointer its arrow back, if this bar is the one holding it.
    void     releaseCursorIfOwner();
    /// The same from inside a frame (`draw`): deferred, never on the spot.
    void     releaseCursorIfOwnerLater();

    bool     inputIsValid();
    /// The browser floating bare: no bar, but its top corners are still grips
    /// (`golemBareZone`). False for every window that wears (or could wear) a bar.
    bool     bare();
    Vector2D cursorRelativeToWindow();
    void     onMouseButton(Event::SCallbackInfo& info, IPointer::SButtonEvent e);
    void     onMouseMove(Vector2D coords);
    /// A scroll on the bar slides this window's card sideways (Max,
    /// 2026-10-08: *"i want to move it by scrolling on the bar"*) — only while
    /// the card is on for the window; any other scroll passes untouched.
    void     onMouseAxis(Event::SCallbackInfo& info, IPointer::SAxisEvent e);

    /// End any press/drag/pointer-hint this bar holds — the overview or the
    /// spread has taken the screen, and their cards own the pointer now.
    void     standDown();

    void     handleDownEvent(Event::SCallbackInfo& info, uint32_t button);
    void     handleUpEvent(Event::SCallbackInfo& info, uint32_t button, bool valid);
    void     handleMovement();
    bool     doButtonPress(Vector2D COORDS);

    CBox     assignedBoxGlobal();

    CHyprSignalListener m_pMouseButtonCallback;
    CHyprSignalListener m_pMouseMoveCallback;
    CHyprSignalListener m_pMouseAxisCallback;

    bool                m_bDraggingThis  = false;
    bool                m_bDragPending   = false;
    bool                m_bResizeFromCorner = false; // the pending/running drag is a RESIZE (pressed on the corner grip)
    bool                m_bCancelledDown = false; // the current press is OURS (the compositor never saw it)
    uint32_t            m_pressedButton  = 0;     // …and which button, so only ITS release is paired with it
    int                 m_ffFloatSignal  = -1;    // the browser float signal as last written by THIS bar

    /// Hover state per button, as a bitfield.
    unsigned int m_iButtonHoverState = 0;
    /// The card button: on for this window, and under the pointer.
    bool         m_cardOn    = false;
    bool         m_cardHover = false;
    bool         m_pinHover  = false; // the pin button, under the pointer (its state is the window's own `m_pinned`)
    /// Back and forward (webapps only — `hasNav`): which one is under the
    /// pointer (-1 = neither), and their glyphs in this bar's ink.
    bool                 hasNav();
    /// The window can be pinned — it floats — so its bar has the pin button.
    bool                 pinShown();
    int                  navMask(); // bit 0 back, bit 1 forward can be used; GOLEM_NAV_SHOWN the pair is there
    int                  m_navDown = -1; // the nav button held down (it acts on the release over itself)
    int                  m_navHover = -1;
    SP<Render::ITexture> m_navTex[3]; // back, forward, translate
    /// The × of the row WITHOUT COLOURS (`g_barOptions.colors` off), set in the
    /// bar's own ink — the shared one is in the red disc's — and where its ink
    /// sits in it; re-made when the ink flips or the scale changes.
    SP<Render::ITexture> m_monoTex;
    CHyprColor           m_monoInk;
    float                m_monoScale = 0.F;
    Vector2D             m_monoInkOffset;
    CHyprColor           m_navInk;
    float                m_navScale = 0.F;

    size_t       getVisibleButtonCount(const Vector2D& bufferSize, const float scale);

    friend class CBarPassElement;
};
