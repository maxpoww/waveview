// Pull in the standard headers Hyprland includes transitively BEFORE the
// private/public hack below, so their include guards are already set and the
// macro can't rewrite libstdc++ access specifiers.
#include <algorithm>
#include <array>
#include <any>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstring>
#include <format>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <unistd.h>
#include <vector>
#include <unordered_map>
#include <unordered_set>

// beginRender()/renderWorkspace() are protected on IHyprRenderer; capturing
// workspace thumbnails needs them. Same hack the official hyprexpo plugin uses —
// must wrap every Hyprland header (they pull Renderer.hpp transitively).
#define private   public
#define protected public
#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/desktop/view/Window.hpp>
#include <hyprland/src/desktop/Workspace.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/helpers/cm/ColorManagement.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Framebuffer.hpp>
#include <hyprland/src/render/pass/RectPassElement.hpp>
#include <hyprland/src/render/pass/TexPassElement.hpp>
#include <hyprland/src/render/pass/BorderPassElement.hpp>
#include <hyprland/src/protocols/core/Compositor.hpp>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/managers/XWaylandManager.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/managers/animation/DesktopAnimationManager.hpp>
#include <hyprland/src/managers/animation/AnimationManager.hpp> // g_pAnimationManager: the windows' `easy` spring (syncEasySpring)
#include <hyprland/src/managers/eventLoop/EventLoopManager.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopTimer.hpp>
#include <hyprland/src/layout/LayoutManager.hpp>
#include <hyprland/src/layout/target/Target.hpp>
#include <hyprland/src/layout/space/Space.hpp>
#include <hyprland/src/managers/CursorManager.hpp>
#include <hyprland/src/managers/KeybindManager.hpp>
#include <hyprland/src/managers/SeatManager.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/devices/IKeyboard.hpp>
#include <hyprland/src/devices/IPointer.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/config/shared/workspace/WorkspaceRuleManager.hpp>
#include <hyprland/src/helpers/Color.hpp>
#include <hyprland/src/helpers/time/Time.hpp>
#undef private
#undef protected

// Golem's titlebars for floating windows (a stripped fork of hyprbars).
#include "hyprbars/bars.hpp"
#include "hyprbars/golemBar.hpp" // GOLEM_BAR_HEIGHT: the spread's cards carry their bars

extern "C" {
#include <lua.h>
}

// ---- Rust brain (FFI) --------------------------------------------------------
struct Rect {
    double x, y, w, h;
};
extern "C" {
const char* waveview_hello();
int         waveview_workspace_tiles(double mw, double mh, double top, double gap, double outer, Rect* out);
int         waveview_tile_for_workspace(int64_t ws_id);
void        waveview_map_window(double tx, double ty, double tw, double th, double mon_x, double mon_y, double mon_w,
                                double mon_h, double wx, double wy, double ww, double wh, Rect* out);
int         waveview_needs_spread(const Rect* wins, int n);
int         waveview_spread_layout(const Rect* wins, int n, double ax, double ay, double aw, double ah, double gap,
                                   Rect* out);
}

// The desk grid: 3 columns, in PAGES of 3 rows stacked downward; the rows
// below the page shown scroll into view. ONE grid for every screen (Max,
// 2026-12-05: "todas en la misma pagina y que se vayan apilando en nuevas
// paginas (hacia abajo) sin importar la pantalla"): desks 1..9 are page 1,
// 10..18 page 2, and so on; a page appears below when the last one fills
// (`pageCount`). Must match the brain's N_TILES.
static constexpr int TILES_PER_PAGE = 9;
static constexpr int MAX_PAGES      = 6;
static constexpr int N_TILES        = TILES_PER_PAGE * MAX_PAGES;
using TileMask                      = uint64_t; // one bit a tile
static_assert(N_TILES <= 64, "a tile mask is 64 bits");
static constexpr TileMask ALL_TILES = N_TILES == 64 ? ~TileMask{0} : (TileMask{1} << N_TILES) - 1;

// The mockup-blessed design (Max, ~/overview-mockup settings 2026-08-30),
// all in LOGICAL px (scaled to draw space at use): bare wallpaper (no tile
// cards / dim / numbers), breathing margins, soft corners, and in-tile
// window gaps ~3x their literal miniature (solo windows stay full-bleed —
// smart gaps).
static constexpr double DSN_GAP        = 20.0; // between tiles
// The SPREAD (level 1 of the reveal ladder — see the spread section below):
// minimum air between spread cards, and the margin the cards keep from the
// usable area's edges. Logical px, like everything designed.
static constexpr double DSN_SPREAD_GAP    = 24.0;
static constexpr double DSN_SPREAD_MARGIN = 16.0;
static constexpr double DSN_OUTER      = 35.0; // side + bottom margins
static constexpr double DSN_TOP_GAP    = 12.0; // below the bar
// Corners: the overview's own radii are gone — the minis (and the drag ghost,
// the rings, the minimize's flight) wear THE WINDOWS' CURVE, read from
// Hyprland (`windowCurve()`, below; design standard 0.1, D1: everything big
// and loose wears the window's curve). They were 20 (minis) and 28 (a tile
// "hover/drop frame" constant no frame used any more).
static constexpr double DSN_WIN_GAP    = 0.028; // in-tile gap, fraction of tile
// The family the overview's words are set in — the standard's sans (design
// standard 0.1, D2), the same list as the title bars' `GOLEM_BAR_FONT`: a
// system without Inter falls back to the generic sans.
static constexpr const char* DSN_FONT = "Inter, Sans";
// Overview borders mirror the DESKTOP's window borders — same thickness on
// every window regardless of its size, per Max. The desktop's border is no
// longer a fixed amber: waverunner pushes `general:col.active_border` as a
// live gradient of the screen's own sampled colours, so the overview reads
// THAT (see borderGradient(true)) rather than a baked constant, and the two
// can never drift (Max, 2026-09-11: "the overview tiles border ... match
// dynamically too"). The constant stays as the fallback for a compositor
// whose config read fails.
// 3 → **2**: the standard's `stroke-focus` (design standard 0.1, D12 — the
// focused window's border is 2 px; the desktop's goes 3 → 2 with it).
static constexpr double     DSN_BORDER_W = 2.0; // logical, scaled at use
// STANDARD'S OWN DEFAULT ACCENT, #ffbe98 (the Standard palette's dark accent,
// the standard's `accent` token) — used ONLY as the fallback when the live
// border gradient cannot be read (design standard 0.1, D6: one accent, the
// palette's; the fallbacks read Standard's default). Never drawn otherwise.
static const CHyprColor     STANDARD_DEFAULT_ACCENT{1.0, 0.745, 0.596, 1.0}; // #ffbe98

// The compositor's LIVE active-border gradient — the very object the desktop
// draws its own window borders from (Window.cpp reads it exactly this way),
// so the overview inherits the colours, the stop count AND the angle for
// free, including whatever waverunner pushed a moment ago.
//
// nullptr whenever the value is missing, is not a gradient, or carries no
// colours; callers then fall back to the flat STANDARD_DEFAULT_ACCENT. This runs
// inside the render hook, where a wrong colour is cosmetic but a null deref
// ends the session — hence a check at every step rather than a bare cast.
// Not static: Golem's titlebars (src/hyprbars/) read it too, to tint a
// floating window's frame from the same live colours. The `m_p` guard needs
// the privates-opening hack at the top of this file, which is why the helper
// lives here rather than being copied into the bar.
Config::CGradientValueData* borderGradient(bool active) {
    static CConfigValue<Config::IComplexConfigValue> s_active("general:col.active_border");
    static CConfigValue<Config::IComplexConfigValue> s_inactive("general:col.inactive_border");
    auto&                                            slot = active ? s_active : s_inactive;
    if (!slot.good() || !slot.m_p) // ptr() dereferences m_p unconditionally
        return nullptr;
    auto* const v = slot.ptr();
    if (!v || v->getDataType() != Config::CVD_TYPE_GRADIENT)
        return nullptr;
    auto* const grad = static_cast<Config::CGradientValueData*>(v);
    return grad->m_colors.empty() ? nullptr : grad;
}

// A plain option of Hyprland's, or `fallback` when it cannot be read — the
// same guard as above: CConfigValue's operator* dereferences m_p
// unconditionally (it is protected, hence here, behind the hack).
template <typename T>
static T configOr(const CConfigValue<T>& v, T fallback) {
    if (!v.good() || !v.m_p)
        return fallback;
    return *v;
}

// THE WINDOWS' CURVE, from Hyprland's own config — ONE source (design
// standard 0.1, D1; today `decoration.rounding` 14 at `rounding_power` 3).
// Worked out exactly as CWindow::rounding() / roundingPower() do: the radius
// is the rounding scaled by power/2 ("perceived roundness consistent" — 14 at
// power 3 draws as a 21 px superellipse), the power clamped to 1..10. In
// LOGICAL px; the square-corners switch is applied where corners are drawn
// (`fitRound`, and the minimize's flight).
struct SWindowCurve {
    double radius = 0.0;
    float  power  = 2.0f;
};
static SWindowCurve windowCurve() {
    static CConfigValue<Config::INTEGER> s_rounding("decoration:rounding");
    static CConfigValue<Config::FLOAT>   s_power("decoration:rounding_power");
    const float                          raw = configOr<Config::FLOAT>(s_power, 2.0f);
    return {(double)configOr<Config::INTEGER>(s_rounding, 0) * (raw / 2.0), std::clamp(raw, 1.0f, 10.0f)};
}

// How much Hyprland dims an unfocused window's content: `dim_strength` while
// `dim_inactive` is on, else 0 — what Window.cpp itself applies. The title
// bars' unfocused strip follows it (golemBar.hpp declares it), so the dim has
// ONE value, the compositor's (design standard 0.1, D10: `dim-unfocused`).
// THE STANDARD (D13): "Reduce motion" (Controls → Accessibility) turns the
// compositor's animations off (the dock's settings.lua); the overview's own
// motions follow it — each one lands in the frame it starts (`motionDt`).
bool golemMotionOff() {
    static CConfigValue<Config::INTEGER> s_on("animations:enabled");
    return !configOr<Config::INTEGER>(s_on, 1);
}

float golemDimInactive() {
    static CConfigValue<Config::INTEGER> s_on("decoration:dim_inactive");
    static CConfigValue<Config::FLOAT>   s_strength("decoration:dim_strength");
    if (!configOr<Config::INTEGER>(s_on, 0))
        return 0.0f;
    return std::clamp(configOr<Config::FLOAT>(s_strength, 0.0f), 0.0f, 1.0f);
}


inline HANDLE              PHANDLE = nullptr;
static bool                g_active = false;
static bool                g_capturing = false; // true while rendering thumbnails, so the render hook doesn't paint the overview into them (grid-in-grid recursion)
static CHyprSignalListener g_renderListener;
static CHyprSignalListener g_keyListener;    // swallows digit/Escape presses while the overview is open (see onKey)
static CHyprSignalListener g_moveListener;   // tracks the cursor for hover/drag (see onMouseMove)
static CHyprSignalListener g_buttonListener; // left-click to pick up / drop a window (see onMouseButton)
static CHyprSignalListener g_swipeBeginListener;  // 3-finger swipe up/down toggles the overview (see onSwipe*)
static CHyprSignalListener g_swipeUpdateListener;
static CHyprSignalListener g_swipeEndListener;
static CHyprSignalListener g_axisListener; // wheel while open scrolls the 3x6 grid (see onMouseAxis)
static CHyprSignalListener g_monitorAddedListener; // a screen arrives: its page word is learned (see PAGES)
static CHyprSignalListener g_windowOpenListener; // gives each new window its (floating-only) titlebar — see src/hyprbars/
static CHyprSignalListener g_windowDestroyListener; // a window dying while MINIMIZED must leave the dock (see PLUGIN_INIT)
static CHyprSignalListener g_windowRulesListener;   // a window began or stopped floating, or became a dialog (see `noteWindowKind`)
static CHyprSignalListener g_windowPinListener;     // a pin from anywhere (the OPTIONS pin pill, a keybind) repaints the title bar's pushpin
static CHyprSignalListener g_windowTitleListener;   // a title change repaints the bar in the tile (dirty-driven capture)
// 🔬 THE SWIPE-BOUNCE HUNT (Max, 2026-09-26: *"i swipe, it shows the content of
// the next WS but lands on this one"* — twice in one night, both right after
// minimize/restore round trips; unloading this plugin made it stop, and the
// unload threw the evidence away). Every focus change WITH ITS REASON and every
// workspace activation go to the trace, next to the swipe begin/end lines, so
// the next occurrence names who pulled focus back.
static CHyprSignalListener g_focusDiagListener, g_wsDiagListener;
static SP<CEventLoopTimer> g_liveTimer; // re-arms every REFRESH_MS while open to keep thumbnails live
static SP<CEventLoopTimer> g_dragCheckTimer; // one-shot after a button event: the compositor's drag state settles around our listener
static SP<CEventLoopTimer> g_handTimer;      // one-shot: the open hand shown at press closes shortly after
// A press shows the hand OPEN for a beat, then closes it, so the grab reads
// as a hand taking hold rather than a shape swap. Deliberately longer than
// the 10ms asked for: a frame is ~16ms at 60Hz, so a 10ms open hand would be
// replaced before it was ever scanned out. This is about the shortest that
// actually renders as a beat.
static constexpr int HAND_CLOSE_MS = 90;
static void                checkResizeDrag(); // defined with the waverunner channel below
static void                checkPlaceDrag();  // ditto: a window drag ended -> window-placed
static void                noteInteraction(bool pointer); // ditto — feeds the daemon's focus-cycle frecency
static void                sendOverviewHover(PHLWINDOW w); // topbar pill follows the overview's pointer
static void                sendOverviewSize(PHLWINDOW w, bool force); // live size while resizing a thumbnail
static void                resetOverviewPill(); // forget what the pill was told (overview opened/closed)

// evdev keycodes as delivered by the input event (xkb code = evdev + 8). Digit
// row is contiguous: KEY_1..KEY_9 = 2..10, so workspace N is keycode N + 1.
static constexpr uint32_t EVDEV_ESC   = 1;
static constexpr uint32_t EVDEV_1     = 2;
static constexpr uint32_t EVDEV_9     = 10;
static constexpr uint32_t EVDEV_Q     = 16;  // KEY_Q — close the hovered window
static constexpr uint32_t EVDEV_LMETA = 125; // Super, tracked so bind combos
static constexpr uint32_t EVDEV_RMETA = 126; // pass through the key swallow
static constexpr uint32_t EVDEV_MUTE  = 113; // KEY_MUTE: the first of the control keys (see onKey)
static bool               g_superHeld = false;

static constexpr auto REFRESH_MS = std::chrono::milliseconds(150);

// One captured thumbnail per grid slot (workspaces 1..9), plus the monitor the
// snapshots belong to — thumbnails are only valid on that monitor. These full
// workspace snapshots are no longer drawn directly; they're the SOURCE pixels we
// crop individual windows out of (see captureWindows).
static SP<Render::IFramebuffer> g_fbs[N_TILES];
/// Whether a tile has been photographed since it became occupied — a collage
/// tile has no snapshot (only solos), so `g_fbs[i]` alone cannot say.
static bool                     g_tileCaptured[N_TILES] = {};
static PHLMONITORREF            g_captureMon;

// ---- SCREENS: every screen its own workspaces (Golem's hyprland.lua) ----
// A screen's workspaces are a BLOCK: the screen's default workspace rule
// names the block's first one and the other 17 follow it (the laptop's
// 1..18, a TV's 101..118). The grid shows one block at a time — its 18
// tiles are that block's workspaces — so every tile <-> workspace conversion
// goes through g_base. Without such rules every base is 0: tiles 1..18, as
// before. A block's base is read from the rules, never assumed: the config
// owns the numbering.
static int64_t g_base = 0; // the block on the grid: tile t is workspace g_base + t + 1
static int     tileFor(int64_t wsId) {
    return waveview_tile_for_workspace(wsId - g_base);
}
static int64_t wsFor(int tile) {
    return g_base + tile + 1;
}
// The base of the block whose first workspace `wsString` names, or 0.
static int64_t baseOfDefault(const std::string& wsString) {
    int64_t    id = 0;
    const auto r  = std::from_chars(wsString.data(), wsString.data() + wsString.size(), id);
    return (r.ec == std::errc{} && id >= 1) ? id - 1 : 0;
}
// Screen `m`'s own block.
static int64_t screenBase(PHLMONITOR m) {
    return m ? baseOfDefault(Config::workspaceRuleMgr()->getDefaultWorkspaceFor(m->m_name)) : 0;
}
// The block workspace `wsId` belongs to: that of the screen its rule binds
// it to, connected or not (a gone screen's workspaces keep their block).
static int64_t blockOf(int64_t wsId) {
    const auto bound = Config::workspaceRuleMgr()->getBoundMonitorStringForWS(std::to_string(wsId));
    if (bound.empty())
        return 0;
    for (const auto& r : Config::workspaceRuleMgr()->getAllWorkspaceRules())
        if (r.m_enabled && r.m_isDefault.value_or(false) && r.m_monitor == bound)
            return baseOfDefault(r.m_workspaceString);
    return 0;
}

// ---- ANOTHER SCREEN'S PAGE, SHOWN HERE ----
// The grid can show a page whose workspaces live on ANOTHER connected screen
// (the TV's, with the overview open on the laptop). They are photographed on
// THEIR screen and laid out exactly as the overview would lay them out there;
// that whole picture is then drawn here through one uniform fit (its grid
// into this screen's grid area). So every hit test, drag and drop keeps
// working in the other screen's own space, unchanged: only the pointer
// (`cursorDrawSpace`) and the drawing (`g_emitFit`) cross over.
//   g_captureMon — the screen the overview is ON: it draws and owns the pointer
//   g_layMon     — the screen whose workspaces the page shows (empty = the same)
static PHLMONITORREF g_layMon;
static PHLMONITOR    ovLay() {
    if (const auto l = g_layMon.lock(); l && l->m_enabled)
        return l;
    return g_captureMon.lock();
}
struct SFit {
    bool   on = false;
    double k = 1.0, ox = 0.0, oy = 0.0;
};
static SFit g_emitFit; // set while drawOverview draws a remote page: every box it emits goes through it
// …and moved by this while a page slides in (see THE SLIDE); zero otherwise.
static Vector2D g_emitShift;
static CBox     fitBox(const SFit& f, const CBox& b) {
    const CBox r = f.on ? CBox{b.x * f.k + f.ox, b.y * f.k + f.oy, b.w * f.k, b.h * f.k} : b;
    return CBox{r.x + g_emitShift.x, r.y + g_emitShift.y, r.w, r.h};
}
static Vector2D fitPoint(const SFit& f, const Vector2D& p) {
    return f.on ? Vector2D{p.x * f.k + f.ox, p.y * f.k + f.oy} : p;
}
static Vector2D unfitPoint(const SFit& f, const Vector2D& p) {
    return f.on ? Vector2D{(p.x - f.ox) / f.k, (p.y - f.oy) / f.k} : p;
}
static int fitRound(const SFit& f, int round) {
    // Every corner the overview and the spread draw goes through here: square
    // while the owner's windows are (Controls → Rounded corners).
    if (g_golemSquare)
        return 0;
    return f.on ? (int)std::lround(round * f.k) : round;
}

// The single wallpaper-only backdrop (no windows, no bars) drawn behind
// everything, replacing the old per-tile repeated wallpapers.
static SP<Render::IFramebuffer> g_bgFB;
// waverunner's Lighting veil (0..1, `set_veil`): how dark the wallpaper is
// made. The backdrop below is the background layer alone, so without it the
// overview showed the wallpaper in its full light (Max, 2026-10-18: "the
// darkness on the BG does not apply on overview").
static float g_veil = 0.0f;

// THE SLIDE (Max, 2026-11-12: "the animations are not great, i want to see the
// slidings between screens"). Turning to another screen's page slides: the
// page going away (photographed as it was last drawn, `g_slideFb`) leaves by
// one side while the new one, wallpaper and all, comes in from the other, as
// the screens stand (the TV right of the laptop: its page comes in from the
// right). Max, the same day: *"make the slidings look as the overview call,
// same speed, aceleration the only diference on the animation is the
// direction"* — so the slide AND the vertical flip ride the opening's own
// clock and curve (`OPEN_SECONDS`, `springOpen`: they follow its dial), with
// the opening's 60 Hz smear. The words stay; their underline travels.
static SP<Render::IFramebuffer> g_slideFb;
static float                    g_slideProg     = 1.0f; // 0..1 through the slide (1 = none)
static double                   g_slidePrevE    = 0.0;  // its eased position on the last frame (the 60 Hz smear)
static int                      g_slideDir      = 0;    // +1: the new page lies right (comes in from the right)
static int64_t                  g_slideFromBase = -1;   // the page it slides away from (its word's underline)
static bool                     g_snapshotting  = false; // drawing the page going away into `g_slideFb`
static float                    g_lastDrawP = 1.0f, g_lastDrawPl = 1.0f; // the zoom and blend last drawn
static bool                     snapshotForSlide(PHLMONITOR d);

// One cropped thumbnail per live window: just that window's pixels, sliced out of
// its workspace snapshot. Drawn as an individually rounded, shrunk rect floating
// over the wallpaper at its slot position.
struct CapWin {
    SP<Render::IFramebuffer> fb;      // the window's own cropped texture
    PHLWINDOWREF             win;     // the live window (for drag → move-to-workspace)
    Rect                     logical; // the window's TRUE box in logical layout coords — always, even on a spread tile
    Rect                     slot;    // its collage seat (spread tiles only) — the TARGET side of the layout blend.
                                      // ⚠ never overwrite `logical` with this: the landing glide interpolates
                                      // true↔slot, and with the slot on both sides it was a no-op — the windows
                                      // JUMPED to their resting point at the overlay drop (Max, 2026-09-16).
    int                      tile;    // grid slot 0..8 (its workspace)
    PHLMONITORREF            mon;     // the screen its workspace is on (SHARED DESKS: not always the map's)
    bool                     active;  // currently focused window
    bool                     spread = false; // its tile shows the collage: no seam-solving, pixels from its solo
    // THE OPEN'S REVEAL FROM THE STAGE (set by `luaRecapture` only while opening):
    // the box this window had in the picture the map opened on — the staged
    // window's maximized rect — so act 1 walks it from there instead of popping;
    // `fresh` = it was not in that picture at all (parked), so it fades in.
    Rect                     from{};
    bool                     hasFrom = false;
    bool                     fresh   = false;
    // What `fb` holds, and where the CONTENT sits in it. A bordered window
    // wholly on screen is cropped as its CARD (bar + border + content), so the
    // landing fades its chrome in from the very texture the mini samples — one
    // texture and one crop per window (the separate card texture this replaced
    // doubled both; ccca877). The mini draws the `uv` sub-rect, the chrome pass
    // draws it whole. A collage window has NO `fb`: it samples its solo (also a
    // card) the same way. A bare window (no border, or cut by the screen edge)
    // is cropped as content, uv = whole.
    bool                     cardTex = false;
    Vector2D                 uvTL{0.0, 0.0}, uvBR{1.0, 1.0};
    CBox                     blurPrev; // last frame's drawn box — the 60 Hz motion blur's other end
    CBox                     screen;  // last-drawn box in draw space (for hit-testing)
    CBox                     drawCur; // eased chase of the mapped slot — re-tiles glide at frame rate
};
// One shared ease rate for every drag chase (slot glides, ghost dims) —
// slowed from the original 14/s snap to sit closer to the desktop's
// window spring, so reactions read as motion, not as teleports.
static constexpr float PREVIEW_RATE = 9.f;
static std::vector<CapWin> g_wins;

// ---- STAGE 2 of the spread: overlapped workspaces render PRE-SPREAD inside
// their overview tiles (Max: "the WS on overview that have overlaped windows
// have to show on the overview all spreaded"). Per tile: whether it hides
// windows, and each window's collage slot. Per window on such a tile: a SOLO
// capture (rendered alone, standalone) — the workspace snapshot holds the
// OCCLUDER's pixels at a buried window's rect, so cropping it can never
// reveal what's hidden.
struct STileSpread {
    bool                                       on = false;
    std::vector<std::pair<PHLWINDOWREF, Rect>> slots; // window → its collage seat (logical, usable-area space)
};
static STileSpread g_tileSpread[N_TILES];

struct SoloCap {
    PHLWINDOWREF             win;
    SP<Render::IFramebuffer> fb; // window-sized; the true pixels, even when buried
};
static std::vector<SoloCap> g_solo;

static const Rect* tileSpreadSlot(int tile, PHLWINDOW w) {
    if (tile < 0 || tile >= N_TILES || !g_tileSpread[tile].on)
        return nullptr;
    for (auto& [ref, slot] : g_tileSpread[tile].slots)
        if (ref.lock() == w)
            return &slot;
    return nullptr;
}

static SoloCap* soloFor(PHLWINDOW w, bool create) {
    for (auto& sc : g_solo)
        if (sc.win.lock() == w)
            return &sc;
    if (!create)
        return nullptr;
    g_solo.push_back({w, nullptr});
    return &g_solo.back();
}

// Windows die; their solo textures must not linger in VRAM.
// Drop solos no collage uses any more: a dead window's, and — the map stays
// up for minutes — those of windows whose tile stopped hiding, or that moved
// tiles (a card-sized texture each, idle otherwise). Off-mask tiles keep their
// slots (computeTileSpreads), so their solos stay. Call AFTER computeTileSpreads.
static void sweepSolos() {
    std::erase_if(g_solo, [](SoloCap& sc) {
        if (const auto w = sc.win.lock())
            for (const auto& ts : g_tileSpread)
                if (ts.on)
                    for (const auto& [ref, slot] : ts.slots)
                        if (ref.lock() == w)
                            return false;
        if (sc.fb)
            sc.fb->release();
        return true;
    });
}
// The texture a window's mini draws with: its solo (a collage window) or its
// own crop. `CapWin::uv` says where the content sits in it.
static SP<Render::ITexture> capTex(const CapWin& cw) {
    if (cw.spread)
        if (const auto w = cw.win.lock())
            if (auto* sc = soloFor(w, false); sc && sc->fb)
                return sc->fb->getTexture();
    return cw.fb ? cw.fb->getTexture() : nullptr;
}

static void computeTileSpreads(PHLMONITOR m, TileMask mask, TileMask occupied); // defined with the spread machinery
static bool openHasAct1(); // defined with the zoom clock
static bool anyOutOfView(const std::vector<Rect>& boxes, PHLMONITOR m); // defined with the spread rung
static void captureSolosForTile(PHLMONITOR m, int tile, const CBox& monbox);    // ditto

// ---- Open warp ---------------------------------------------------------------
// The overview opens under your hand: the pointer lands on the thumbnail of the
// window you called it FROM, so the first gesture is already aimed at where you
// were. Without it the pointer stays wherever it was parked — usually nowhere
// near the window you just left — and every open starts with a hunt.
//
// It has to wait for the zoom to settle: a window's drawn box is only known
// after a frame is laid out (`CapWin::screen` is filled during the draw), and
// warping mid-zoom would land the pointer where the thumbnail *was* a moment
// before it slid on.
// The pointer is HIDDEN for the length of the zoom and shown again once it has
// been placed, so the move is never seen: the cursor simply is where it should
// be when the overview arrives, instead of visibly jumping across the screen
// after the tiles land (Max, 2026-09-03: "can we hide the pointer during the
// relocation?"). Every exit from the pending state must show it again — a
// hidden pointer is the worst thing to leave behind.
static PHLWINDOWREF g_warpWin;              // the window focused when we opened
static bool         g_warpPending = false;  // still owed a warp this open
static bool         g_warpLaterArmed = false; // the owed warp is queued for right after this frame
static UP<SEventLoopDoLaterLock> g_warpLaterLock;
// The other calls queued for after the frame (2.51): held by a lock each, so
// the unload can take them back — a plain doLater queued in the iteration of
// an unload ran our code after the dlclose.
static UP<SEventLoopDoLaterLock> g_closeNetLock;     // close: a gesture outlived the map
static UP<SEventLoopDoLaterLock> g_pushSettleLock;   // a push's end, out of the render pass
static UP<SEventLoopDoLaterLock> g_restoreDesksLock; // a screen plugged in: its desks back
static bool         g_warpHidCursor = false; // we are the ones hiding it
static Vector2D     g_warpFromCursor;       // where the pointer sat at open
// Deliberate pointer motion during the zoom cancels the warp: if the hand is
// already driving, yanking the cursor away is worse than not helping. But the
// whole pending window is the open's flight, during which the pointer is
// HIDDEN — nobody is aiming a pointer they cannot see. At 8 px, touchpad noise
// (finger-lift, a resting palm, the pad's own settling) cancelled gesture
// opens at random and the feature read as unreliable (Max, 2026-09-03: "it
// works sometimes, sometimes it does not"). Consistency IS the feature; the
// cancel only needs to catch a genuine flick — a hand demonstrably going
// somewhere — so the threshold is a flick, not a jitter.
static constexpr double WARP_CANCEL_SLOP = 150.0;
// …but the 3-finger swipe OPENS the overview mid-gesture, with the fingers
// still on the pad — lifting them delivers residual pointer motion that is
// part of *invoking*, not of aiming, and it was cancelling the warp every
// time (Max, 2026-09-03: "works with supr+r but not so well calling overview
// with gesture" — Super+R produces no pointer motion, the swipe does). While
// the swipe is live, and for a beat after the fingers leave, such motion
// re-baselines the cancel reference instead of cancelling.
static bool            g_swipeLive = false;
// Presses we swallowed while owning the pointer / keyboard, by code — only THOSE
// releases are ours to swallow. A press the compositor saw (before we opened,
// or on the OPTIONS strip) must reach it whole: swallowing its release leaves a
// PHANTOM HELD BUTTON in Hyprland — pointer focus pinned to one window and
// every workspace switch bouncing back to it. That is the swipe bounce of
// 2026-09-26 (the titlebars had the same hole, see golemBar.cpp); a stuck key
// is the keyboard's version.
static std::vector<uint32_t> g_ownedButtons, g_ownedKeys;
static bool ownInput(std::vector<uint32_t>& owned, uint32_t code, bool pressed) {
    const auto it = std::find(owned.begin(), owned.end(), code);
    if (pressed) {
        if (it == owned.end())
            owned.push_back(code);
        return true;
    }
    if (it == owned.end())
        return false;
    owned.erase(it);
    return true;
}
static Time::steady_tp g_swipeEndAt{};
static constexpr auto  SWIPE_SETTLE = std::chrono::milliseconds(300);

static void cursorOutsideFrame(std::function<void()> fn); // see g_inFrame: a cursor change never runs mid-frame

// Show the pointer again if the open warp hid it. Idempotent, and safe to call
// from any path that ends the pending state (warp done, cancelled, overview
// closed) — whoever gets there first restores it.
static void endWarpHide() {
    if (!g_warpHidCursor)
        return;
    g_warpHidCursor = false;
    cursorOutsideFrame([] { g_pHyprRenderer->setCursorHidden(false); });
}

// Pointer interaction, all in "draw space" (whole monitor = [0,0,transformedSize]).
// Tracked by window handle, not g_wins index — the vector is rebuilt every capture.
static PHLWINDOWREF g_hoverWin;              // window under the cursor (gets a border)
static PHLWINDOWREF g_dragWin;              // window pressed on; becomes a drag once the cursor moves past CLICK_SLOP
static Vector2D     g_dragCursor;            // current cursor in draw space (while dragging)
static Vector2D     g_pressPos;              // cursor at button-press (draw space) — to tell a click from a drag
static bool         g_dragMoved = false;     // cursor left the CLICK_SLOP radius since press → treat as a drag, not a click
static int          g_pressTile = -1;        // empty tile a press landed on (release within slop → jump), or -1
// The left button is down on the map, from the press to its release. A drag
// can only BEGIN while it is: the release's own clean-up (the screen shown
// again, the window focused) moves the pointer in software with the press
// still on record, and that motion began a second, real compositor drag
// with no button to ever end it — the window parked off-screen ("it
// disappears") or carried by the bare pointer ("stuck to the pointer")
// (Max, 2026-11-18, a window dragged from a desk the screen was not showing).
static bool         g_buttonHeld = false;
// True while our render hook runs (inside the compositor's frame). Nothing
// that can begin a drag, land a commit or turn a page may run then: those
// photograph workspaces (captureWorkspaces), and a capture nested in a frame
// clears and re-targets the render state under the frame being drawn — the
// title bar's pass element then read a dead monitor: Hyprland SEGV
// (2026-11-18, a press held as the opening zoom landed, whose warp began a
// drag from inside the frame). The live timer and real motion do that work.
static bool         g_inFrame = false;
// ⛔ Nor may the POINTER'S PICTURE change inside a frame. With a hardware
// cursor (the plane most laptops' Intel GPUs give it; the dev box draws its
// pointer in software, so it never met this) Hyprland redraws the pointer's
// picture the moment its shape changes or it is shown again — a whole
// begin/endRender of its own, which leaves the frame being drawn without its
// monitor: the next window in that frame read a dead one, Hyprland SEGV in
// CMonitor::useFP16, and the session came back at the lock screen (ASUS
// X550LC, 2026-12-13: EVERY open of the overview with a window to land on —
// the open warp dressed the pointer from inside the frame). Inside our render
// hook a shape or a show is only noted, in order, and done right after the
// frame; anywhere else at once (after anything still noted, so the order
// stays the order asked).
static std::vector<std::function<void()>> g_cursorLater;
static UP<SEventLoopDoLaterLock>         g_cursorLaterLock;
static bool                              g_cursorLaterArmed = false;
static void                              flushCursorLater() {
    g_cursorLaterArmed = false;
    auto fns           = std::move(g_cursorLater);
    g_cursorLater.clear();
    for (auto& fn : fns)
        fn();
}
static void cursorOutsideFrame(std::function<void()> fn) {
    if (!g_inFrame) {
        flushCursorLater();
        fn();
        return;
    }
    g_cursorLater.push_back(std::move(fn));
    if (g_cursorLaterArmed || !g_pEventLoopManager)
        return;
    g_cursorLaterArmed = true;
    g_cursorLaterLock  = g_pEventLoopManager->doLaterLock([] { flushCursorLater(); });
}
static void setCursorName(const std::string& name) {
    cursorOutsideFrame([name] {
        if (g_pCursorManager)
            g_pCursorManager->setCursorFromName(name);
    });
}
// Left presses swallowed while a gesture was in flight (a second pointing
// device): each one's release is swallowed too, and the button stays owned
// for the gesture's own release (one BTN_LEFT, two hands — 2026-11-18).
static int          g_extraPresses = 0;
// A press that releases within this radius (draw-space px) is a click (jump to
// the window), not a drag (move it to another workspace).
static constexpr double CLICK_SLOP = 12.0;
// BTN_LEFT (0x110) comes from linux/input-event-codes.h, pulled in transitively.

// Page-based scroll (per Max): the 3x6 grid is two PAGES of 3x3. One wheel
// notch flips a page (eased, dt-based — target set by input, position
// chases in onRender); digits 1..9 select within the current page.
static double          g_scroll       = 0.0;
static double          g_scrollTarget = 0.0;
static double          g_scrollFrom   = 0.0; // flip start position
static float           g_scrollProg   = 1.0; // 0..1 through the flip (1 = settled)
static int             g_page         = 0; // the page on show: 0 = desks 1-9, 1 = 10-18, … (`pageCount`)
static Time::steady_tp g_pageFlipAt{};     // cooldown: one notch = one flip
// THE TOUR (Max, 2026-11-12: "the scrolling on the overview to happen always
// with the same gesture that opens the overview"). Pressed again while the map
// is up, the key or the swipe that opened it goes on to the next place holding
// windows that this visit has not shown yet, and closes only when none is
// left (see `tourNext`). A place is a screen's page and its half; every place
// shown counts, however it was reached (the tour, a scroll, a word, a drag
// held at an edge), so the tour never shows one twice.
struct STourStop {
    int64_t base = 0; // the block (the screen's page)
    int     page = 0; // its page down: 0 = desks 1-9, 1 = 10-18, …
};
static std::vector<STourStop> g_toured;
static bool                   toured(int64_t base, int page) {
    return std::ranges::any_of(g_toured, [&](const STourStop& s) { return s.base == base && s.page == page; });
}
static void noteToured() {
    if (!toured(g_base, g_page))
        g_toured.push_back({g_base, g_page});
}

// How many of the grid's pages are in use (Max, 2026-12-05: "que se vayan
// apilando en nuevas paginas (hacia abajo)"): the first, every page down to
// the last one with a desk in use (a window on it, or on show on a screen),
// and one empty page more when that last one is FULL — so a new page appears
// below as the last fills, ready for what comes next. Never fewer than the
// page on show (a page emptied while you look at it stays until you leave).
static int pageCount() {
    std::array<bool, N_TILES> used{};
    for (const auto& ws : g_pCompositor->getWorkspaces()) {
        if (!ws || ws->m_isSpecialWorkspace)
            continue;
        const int t = tileFor(ws->m_id);
        if (t < 0)
            continue;
        const auto host = ws->m_monitor.lock();
        if (ws->getWindows() > 0 || (host && host->m_enabled && host->activeWorkspaceID() == ws->m_id))
            used[t] = true;
    }
    int last = 0;
    for (int t = 0; t < N_TILES; ++t)
        if (used[t])
            last = t / TILES_PER_PAGE;
    bool full = true;
    for (int t = last * TILES_PER_PAGE; t < (last + 1) * TILES_PER_PAGE; ++t)
        full = full && used[t];
    const int n = std::max(last + 1 + (full ? 1 : 0), g_page + 1);
    return std::clamp(n, 1, MAX_PAGES);
}

// The carried window's picture, for a page that does not hold the window: the
// ghost is drawn from its capture, and a page's captures are of ITS
// workspaces only. Taken from the page it leaves (`carryDragged`); kept while
// it travels on.
struct SDragCarry {
    PHLWINDOWREF             win;
    SP<Render::IFramebuffer> fb;
    Vector2D                 uvTL{0.0, 0.0}, uvBR{1.0, 1.0};
};
static SDragCarry g_dragCarry;

// A dragged window held at an edge of the map's screen (see `tickEdgeHold`).
enum eEdgeHold : uint8_t {
    EDGE_NONE,
    EDGE_LEFT,
    EDGE_RIGHT,
    EDGE_UP,
    EDGE_DOWN
};
static eEdgeHold        g_edgeHold = EDGE_NONE;
static Time::steady_tp  g_edgeHoldSince{};
// 450 → **300 ms**: the standard's `delay-intent` (design standard 0.1, D14 —
// the wait before something opens because the pointer rested on it).
static constexpr auto   EDGE_HOLD    = std::chrono::milliseconds(300);
static constexpr double EDGE_HOLD_PX = 2.0; // logical px from the screen's edge
static bool             tickEdgeHold();
// Wall-clock dt of the current frame (set in onRender), for the preview glide.
static float           g_frameDt      = 0.016f;
// A REAL compositor drag is running for the overview drag (begun at grab so
// the siblings re-tile live — no hole where the window was). Ended at drop,
// or back at home on cancel/close.
static bool            g_dragReal       = false;
static Vector2D        g_dragHomeCenter = {};
// The cursor ghost SHAPESHIFTS to preview its destination: eased dims chase
// the slot it would take (complement half / full empty view / own size),
// anchored by the grab point as a fraction of the box.
static double          g_ghostW = 0.0, g_ghostH = 0.0;
static double          g_ghostWantW = 0.0, g_ghostWantH = 0.0;
static double          g_grabFracX = 0.5, g_grabFracY = 0.5;
// Live-commit state (see the "life reaction" block before updateHoverAt).
static constexpr auto DWELL           = std::chrono::milliseconds(120);
static constexpr auto COMMIT_COOLDOWN = std::chrono::milliseconds(150);
// How long the ~20fps capture boost runs after a commit/regrab/drop: must
// cover the whole "windows" spring + settle tail (spring "easy" ≈ 700ms;
// double this when slow-mo debugging halves the spring stiffness).
static constexpr auto BOOST_MS        = std::chrono::milliseconds(700);
static Time::steady_tp g_lastCommit{};
struct LiveCommit {
    bool         active = false; // false = no target under the cursor
    int          tile   = -1;
    PHLWINDOWREF under;       // split target; empty = whole-view insert
    int          side   = -1; // quadrant side, so crossing a diagonal re-commits
};
static LiveCommit      g_commit;        // what is actually placed right now
static LiveCommit      g_pending;       // last seen hover signature
static Time::steady_tp g_pendingSince{};
static int             g_origWS = -1;   // cancel restores these
static Vector2D        g_origHome{};
static Vector2D        g_origSize{};    // …its size there (a float's)
static Vector2D        g_origMonPos{};  // …and the origin of the monitor it stood on (see `seatAtOrigin`)
static PHLMONITORREF   g_origMon;       // …that monitor
// What every screen showed when the gesture's window was picked up. A drag in
// the map does not change it, but the compositor's drag focuses the window it
// holds, and focusing a window on a workspace not on show brings that
// workspace up. So picking a window up from a workspace not shown, or landing
// it on one for a moment on the way (every live commit), left the screen on
// that workspace, empty once the window went on; and a cancel then lost the
// window's own workspace (emptied and not shown, it went) and left the window
// where it had passed. Given back as the gesture ends, however it ends
// (`reshowOrigin`); found 2026-11-12 in v2.27, made common by carrying a
// window over the tiles to an edge.
static std::vector<std::pair<PHLMONITORREF, int64_t>> g_origShown;
static bool            g_origFloating = false; // float state at gesture start
static TileMask        g_dirtyTiles   = 0;     // tiles touched since the last full capture
// The commit machinery warps the cursor (beginRealDrag / endRealDrag seed
// their drags with warps); each warp fires a SYNTHETIC motion event that
// re-entered updateHoverAt and overwrote g_dragCursor mid-commit — the
// trace showed a commit with desk=(-579,-622), an off-screen drop point,
// which is how dwindle got fed garbage (and windows came out floating).
static bool            g_busy = false;
// Every machinery function guards itself: the 2026-08-30 ws3 float leak was
// the RELEASE path running endRealDrag/placeAt unguarded — their warps fed
// back into updateHoverAt, which re-captured g_origFloating mid-machinery
// (window transiently floating) and re-entered beginRealDrag. Save/restore
// nests, so guarded functions can call each other.
struct SBusyScope {
    bool prev;
    SBusyScope() : prev(g_busy) { g_busy = true; }
    ~SBusyScope() { g_busy = prev; }
};
static Time::steady_tp g_boostUntil{};  // fast recapture while a real re-tile springs

// Mark the workspace's tile for the next partial capture; no-op off-grid.
static void markDirty(int64_t wsId) {
    if (const int t = tileFor(wsId); t >= 0)
        g_dirtyTiles |= (TileMask{1} << t);
}
// Capture at ~20fps for the next BOOST_MS — a real re-tile is springing
// and the tiles should show the actual animation.
static void boostCaptures() {
    g_boostUntil = Time::steadyNow() + BOOST_MS;
    if (g_liveTimer)
        g_liveTimer->updateTimeout(std::chrono::milliseconds(50));
}

// ---- DIRTY-DRIVEN LIVE CAPTURE ---------------------------------------------
//
// The live timer used to re-photograph EVERY occupied workspace every
// REFRESH_MS while the map was up. Measured 2026-09-26 over 2000 passes: p50
// 6 ms, p90 16 ms (a whole 60 Hz frame), p99 157 ms, growing ~1 ms per window
// — each pass a stall inside the compositor's loop, 6–7 times a second, for a
// desktop that is mostly NOT changing. Now a tile is re-photographed only when
// one of its windows changed since the last photograph:
//   · its surface COMMITTED (a per-surface listener, `watchWindowCommits`);
//   · its geometry or look changed — position, size, float/fullscreen state,
//     alpha, the dim, the border fade (`scanWindowChanges`: a small signature
//     per window compared once a tick, microseconds);
//   · it appeared, vanished, changed tile or title (bus events);
//   · the drag machinery said so (`markDirty`, as before).
// A FULL pass every `FULL_PASS_EVERY` ticks (~1 s) is the net for what none of
// those can see (the daemon's colour pass rewriting border gradients, a
// desynced subsurface). At rest nothing is captured and nothing is damaged, so
// the compositor idles; a video keeps its own tile live at the same cadence as
// before. What the thumbnails show is unchanged; only the wasted work is gone.
struct SWinSig {
    int    tile;
    double x, y, w, h;
    float  dim, border, alpha;
    bool   floating, fullscreen;
    bool   operator==(const SWinSig&) const = default;
};
static std::unordered_map<const void*, SWinSig>             g_winSigs;
static std::unordered_map<const void*, CHyprSignalListener> g_commitListeners;
static int                                                  g_ticksSinceFullPass = 0;
static constexpr int                                        FULL_PASS_EVERY      = 7;

static void watchWindowCommits(PHLWINDOW w) {
    if (!w || !w->wlSurface() || !w->wlSurface()->resource())
        return;
    PHLWINDOWREF ref = w;
    g_commitListeners[w.get()] = w->wlSurface()->resource()->m_events.commit.listen([ref] {
        if (const auto ww = ref.lock())
            markDirty(ww->workspaceID());
    });
}
static void unwatchWindow(PHLWINDOW w) {
    if (!w)
        return;
    g_commitListeners.erase(w.get());
    g_winSigs.erase(w.get());
}
// Compare every window on `m` against its last signature, refreshing the
// signatures as it goes; returns the tiles that changed (a window that moved
// tiles dirties both). Windows gone since the last scan dirty their tile.
static TileMask scanWindowChanges(PHLMONITOR m) {
    TileMask dirty = 0;
    auto     bit   = [](int t) { return t >= 0 ? (TileMask{1} << t) : TileMask{0}; };
    std::unordered_set<const void*> seen;
    for (auto& w : g_pCompositor->m_windows) {
        if (!w || !w->m_isMapped || w->isHidden() || tileFor(w->workspaceID()) < 0) // (a page's desks can be on any screen)
            continue;
        const CBox    b = w->getWindowMainSurfaceBox();
        const SWinSig sig{tileFor(w->workspaceID()), b.x, b.y, b.w, b.h, w->m_dimPercent->value(),
                          w->m_borderFadeAnimationProgress->value(), w->effectiveAlpha(), w->m_isFloating, w->isFullscreen()};
        seen.insert(w.get());
        const auto it = g_winSigs.find(w.get());
        if (it == g_winSigs.end()) {
            dirty |= bit(sig.tile);
            g_winSigs.emplace(w.get(), sig);
        } else if (!(it->second == sig)) {
            dirty |= bit(it->second.tile) | bit(sig.tile);
            it->second = sig;
        }
    }
    for (auto it = g_winSigs.begin(); it != g_winSigs.end();) {
        if (seen.contains(it->first)) {
            ++it;
            continue;
        }
        dirty |= bit(it->second.tile);
        it = g_winSigs.erase(it);
    }
    return dirty;
}
// Frame events to every workspace's clients so backgrounded apps keep producing
// frames — otherwise their thumbnails would freeze (Wayland only renders
// visible surfaces). What makes all tiles live, at the cost of keeping
// background apps awake while the overview is open. Every tick, captured or not.
static void keepClientsPainting(PHLMONITOR m) {
    for (int i = 0; i < N_TILES; ++i)
        if (const auto ws = g_pCompositor->getWorkspaceByID(wsFor(i))) {
            const auto wm = ws->m_monitor.lock();
            g_pHyprRenderer->sendFrameEventsToWorkspace(wm ? wm : m, ws, Time::steadyNow());
        }
}
// Float-leak watch (diagnosis, v0.21): every gesture end arms this; the live
// timer then compares the window's float state against what the gesture
// promised, for 3s — catching a leak that happens AFTER the synchronous
// nets ran (the only place left: every static path is netted).
static PHLWINDOWREF    g_watchWin;
static bool            g_watchFloatExpect = false;
static Time::steady_tp g_watchSince{};
// Border resize (v0.25): hovering a thumbnail's edge flips the pointer to a
// resize shape; the LEFT press then resizes instead of moving — exactly the
// desktop's resize_on_border, scaled into the tile. No drag-controller
// session and no cursor warps — resizeTarget() applies scaled deltas
// directly (dwindle adjusts ratios, floats change size), so none of the
// warp-feedback hazards of the move machinery exist here. Edges resize one
// axis (the mask zeroes the other), corners both.
static bool                g_resizing     = false;
static PHLWINDOWREF        g_resizeWin;
static Layout::eRectCorner g_resizeCorner = Layout::CORNER_NONE;
static Vector2D            g_resizeMask;  // 1/0 per axis: which deltas this zone applies
static Vector2D            g_resizeLast;  // drawn-space cursor at the last applied step
static Vector2D            g_resizeScale; // drawn px -> desktop logical px for the window's tile
// Hover side of it: the zone under the pointer, live between motions.
static PHLWINDOWREF        g_edgeWin;
static Layout::eRectCorner g_edgeCorner = Layout::CORNER_NONE;
static Vector2D            g_edgeMask;
static std::string         g_edgeShape; // resize cursor we set; empty = not ours

// Zoom animation: 0 = zoomed fully into g_zoomTile (that workspace fills the
// screen), 1 = the whole 3x3 grid at its rest layout. Opening animates 0->1,
// closing 1->0. g_zoomTile is the tile the zoom pivots on.
static float           g_anim       = 0.0f;
static float           g_animTarget = 0.0f;
static int             g_zoomTile   = 0;
static Time::steady_tp g_animLastT;
// A close held over Golem's STAGE, waiting for waverunner to rebuild the stage
// so the zoom can fly into a picture of it rather than of the bare workspace
// (see `startClose`). `g_stageCloseAt` is when the hold began — the map must
// never stay open because an answer never came.
static bool            g_stageClosePending = false;
// While true, `drawOverview` PAINTS the stage's dim over everything outside the
// staged window — the only way it can land as a step, because a capture can
// carry `dim_around` in one tile only. Set by `stage_ready` on the same frame as
// the morph; cleared at the disengage and on every open.
static bool            g_stageDimPaint     = false;
// Ask waverunner for the REAL dim once, from the first linger frame — under the
// overlay, so the desktop is already dark when it lifts and the painted dim it
// replaces is the same shape.
static bool            g_stageDimAsk       = false;
/// Must match waverunner's `hypr::STAGE_DIM` — the stage's `decoration:dim_around`.
static constexpr float GOLEM_STAGE_DIM     = 0.8f;
static Time::steady_tp g_stageCloseAt;
static constexpr auto  STAGE_CLOSE_WAIT    = std::chrono::milliseconds(400);
/// THE OPEN IS TWO ACTS — the close's, played forward (Max, 2026-09-25: *"i want
/// to see the windows spreading (if there is overlapped windows) and then i want
/// to see them get small until their resting place"*). Act 1: the tile's windows
/// spread apart at FULL SIZE (zoom held at the desktop). Act 2: the zoom shrinks
/// the arrangement into its tile. Run together (as before), the reveal happened
/// inside a shrinking picture and read as one instant blur. Act 2 joins once
/// act 1 has SHOWN a quarter of its travel (see onRender), so they hand over in
/// one breath. No overlap on the tile → no act 1, straight to the zoom.
/// Whether this open was called from the STAGE — decided at the open and held
/// through the close: the stage flips the act order (no reveal at all, the
/// tile is already at its arrangement once the real picture is in).
static bool            g_openedFromStage   = false;
/// From the stage, the map opens on a picture of the STAGE (one maximized
/// window); the real workspace only exists once waverunner has suspended the
/// stage and asked us to `recapture` (~60ms). Act 1 waits for that picture —
/// the overlay at rest IS the stage, so the wait is invisible — and gives up
/// after this long so a lost answer can never freeze the open.
static bool                  g_openHold = false;
static Time::steady_tp       g_openHoldAt;
static constexpr auto        OPEN_HOLD_MAX = std::chrono::milliseconds(250);
/// Escalated from a live level-1 spread: act 1 already happened on screen, and
/// the cards wear their bars — those fade over the zoom instead.
static bool                  g_openFromSpread = false;
/// The window a CLOSE was picked for (overview click). Like the spread's pick:
/// it was raised under the map at click time, so its mini glides home drawn
/// LAST and wearing the active ring — the landing ends on the real, focused,
/// on-top window instead of sliding home under a sibling and popping up.
static PHLWINDOWREF          g_ovPick;
/// Arrival detection for the settled chase (see drawOverview): the frame an
/// animation lands takes its final box outright. Reset at every open.
static bool                  g_ovWasSettled = false, g_ovChasing = false;
/// The open's reveal (act 1), 0..1. Reset on every open; advanced per frame in
/// `onRender` on the open's own clock (`OPEN_SECONDS`).
static float           g_openBlend         = 0.0f;
// The close's layout blend: the windows glide home from their collage seats
// WHILE the zoom carries the tile to full screen — one clock, landing together
// (Max, 2026-09-25: *"make the overview closing and the spread closing happen
// at the same time"*; the two-act close it replaced is in the history, ccca877).
static float           g_landAnim    = 0.0f; // 1 → 0 through the close's landing act
static int             g_closeLinger = 0;    // desktop-identical overlay frames held over the hand-off
// VRAM is freed on a timer tick ~450ms AFTER a close, never at the hand-off:
// releasing ~0.5GB in one synchronous burst inside the render callback could
// leave the WALLPAPER texture non-resident for one frame — the whole
// background rendered black once (THE BLINK, caught on video 2026-09-16;
// invisible on the old dark wallpaper, a flash on the new light one).
static bool g_freePending = false;

// Trackpad gesture: a 3-finger vertical swipe toggles the overview (up = open,
// down = close). Deltas accumulate over the gesture; once the dominant axis is
// vertical and past SWIPE_TRIGGER we fire once and latch until the gesture ends.
static uint32_t         g_swipeFingers = 0;
static Vector2D         g_swipeAcc;
static bool             g_swipeFired   = false;
static constexpr double SWIPE_TRIGGER  = 120.0; // accumulated px of vertical travel

// While Golem's STAGE owns the screen the same 3/4-finger swipe walks the
// border along its deck instead of changing workspace, and waverunner stages
// whatever it lands on when the fingers leave. We only report travel: how far a
// tile is, and which tile that makes, is the deck's business.
static bool             g_stageSwipe     = false; // this gesture belongs to the deck
static double           g_stageSwipeDx   = 0.0;   // total travel, positive rightward
static double           g_stageSwipeSent = 0.0;   // travel at the last message
// Travel between messages. Finer than the deck's own per-tile distance so the
// border never lags a tile behind the fingers, coarse enough that a long swipe
// is a dozen messages rather than a hundred.
static constexpr double STAGE_SWIPE_GRAIN = 25.0;

static double mix(double a, double b, double t) {
    return a + (b - a) * t;
}

// ---- GOLEM MOTION: one spring for every movement --------------------------
//
// Max, 2026-09-25: *"the animations does not feel premium… the way they land,
// the accelerations… every animation have a different speed, it's not
// cohesive, does not feel like one experience."* Ten motions on four curves at
// eight speeds, none of them matching how the compositor itself moves windows.
//
// Now every movement here — overview open/close (both acts), the stage's way in
// and out, the spread, the page flip, the minimize and restore flies — follows
// ONE shape: the step response of the SAME spring Golem's windows move with
// (hyprland.lua `hl.curve("easy")`, ζ≈0.94), integrated exactly as hyprutils
// does (semi-implicit Euler, 240 Hz substeps): fast off the mark, then a settle.
//
// Used as a FINITE curve: the response truncated at `LAND_REACH` and normalized
// so it lands EXACTLY — the overlay hands off to the real desktop and needs a
// true end. Each motion has a TIME SCALE (the same spring, faster) — the dials
// the tuning session settled on, LOCKED at the graduation. The classic
// hand-tuned curves that preceded the spring, and the A/B switch between them,
// were removed at the graduation (the last commit carrying them: ccca877).
//
// THE WINDOWS' `easy` SPRING IS READ FROM HYPRLAND (design standard 0.1, D13:
// one window spring, defined once — in Golem's
// system/home/hypr/standard/animations.lua, `hl.curve("easy", …)`):
// `syncEasySpring()` (below) asks the compositor's animation manager for it
// where a motion starts and rebuilds every table here when it changed, so the
// map and the windows can no longer drift apart. EASY_FALLBACK is used only
// until a spring named "easy" exists — it equals that file's values today
// (0.85⁴·0.9 the time of 71.2633/15.8273644, same shape).
struct SSpring {
    float k, c, m; // stiffness, dampening, mass
};
static constexpr SSpring EASY_FALLBACK{322.8714f, 33.6891f, 1.0f};
static SSpring           g_easy = EASY_FALLBACK; // the one the tables below were built from
static constexpr int     SPRING_N = 512;
struct SSpringTable {
    float  v[SPRING_N + 1];
    float  seconds;
    explicit SSpringTable(float reach, float timeScale = 1.0f, const SSpring& s = g_easy) {
        // A time scale < 1 is the same spring, faster: k/s², c/s. The mass
        // divides both, as in any spring (a = (−k·x − c·v)/m; Golem's is 1).
        const float SPRING_K = s.k / (s.m * timeScale * timeScale), SPRING_C = s.c / (s.m * timeScale);
        // Pass 1: find where the response reaches `reach`.
        const float h = 1.0f / 240.0f;
        float       x = 0.f, vel = 0.f, t = 0.f;
        while (x < reach && t < 3.f) {
            vel += (-SPRING_K * (x - 1.f) - SPRING_C * vel) * h;
            x += vel * h;
            t += h;
        }
        seconds = t;
        // Pass 2: sample it finely over [0, seconds].
        x = 0.f, vel = 0.f;
        const int   steps = 64 * SPRING_N;
        const float hh    = seconds / steps;
        v[0]              = 0.f;
        for (int i = 1; i <= steps; ++i) {
            vel += (-SPRING_K * (x - 1.f) - SPRING_C * vel) * hh;
            x += vel * hh;
            if (i % 64 == 0)
                v[i / 64] = x;
        }
        const float end = v[SPRING_N];
        for (auto& e : v)
            e /= end; // lands exactly on 1
    }
};
// THE LANDING — no slow motion (Max, 2026-09-25: *"the windows land in slow
// motion… i want them to be as snappy as we made them and just land steady"*).
// A spring's last few percent are a long creep (at the 99% cut the windows
// arrive at 7% of their average speed). Every curve is cut at LAND_REACH
// instead: the SAME fast part, stopped where the creep would begin — they
// arrive at ~37% of average speed and simply stop. **The landing's dial**
// (higher = softer landing, lower = harder stop).
static constexpr float    LAND_REACH = 0.9f; // 0.99/0.97 → 0.9
// (The tables and their durations are NOT const: `syncEasySpring` rebuilds
// them when Hyprland's `easy` spring changes.)
static SSpringTable       g_springTable{LAND_REACH};
static float              MOTION_SECONDS = g_springTable.seconds;
// THE SPREAD'S CUT: the same spring, truncated at 97% instead of 99% — same
// start, ~25% less tail. The spread is the one motion played at FULL SIZE, so
// the spring's soft settle there is big windows creeping the last few cm, and
// it read as "a lot slower than the others" at the very same duration (Max,
// 2026-09-25). Everywhere else the settle happens small, inside the zoom.
// Tuned on its own from here (Max, 2026-09-25: *"tune them one by one,
// starting with spread, make spread out and in snappier"*): its own time
// scale on top of the shared spring. **The spread's dial.**
static constexpr float    SPREAD_TIME_SCALE = 0.7f; // 1.0 → 0.8 → 0.68 → 0.58 → 0.5 → 0.43 → (slow-motion fix) 0.55 → 0.7
static SSpringTable       g_springTableSpread{LAND_REACH, SPREAD_TIME_SCALE};
// THE OVERVIEW OPEN's own dial (Max, 2026-09-25, tuning one by one: *"now make
// overview open snappier"*) — both its acts (the reveal in the tile, the zoom
// out) and from the stage too; the closes keep the shared spring.
static constexpr float    OPEN_TIME_SCALE = 1.0f; // 1.0 → 0.8 → 0.68 → 0.58 → 0.5 → (slow-motion fix) 0.65 → 0.82 → 1.0
static SSpringTable       g_springTableOpen{LAND_REACH, OPEN_TIME_SCALE};
static float              OPEN_SECONDS = g_springTableOpen.seconds;
// THE MINIMIZE's own dial (Max, 2026-09-26: *"make it softer, it's too
// snappy"*; he wanted the fly SMOOTHER, not re-built — the re-built v1.33
// fly was reverted). The restore fly keeps the shared spring.
static constexpr float    MINIMIZE_TIME_SCALE = 0.95f; // 1.0 → 1.3 → 1.18 → 1.08 → 0.95
static SSpringTable       g_springTableMin{LAND_REACH, MINIMIZE_TIME_SCALE};
static float              MINIMIZE_SECONDS = g_springTableMin.seconds;
// THE RESTORE's own dial (Max, 2026-09-26: *"make restore snappier"*, after
// first matching it to the minimize).
static constexpr float    RESTORE_TIME_SCALE = 0.62f; // (minimize's 1.08) → 0.92 → 0.8 → 0.68 → 0.57 → 0.62
static SSpringTable       g_springTableRestore{LAND_REACH, RESTORE_TIME_SCALE};
static float              RESTORE_SECONDS = g_springTableRestore.seconds;
static float              SPREAD_SECONDS  = g_springTableSpread.seconds;
// The spring's shape over normalized time u ∈ [0,1].
static float springCurve(float u, const SSpringTable& t = g_springTable) {
    u              = std::clamp(u, 0.0f, 1.0f);
    const float  f = u * SPRING_N;
    const int    i = std::min(SPRING_N - 1, (int)f);
    return t.v[i] + (t.v[i + 1] - t.v[i]) * (f - i);
}
// Its inverse (the curve is monotone): which time shows position p.
static float invSpringCurve(float p, const SSpringTable& t = g_springTable) {
    p      = std::clamp(p, 0.0f, 1.0f);
    int lo = 0, hi = SPRING_N;
    while (hi - lo > 1) {
        const int mid = (lo + hi) / 2;
        (t.v[mid] < p ? lo : hi) = mid;
    }
    const float a = t.v[lo], b = t.v[hi];
    return (lo + (b > a ? (p - a) / (b - a) : 0.f)) / SPRING_N;
}
// A progress running TOWARD 1 (an opening) and one running TOWARD 0 (a
// closing) each ride the curve forward in their own direction of travel —
// never the curve backwards (that is an ease-in: all motion at the end).
[[maybe_unused]] static float springToward1(float a) { // (the slides moved to the opening's curve; kept as the pair of springToward0)
    return springCurve(a);
}
static float springToward0(float a) {
    return 1.0f - springCurve(1.0f - a);
}
static float springOpen(float a) {
    return springCurve(a, g_springTableOpen);
}

// ---- FRAME PACING + 60 Hz MOTION BLUR -------------------------------------
//
// Max, 2026-09-25: *"i have my screen on 60hz now… could we give the favor to
// our users friends that have a 60hz screen?"* — without touching the tuned
// speeds, and without changing anything at high refresh.
//
// 1. EVEN STEPS (every refresh rate). An animation advanced by "time since
//    the last render callback" steps unevenly: callbacks land anywhere inside
//    the refresh interval, frames reach the glass on the vblank grid. The
//    step is snapped to whole refresh periods whenever it is near one — a
//    missed frame counts as two, never as a hiccup — so on screen every step
//    is exactly one period's worth of motion. (Off the grid — VRR running
//    slower than the mode — the raw dt stands.)
static float pacedDt(float dt, PHLMONITOR m) {
    if (dt <= 0.f || dt > 0.1f)
        return m && m->m_refreshRate > 1.f ? 1.0f / m->m_refreshRate : 0.016f;
    if (!m || m->m_refreshRate <= 1.f)
        return dt;
    const float period = 1.0f / m->m_refreshRate;
    const float n      = std::round(dt / period);
    if (n >= 1.f && std::abs(dt / period - n) < 0.25f)
        return n * period;
    return dt;
}

// The motions' clock: the wall's, or "all at once" while motion is reduced
// (every progress below is clamped, so a huge step lands it at once).
static float motionDt(float dt) {
    return golemMotionOff() ? 1.0e6f : dt;
}

// 2. MOTION BLUR, BELOW 100 Hz ONLY. At 60 Hz the tuned motions are 8–15
//    frames, and at their fastest a window jumps >100px between two of them —
//    the eye sees positions, not movement. Film's answer: smear each frame
//    along the path it covered since the last one. A moving texture is drawn
//    with faint GHOSTS back toward where it was on the previous frame (under
//    the real one, fading with distance). It scales itself: the ghosts span
//    exactly one frame's travel, so they vanish as the motion lands. At
//    ≥100 Hz none of this runs — high-refresh screens look exactly as before.
static constexpr float BLUR_BELOW_HZ   = 100.f;
static constexpr int   BLUR_GHOSTS     = 3;     // in-between samples per frame
static constexpr float BLUR_ALPHA      = 0.42f; // the nearest ghost; farther ones fade
static constexpr double BLUR_MIN_TRAVEL = 6.0;  // px/frame (physical) below which nothing is smeared
static bool blurOn(PHLMONITOR m) {
    return m && m->m_refreshRate < BLUR_BELOW_HZ;
}
// Draw the ghosts of a texture that moved from `prev` to `cur` this frame
// (call BEFORE drawing the real one, so the ghosts sit under it). `draw` puts
// one sample on screen at a box with an alpha.
template <typename F>
static void drawMotionGhosts(PHLMONITOR m, const CBox& prev, const CBox& cur, float baseAlpha, F&& draw) {
    if (!blurOn(m) || prev.w <= 0.0 || cur.w <= 0.0)
        return;
    const double travel = std::abs(cur.x - prev.x) + std::abs(cur.y - prev.y) + std::abs(cur.w - prev.w) + std::abs(cur.h - prev.h);
    if (travel < BLUR_MIN_TRAVEL)
        return;
    for (int g = BLUR_GHOSTS; g >= 1; --g) { // farthest first, so nearer ghosts stack above it
        const double f = (double)g / (BLUR_GHOSTS + 1); // 0 = here, 1 = last frame's box
        const CBox   b{mix(cur.x, prev.x, f), mix(cur.y, prev.y, f), mix(cur.w, prev.w, f), mix(cur.h, prev.h, f)};
        draw(b, baseAlpha * BLUR_ALPHA * (float)(1.0 - f));
    }
}

// ---- The SPREAD (macOS-style per-workspace exposé) ---------------------------
//
// Level 1 of the reveal ladder. The 3-up swipe means "reveal what's hidden,
// one level at a time": when windows on the current workspace hide each
// other, the first swipe spreads THEM apart (this); the second escalates to
// the overview (level 2). With nothing hidden here, level 1 has nothing to
// show and the swipe goes straight to the overview — today's behaviour,
// untouched. Golem is floating-first, so on most workspaces the spread IS
// the first rung; tiled workspaces (edges kiss, never cross) skip it.
//
// Interactions (Max, 2026-09-16): click a card → home, that window raised +
// focused; click the space between cards → just home; 3-down/Escape → home;
// 3-up again → the overview. Digits mean workspaces here too.
//
// Cards are captured STANDALONE (renderWindow's standalone flag reaches
// buried windows — a crop out of the stacked workspace snapshot would hold
// the occluder's pixels), and drawn over the same wallpaper backdrop the
// overview uses. The layout is the brain's: displacement-preserving, so the
// pile exhales instead of snapping to a grid.
struct SpreadWin {
    PHLWINDOWREF             win;
    SP<Render::IFramebuffer> fb;      // the window's own standalone capture
    Rect                     home;    // real window box (logical) — where the card rests at p=0
    Rect                     spread;  // brain-assigned slot (logical) — where it rests at p=1
    CBox                     drawCur; // eased chase of the slot, once settled (re-layouts glide)
    CBox                     screen;  // last-drawn box in draw space (hit-testing)
    CBox                     blurPrev; // last frame's drawn box — the 60 Hz motion blur's other end
};
static std::vector<SpreadWin>   g_spreadWins;
static bool                     g_spreadActive = false;
static bool                     g_spreadWasSettled = false; // arrival detection (see drawSpread); reset at open
static float                    g_spreadAnim = 0.0f, g_spreadTarget = 0.0f;
static Time::steady_tp          g_spreadLastT;
static int64_t                  g_spreadWs = -1; // the workspace the spread belongs to
// THE SPREAD OF ONE APP (Max, 2026-10-22: waverunner's lone-app "Show all"
// — "mostrar todas las ventanas abiertas como haría SPREAD"): while this is
// a class (lowercased), the spread is that app's windows from EVERY workspace
// of the monitor, one or more, instead of this workspace's hidden ones; a
// pick on another workspace switches there. `hl.plugin.waveview.spread_app`.
static std::string              g_spreadApp;
static PHLMONITORREF            g_spreadMon;
static PHLWINDOWREF             g_spreadHover; // card under the pointer (gets the ring)
static PHLWINDOWREF             g_spreadPick;  // clicked card — glides home on top of the rest
static SP<Render::IFramebuffer> g_spreadSrcFB; // scratch: one window rendered alone, then cropped

static bool wsNeedsSpread(PHLMONITOR m);
static void cardExtents(PHLWINDOW w, double& top, double& side); // bar + border past the surface box
static void openSpread(PHLMONITOR m);
static void closeSpread();                            // glide the cards home
static void snapCloseSpread(bool tellDaemon = true);  // instant — the overview or the stage is taking the screen
static void notifyWaverunner(bool on);                // defined with the daemon channel below

// The overview or the spread is on screen: pointer input belongs to their
// CARDS, not to the desktop beneath. Golem's titlebars (src/hyprbars/) stand
// down on this — a press must never take hold of an invisible bar under the
// overlay (focus/raise/drag of a hidden window, and a swallowed release left
// the closed hand stuck; Max, 2026-09-16). Not static: the bars link against
// it.
bool waveviewOwnsScreen() {
    return g_active || g_spreadActive;
}

// ---- MINIMIZE to the dock (the orange button; Max, 2026-09-16: "same as
// macOS. (not to the icon) to the dock") --------------------------------------
// The window's decorated card FLIES into the dock while the window itself
// parks on `special:minimized`; waverunner then shows a per-window thumbnail
// entry (the deck's .rgba flow) that calls `hl.plugin.waveview.restore_min`
// on click — the card flies back out and the window returns to its
// workspace, focused.
struct MinFly {
    SP<Render::IFramebuffer> fb;      // the decorated card
    CBox                     from, to; // draw-space
    float                    t = 0.0f;
    PHLMONITORREF            mon;
    std::string              landMsg; // sent to the daemon when the card lands ("" = nothing)
    CBox                     blurPrev = {}; // last frame's box (60 Hz motion blur) — after here: MinFly is brace-built
    Time::steady_tp          lastT{};       // its OWN clock: a shared one was drained by every other monitor's pass
    // A RESTORE fly: the real window, held invisible while its card flies home
    // and revealed on the landing frame (see `luaRestoreMin`).
    PHLWINDOWREF             reveal = {};
};
// Show / hide a window through its "moved from a workspace" alpha — the fade
// Hyprland itself plays when a window arrives on a workspace (the restore's
// DOUBLE animation, Max 2026-09-26: *"when the animated window gets to resting
// another window is there already, like a fade in mixed with the restore"*).
// Warped, so it never animates on its own: hidden for the whole flight, whole
// on the landing frame.
static void setArrivalAlpha(const PHLWINDOW& w, float a) {
    if (w)
        w->alpha(Desktop::View::WINDOW_ALPHA_MOVE_FROM_WORKSPACE)->setValueAndWarp(a);
}
static std::vector<MinFly> g_minFlies;
// A finished fly's texture (window-sized, ~25MB) must NOT be released inside
// the render callback: a big synchronous GL free there dropped the wallpaper
// for one frame — the same blink freeCaptures had, and Max saw it on both the
// minimize and the restore fly (2026-09-16). The fb is parked here and freed
// on a timer between frames.
static std::vector<SP<Render::IFramebuffer>> g_minReap;
static SP<CEventLoopTimer>                   g_minReapTimer;
struct MinRec {
    std::string  addr;
    int64_t      ws = 1; // where it returns to
    PHLWINDOWREF win;
};
static std::vector<MinRec> g_minimized;
static constexpr int       MIN_THUMB_SIZE = 256; // == waverunner's ICON_SIZE: the .rgba drops straight into a texture layer

static std::string minThumbDir() {
    const char* rt = getenv("XDG_RUNTIME_DIR");
    return std::string(rt ? rt : "/tmp") + "/waverunner-min";
}
static std::string windowAddr(PHLWINDOW w) {
    return std::format("0x{:x}", (uintptr_t)w.get());
}
void golemMinimize(PHLWINDOW w); // defined with the deck-capture plumbing it reuses; the bars call it

// Whether Golem's STAGE owns the screen. Defined up here because the spread
// refuses to open over it; the full story lives at its old site above
// toggle(), where waverunner sets it via set_stage.
static bool g_stageMode = false;
// THE SCREEN the stage is on (waverunner's `set_stage(true, "<screen>")`): the
// stage is ONE screen's (Max, 2026-12-05: "si llamo stage en una pantalla las
// otras tienen que seguir como si nada"). Its gestures, its spread lock and its
// overview hand-offs are that screen's; every other screen goes on as ever.
// Empty: every screen, as a waverunner that names none means.
static std::string g_stageMon;
static bool        stagedOn(PHLMONITOR m) {
    return g_stageMode && (g_stageMon.empty() || !m || m->m_name == g_stageMon);
}
// The gesture that began on the stage's screen (taken at its begin).
static bool g_stageGesture = false;
// The desk the stage's screen shows. No other screen takes it — not a swipe,
// not Super+N, not a pick in the map (Max, 2026-12-06: "stage por pantalla
// falla cuando tengo stage en una pantalla y en la otra cambio de espacio de
// trabajo. se rompe" — the other screen's swipe PUSHED the staged desk over to
// itself and left the stage on an empty desk).
static bool stageDesk(int64_t id) {
    if (!g_stageMode || g_stageMon.empty())
        return false;
    for (const auto& mon : g_pCompositor->m_monitors)
        if (mon && mon->m_enabled && mon->m_name == g_stageMon)
            return mon->activeWorkspaceID() == id;
    return false;
}

// Defined further down; used by the pointer handlers above their definitions.
static void jumpTo(int wsId, bool startTheClose = true);
static void beginCloseZoom(); // put the close on its curve (see `startClose`)
static void beginStageCloseZoom();   // the stage's way back: a short zoom
static void jumpToWindow(PHLWINDOW w);
static void drawPushOut(PHLMONITOR fm); // the desk swipe's (SHARED DESKS)
static void updateHoverAt(PHLMONITOR m, const Vector2D& c);
static void keepPointerOn(PHLMONITOR d); // a carried window stays on the map's screen (see `tickEdgeHold`)
static void reassertOverviewCursor(); // undo the compositor's border icon (defined with the cursor owner)
static void closeOverview();

// THE LOCK SCREEN OWNS THE INPUT (the night audit, 2026-12-18): Hyprland hands
// the plugin's listeners every key, motion, button and swipe BEFORE its own lock
// handling, and once the lock is confirmed the overview is no longer drawn — an
// overview or spread left open (or opened by a swipe at hyprlock) went on taking
// the password's letters, `q` closed the window under an invisible mini, digits
// moved desks. Locked: nothing opens, what is open folds, the input goes on.
static bool sessionLocked() {
    return g_pSessionLockManager && g_pSessionLockManager->isSessionLocked();
}
static void foldForLock() {
    if (g_active)
        closeOverview();
    if (g_spreadActive)
        closeSpread();
}
static void cancelGesture(); // a held drag or live resize let go, as Escape does (see its definition)
static PHLWINDOW windowByAddr(const std::string& addrStr);
static void healLostDrag(); // the live timer's: a drag the compositor dropped behind our back (see its definition)
static void beginRealDrag(PHLWINDOW dw, bool capture = true);
static void endRealDrag(std::optional<Vector2D> at, PHLWINDOW splitTarget = nullptr);
static void checkFloatWatch();
static void maybeCommit(PHLMONITOR m);
static void restoreFloatState(PHLWINDOW dw);
static bool seatFloat(PHLWINDOW dw, const Vector2D& centre, const Vector2D& size = {});
static bool movableFloat(const PHLWINDOW& w);
static void deskToScreen(PHLWORKSPACE ws, PHLMONITOR to);
static CBox floatOnScreen(const PHLWINDOW& w, const CBox& rel, PHLMONITOR from, PHLMONITOR to, bool remember = true);

static void damageAll() {
    for (auto& m : g_pCompositor->m_monitors) {
        g_pHyprRenderer->damageMonitor(m);
        g_pCompositor->scheduleFrameForMonitor(m);
    }
}

static void renderRect(const CBox& box, const CHyprColor& color, int round = 0, float roundingPower = 2.0f) {
    CRectPassElement::SRectData data;
    data.box           = fitBox(g_emitFit, box);
    data.color         = color;
    data.round         = fitRound(g_emitFit, round);
    data.roundingPower = roundingPower;
    g_pHyprRenderer->m_renderPass.add(makeUnique<CRectPassElement>(data));
}

// A rounded ring around a window box — shared by the overview's minis and
// the spread's cards so both wear the SAME paint: the compositor's own
// border pass fed the live `general:col.*_border` gradients (active for the
// hover/focus affordance, inactive for a card at rest — the desktop's own
// language). Falls back to a flat amber halo when a gradient is unreadable.
static void haloAround(PHLMONITOR m, const CBox& box, int round, bool active = true, float roundingPower = 2.0f) {
    auto* const grad = borderGradient(active);
    if (!grad) {
        const double bw = DSN_BORDER_W * m->m_scale;
        renderRect(CBox{box.x - bw, box.y - bw, box.w + 2.0 * bw, box.h + 2.0 * bw}, STANDARD_DEFAULT_ACCENT,
                   round + (int)std::lround(bw), roundingPower);
        return;
    }
    CBorderPassElement::SBorderData bd;
    bd.box           = fitBox(g_emitFit, box);
    bd.grad1         = *grad;
    bd.round         = fitRound(g_emitFit, round);
    bd.roundingPower = roundingPower;
    bd.borderSize    = (int)std::lround(DSN_BORDER_W);
    bd.a             = 1.F;
    g_pHyprRenderer->m_renderPass.add(makeUnique<CBorderPassElement>(std::move(bd)));
}

// Stock CTexPassElement can only stretch its whole texture into `box` — the
// stretch is what made morphing windows look mangled. Its one source-crop
// path (allowCustomUV) reads UVs from the renderer's GLOBAL render data at
// draw time, so these two EK_CUSTOM elements bracket it: the first plants
// the UVs and emits the tex element, the trailing one restores the (-1,-1)
// sentinel so nothing drawn later inherits the crop.
// THUMBNAIL QUALITY (Max, 2026-09-25: *"the thumbnails are super poor quality
// on overview"*). Every capture is full resolution, drawn 3–4× smaller in its
// tile — and plain GL_LINEAR minification samples only 2×2 texels, so text
// and edges came out aliased and shimmering. The deck learned this first
// (`blitAndRead`: "not the resolution"). A mip chain per capture + trilinear
// sampling, regenerated after every re-photograph (~a fraction of a ms each);
// Hyprland reads `tex->minFilter` at draw time, so the flag is the switch.
static void mipmapFB(const SP<Render::IFramebuffer>& fb) {
    const auto t = fb ? fb->getTexture() : nullptr;
    if (!t)
        return;
    glBindTexture(GL_TEXTURE_2D, t->m_texID);
    while (glGetError() != GL_NO_ERROR) {}
    glGenerateMipmap(GL_TEXTURE_2D);
    const bool ok = glGetError() == GL_NO_ERROR;
    t->minFilter  = ok ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR; // an incomplete chain would sample black
    t->setTexParameter(GL_TEXTURE_MIN_FILTER, t->minFilter);
    glBindTexture(GL_TEXTURE_2D, 0);
}

// ---- A TURNED SCREEN (Max, 2026-12-06: his TCL stands vertical) ----------
// Hyprland renders a turned screen (transform 90/180/270, flipped) in the
// screen's own pixels — turned — and so every capture of it came out turned:
// its windows lay on their side in the tiles, and a window's crop, cut by a
// render pass at the top left of the work buffer, came from the wrong corner of
// a turned picture (the "broken" windows). So a capture of a turned screen is
// TURNED BACK the moment it is taken (`turnUpright`): copied by a tiny shader
// of our own into a framebuffer of the screen's upright size; and a crop of it
// is cut by the same shader (`copyTurned` with no turn), never by a render pass
// on the turned screen. Everything downstream (tiles, minis, the landing, the
// spread) then sees an upright picture, as on any other screen.
static void   trace(const char* fmt, ...);
static GLuint g_turnProg = 0, g_turnVao = 0, g_turnVbo = 0;
static GLint  g_turnPosLoc = -1, g_turnTcLoc = -1, g_turnTexLoc = -1;
static int    g_turnMap = -1; // (debug: `turn_debug(k)` tries the k-th of the square's 8 symmetries for transform 90)
static bool   turnProgram() {
    if (g_turnProg)
        return true;
    static const char* VS = "#version 300 es\nprecision highp float;\nin vec2 pos;\nin vec2 tc;\nout vec2 v_tc;\n"
                            "void main() { gl_Position = vec4(pos, 0.0, 1.0); v_tc = tc; }\n";
    static const char* FS = "#version 300 es\nprecision highp float;\nuniform sampler2D tex;\nin vec2 v_tc;\nout vec4 frag;\n"
                            "void main() { frag = texture(tex, v_tc); }\n";
    auto compile = [](GLenum type, const char* src) -> GLuint {
        const GLuint sh = glCreateShader(type);
        glShaderSource(sh, 1, &src, nullptr);
        glCompileShader(sh);
        GLint ok = 0;
        glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[512] = {};
            glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
            trace("turn: shader failed: %s", log);
            glDeleteShader(sh);
            return 0;
        }
        return sh;
    };
    const GLuint vs = compile(GL_VERTEX_SHADER, VS), fs = compile(GL_FRAGMENT_SHADER, FS);
    if (!vs || !fs)
        return false;
    const GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        trace("turn: program failed to link");
        glDeleteProgram(prog);
        return false;
    }
    g_turnProg   = prog;
    g_turnPosLoc = glGetAttribLocation(prog, "pos");
    g_turnTcLoc  = glGetAttribLocation(prog, "tc");
    g_turnTexLoc = glGetUniformLocation(prog, "tex");
    glGenVertexArrays(1, &g_turnVao);
    glGenBuffers(1, &g_turnVbo);
    return true;
}
// The square's eight symmetries on a normalized point: 0 = as it is, 1..3 =
// turned a quarter more each time, 4..7 = the same, mirrored.
static Vector2D squareSym(int k, Vector2D p) {
    const double x = p.x, y = p.y;
    Vector2D     q;
    switch (k & 3) {
        case 0: q = {x, y}; break;
        case 1: q = {y, 1.0 - x}; break;
        case 2: q = {1.0 - x, 1.0 - y}; break;
        default: q = {1.0 - y, x}; break;
    }
    if (k & 4)
        q.x = 1.0 - q.x;
    return q;
}
// Where an upright point of screen `m`'s picture lies in its turned capture.
static Vector2D turnedOf(wl_output_transform t, Vector2D p) {
    // Calibrated on the rig (transform 1, a foot window's text): see `turn_debug`.
    const int k90 = g_turnMap >= 0 ? g_turnMap : 1;
    switch (t) {
        case WL_OUTPUT_TRANSFORM_NORMAL: return p;
        case WL_OUTPUT_TRANSFORM_90: return squareSym(k90, p);
        case WL_OUTPUT_TRANSFORM_180: return squareSym(k90, squareSym(k90, p));
        case WL_OUTPUT_TRANSFORM_270: return squareSym(k90, squareSym(k90, squareSym(k90, p)));
        case WL_OUTPUT_TRANSFORM_FLIPPED: return {1.0 - p.x, p.y};
        case WL_OUTPUT_TRANSFORM_FLIPPED_90: return turnedOf(WL_OUTPUT_TRANSFORM_90, {1.0 - p.x, p.y});
        case WL_OUTPUT_TRANSFORM_FLIPPED_180: return turnedOf(WL_OUTPUT_TRANSFORM_180, {1.0 - p.x, p.y});
        case WL_OUTPUT_TRANSFORM_FLIPPED_270: return turnedOf(WL_OUTPUT_TRANSFORM_270, {1.0 - p.x, p.y});
    }
    return p;
}
static bool screenTurned(PHLMONITOR m) {
    return m && m->m_transform != WL_OUTPUT_TRANSFORM_NORMAL;
}
// Copy the upright rect [tl, br] (normalized) of `src`, a picture turned by `t`,
// into the whole of `dst` (w × h). GL state is put back as it was found.
static bool copyTurned(const SP<Render::ITexture>& src, Vector2D tl, Vector2D br, wl_output_transform t, const SP<Render::IFramebuffer>& dst, int w, int h,
                       const CBox* into = nullptr) {
    const auto dtex = dst ? dst->getTexture() : nullptr;
    if (!src || !dtex || w < 1 || h < 1 || !turnProgram())
        return false;
    GLint prevProg = 0, prevVao = 0, prevBuf = 0, prevFb = 0, prevTex = 0, prevActive = 0, vp[4] = {};
    glGetIntegerv(GL_CURRENT_PROGRAM, &prevProg);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &prevVao);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prevBuf);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFb);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActive);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
    glGetIntegerv(GL_VIEWPORT, vp);
    const GLboolean blend = glIsEnabled(GL_BLEND), scissor = glIsEnabled(GL_SCISSOR_TEST);

    GLuint fbo = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dtex->m_texID, 0);
    bool ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (ok) {
        glDisable(GL_BLEND);
        glDisable(GL_SCISSOR_TEST);
        // `into`: only that part of `dst`, the rest cleared (a picture inside a
        // square tile; row 0 is the top, as above).
        if (into) {
            glViewport(0, 0, w, h);
            glClearColor(0.0F, 0.0F, 0.0F, 0.0F);
            glClear(GL_COLOR_BUFFER_BIT);
            glViewport((GLint)std::lround(into->x), (GLint)std::lround(into->y), (GLsizei)std::lround(into->w), (GLsizei)std::lround(into->h));
        } else
            glViewport(0, 0, w, h);
        glUseProgram(g_turnProg);
        glBindTexture(GL_TEXTURE_2D, src->m_texID);
        glUniform1i(g_turnTexLoc, 0);
        // The four corners: clip-space position, then where that corner of the
        // upright rect lies in the turned picture. Hyprland keeps a picture's TOP
        // row at v = 0 of its framebuffer (row 0): so the top of what is written
        // goes to clip y = -1, and a point's v is read as it is — no flip either
        // way (one flip on each side cancelled on a whole picture and cut a part
        // from the mirrored place).
        const Vector2D corners[4] = {{0, 0}, {0, 1}, {1, 0}, {1, 1}};
        float          verts[16];
        for (int i = 0; i < 4; ++i) {
            const Vector2D c  = corners[i];
            const Vector2D up = {tl.x + (br.x - tl.x) * c.x, tl.y + (br.y - tl.y) * c.y};
            const Vector2D tc = turnedOf(t, up);
            verts[i * 4 + 0]  = (float)(c.x * 2.0 - 1.0);
            verts[i * 4 + 1]  = (float)(c.y * 2.0 - 1.0);
            verts[i * 4 + 2]  = (float)tc.x;
            verts[i * 4 + 3]  = (float)tc.y;
        }
        glBindVertexArray(g_turnVao);
        glBindBuffer(GL_ARRAY_BUFFER, g_turnVbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_DYNAMIC_DRAW);
        glEnableVertexAttribArray(g_turnPosLoc);
        glVertexAttribPointer(g_turnPosLoc, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)0);
        glEnableVertexAttribArray(g_turnTcLoc);
        glVertexAttribPointer(g_turnTcLoc, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)(2 * sizeof(float)));
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        ok = glGetError() == GL_NO_ERROR;
        if (getenv("WAVEVIEW_DUMP_DECK"))
            trace("turn: copy t=%d tl=%.3f,%.3f br=%.3f,%.3f dst=%dx%d into=%s tc0=%.3f,%.3f tc3=%.3f,%.3f src=%.0fx%.0f ok=%d", (int)t, tl.x, tl.y, br.x, br.y, w, h,
                  into ? std::format("{:.0f},{:.0f},{:.0f},{:.0f}", into->x, into->y, into->w, into->h).c_str() : "-", verts[2], verts[3], verts[14], verts[15],
                  src->m_size.x, src->m_size.y, (int)ok);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, prevFb);
    glDeleteFramebuffers(1, &fbo);
    glBindTexture(GL_TEXTURE_2D, prevTex);
    glActiveTexture(prevActive);
    glBindVertexArray(prevVao);
    glBindBuffer(GL_ARRAY_BUFFER, prevBuf);
    glUseProgram(prevProg);
    glViewport(vp[0], vp[1], vp[2], vp[3]);
    if (blend)
        glEnable(GL_BLEND);
    if (scissor)
        glEnable(GL_SCISSOR_TEST);
    return ok;
}
static bool prepCapture(const SP<Render::IFramebuffer>& fb, double w, double h, PHLMONITOR m);
// A capture of a turned screen, turned upright in place: `fb` becomes a
// framebuffer of the screen's upright size holding the picture as it is seen.
// Nothing for an upright screen.
static void turnUpright(SP<Render::IFramebuffer>& fb, PHLMONITOR m) {
    if (!screenTurned(m) || !fb || !fb->getTexture())
        return;
    auto up = g_pHyprRenderer->createFB("waveview-upright");
    if (!prepCapture(up, m->m_transformedSize.x, m->m_transformedSize.y, m))
        return;
    if (!copyTurned(fb->getTexture(), {0, 0}, {1, 1}, m->m_transform, up, (int)m->m_transformedSize.x, (int)m->m_transformedSize.y)) {
        trace("turn: could not turn a capture of %s upright", m->m_name.c_str());
        up->release();
        return;
    }
    fb->release();
    fb = up;
}
// The size a capture of `m` has once upright: its turned size for a turned screen.
static Vector2D uprightSize(PHLMONITOR m) {
    return screenTurned(m) ? m->m_transformedSize : m->m_pixelSize;
}

class CUVResetElement : public IPassElement {
  public:
    SP<Render::ITexture> tex; // whose minFilter to restore (may be null)
    CUVResetElement(SP<Render::ITexture> t) : tex(t) {}
    virtual std::vector<UP<IPassElement>> draw() {
        g_pHyprRenderer->m_renderData.primarySurfaceUVTopLeft     = Vector2D(-1, -1);
        g_pHyprRenderer->m_renderData.primarySurfaceUVBottomRight = Vector2D(-1, -1);
        (void)tex; // minFilter is the capture's to own now (mipmapFB) — never reset it here
        return {};
    }
    virtual bool needsLiveBlur() {
        return false;
    }
    virtual bool needsPrecomputeBlur() {
        return false;
    }
    virtual const char* passName() {
        return "waveviewUVReset";
    }
    virtual ePassElementType type() {
        return EK_CUSTOM;
    }
};

class CUVTexElement : public IPassElement {
  public:
    CTexPassElement::SRenderData data;
    Vector2D                     uvTL, uvBR;
    CUVTexElement(CTexPassElement::SRenderData&& d, const Vector2D& tl, const Vector2D& br) : data(std::move(d)), uvTL(tl), uvBR(br) {}
    virtual std::vector<UP<IPassElement>> draw() {
        g_pHyprRenderer->m_renderData.primarySurfaceUVTopLeft     = uvTL;
        g_pHyprRenderer->m_renderData.primarySurfaceUVBottomRight = uvBR;
        data.allowCustomUV                                        = true;
        // NOTE: no filter games here. This element only cover-crops small
        // aspect drifts now (seam-snapped minis); the big animated morphs
        // that needed mipmaps are retired — live commits replaced them,
        // and the per-capture glGenerateMipmap cost went with them.
        std::vector<UP<IPassElement>> out;
        out.emplace_back(makeUnique<CTexPassElement>(data));
        out.emplace_back(makeUnique<CUVResetElement>(data.tex));
        return out;
    }
    virtual bool needsLiveBlur() {
        return false;
    }
    virtual bool needsPrecomputeBlur() {
        return false;
    }
    virtual std::optional<CBox> boundingBox() {
        return data.box.copy().scale(1.F / g_pHyprRenderer->m_renderData.pMonitor->m_scale).round();
    }
    virtual const char* passName() {
        return "waveviewUVTex";
    }
    virtual ePassElementType type() {
        return EK_CUSTOM;
    }
};

// A CAPTURE is rendered in the screen's WORK buffer and copied as it is into
// its framebuffer: so that framebuffer must be the work buffer's format and say
// what its pixels are, as Hyprland's own snapshots do (makeSnapshot). An HDR
// screen's work buffer is 16-bit float (stock Hyprland: linear light, 1.0 = 80
// nits; Standard's: sRGB-encoded, its SDR white at 1.0): an untagged 8-bit
// capture clipped everything brighter and, drawn back as if sRGB, came out
// posterized and far too bright (Max, 2026-12-03: the overview and spread tiles
// "all pixeled and super bright"). Taking the format and the description from
// the screen keeps the copy exact either way. In SDR it is what it always was:
// 8-bit, the screen's own sRGB. `false`: no framebuffer (the caller skips).
// The largest side a capture may have: the GPU's own limit (asked once, the
// capture's EGL context is current here).
static double maxCaptureSide() {
    static GLint side = 0;
    if (side <= 0) {
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &side);
        if (side <= 0)
            side = 4096;
    }
    return side;
}

static bool prepCapture(const SP<Render::IFramebuffer>& fb, double w, double h, PHLMONITOR m) {
    // A size Hyprland can allocate, always (the night audit, 2026-12-18):
    // `IFramebuffer::alloc` asserts w > 0 && h > 0 and an incomplete
    // framebuffer asserts too — both ABORT the compositor. A screen with no
    // mode yet is 0x0 (a TV asleep at boot), a window pinched past the GPU's
    // texture limit is too big, a NaN is neither. Kept within [1, the GPU's
    // limit]; most callers draw into the buffer whatever this returns.
    const double side = maxCaptureSide();
    w = std::isfinite(w) ? std::clamp(w, 1.0, side) : 1.0;
    h = std::isfinite(h) ? std::clamp(h, 1.0, side) : 1.0;
    const DRMFormat fmt = m && m->useFP16() ? DRM_FORMAT_ABGR16161616F : DRM_FORMAT_ABGR8888;
    if (!fb->isAllocated() || fb->m_size != Vector2D(w, h) || fb->m_drmFormat != fmt) {
        fb->release();
        if (!fb->alloc((int)w, (int)h, fmt))
            return false;
    }
    // (After alloc: the description lives on the texture, which a new alloc replaces.)
    if (m)
        fb->setImageDescription(m->workBufferImageDescription());
    return true;
}

// Capture just the wallpaper into g_bgFB: the built-in background plus any
// background-layer surfaces (hyprpaper etc.), nothing else. This is the single
// backdrop the whole overview floats over. Must run inside the capture flow
// (EGL current, its own beginRender/endRender), like the workspace snapshots.
static void captureBackdrop(PHLMONITOR m, const CBox& monbox) {
    if (!g_bgFB)
        g_bgFB = g_pHyprRenderer->createFB("waveview-bg");
    prepCapture(g_bgFB, monbox.w, monbox.h, m);

    CRegion fakeDamage{0, 0, INT16_MAX, INT16_MAX};
    g_pHyprRenderer->beginRender(m, fakeDamage, Render::RENDER_MODE_FULL_FAKE, nullptr, g_bgFB);
    glClearColor(0.0F, 0.0F, 0.0F, 1.0F);
    glClear(GL_COLOR_BUFFER_BIT);

    const auto now = Time::steadyNow();
    g_pHyprRenderer->renderBackground(m); // Hyprland's built-in wallpaper (covered by hyprpaper if present)
    for (auto& ref : m->m_layerSurfaceLayers[0]) // background layer: hyprpaper & friends draw here
        if (const auto ls = ref.lock())
            g_pHyprRenderer->renderLayer(ls, m, now);
    // The veil over it, as the desktop draws it (oversized: whatever space the
    // box is read in, it covers the whole picture).
    if (g_veil > 0.0f)
        renderRect(CBox{-monbox.w, -monbox.h, monbox.w * 3.0, monbox.h * 3.0}, CHyprColor(0.0, 0.0, 0.0, g_veil));

    g_pHyprRenderer->m_renderData.blockScreenShader = true;
    g_pHyprRenderer->endRender();
    turnUpright(g_bgFB, m);
}

// Slice each mapped window out of its workspace snapshot into its own small FB,
// so it can be drawn as an individual floating rect. We crop by custom UV
// (allowCustomUV) into g_fbs[tile] — the window's normalized rect within the full
// monitor-resolution snapshot — rather than re-rendering the window, so this
// reuses the proven workspace capture and needs no standalone-window render.
static void captureWindows(PHLMONITOR m, TileMask mask = ALL_TILES) {
    // Remember each window's last-drawn hit-box so pointer hit-testing keeps
    // working across the rebuild — otherwise the fresh entries carry a zeroed
    // box until the next drawOverview, and a pointer move in that gap drops the
    // hover (the border blinks ~every REFRESH_MS).
    struct Carry {
        CBox                     screen;
        CBox                     drawCur;
        SP<Render::IFramebuffer> fb; // reused next cycle — see below
    };
    std::vector<std::pair<PHLWINDOWREF, Carry>> prevBoxes;
    prevBoxes.reserve(g_wins.size());
    // Mid-drag, the dragged window is parked offscreen — recropping it
    // would blank the cursor ghost. Stash its whole capture and reuse it.
    std::optional<CapWin> stashDragged;
    // SHARED DESKS: the page is photographed screen by screen (see
    // `captureWorkspaces`); this pass rebuilds the entries of screen `m` only.
    std::vector<CapWin> others;
    for (auto& cw : g_wins) {
        const auto cww = cw.win.lock();
        if (cww && cw.mon.lock() != m && cww->m_monitor.lock() != m) {
            others.push_back(cw);
            continue;
        }
        const bool isDragged = g_dragReal && cw.win.lock() && cw.win.lock() == g_dragWin.lock();
        // Each window's FB rides along to the rebuild: creating a fresh GL
        // framebuffer per window on EVERY capture (up to 20/s each during
        // the boost) churned the driver into a progressive mid-drag
        // slowdown ("after a few movements all gets slowed down").
        prevBoxes.emplace_back(cw.win, Carry{cw.screen, cw.drawCur, isDragged ? nullptr : cw.fb});
        if (isDragged)
            stashDragged = cw; // keep its fb alive
    }
    g_wins = std::move(others);

    const double scale = m->m_scale;
    for (auto& w : g_pCompositor->m_windows) {
        if (!w || !w->m_isMapped || w->isHidden() || w->monitorID() != m->m_id)
            continue;
        if (stashDragged && w == g_dragWin.lock()) {
            // Parked offscreen — reuse its capture. Only on its own page: one
            // carried to another page on this screen (a gone screen's) is drawn
            // from `g_dragCarry`, and its stale box would join that page's tile.
            if (tileFor(w->workspaceID()) >= 0)
                g_wins.push_back(*stashDragged);
            continue;
        }
        const int tile = tileFor(w->workspaceID());
        if (tile < 0)
            continue;
        const CBox wb = w->getWindowMainSurfaceBox(); // logical coords, CURRENT (pixels live here)
        if (wb.w <= 1.0 || wb.h <= 1.0)
            continue;
        // The tile mapping uses the spring GOAL, not the mid-flight value:
        // sampling in-flight geometry at capture cadence made minis flip
        // across snap/seam thresholds between snapshots ("jumps"). Goals
        // move exactly once per commit; the draw-side glide animates the
        // transition at full frame rate. (Delta on top of the surface box,
        // so surface-vs-frame offsets stay whatever they were.)
        const Vector2D gdp = w->m_realPosition->goal() - w->m_realPosition->value();
        const Vector2D gds = w->m_realSize->goal() - w->m_realSize->value();

        CapWin cw;
        cw.win     = w;
        cw.logical = Rect{wb.x + gdp.x, wb.y + gdp.y, wb.w + gds.x, wb.h + gds.y};
        cw.tile    = tile;
        cw.mon     = m;
        cw.active  = g_pCompositor->isWindowActive(w);

        // The window as a CARD (bar + border around the content), and where the
        // content sits in that card — the sub-rect a mini draws when its
        // texture is a card (a solo, or the crop below).
        double top = 0.0, side = 0.0;
        cardExtents(w, top, side);
        const double   cbw = wb.w + 2.0 * side, cbh = wb.h + top + side;
        const Vector2D contentTL{side / cbw, top / cbh}, contentBR{(side + wb.w) / cbw, (top + wb.h) / cbh};

        // STAGE 2: a tile that hides windows shows its COLLAGE — the mini sits
        // at its spread slot, and its pixels come from its SOLO capture (the
        // snapshot holds the occluder's pixels at a buried rect; a collage tile
        // has no snapshot at all). No crop of our own: the solo is drawn
        // directly, content sub-rect for the mini, whole for the chrome fade.
        if (const Rect* slot = tileSpreadSlot(tile, w)) {
            cw.spread  = true;
            cw.slot    = *slot; // `logical` keeps the TRUE box — see the field's warning
            cw.cardTex = true;
            cw.uvTL    = contentTL;
            cw.uvBR    = contentBR;
            for (auto& pb : prevBoxes) // carry hit-box + slot glide forward across the rebuild
                if (pb.first.lock() == w) {
                    cw.screen  = pb.second.screen;
                    cw.drawCur = pb.second.drawCur;
                    if (pb.second.fb) { // last cycle's crop: a collage window needs none
                        pb.second.fb->release();
                        pb.second.fb.reset();
                    }
                    break;
                }
            g_wins.push_back(std::move(cw));
            continue;
        }

        const auto srcTex = g_fbs[tile] ? g_fbs[tile]->getTexture() : nullptr;
        if (!srcTex)
            continue;
        // THE CROP. A bordered window wholly on screen is cropped as its CARD:
        // the landing fades the chrome in from this very texture (Max,
        // 2026-09-25: *"some windows land with no title bar, the title bar
        // shows up after landing"* — before, only collage windows had a card).
        // Otherwise the VISIBLE part of the content: a window hanging off the
        // screen edge (put away, 2026-09-25) shows the way the DESKTOP shows it
        // — only the part on screen, at its place, cut by the tile edge — and
        // the mini's box is clipped to match, or the on-screen sliver would be
        // stretched across the whole window's box (the garbage).
        const CBox cardBox{wb.x - side, wb.y - top, cbw, cbh};
        const bool card = top > 0.0 && cardBox.x >= m->m_position.x && cardBox.y >= m->m_position.y &&
            cardBox.x + cardBox.w <= m->m_position.x + m->m_size.x && cardBox.y + cardBox.h <= m->m_position.y + m->m_size.y;
        CBox crop = cardBox;
        if (card) {
            cw.cardTex = true;
            cw.uvTL    = contentTL;
            cw.uvBR    = contentBR;
        } else {
            const double vx0 = std::max(wb.x, m->m_position.x), vy0 = std::max(wb.y, m->m_position.y);
            const double vx1 = std::min(wb.x + wb.w, m->m_position.x + m->m_size.x);
            const double vy1 = std::min(wb.y + wb.h, m->m_position.y + m->m_size.y);
            if (vx1 - vx0 <= 0.0 || vy1 - vy0 <= 0.0)
                continue; // fully offscreen
            crop = CBox{vx0, vy0, vx1 - vx0, vy1 - vy0};
            if (vx0 > wb.x + 0.5 || vy0 > wb.y + 0.5 || vx1 < wb.x + wb.w - 0.5 || vy1 < wb.y + wb.h - 0.5)
                cw.logical = Rect{vx0 + gdp.x, vy0 + gdp.y, vx1 - vx0, vy1 - vy0};
        }
        // The crop as normalized UV within the full-workspace snapshot.
        const Vector2D uvTL{std::clamp((crop.x - m->m_position.x) / m->m_size.x, 0.0, 1.0),
                            std::clamp((crop.y - m->m_position.y) / m->m_size.y, 0.0, 1.0)};
        const Vector2D uvBR{std::clamp((crop.x + crop.w - m->m_position.x) / m->m_size.x, 0.0, 1.0),
                            std::clamp((crop.y + crop.h - m->m_position.y) / m->m_size.y, 0.0, 1.0)};
        const int fbw = std::max(1, (int)std::lround(crop.w * scale));
        const int fbh = std::max(1, (int)std::lround(crop.h * scale));
        for (auto& pb : prevBoxes)
            if (pb.first.lock() == w && pb.second.fb) {
                cw.fb = std::move(pb.second.fb); // last cycle's FB, storage intact
                break;
            }
        // Mid-spring, windows genuinely OVERLAP in the workspace snapshot
        // (the landed window slides over the target's kept half; siblings
        // cross while re-tiling) — a crop taken then contains slivers of
        // the neighbour ("the content gets mixed"). While this window
        // overlaps any sibling, hold its last clean crop; the refresh
        // resumes the moment they separate.
        bool overlapped = false;
        for (auto& o : g_pCompositor->m_windows) {
            if (!o || o == w || !o->m_isMapped || o->isHidden() || o->workspaceID() != w->workspaceID())
                continue;
            const CBox   ob = o->getWindowMainSurfaceBox();
            const double ix = std::min(wb.x + wb.w, ob.x + ob.w) - std::max(wb.x, ob.x);
            const double iy = std::min(wb.y + wb.h, ob.y + ob.h) - std::max(wb.y, ob.y);
            if (ix > 1.0 && iy > 1.0) {
                overlapped = true;
                break;
            }
        }

        // Off-mask windows keep last cycle's crop untouched (their tile's
        // snapshot wasn't re-rendered either) — unless the FB is missing or
        // wrong-sized, which forces a fresh crop regardless.
        bool fresh = (mask & (TileMask{1} << tile)) != 0;
        if (!cw.fb) {
            cw.fb = g_pHyprRenderer->createFB("waveview-win");
            prepCapture(cw.fb, fbw, fbh, m);
            fresh      = true;
            overlapped = false; // no clean crop to keep — even a mixed one beats a blank
        } else if (overlapped) {
            fresh = false; // hold the last clean crop (size drift bridged by cover-crop)
        } else if (cw.fb->m_size != Vector2D(fbw, fbh) || cw.fb->m_drmFormat != (m->useFP16() ? DRM_FORMAT_ABGR16161616F : DRM_FORMAT_ABGR8888)) {
            prepCapture(cw.fb, fbw, fbh, m);
            fresh = true;
        }

        if (fresh && screenTurned(m)) {
            // A turned screen: the snapshot is upright already (`turnUpright`),
            // and a render pass on the turned screen would cut the crop from the
            // wrong corner of its turned work buffer — so the crop is copied
            // straight out of the upright picture.
            copyTurned(srcTex, uvTL, uvBR, WL_OUTPUT_TRANSFORM_NORMAL, cw.fb, fbw, fbh);
            mipmapFB(cw.fb);
        } else if (fresh) {
            CRegion fakeDamage{0, 0, INT16_MAX, INT16_MAX};
            g_pHyprRenderer->beginRender(m, fakeDamage, Render::RENDER_MODE_FULL_FAKE, nullptr, cw.fb);
            glClearColor(0.0F, 0.0F, 0.0F, 0.0F); // transparent: only the window's pixels
            glClear(GL_COLOR_BUFFER_BIT);

            Render::GL::CHyprOpenGLImpl::STextureRenderData td;
            td.allowCustomUV               = true;
            td.primarySurfaceUVTopLeft     = uvTL;
            td.primarySurfaceUVBottomRight = uvBR;
            Render::GL::g_pHyprOpenGL->renderTexture(srcTex, CBox{0.0, 0.0, (double)fbw, (double)fbh}, td);

            g_pHyprRenderer->m_renderData.blockScreenShader = true;
            g_pHyprRenderer->endRender();
            mipmapFB(cw.fb);
        }

        for (auto& pb : prevBoxes) // carry hit-box + slot glide forward across the rebuild
            if (pb.first.lock() == w) {
                cw.screen  = pb.second.screen;
                cw.drawCur = pb.second.drawCur;
                break;
            }

        g_wins.push_back(std::move(cw));
    }
    for (auto& pb : prevBoxes)
        if (pb.second.fb)
            pb.second.fb->release(); // window vanished (or joined a collage): free its texture storage
}

// Render each of the 9 workspaces into its own framebuffer thumbnail. This does
// its own beginRender/endRender per workspace, so it MUST run outside the
// monitor's render pass (we call it from the toggle handler, never from a render
// stage) — nesting render passes corrupts GL state. Snapshots are captured at
// tile resolution; CTexPassElement rescales them to the tile box on draw, so the
// capture size only affects sharpness, never layout. Mirrors hyprexpo's proven
// flow for the 0.55 render API.
// The monitor's reserved top strip (the OPTIONS topbar's exclusive zone) in
// draw-space px. The overview keeps the bar alive in that strip: tiles are
// laid out below it, so the bar gets its own place instead of overlapping
// the top row. (Draw space = transformed pixels; the reserve is logical.)
static double topInset(PHLMONITOR m) {
    return std::round(m->m_reservedArea.top() * m->m_scale);
}

// Is the pointer over the OPTIONS bar's reserved strip? The overview keeps
// the bar alive up there (tiles are laid out below it), so its pills must
// stay hoverable and clickable — the X is the overview's exit. We swallow
// every pointer event while open, so without this the bar would be visible
// but dead (Max, 2026-08-31: "the whole options click does not work on
// overview"). Logical coords: the cursor and the reserve both are.
static bool inTopbarStrip(PHLMONITOR m) {
    if (!m)
        return false;
    const double inset = m->m_reservedArea.top();
    if (inset <= 0.0)
        return false;
    const auto c = g_pInputManager->getMouseCoordsInternal();
    return c.x >= m->m_position.x && c.x < m->m_position.x + m->m_size.x && c.y >= m->m_position.y && c.y < m->m_position.y + inset;
}

// The monitor's USABLE logical area — position/size minus every reserved
// strip. Windows are mapped into tiles against THIS, not the full monitor:
// mapping against the full monitor bakes the bar strip into every tile as
// a dead band no window can ever occupy (the "out gaps" that survived four
// rounds of seam logic — a maximized window must BE the full tile).
struct SUsable {
    double x, y, w, h;
};
static SUsable usableArea(PHLMONITOR m) {
    const double l = m->m_reservedArea.left(), r = m->m_reservedArea.right();
    const double t = m->m_reservedArea.top(), b = m->m_reservedArea.bottom();
    return {m->m_position.x + l, m->m_position.y + t, std::max(1.0, m->m_size.x - l - r),
            std::max(1.0, m->m_size.y - t - b)};
}

// 3x6 tiles below the reserved strip plus the design's top-gap, shifted up
// by the current grid scroll — the ONE tile source shared by draw, capture,
// hit-testing, and the schematic, so they can't disagree.
static int computeTiles(PHLMONITOR m, Rect* out) {
    const double s   = m->m_scale;
    const double top = topInset(m) + std::round(DSN_TOP_GAP * s);
    const int    n   = waveview_workspace_tiles(m->m_transformedSize.x, m->m_transformedSize.y, top,
                                                DSN_GAP * s, DSN_OUTER * s, out);
    for (int i = 0; i < n && i < N_TILES; ++i)
        out[i].y -= g_scroll;
    return n;
}

// The scroll distance of one page flip: page 2's first row lands exactly
// where page 1's did (row 3's unscrolled y minus row 0's).
static double pageStep(PHLMONITOR m) {
    const double saved = g_scroll;
    g_scroll           = 0.0;
    Rect tiles[N_TILES];
    const int n = computeTiles(m, tiles);
    g_scroll    = saved;
    return n == N_TILES ? tiles[9].y - tiles[0].y : 0.0;
}

// The area a screen's grid takes (its first page's 9 tiles, unscrolled), in
// its own draw space.
static CBox gridArea(PHLMONITOR m) {
    const double saved = g_scroll;
    g_scroll           = 0.0;
    Rect      t[N_TILES];
    const int n = computeTiles(m, t);
    g_scroll    = saved;
    if (n < 9)
        return {};
    double x0 = t[0].x, y0 = t[0].y, x1 = t[0].x + t[0].w, y1 = t[0].y + t[0].h;
    for (int i = 1; i < 9; ++i) {
        x0 = std::min(x0, t[i].x);
        y0 = std::min(y0, t[i].y);
        x1 = std::max(x1, t[i].x + t[i].w);
        y1 = std::max(y1, t[i].y + t[i].h);
    }
    return {x0, y0, x1 - x0, y1 - y0};
}
// The fit that draws the page's screen (`g_layMon`) on the overview's screen:
// its grid as large as this screen's own grid allows, kept in shape, centred
// on it. Off when the page is this screen's own.
static SFit pageFit() {
    SFit       f;
    const auto d = g_captureMon.lock();
    const auto l = ovLay();
    if (!d || !l || d == l)
        return f;
    const CBox gd = gridArea(d), gl = gridArea(l);
    if (gd.w <= 0.0 || gd.h <= 0.0 || gl.w <= 0.0 || gl.h <= 0.0)
        return f;
    f.on = true;
    f.k  = std::min(gd.w / gl.w, gd.h / gl.h);
    f.ox = gd.x + (gd.w - gl.w * f.k) / 2.0 - gl.x * f.k;
    f.oy = gd.y + (gd.h - gl.h * f.k) / 2.0 - gl.y * f.k;
    return f;
}

// Debug trace for the drag rounds (Max reproduces, we read the log): appended to
// $XDG_RUNTIME_DIR/waveview-trace.log, ms since plugin load. In the user's own
// tmpfs (never /tmp, which every user shares) and cut back to nothing past 4 MiB:
// it grew without end, several lines a second with the overview up (the night
// audit, 2026-12-18). Closed at unload (each reload had leaked it).
static FILE* g_traceFile = nullptr;
static void  trace(const char* fmt, ...) {
    // (A test compositor names its own file, so its lines never mix with the session's.)
    if (!g_traceFile) {
        std::string path;
        if (const char* t = getenv("WAVEVIEW_TRACE"))
            path = t;
        else if (const char* r = getenv("XDG_RUNTIME_DIR"))
            path = std::string(r) + "/waveview-trace.log";
        else
            path = "/tmp/waveview-trace.log";
        g_traceFile = fopen(path.c_str(), "a");
    }
    FILE* f = g_traceFile;
    if (!f)
        return;
    struct stat st;
    if (fstat(fileno(f), &st) == 0 && st.st_size > 4 * 1024 * 1024 && ftruncate(fileno(f), 0) == 0)
        fprintf(f, "(trace cut back at 4 MiB)\n");
    static const auto t0 = Time::steadyNow();
    fprintf(f, "%9.1f ", std::chrono::duration<double, std::milli>(Time::steadyNow() - t0).count());
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fflush(f);
}

// `mask`: which tiles to re-render. A commit touches at most two workspaces;
// re-rendering all 18 at the 20fps boost (~360 workspace renders/s) is what
// froze the drag after a few movements. Skipped tiles keep their snapshot.
// SHARED DESKS (Max, 2026-11-12): a page's desks can be on any screen, so the
// page is photographed screen by screen — each desk on the screen it is on,
// at that screen's size. `g_capMine`: the tiles of the screen being done; the
// loops that free or re-decide a tile's state keep to those.
static TileMask   g_capMine = ALL_TILES;
static PHLMONITOR tileMon(int tile) {
    if (const auto ws = g_pCompositor->getWorkspaceByID(wsFor(tile)))
        if (const auto wm = ws->m_monitor.lock(); wm && wm->m_enabled)
            return wm;
    return g_captureMon.lock(); // no such desk yet: nothing to photograph, the map's screen stands in
}
static void captureWorkspacesOn(PHLMONITOR m, TileMask mask);
// The part of tile `t` (laid out for screen `lay`) that a desk living on screen
// `tm` takes: all of it on the map's own screen, else the largest piece of it
// in `tm`'s shape, centred — the desk keeps its shape in its tile.
static Rect tileSeat(PHLMONITOR lay, const Rect& t, PHLMONITOR tm) {
    if (!tm || tm == lay)
        return t;
    const SUsable u = usableArea(tm);
    const double  k = std::min(t.w / u.w, t.h / u.h);
    return Rect{t.x + (t.w - u.w * k) / 2.0, t.y + (t.h - u.h * k) / 2.0, u.w * k, u.h * k};
}
static void captureWorkspaces(PHLMONITOR d, TileMask mask = ALL_TILES) {
    if (const auto cm = g_captureMon.lock())
        d = cm;
    if (!d)
        return;
    std::vector<std::pair<PHLMONITOR, TileMask>> screens{{d, TileMask{0}}}; // the map's own first: it photographs the backdrop
    for (int i = 0; i < N_TILES; ++i) {
        const auto tm = tileMon(i);
        auto       it = std::ranges::find_if(screens, [&](const auto& e) { return e.first == tm; });
        if (it == screens.end()) {
            screens.emplace_back(tm, 0u);
            it = screens.end() - 1;
        }
        it->second |= TileMask{1} << i;
    }
    for (const auto& [mon, mine] : screens) {
        g_capMine = mine;
        captureWorkspacesOn(mon, mask);
    }
    g_capMine = ALL_TILES;
    // What no screen's pass owns any more: a window gone, off the page, or
    // whose desk went to a screen since.
    std::erase_if(g_wins, [](const CapWin& cw) {
        const auto w = cw.win.lock();
        if (!w)
            return true;
        if (g_dragReal && w == g_dragWin.lock())
            return false;
        return tileFor(w->workspaceID()) < 0 || w->m_monitor.lock() != cw.mon.lock();
    });
}
static void captureWorkspacesOn(PHLMONITOR m, TileMask mask) {
    if (!m)
        return;

    Rect tiles[N_TILES];
    if (computeTiles(m, tiles) < N_TILES)
        return;
    const auto capT0 = Time::steadyNow();

    Render::GL::g_pHyprOpenGL->makeEGLCurrent();

    // Render each workspace at FULL monitor resolution; CTexPassElement scales the
    // texture down into the tile on draw. Rendering into a tile-sized box instead
    // makes renderWorkspace clip surfaces (only decorations survive) — so don't.
    const CBox monbox{0.0, 0.0, m->m_pixelSize.x, m->m_pixelSize.y};
    const auto startedOn = m->m_activeWorkspace;

    g_pHyprRenderer->m_bBlockSurfaceFeedback = true; // don't send frame callbacks for the fake render
    g_capturing                              = true; // suppress our own render hook while we render into thumbnails
    m->m_solitaryClient.reset(); // clear the "one fullscreen window covers all" optimization, else renderWorkspace draws only that window (Hyprland recomputes it next frame)
    if (startedOn)
        startedOn->m_visible = false; // hide the real active ws; otherwise its on-screen windows bleed into every tile

    // Occupancy: an empty workspace's snapshot is never sampled (the
    // backdrop is g_bgFB; minis crop from their OWN tile's snapshot), so
    // rendering it is pure waste — and each FB is monitor-res ABGR
    // (~25MB at 3200x2000). Empty tiles are skipped AND their FBs freed;
    // an occupied tile with no valid FB is captured even off-mask (a
    // window can land on a previously-empty view mid-boost — without the
    // force it would vanish from the grid until the next full pass).
    TileMask occupied = 0;
    for (auto& w : g_pCompositor->m_windows) {
        if (!w || !w->m_isMapped || w->isHidden() || w->monitorID() != m->m_id)
            continue;
        if (const int t = tileFor(w->workspaceID()); t >= 0)
            occupied |= (TileMask{1} << t);
    }

    // STAGE 2: decide which tiles show their collage, and where every window
    // of those tiles sits — before any pixels move, so the snapshot loop can
    // solo-capture exactly the windows the collage needs.
    computeTileSpreads(m, mask, occupied);
    sweepSolos();

    for (int i = 0; i < N_TILES; ++i) {
        if (!(g_capMine & (TileMask{1} << i)))
            continue; // another screen's desk
        auto& fb = g_fbs[i];
        if (!(occupied & (TileMask{1} << i))) {
            if (fb) {
                fb->release();
                fb.reset();
            }
            g_tileCaptured[i] = false;
            continue;
        }
        const bool collage = g_tileSpread[i].on;
        if (!(mask & (TileMask{1} << i)) && g_tileCaptured[i] &&
            (collage || (fb && fb->m_size == uprightSize(m) && fb->m_drmFormat == (m->useFP16() ? DRM_FORMAT_ABGR16161616F : DRM_FORMAT_ABGR8888))))
            continue; // not dirty: last photograph stands
        if (collage) {
            // A collage tile is drawn from its SOLOS alone (every window
            // rendered ALONE — the stacked snapshot would hold the occluder's
            // pixels at a buried rect and was never sampled): no snapshot.
            if (fb) {
                fb->release();
                fb.reset();
            }
        } else {
            if (!fb)
                fb = g_pHyprRenderer->createFB("waveview");
            prepCapture(fb, monbox.w, monbox.h, m);

            CRegion fakeDamage{0, 0, INT16_MAX, INT16_MAX};
            g_pHyprRenderer->beginRender(m, fakeDamage, Render::RENDER_MODE_FULL_FAKE, nullptr, fb);
            glClearColor(0.0F, 0.0F, 0.0F, 1.0F);
            glClear(GL_COLOR_BUFFER_BIT);

            if (const auto ws = g_pCompositor->getWorkspaceByID(wsFor(i))) {
                m->m_activeWorkspace = ws; // renderWorkspace draws the monitor's active ws
                // Snap this workspace's windows to their on-screen positions (non-active
                // workspaces are parked offscreen), else renderWorkspace captures nothing
                // of it. instant=true so the real desktop doesn't visibly animate.
                g_pDesktopAnimationManager->startAnimation(ws, CDesktopAnimationManager::ANIMATION_TYPE_IN, true, true);
                ws->m_visible = true;
                g_pHyprRenderer->renderWorkspace(m, ws, Time::steadyNow(), monbox);
                ws->m_visible = false;
                g_pDesktopAnimationManager->startAnimation(ws, CDesktopAnimationManager::ANIMATION_TYPE_OUT, false, true);
            }

            g_pHyprRenderer->m_renderData.blockScreenShader = true;
            g_pHyprRenderer->endRender();
            turnUpright(fb, m); // (a turned screen's picture stands up: see `turnUpright`)
        }
        g_tileCaptured[i] = true;

        // A hiding tile needs each of its windows ALONE. Same on-screen
        // juggling as a snapshot, one render pass per window — never nested
        // (nesting render passes corrupts GL).
        if (collage)
            if (const auto ws = g_pCompositor->getWorkspaceByID(wsFor(i))) {
                m->m_activeWorkspace = ws;
                g_pDesktopAnimationManager->startAnimation(ws, CDesktopAnimationManager::ANIMATION_TYPE_IN, true, true);
                ws->m_visible = true;
                captureSolosForTile(m, i, monbox);
                ws->m_visible = false;
                g_pDesktopAnimationManager->startAnimation(ws, CDesktopAnimationManager::ANIMATION_TYPE_OUT, false, true);
            }
    }

    // With the workspace snapshots ready, build the two things we actually
    // draw: the single wallpaper backdrop (skipped on partial captures —
    // wallpaper doesn't change mid-drag), and one cropped texture per window.
    if ((mask == ALL_TILES || !g_bgFB) && m == g_captureMon.lock())
        captureBackdrop(m, monbox);
    const auto capT1 = Time::steadyNow();
    captureWindows(m, mask);
    const auto capT2 = Time::steadyNow();

    g_capturing                              = false;
    g_pHyprRenderer->m_bBlockSurfaceFeedback = false;
    m->m_activeWorkspace                     = startedOn;
    if (startedOn) {
        startedOn->m_visible = true; // restore the real active workspace on the live desktop
        g_pDesktopAnimationManager->startAnimation(startedOn, CDesktopAnimationManager::ANIMATION_TYPE_IN, true, true);
    }

    keepClientsPainting(m);
    if (!g_captureMon.lock()) // set at the open: `m` may be the screen of the page shown, not the overview's
        g_captureMon = m;
    if (mask == ALL_TILES) {
        (void)scanWindowChanges(m); // a full pass photographed everything: the signatures match it now
        g_dirtyTiles = 0;
    }
    trace("capture mask=%05x wins=%zu dur=%.1fms (tiles %.1f, crops %.1f)", mask, g_wins.size(),
          std::chrono::duration<double, std::milli>(Time::steadyNow() - capT0).count(),
          std::chrono::duration<double, std::milli>(capT1 - capT0).count(),
          std::chrono::duration<double, std::milli>(capT2 - capT1).count());
}

// Release every capture buffer: the workspace snapshots, the backdrop, and
// the per-window crops — roughly half a GB of VRAM at 3200x2000. Runs at
// full-close (the overview holds GPU memory only while it's on screen; the
// reopen recaptures everything anyway) and at unload. Safe mid-frame: the
// render pass was cleared at this frame's beginRender, so no queued element
// still references these textures.
static void freeCaptures() {
    if (g_slideFb) {
        g_slideFb->release();
        g_slideFb.reset();
    }
    g_slideProg = 1.0f;
    for (auto& fb : g_fbs) {
        if (fb)
            fb->release();
        fb.reset();
    }
    if (g_bgFB) {
        g_bgFB->release();
        g_bgFB.reset();
    }
    for (auto& cw : g_wins)
        if (cw.fb)
            cw.fb->release();
    g_wins.clear();
    for (auto& c : g_tileCaptured)
        c = false;
    for (auto& ts : g_tileSpread) {
        ts.on = false;
        ts.slots.clear();
    }
    for (auto& sc : g_solo)
        if (sc.fb)
            sc.fb->release();
    g_solo.clear();
    if (g_spreadSrcFB) { // shared with the level-1 spread; both free it guarded
        g_spreadSrcFB->release();
        g_spreadSrcFB.reset();
    }
}

// ---- The spread's machinery ---------------------------------------------------
// (State and the ladder story live with the globals near the top.)

// The spread's cast, in draw order: tiled first, then floating (the desktop's
// own stacking), the fullscreen window last — it covers everything out there,
// so its card rides on top in here. Pinned floats show on every workspace and
// join the cast.
// Whether `w` is one of the app the spread of one app shows (its class or
// the class it opened with, as the dock knows it).
static bool spreadAppWindow(PHLWINDOW w) {
    auto lower = [](std::string s) {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        return s;
    };
    return lower(w->m_initialClass) == g_spreadApp || lower(w->fetchClass()) == g_spreadApp;
}

static std::vector<PHLWINDOW> spreadPopulation(PHLMONITOR m) {
    std::vector<PHLWINDOW> tiled, floating;
    PHLWINDOW              fs;
    const auto             wsid = m->activeWorkspaceID();
    if (!g_spreadApp.empty()) {
        // One app's windows, this workspace's first, then the others' —
        // never a special workspace's (the stage's park, the minimized).
        std::vector<PHLWINDOW> here, away;
        for (auto& w : g_pCompositor->m_windows) {
            if (!w || !w->m_isMapped || w->isHidden() || w->m_fadingOut || w->monitorID() != m->m_id)
                continue;
            if (!w->m_workspace || w->onSpecialWorkspace() || !spreadAppWindow(w))
                continue;
            (w->workspaceID() == wsid ? here : away).push_back(w);
        }
        here.insert(here.end(), away.begin(), away.end());
        return here;
    }
    for (auto& w : g_pCompositor->m_windows) {
        if (!w || !w->m_isMapped || w->isHidden() || w->m_fadingOut || w->monitorID() != m->m_id)
            continue;
        if (w->workspaceID() != wsid && !w->m_pinned)
            continue;
        if (w->isFullscreen())
            fs = w;
        else
            (w->m_isFloating ? floating : tiled).push_back(w);
    }
    tiled.insert(tiled.end(), floating.begin(), floating.end());
    if (fs)
        tiled.push_back(fs);
    return tiled;
}

// The window's box in logical coords, aimed at where it is GOING (spring
// goals) — the same trick CapWin::logical uses, so a mid-spring desktop
// spreads from its landed state, not a transient.
static Rect spreadHome(PHLWINDOW w) {
    const CBox     wb  = w->getWindowMainSurfaceBox();
    const Vector2D gdp = w->m_realPosition->goal() - w->m_realPosition->value();
    const Vector2D gds = w->m_realSize->goal() - w->m_realSize->value();
    return Rect{wb.x + gdp.x, wb.y + gdp.y, wb.w + gds.x, wb.h + gds.y};
}

// How far a spread CARD extends past the surface box: Golem's bar above a
// window that wears one (`Bars::barShown`: the floats as made, the tiles too
// when the owner chose so — it had been "every float", which also stood the
// bare browser's card 25 px too tall), the border all around; a fullscreen
// window is bare. The card is the
// window AS IT LOOKS on the desktop (Max, 2026-09-16: "the windows [should]
// have the bar on [the spread]; the bars should vanish only on the
// overview") — the 3x3's minis stay bare surface crops.
static void cardExtents(PHLWINDOW w, double& top, double& side) {
    if (w->isFullscreen()) {
        top  = 0.0;
        side = 0.0;
        return;
    }
    side = (double)w->getRealBorderSize();
    top  = side + (Bars::barShown(w) ? (double)GOLEM_BAR_HEIGHT : 0.0);
}

// The level-1 spread's unit of layout, capture and hit-testing: the whole
// card. (Stage 2 keeps using [`spreadHome`] — its tile minis are bar-less, so
// slots from surface boxes keep slot and pixels the same aspect.)
static Rect spreadCard(PHLWINDOW w) {
    Rect   r = spreadHome(w);
    double top = 0.0, side = 0.0;
    cardExtents(w, top, side);
    return Rect{r.x - side, r.y - top, r.w + 2.0 * side, r.h + top + side};
}

// STAGE 2's layout: which tiles hide windows, and where each window sits
// once spread. Slots are computed in the SAME space as the level-1 spread
// (the monitor's usable area, same margins, same gap), so a tile shows the
// very collage the spread shows full-screen — the escalation morph is a pure
// scale. Off-mask tiles keep their collage exactly like they keep their
// snapshot; a mid-drag window is out of its collage like it is out of its
// tile (its parked-offscreen box would poison the layout).
static void computeTileSpreads(PHLMONITOR m, TileMask mask, TileMask occupied) {
    for (int i = 0; i < N_TILES; ++i) {
        if (!(g_capMine & (TileMask{1} << i)))
            continue; // another screen's desk
        if (!(mask & (TileMask{1} << i)) && g_tileCaptured[i])
            continue; // not dirty: last collage stands with the last photograph
        auto& ts = g_tileSpread[i];
        ts.on    = false;
        ts.slots.clear();
        if (!(occupied & (TileMask{1} << i)))
            continue;
        // THE SAME LAYOUT AS THE LEVEL-1 SPREAD, input for input (Max,
        // 2026-09-25: *"the spread order should remain to the overview"*).
        // This used to lay out bare SURFACE boxes in raw m_windows order while
        // the spread laid out CARDS (bar + border) in spreadPopulation's order
        // (tiled, floating, fullscreen) — the bar changes every float's aspect,
        // the justified collage picks rows by aspect, so the two could land
        // different rows and the windows SWAPPED at the escalation. Now: the
        // same population order, the same cards, then each card's slot is
        // inset to where its CONTENT sits in it (the minis stay bar-less).
        std::vector<PHLWINDOW> tiled, floating;
        PHLWINDOW              fs;
        for (auto& w : g_pCompositor->m_windows) {
            if (!w || !w->m_isMapped || w->isHidden() || w->m_fadingOut || w->monitorID() != m->m_id)
                continue;
            if (tileFor(w->workspaceID()) != i)
                continue;
            if (g_dragReal && w == g_dragWin.lock())
                continue;
            if (w->isFullscreen())
                fs = w;
            else
                (w->m_isFloating ? floating : tiled).push_back(w);
        }
        std::vector<PHLWINDOW> wins = std::move(tiled);
        wins.insert(wins.end(), floating.begin(), floating.end());
        if (fs)
            wins.push_back(fs);
        if (wins.empty())
            continue;
        std::vector<Rect> boxes, cards;
        boxes.reserve(wins.size());
        cards.reserve(wins.size());
        for (const auto& w : wins) {
            boxes.push_back(spreadHome(w));
            cards.push_back(spreadCard(w));
        }
        if (!waveview_needs_spread(boxes.data(), (int)boxes.size()) && !anyOutOfView(cards, m))
            continue; // (a put-away window counts as hidden — see anyOutOfView)
        std::vector<Rect> slots(wins.size());
        const SUsable     u = usableArea(m);
        waveview_spread_layout(cards.data(), (int)cards.size(), u.x + DSN_SPREAD_MARGIN, u.y + DSN_SPREAD_MARGIN,
                               std::max(1.0, u.w - 2.0 * DSN_SPREAD_MARGIN), std::max(1.0, u.h - 2.0 * DSN_SPREAD_MARGIN),
                               DSN_SPREAD_GAP, slots.data());
        ts.on = true;
        for (size_t k = 0; k < wins.size(); ++k) {
            const Rect&  c  = cards[k];
            const Rect&  b  = boxes[k];
            const double kx = c.w > 0.0 ? slots[k].w / c.w : 1.0;
            const double ky = c.h > 0.0 ? slots[k].h / c.h : 1.0;
            ts.slots.emplace_back(wins[k], Rect{slots[k].x + (b.x - c.x) * kx, slots[k].y + (b.y - c.y) * ky, b.w * kx, b.h * ky});
        }
    }
}

// Render each window of a hiding tile ALONE (standalone reaches buried
// windows) into the shared monitor scratch, then crop it into its own solo
// texture. The caller has the workspace snapped on-screen and visible, and
// calls from OUTSIDE any render pass.
// A PUT-AWAY window (Max, 2026-09-25: parked mostly off a screen edge so it
// can be pulled back later) used to come out as garbage: the card crop is a UV
// rect within a MONITOR-sized render, clamped to the monitor — so only the
// sliver on screen was cropped, then stretched across the whole card.
//
// So it is rendered SHIFTED fully on-screen and the shifted box is cropped.
// The shift rides `m_floatingOffset` — Hyprland's own render-only offset,
// honoured CONSISTENTLY by the surface pass, its visibility box, border,
// shadow and our bar. A render-modifier translate was tried first and only
// moved the paint, not the damage/scissor regions each element clips with
// (window content, border and bar each clip differently) — a window off the
// LEFT edge lost 2/3 of its content, one off the RIGHT lost 2/3 of its bar.
// The offset must hold until `endRender` (the pass draws there): call
// `endWindowCrop` right after it. Windows already on screen: no shift.
struct SWindowCrop {
    CBox     box;   // the box to crop, logical
    Vector2D saved; // the window's own floating offset, restored by endWindowCrop
    Vector2D shift;
};
static SWindowCrop renderWindowForCrop(PHLWINDOW w, PHLMONITOR m, const CBox& cb, bool covered) {
    const double mx = m->m_position.x, my = m->m_position.y, mw = m->m_size.x, mh = m->m_size.y;
    auto fit = [](double pos, double len, double lo, double span) {
        double d = 0.0;
        if (pos + len > lo + span)
            d = (lo + span) - (pos + len);
        if (pos + d < lo)
            d = lo - pos; // larger than the monitor: keep the top-left
        return std::round(d);
    };
    SWindowCrop c;
    c.shift = Vector2D{fit(cb.x, cb.w, mx, mw), fit(cb.y, cb.h, my, mh)};
    c.saved = w->m_floatingOffset;
    c.box   = CBox{cb.x + c.shift.x, cb.y + c.shift.y, cb.w, cb.h};
    w->m_floatingOffset = c.saved + c.shift;
    g_pHyprRenderer->renderWindow(w, m, Time::steadyNow(), !covered, Render::RENDER_PASS_ALL, false, covered);
    return c;
}
static void endWindowCrop(PHLWINDOW w, const SWindowCrop& c) {
    w->m_floatingOffset = c.saved;
}

static void captureSolosForTile(PHLMONITOR m, int tile, const CBox& monbox) {
    if (!g_spreadSrcFB)
        g_spreadSrcFB = g_pHyprRenderer->createFB("waveview-spread-src");
    prepCapture(g_spreadSrcFB, monbox.w, monbox.h, m);
    const double scale = m->m_scale;
    for (auto& [ref, slot] : g_tileSpread[tile].slots) {
        const auto w = ref.lock();
        if (!w)
            continue;
        const CBox wb = w->getWindowMainSurfaceBox();
        if (wb.w <= 1.0 || wb.h <= 1.0)
            continue;

        // Normally DECORATED and card-sized: the solo carries the window's
        // bar and border, so the close's landing act can fade that chrome in
        // (the "bars coming back" fix). BUT a window fully COVERED by a
        // fullscreen sibling has effectiveAlpha 0, and renderWindow SKIPS an
        // alpha-0 window unless it is `standalone` — so its solo came back
        // blank and the overview tile dropped it entirely (Max, 2026-09-16:
        // "i go from stage to overview and there is no windows"). Render a
        // covered window STANDALONE (bare, but it appears); visible windows
        // keep the decorated path.
        const bool covered = w->effectiveAlpha() <= 0.001F;
        CRegion    fakeDamage{0, 0, INT16_MAX, INT16_MAX};
        g_pHyprRenderer->beginRender(m, fakeDamage, Render::RENDER_MODE_FULL_FAKE, nullptr, g_spreadSrcFB);
        glClearColor(0.0F, 0.0F, 0.0F, 0.0F);
        glClear(GL_COLOR_BUFFER_BIT);
        double top = 0.0, side = 0.0;
        cardExtents(w, top, side);
        const CBox cb{wb.x - side, wb.y - top, wb.w + 2.0 * side, wb.h + top + side};
        const auto crop = renderWindowForCrop(w, m, cb, covered);
        g_pHyprRenderer->m_renderData.blockScreenShader = true;
        g_pHyprRenderer->endRender();
        endWindowCrop(w, crop);
        const CBox cc = crop.box;

        const double u0 = std::clamp((cc.x - m->m_position.x) / m->m_size.x, 0.0, 1.0);
        const double v0 = std::clamp((cc.y - m->m_position.y) / m->m_size.y, 0.0, 1.0);
        const double u1 = std::clamp((cc.x + cc.w - m->m_position.x) / m->m_size.x, 0.0, 1.0);
        const double v1 = std::clamp((cc.y + cc.h - m->m_position.y) / m->m_size.y, 0.0, 1.0);
        if (u1 - u0 <= 0.0 || v1 - v0 <= 0.0)
            continue;
        const auto srcTex = g_spreadSrcFB->getTexture();
        if (!srcTex)
            continue;

        const int fbw = std::max(1, (int)std::lround(cb.w * scale));
        const int fbh = std::max(1, (int)std::lround(cb.h * scale));
        auto*     sc  = soloFor(w, true);
        if (!sc->fb)
            sc->fb = g_pHyprRenderer->createFB("waveview-solo");
        prepCapture(sc->fb, fbw, fbh, m);

        if (screenTurned(m)) // (cut straight out of the turned picture, upright: see `turnUpright`)
            copyTurned(srcTex, {u0, v0}, {u1, v1}, m->m_transform, sc->fb, fbw, fbh);
        else {
            g_pHyprRenderer->beginRender(m, fakeDamage, Render::RENDER_MODE_FULL_FAKE, nullptr, sc->fb);
            glClearColor(0.0F, 0.0F, 0.0F, 0.0F);
            glClear(GL_COLOR_BUFFER_BIT);
            Render::GL::CHyprOpenGLImpl::STextureRenderData td;
            td.allowCustomUV               = true;
            td.primarySurfaceUVTopLeft     = Vector2D(u0, v0);
            td.primarySurfaceUVBottomRight = Vector2D(u1, v1);
            Render::GL::g_pHyprOpenGL->renderTexture(srcTex, CBox{0.0, 0.0, (double)fbw, (double)fbh}, td);
            g_pHyprRenderer->m_renderData.blockScreenShader = true;
            g_pHyprRenderer->endRender();
        }
        mipmapFB(sc->fb);
    }
}

// Whether the current workspace hides anything — i.e. whether the spread rung
// exists on this monitor right now. Tiled layouts (edges kiss, never cross)
// and lone windows answer no, and the swipe goes straight to the overview.
// A window hanging past the monitor's edge (put away) is HIDDEN too — the
// spread brings it into view (Max, 2026-09-25: *"windows… out the visual
// space, lets use spread also to bring them (they count as overlapped)"*).
// Even a lone one.
static bool anyOutOfView(const std::vector<Rect>& boxes, PHLMONITOR m) {
    constexpr double EPS = 2.0;
    for (const auto& b : boxes)
        if (b.x < m->m_position.x - EPS || b.y < m->m_position.y - EPS || b.x + b.w > m->m_position.x + m->m_size.x + EPS ||
            b.y + b.h > m->m_position.y + m->m_size.y + EPS)
            return true;
    return false;
}

static bool wsNeedsSpread(PHLMONITOR m) {
    if (!m)
        return false;
    const auto pop = spreadPopulation(m);
    if (pop.empty())
        return false;
    std::vector<Rect> boxes;
    boxes.reserve(pop.size());
    for (const auto& w : pop)
        boxes.push_back(spreadCard(w)); // a bar hiding something is hiding too
    return waveview_needs_spread(boxes.data(), (int)boxes.size()) != 0 || anyOutOfView(boxes, m);
}

// (Re)build g_spreadWins from a population: fresh homes, a fresh brain
// layout, captures and glide state carried across by window — so a
// mid-spread re-layout (a window opened or closed) glides instead of
// flashing blank.
static void layoutSpread(PHLMONITOR m, const std::vector<PHLWINDOW>& pop) {
    const size_t      n = pop.size();
    std::vector<Rect> homes(n), slots(n);
    for (size_t i = 0; i < n; ++i)
        homes[i] = spreadCard(pop[i]); // the CARD (bar + border) is the layout unit

    const SUsable u = usableArea(m);
    waveview_spread_layout(homes.data(), (int)n, u.x + DSN_SPREAD_MARGIN, u.y + DSN_SPREAD_MARGIN,
                           std::max(1.0, u.w - 2.0 * DSN_SPREAD_MARGIN), std::max(1.0, u.h - 2.0 * DSN_SPREAD_MARGIN),
                           DSN_SPREAD_GAP, slots.data());

    std::vector<SpreadWin> next(n);
    for (size_t i = 0; i < n; ++i) {
        next[i].win    = pop[i];
        next[i].home   = homes[i];
        next[i].spread = slots[i];
        for (auto& old : g_spreadWins)
            if (old.win.lock() == pop[i]) {
                next[i].fb      = std::move(old.fb); // keep the texture storage (churn lesson from captureWindows)
                next[i].drawCur = old.drawCur;
                next[i].screen  = old.screen;
                break;
            }
    }
    for (auto& old : g_spreadWins)
        if (old.fb)
            old.fb->release(); // window left the cast: free its texture
    g_spreadWins = std::move(next);
}

// Capture every card's true pixels. renderWindow with `standalone` reaches a
// BURIED window (alpha forced opaque, corners square — we round at draw), and
// rendering into a monitor-sized scratch then cropping by UV is the proven
// flow from captureWindows — smaller render targets clip surfaces. Runs
// outside the render pass, like every capture here.
static void captureSpreadTextures(PHLMONITOR m, bool alsoBackdrop) {
    Render::GL::g_pHyprOpenGL->makeEGLCurrent();

    const CBox monbox{0.0, 0.0, m->m_pixelSize.x, m->m_pixelSize.y};
    g_pHyprRenderer->m_bBlockSurfaceFeedback = true;
    g_capturing                              = true;
    m->m_solitaryClient.reset(); // else a fullscreen window would be the only thing renderWindow ever draws

    if (!g_spreadSrcFB)
        g_spreadSrcFB = g_pHyprRenderer->createFB("waveview-spread-src");
    prepCapture(g_spreadSrcFB, monbox.w, monbox.h, m);

    const double scale = m->m_scale;
    for (auto& sw : g_spreadWins) {
        const auto w = sw.win.lock();
        if (!w)
            continue;
        const CBox wb = w->getWindowMainSurfaceBox();
        if (wb.w <= 1.0 || wb.h <= 1.0)
            continue;

        // The window alone, at its real position, into the scratch — with
        // its DECORATIONS: the card is the window as it looks (bar, border,
        // baked corners; Max, 2026-09-16). `standalone` hard-disables
        // decorations, so this is a plain decorated render; it still reaches
        // a buried window (occlusion lives in damage/pass logic, not here) —
        // EXCEPT a window whose alpha is 0 (covered by a fullscreen sibling),
        // which renderWindow skips unless `standalone`; render those bare so
        // they still appear (the overview's covered-window fix, same class).
        const bool covered = w->effectiveAlpha() <= 0.001F;
        CRegion    fakeDamage{0, 0, INT16_MAX, INT16_MAX};
        // A window of ANOTHER workspace (the spread of one app): that
        // workspace is made the shown one for its render, its windows snapped
        // on screen — the overview's own juggling (captureWorkspaces) — and
        // put back right after.
        const auto   realActive = m->m_activeWorkspace;
        PHLWORKSPACE away       = (w->m_workspace && w->m_workspace != realActive) ? w->m_workspace : nullptr;
        if (away) {
            m->m_activeWorkspace = away;
            g_pDesktopAnimationManager->startAnimation(away, CDesktopAnimationManager::ANIMATION_TYPE_IN, true, true);
            away->m_visible = true;
        }
        g_pHyprRenderer->beginRender(m, fakeDamage, Render::RENDER_MODE_FULL_FAKE, nullptr, g_spreadSrcFB);
        glClearColor(0.0F, 0.0F, 0.0F, 0.0F);
        glClear(GL_COLOR_BUFFER_BIT);
        // Crop the CARD box — bar strip and border included — into its own
        // texture (UV within the monitor). The shadow stays outside the
        // crop; what little enters the corner cutouts reads as depth.
        double top = 0.0, side = 0.0;
        cardExtents(w, top, side);
        const CBox cb{wb.x - side, wb.y - top, wb.w + 2.0 * side, wb.h + top + side};
        const auto crop = renderWindowForCrop(w, m, cb, covered); // a put-away window comes in whole
        g_pHyprRenderer->m_renderData.blockScreenShader = true;
        g_pHyprRenderer->endRender();
        endWindowCrop(w, crop);
        if (away) {
            away->m_visible = false;
            g_pDesktopAnimationManager->startAnimation(away, CDesktopAnimationManager::ANIMATION_TYPE_OUT, false, true);
            m->m_activeWorkspace = realActive;
        }
        const CBox cc = crop.box;

        const double u0 = std::clamp((cc.x - m->m_position.x) / m->m_size.x, 0.0, 1.0);
        const double v0 = std::clamp((cc.y - m->m_position.y) / m->m_size.y, 0.0, 1.0);
        const double u1 = std::clamp((cc.x + cc.w - m->m_position.x) / m->m_size.x, 0.0, 1.0);
        const double v1 = std::clamp((cc.y + cc.h - m->m_position.y) / m->m_size.y, 0.0, 1.0);
        if (u1 - u0 <= 0.0 || v1 - v0 <= 0.0)
            continue;
        const auto srcTex = g_spreadSrcFB->getTexture();
        if (!srcTex)
            continue;

        const int fbw = std::max(1, (int)std::lround(cb.w * scale));
        const int fbh = std::max(1, (int)std::lround(cb.h * scale));
        if (!sw.fb)
            sw.fb = g_pHyprRenderer->createFB("waveview-spread-win");
        prepCapture(sw.fb, fbw, fbh, m);

        if (screenTurned(m)) { // (cut straight out of the turned picture, upright: see `turnUpright`)
            copyTurned(srcTex, {u0, v0}, {u1, v1}, m->m_transform, sw.fb, fbw, fbh);
            continue;
        }
        g_pHyprRenderer->beginRender(m, fakeDamage, Render::RENDER_MODE_FULL_FAKE, nullptr, sw.fb);
        glClearColor(0.0F, 0.0F, 0.0F, 0.0F);
        glClear(GL_COLOR_BUFFER_BIT);
        Render::GL::CHyprOpenGLImpl::STextureRenderData td;
        td.allowCustomUV               = true;
        td.primarySurfaceUVTopLeft     = Vector2D(u0, v0);
        td.primarySurfaceUVBottomRight = Vector2D(u1, v1);
        Render::GL::g_pHyprOpenGL->renderTexture(srcTex, CBox{0.0, 0.0, (double)fbw, (double)fbh}, td);
        g_pHyprRenderer->m_renderData.blockScreenShader = true;
        g_pHyprRenderer->endRender();
    }

    if (alsoBackdrop || !g_bgFB)
        captureBackdrop(m, monbox);

    g_capturing                              = false;
    g_pHyprRenderer->m_bBlockSurfaceFeedback = false;

    // Buried clients only keep painting if someone asks for frames — the
    // whole point of the spread is watching them come out alive (one app's
    // spread: every workspace its windows are on).
    std::vector<int64_t> asked;
    if (const auto ws = g_pCompositor->getWorkspaceByID(g_spreadWs)) {
        g_pHyprRenderer->sendFrameEventsToWorkspace(m, ws, Time::steadyNow());
        asked.push_back(g_spreadWs);
    }
    for (auto& sw : g_spreadWins)
        if (const auto w = sw.win.lock(); w && w->m_workspace && std::find(asked.begin(), asked.end(), w->workspaceID()) == asked.end()) {
            g_pHyprRenderer->sendFrameEventsToWorkspace(m, w->m_workspace, Time::steadyNow());
            asked.push_back(w->workspaceID());
        }
}

// Release everything the spread holds. Its VRAM lifetime mirrors the
// overview's: held only while on screen.
// Release the level-1 cards' textures; the next layout allocates fresh ones.
static void freeSpreadCards() {
    for (auto& sw : g_spreadWins)
        if (sw.fb)
            sw.fb->release();
    g_spreadWins.clear();
}

static void freeSpread() {
    for (auto& sw : g_spreadWins)
        if (sw.fb)
            sw.fb->release();
    g_spreadWins.clear();
    if (g_spreadSrcFB) {
        g_spreadSrcFB->release();
        g_spreadSrcFB.reset();
    }
    // The backdrop is shared with the overview; only drop it when the
    // overview isn't the one still using it.
    if (!g_active && g_bgFB) {
        g_bgFB->release();
        g_bgFB.reset();
    }
}

// The spread reached fully-closed (or something snapped it away): forget it.
// `tellDaemon = false` is the escalation hand-off: the daemon's conceal
// (dock hidden) carries straight into the overview's own overview-on — an
// off/on pair on two detached socket threads could land out of order.
static void finishSpreadClose(bool tellDaemon = true) {
    if (tellDaemon)
        notifyWaverunner(false); // the dock comes back with the desktop
    g_spreadActive = false;
    g_spreadTarget = 0.0f;
    g_spreadAnim   = 0.0f;
    g_ownedButtons.clear();
    g_ownedKeys.clear();
    g_spreadWs     = -1;
    g_spreadApp.clear();
    g_spreadHover.reset();
    g_spreadPick.reset();
    g_spreadMon.reset();
    // Same deferral as the overview's close: freeing the cards' VRAM at the
    // hand-off frame is what blinked the wallpaper.
    g_freePending = true;
    if (!g_active && g_liveTimer)
        g_liveTimer->updateTimeout(std::chrono::milliseconds(450));
}

// THE ONE SPRING (design standard 0.1, D13): re-reads Hyprland's `easy` spring
// and, when it differs from the one the tables were built from, rebuilds them
// all. Called where a motion STARTS from rest — the overview's toggle, the
// spread's open, a minimize or restore fly while no other fly is up — so a
// config reload that redefines `easy` reaches the next motion, not one in
// flight. Unchanged, it is two hash lookups. No listener, no timer: nothing
// outlives a plugin unload.
static void syncEasySpring() {
    if (!g_pAnimationManager || !g_pAnimationManager->springExists("easy"))
        return; // not (yet) defined: keep what the tables have
    const auto s = g_pAnimationManager->getSpring("easy");
    if (!s)
        return;
    const SSpring e{s->stiffness, s->damping, s->mass};
    if (!(e.k > 0.0f && e.c > 0.0f && e.m > 0.0f))
        return;
    if (e.k == g_easy.k && e.c == g_easy.c && e.m == g_easy.m)
        return;
    g_easy               = e;
    g_springTable        = SSpringTable{LAND_REACH};
    g_springTableSpread  = SSpringTable{LAND_REACH, SPREAD_TIME_SCALE};
    g_springTableOpen    = SSpringTable{LAND_REACH, OPEN_TIME_SCALE};
    g_springTableMin     = SSpringTable{LAND_REACH, MINIMIZE_TIME_SCALE};
    g_springTableRestore = SSpringTable{LAND_REACH, RESTORE_TIME_SCALE};
    MOTION_SECONDS       = g_springTable.seconds;
    SPREAD_SECONDS       = g_springTableSpread.seconds;
    OPEN_SECONDS         = g_springTableOpen.seconds;
    MINIMIZE_SECONDS     = g_springTableMin.seconds;
    RESTORE_SECONDS      = g_springTableRestore.seconds;
    trace("spring: easy from Hyprland k=%.4f c=%.4f m=%.3f -> motion %.3fs open %.3fs spread %.3fs", e.k, e.c, e.m, MOTION_SECONDS,
          OPEN_SECONDS, SPREAD_SECONDS);
}

static void openSpread(PHLMONITOR m) {
    if (sessionLocked())
        return;
    if (g_spreadActive || g_active || stagedOn(m) || !m)
        return;
    syncEasySpring();
    const auto pop = spreadPopulation(m);
    // A lone window: only if it is put away (one app's spread shows even one).
    if (pop.empty() || (g_spreadApp.empty() && pop.size() < 2 && !wsNeedsSpread(m)))
        return;
    g_spreadWs  = m->activeWorkspaceID();
    g_spreadMon = m;
    layoutSpread(m, pop);
    captureSpreadTextures(m, true);
    g_spreadActive = true;
    g_freePending  = false; // reopened before the deferred free: the captures are live again
    g_spreadAnim       = 0.0f;
    g_spreadTarget     = 1.0f;
    g_spreadWasSettled = false;
    g_spreadLastT  = Time::steadyNow();
    g_spreadHover.reset();
    g_spreadPick.reset();
    notifyWaverunner(true); // the dock hides while we own the screen, exactly like the overview
    if (g_liveTimer)
        g_liveTimer->updateTimeout(REFRESH_MS);
    trace("spread open ws=%d wins=%zu", (int)g_spreadWs, g_spreadWins.size());
    damageAll();
}

// The spread's progress curve, per DIRECTION. Opening eases OUT of the pile
// (fast leave, gentle arrival at the collage: 1-(1-a)³). Closing must ease
// out INTO the pile (a³: fast leave, gentle landing) — running the opening
// curve backwards is ease-IN: the cards barely move, then cover everything
// in the last frames and hit home at full speed, straight into the overlay
// drop. That was Max's "too aggressive… I guess there is no animation at
// all" (2026-09-16): all the motion lived in three frames before a cut.
static float spreadProgress() {
    // Its own spring cut (`g_springTableSpread`), ridden forward in each
    // direction of travel — never the curve backwards.
    return g_spreadTarget >= 0.5f ? springCurve(g_spreadAnim, g_springTableSpread)
                                  : 1.0f - springCurve(1.0f - g_spreadAnim, g_springTableSpread);
}

static void closeSpread() {
    if (!g_spreadActive || g_spreadTarget <= 0.0f)
        return;
    // Mid-open retarget: map the CURRENT position onto the closing direction —
    // the cards turn around from exactly where they are, no teleport.
    g_spreadAnim   = 1.0f - invSpringCurve(1.0f - springCurve(g_spreadAnim, g_springTableSpread), g_springTableSpread);
    g_spreadTarget = 0.0f;
    g_spreadLastT  = Time::steadyNow();
    trace("spread close (glide)");
    damageAll();
}

static void snapCloseSpread(bool tellDaemon) {
    if (!g_spreadActive)
        return;
    trace("spread close (snap)");
    finishSpreadClose(tellDaemon);
    damageAll();
}

// A card was clicked: THIS window, on top, focused — the payoff interaction.
// The desktop change happens NOW, under the covering backdrop; the cards then
// glide home over an already-correct desktop, the picked one riding on top.
// Skip a focus change's fades to their end on workspace `ws` — the new focus
// lit, the one it replaced dimmed, borders/shadows/bars at their new colours —
// so a re-photograph taken right after shows the FOCUSED desktop (land
// focused; the overview's and the spread's picks both use it).
static void settleFocusLook(int ws) {
    for (auto& o : g_pCompositor->m_windows) {
        if (!o || !o->m_isMapped || o->workspaceID() != ws)
            continue;
        o->m_dimPercent->warp();
        o->m_borderFadeAnimationProgress->warp();
        o->m_realShadowColor->warp();
        Bars::settleFocus(o);
    }
}

static void pickSpread(PHLWINDOW w) {
    if (!w) {
        closeSpread();
        return;
    }
    // A fullscreen sibling would keep the pick buried — drop the fullscreen
    // (the window keeps running; picking it itself just closes over it).
    for (auto& sw : g_spreadWins)
        if (const auto o = sw.win.lock(); o && o != w && o->isFullscreen()) {
            g_pCompositor->setWindowFullscreenInternal(o, FSMODE_NONE);
            sw.home = spreadHome(o); // its box just changed; glide home to the new one
        }
    // One app's spread: a window on another workspace takes us there (the
    // spread now belongs to it, so the switch does not fold it away).
    if (const auto m = g_spreadMon.lock(); m && w->workspaceID() != m->activeWorkspaceID() && g_pKeybindManager) {
        g_spreadWs    = w->workspaceID();
        const auto it = g_pKeybindManager->m_dispatchers.find("workspace");
        if (it != g_pKeybindManager->m_dispatchers.end())
            it->second(std::to_string(w->workspaceID()));
    }
    g_pCompositor->changeWindowZOrder(w, true);
    Desktop::focusState()->fullWindowFocus(w, Desktop::FOCUS_REASON_CLICK);
    // LAND FOCUSED, as the overview's pick does: settle the fades under the
    // cards and re-photograph them, so the glide home already wears the
    // focused look (Max, 2026-09-25: *"from spread they still focus after
    // landing"*).
    settleFocusLook(w->workspaceID());
    if (const auto m = g_spreadMon.lock())
        captureSpreadTextures(m, false);
    g_spreadPick = w;
    trace("spread pick ws=%d class=%s", (int)w->workspaceID(), w->fetchClass().c_str());
    closeSpread();
}

// The live-timer's spread tick: the desktop may have moved on (workspace
// switched under us → fold instantly; a window opened/closed → re-layout and
// glide), and the cards' pixels stay fresh.
static void refreshSpread(PHLMONITOR m) {
    if (m->activeWorkspaceID() != g_spreadWs) {
        snapCloseSpread();
        return;
    }
    const auto pop = spreadPopulation(m);
    if (pop.empty() || (g_spreadApp.empty() && pop.size() < 2 && !wsNeedsSpread(m))) {
        closeSpread(); // a lone window on screen hides nothing; nothing left to hold open
        return;
    }
    bool changed = pop.size() != g_spreadWins.size();
    if (!changed)
        for (size_t i = 0; i < pop.size(); ++i)
            if (g_spreadWins[i].win.lock() != pop[i]) {
                changed = true;
                break;
            }
    if (changed)
        layoutSpread(m, pop);
    captureSpreadTextures(m, false);
}

// Schematic fallback: dark tiles + each live window mapped into its workspace
// tile (focused window highlighted). Used on monitors we haven't captured
// thumbnails for. Tiles are pixel-space; window boxes are logical — the brain
// reconciles the two.
// ---- PAGES: one block of workspaces at a time ----
// Every screen has its page, laid out like the screens stand (a TV right of
// the laptop: its page right of the laptop's), and the overview opens on the
// page of the screen it is on. Another connected screen's page is
// photographed THERE and fitted here (see `g_layMon`). A screen that is GONE
// keeps its page, wherever its workspaces went: kept apart, never merged into
// another screen's, and gone once nothing is left on it (Max, 2026-11-07:
// "al desenchufar quedan aparte ... la pagina deberia desaparecer si queda
// vacia y la pantalla esta vacia"). Words along the bottom name the pages; a
// click on one or a sideways scroll turns the page, and a window dropped on
// one goes to that page.
struct SPage {
    int64_t       base = 0;
    std::string   label;
    bool          gone = false; // its screen is not connected
    PHLMONITORREF lay;          // the screen its workspaces are on
    double        x    = 0.0;   // where its screen stands (a gone one: where it stood)
};
struct SPageWord {
    CBox    hit;
    int64_t base = 0;
};
static std::vector<SPage>                                    g_pages;
static std::vector<SPageWord>                                g_pageWords;   // as last drawn: what a click or a drop hits
static std::unordered_map<std::string, std::string>          g_screenNames; // rule monitor string -> its page's word
static std::unordered_map<std::string, double>               g_screenX;     // rule monitor string -> where it stood
static std::unordered_map<std::string, SP<Render::ITexture>> g_wordTex;     // text textures, by word + ink + size
static Time::steady_tp                                       g_pageShownAt{};
static double                                                g_sideAcc = 0.0; // sideways finger travel toward a turn
static constexpr double                                      PAGE_FADE_MS = 160.0;

static std::string screenRuleKey(PHLMONITOR m) {
    return m->m_description.empty() ? m->m_name : "desc:" + m->m_description;
}
static bool isPanelOutput(const std::string& name) {
    return name.starts_with("eDP") || name.starts_with("LVDS") || name.starts_with("DSI");
}
// Every connected screen's word, remembered for when it is gone.
static void learnScreenNames() {
    for (const auto& mon : g_pCompositor->m_monitors) {
        if (!mon || mon->m_name.starts_with("FALLBACK"))
            continue;
        const std::string model = mon->m_output ? mon->m_output->model : "";
        g_screenNames[screenRuleKey(mon)] = isPanelOutput(mon->m_name) ? "Laptop" : !model.empty() ? model : mon->m_name;
        g_screenX[screenRuleKey(mon)]     = mon->m_position.x;
    }
}
// The rule monitor string of the screen whose block starts after `base`.
static std::string blockScreen(int64_t base) {
    for (const auto& r : Config::workspaceRuleMgr()->getAllWorkspaceRules())
        if (r.m_enabled && r.m_isDefault.value_or(false) && baseOfDefault(r.m_workspaceString) == base)
            return r.m_monitor;
    return "";
}
static bool screenConnected(const std::string& key) {
    for (const auto& mon : g_pCompositor->m_monitors)
        if (mon && mon->m_enabled && screenRuleKey(mon) == key)
            return true;
    return false;
}
static void computePages(PHLMONITOR d) {
    g_pages.clear();
    if (!d)
        return;
    learnScreenNames();
    auto has = [](int64_t b) { return std::ranges::any_of(g_pages, [b](const SPage& pg) { return pg.base == b; }); };
    auto labelFor = [](const std::string& key, int64_t b) {
        const auto  it    = g_screenNames.find(key);
        std::string label = it != g_screenNames.end() ? it->second : key.starts_with("desc:") ? key.substr(5) : key;
        if (it == g_screenNames.end() && key.starts_with("desc:")) {
            // "<make> <model> <serial>": the model is the word before the serial
            std::vector<std::string> words;
            std::istringstream       in(label);
            for (std::string w; in >> w;)
                words.push_back(w);
            if (words.size() > 1 && (words.back().starts_with("0x") || words.back().find_first_not_of("0123456789") == std::string::npos))
                words.pop_back();
            if (!words.empty())
                label = words.back();
        }
        return label.empty() ? std::to_string(b + 1) : label;
    };
    // Every connected screen, where it stands. The overview's own first, so a
    // block two screens share (no rules: everything is 0) stays its page.
    std::vector<PHLMONITOR> mons{d};
    for (const auto& mon : g_pCompositor->m_monitors)
        if (mon && mon != d && mon->m_enabled && !mon->m_name.starts_with("FALLBACK"))
            mons.push_back(mon);
    for (const auto& mon : mons) {
        const int64_t b = screenBase(mon);
        if (!has(b))
            g_pages.push_back({b, labelFor(screenRuleKey(mon), b), false, mon, mon->m_position.x});
    }
    // Every gone screen whose workspaces still hold a window (or one on show).
    for (const auto& ws : g_pCompositor->getWorkspaces()) {
        const auto host = ws ? ws->m_monitor.lock() : nullptr;
        if (!host || ws->m_isSpecialWorkspace || ws->m_id < 1)
            continue;
        const int64_t b = blockOf(ws->m_id);
        if (has(b) || (ws->getWindows() == 0 && ws->m_id != host->activeWorkspaceID()))
            continue;
        const auto key = blockScreen(b);
        const auto xi  = g_screenX.find(key);
        g_pages.push_back({b, labelFor(key, b), !key.empty() && !screenConnected(key), host, xi != g_screenX.end() ? xi->second : 1e9 + (double)b});
    }
    std::ranges::stable_sort(g_pages, [](const SPage& a, const SPage& b) { return a.x != b.x ? a.x < b.x : a.base < b.base; });
}
static int pageIndex(int64_t base) {
    for (size_t i = 0; i < g_pages.size(); ++i)
        if (g_pages[i].base == base)
            return (int)i;
    return -1;
}

// Put block `base` on the grid: every tile is another workspace now, so the
// per-tile photographs and the vertical page start over. Its workspaces are
// photographed on the screen they are on (`g_layMon`). `force`: again, though
// it is the page shown (its screen changed under it).
static void showPage(int64_t base, bool force = false, bool slide = false) {
    const auto d = g_captureMon.lock();
    if (!d || (base == g_base && !force))
        return;
    // Slid only when asked (a turn), with the map at rest, between two pages
    // that both stand somewhere; anything else (a close going home, a page
    // emptied from elsewhere, a screen gone) keeps the quick fade.
    const int from = pageIndex(g_base), to = pageIndex(base);
    g_slideProg    = 1.0f; // a slide still running ends here (a new one may start)
    const bool slid = slide && from >= 0 && to >= 0 && from != to && g_anim >= 0.999f && g_animTarget >= 0.5f && snapshotForSlide(d);
    if (slid) {
        g_slideDir      = to > from ? 1 : -1;
        g_slideFromBase = g_base;
        g_slideProg     = 0.0f;
        g_slidePrevE    = 0.0;
    }
    // SHARED DESKS: the page is laid out on the map's own screen whatever
    // screens its desks are on (each is photographed where it is).
    PHLMONITOR lay = d;
    trace("page %lld -> %lld on %s", (long long)g_base, (long long)base, lay->m_name.c_str());
    g_base   = base;
    g_layMon = lay == d ? PHLMONITORREF{} : PHLMONITORREF{lay};
    for (int i = 0; i < N_TILES; ++i)
        g_tileCaptured[i] = false;
    g_hoverWin.reset();
    g_page       = 0;
    g_scroll     = g_scrollTarget = g_scrollFrom = 0.0;
    g_scrollProg = 1.0f;
    const int t  = tileFor(lay->activeWorkspaceID());
    g_zoomTile   = t >= 0 ? t : 0;
    g_pageShownAt = slid ? Time::steady_tp{} : Time::steadyNow(); // a slide is its own entrance
    captureWorkspaces(lay, ALL_TILES);
    damageAll();
}

// The page shown, again, if its screen is not where it was photographed (a
// screen came or went with the overview up); false when nothing changed.
static bool resyncPage() {
    const int  at = pageIndex(g_base);
    const auto d  = g_captureMon.lock();
    if (at < 0 || !d)
        return false;
    // SHARED DESKS: the page is always laid out on the map's own screen and
    // each desk photographed where it is — a screen coming or going changes
    // only where a tile's picture is taken, tick by tick.
    return false;
}

// The page word under draw-space point `c`, as its block's base; -1 for none.
// (`c` is in the page's space, like every grid point; the words are drawn
// in the overview screen's own.)
static int64_t pageWordAt(const Vector2D& c) {
    const Vector2D q = fitPoint(pageFit(), c);
    for (const auto& w : g_pageWords)
        if (w.hit.containsPoint(q))
            return w.base;
    return -1;
}

// A window dropped on another page's word: onto the workspace that page's
// screen is showing, if it shows one of the page's; else the page's first
// workspace with windows; else its first. A float crossing to another screen
// takes the same share of that one (`floatOnScreen`).
static void sendToPage(PHLWINDOW w, int64_t base) {
    const auto d = g_captureMon.lock();
    if (!d || !w)
        return;
    // SHARED DESKS: a desk of that page some screen is showing, else…
    int64_t to = -1;
    for (const auto& mon : g_pCompositor->m_monitors)
        if (mon && mon->m_enabled && to < 0)
            if (const auto a = mon->activeWorkspaceID(); a > base && a <= base + N_TILES)
                to = a;
    for (int i = 1; to < 0 && i <= N_TILES; ++i)
        if (const auto ws = g_pCompositor->getWorkspaceByID(base + i); ws && ws->getWindows() > 0)
            to = base + i;
    if (to < 0)
        to = base + 1;
    auto ws = g_pCompositor->getWorkspaceByID(to);
    if (!ws)
        ws = g_pCompositor->createNewWorkspace(to, d->m_id);
    if (!ws)
        return;
    const auto host = ws->m_monitor.lock() ? ws->m_monitor.lock() : d;
    const auto from = w->m_monitor.lock();
    trace("page drop ws=%d -> %lld (%s)", (int)w->workspaceID(), (long long)to, host->m_name.c_str());
    const bool    crosses = from && from != host && movableFloat(w);
    const SUsable uf      = usableArea(from ? from : host);
    const CBox    was     = w->getWindowMainSurfaceBox(); // (before the move: Hyprland shifts it by the screens' offset)
    g_pCompositor->moveWindowToWorkspaceSafe(w, ws);
    if (crosses && movableFloat(w)) {
        const CBox b = floatOnScreen(w, CBox{was.x - uf.x, was.y - uf.y, was.w, was.h}, from, host);
        seatFloat(w, {b.x + b.w / 2.0, b.y + b.h / 2.0}, {b.w, b.h});
    }
}

static SP<Render::ITexture> wordTexture(const std::string& text, const CHyprColor& ink, int pt, bool italic) {
    // The whole ink in the key: the two page words differ by ALPHA alone now
    // (white / white at 60 %), and a key of the red channel gave them one texture.
    const auto key = std::format("{}|{:.2f},{:.2f},{:.2f},{:.2f}|{}|{}", text, ink.r, ink.g, ink.b, ink.a, pt, italic);
    if (const auto it = g_wordTex.find(key); it != g_wordTex.end() && it->second)
        return it->second;
    auto tex = g_pHyprRenderer->renderText(text, ink, pt, italic, DSN_FONT, 0);
    if (tex)
        g_wordTex[key] = tex;
    return tex;
}

// The page words, centred along the bottom margin under the grid: the page
// on the grid underlined, a gone screen's word in italics. Drawn only with
// more than one page and only near the full grid (they fade in with it).
static void drawPageWords(PHLMONITOR m, float p) {
    g_pageWords.clear();
    if (g_pages.size() < 2 || p < 0.6f)
        return;
    const double sc    = m->m_scale;
    const float  a     = std::clamp((p - 0.6f) / 0.4f, 0.0f, 1.0f);
    const int    pt    = (int)std::lround(12.0 * sc);
    const double gap   = 26.0 * sc;
    const double padX  = 12.0 * sc, padY = 7.0 * sc;
    const double mw    = m->m_transformedSize.x, mh = m->m_transformedSize.y;
    const double baseY = mh - DSN_OUTER * sc / 2.0;

    struct SW {
        SP<Render::ITexture> tex;
        int64_t              base;
        bool                 on;
    };
    std::vector<SW> ws;
    double          total = 0.0;
    for (const auto& pg : g_pages) {
        const bool on = pg.base == g_base;
        // The standard's inks on the dark plate (design standard 0.1, D4/D5):
        // the page shown in `ink` (white), the others in `ink-secondary`
        // (white at 60 %). They were (.94,.93,.97) and (.70,.69,.76).
        auto tex = wordTexture(pg.label, on ? CHyprColor(1.0, 1.0, 1.0, 1.0) : CHyprColor(1.0, 1.0, 1.0, 0.6), pt, pg.gone);
        if (!tex || tex->m_size.x < 1)
            continue;
        total += tex->m_size.x + (ws.empty() ? 0.0 : gap);
        ws.push_back({tex, pg.base, on});
    }
    if (ws.size() < 2)
        return;
    const double th = ws.front().tex->m_size.y;
    // a quiet plate under the words, so they read on any wallpaper
    renderRect(CBox{(mw - total) / 2.0 - padX * 1.5, baseY - th / 2.0 - padY, total + padX * 3.0, th + padY * 2.0},
               CHyprColor(0.0, 0.0, 0.0, 0.30 * a), (int)std::lround(th / 2.0 + padY));
    double x = (mw - total) / 2.0;
    CBox   onBox, fromBox;
    for (const auto& w : ws) {
        const CBox box{x, baseY - w.tex->m_size.y / 2.0, w.tex->m_size.x, w.tex->m_size.y};
        CTexPassElement::SRenderData td;
        td.tex = w.tex;
        td.box = box;
        td.a   = a;
        g_pHyprRenderer->m_renderPass.add(makeUnique<CTexPassElement>(td));
        if (w.on)
            onBox = box;
        if (w.base == g_slideFromBase)
            fromBox = box;
        g_pageWords.push_back({CBox{box.x - gap / 2.0, box.y - padY, box.w + gap, box.h + padY * 2.0}, w.base});
        x += w.tex->m_size.x + gap;
    }
    // The underline: under the page shown, travelling there with the slide.
    if (onBox.w > 0.0) {
        CBox u = onBox;
        if (g_slideProg < 1.0f && fromBox.w > 0.0) {
            const double e = springOpen(g_slideProg);
            u              = CBox{mix(fromBox.x, onBox.x, e), onBox.y, mix(fromBox.w, onBox.w, e), onBox.h};
        }
        renderRect(CBox{u.x, u.y + u.h + 2.0 * sc, u.w, std::max(1.0, std::round(1.5 * sc))}, CHyprColor(1.0, 1.0, 1.0, 0.9 * a)); // the word's ink (white)
    }
}

// The backdrop (the page screen's wallpaper) over the whole of the overview's
// screen `m`: covering it, kept in shape — another screen's wallpaper is
// another shape.
static void drawBackdrop(PHLMONITOR m, float a) {
    const auto bg = g_bgFB ? g_bgFB->getTexture() : nullptr;
    if (!bg || bg->m_size.x < 1 || bg->m_size.y < 1)
        return;
    CTexPassElement::SRenderData td;
    td.tex = bg;
    td.box = CBox{g_emitShift.x, g_emitShift.y, m->m_transformedSize.x, m->m_transformedSize.y};
    td.a   = a;
    const double ta = bg->m_size.x / bg->m_size.y, ba = td.box.w / std::max(1.0, td.box.h);
    if (std::abs(ta - ba) <= 0.01 * ta) {
        g_pHyprRenderer->m_renderPass.add(makeUnique<CTexPassElement>(td));
        return;
    }
    Vector2D tl{0.0, 0.0}, br{1.0, 1.0};
    if (ba > ta) { // the screen is wider: lose some top and bottom
        tl.y = (1.0 - ta / ba) / 2.0;
        br.y = 1.0 - tl.y;
    } else {
        tl.x = (1.0 - ba / ta) / 2.0;
        br.x = 1.0 - tl.x;
    }
    g_pHyprRenderer->m_renderPass.add(makeUnique<CUVTexElement>(std::move(td), tl, br));
}

// A turned page fades its tiles in over the wallpaper.
static void drawPageFade(PHLMONITOR m) {
    const double ms = std::chrono::duration<double, std::milli>(Time::steadyNow() - g_pageShownAt).count();
    if (ms >= PAGE_FADE_MS || !g_bgFB)
        return;
    drawBackdrop(m, (float)(1.0 - ms / PAGE_FADE_MS));
    g_pHyprRenderer->damageMonitor(m);
    g_pCompositor->scheduleFrameForMonitor(m);
}

static void drawSchematic(PHLMONITOR m, const Rect tiles[N_TILES]) {
    const int64_t schematicBase = screenBase(m); // not the grid's block: this screen's own
    for (int i = 0; i < N_TILES; ++i)
        renderRect(CBox{tiles[i].x, tiles[i].y, tiles[i].w, tiles[i].h}, CHyprColor(0.0, 0.0, 0.0, 0.35));

    for (auto& w : g_pCompositor->m_windows) {
        if (!w || !w->m_isMapped || w->isHidden() || w->monitorID() != m->m_id)
            continue;
        const int ti = waveview_tile_for_workspace(w->workspaceID() - schematicBase);
        if (ti < 0)
            continue;

        const CBox    wb = w->getWindowMainSurfaceBox();
        Rect          mini;
        const SUsable u = usableArea(m);
        waveview_map_window(tiles[ti].x, tiles[ti].y, tiles[ti].w, tiles[ti].h, u.x, u.y, u.w, u.h, wb.x, wb.y, wb.w,
                            wb.h, &mini);
        if (mini.w <= 0.0 || mini.h <= 0.0)
            continue;

        const bool active = g_pCompositor->isWindowActive(w);
        renderRect(CBox{mini.x, mini.y, mini.w, mini.h},
                   active ? CHyprColor(0.40, 0.70, 1.0, 0.90) : CHyprColor(0.85, 0.85, 0.90, 0.80));
    }
}

static int  tileAt(PHLMONITOR m, const Vector2D& c);
static bool tileEmpty(int tile);

// Draw the overview onto the current monitor at zoom progress `p` (0 = zoomed
// into `zoomTile`, 1 = full grid), pivoting the zoom on `zoomTile`. The look is
// just the wallpaper with each window floating over it as an individually
// rounded, slightly-shrunk rect — no per-tile backgrounds, borders, or dimming.
static void drawOverview(PHLMONITOR rm, float p, float pl, int zoomTile) {
    if (!rm)
        return;

    // No captures for this monitor: fall back to the flat schematic.
    if (g_captureMon.lock() != rm || !g_bgFB) {
        Rect rt[N_TILES];
        if (computeTiles(rm, rt) == N_TILES)
            drawSchematic(rm, rt);
        return;
    }

    // `rm` is the screen drawn on; `m` the screen whose page is up — the same
    // screen, or another one whose whole picture is fitted onto this one
    // (see `g_layMon`): from here on everything is laid out in `m`'s space
    // and every box emitted goes through the fit.
    const auto m = ovLay();
    Rect       tiles[N_TILES];
    if (!m || computeTiles(m, tiles) < N_TILES)
        return;
    const SFit fit = pageFit();
    struct SFitOff {
        ~SFitOff() {
            g_emitFit   = {};
            g_emitShift = {};
        }
    } fitOff;
    if (!g_snapshotting) {
        g_lastDrawP  = p;
        g_lastDrawPl = pl;
    }
    // THE SLIDE: the page going away leaves by one side, this one (everything
    // it draws, through `g_emitShift`) comes in from the other.
    const bool   sliding = !g_snapshotting && g_slideProg < 1.0f && g_slideDir != 0 && g_slideFb && g_slideFb->isAllocated();
    const double slideW  = rm->m_transformedSize.x;
    const double slideE  = sliding ? (double)springOpen(g_slideProg) : 1.0;
    const double slideH  = rm->m_transformedSize.y;
    // Where this page stood on the last frame, relative to where it stands
    // now — the 60 Hz smear of everything it draws spans that (see
    // `drawMotionGhosts`; at 100 Hz and up nothing is smeared).
    const double shiftNow = sliding ? g_slideDir * (1.0 - slideE) * slideW : 0.0;
    const double shiftWas = sliding ? g_slideDir * (1.0 - g_slidePrevE) * slideW : 0.0;
    if (sliding) {
        const auto oldTex  = g_slideFb->getTexture();
        auto       drawOld = [&](const CBox& b, float a) {
            CTexPassElement::SRenderData od;
            od.tex = oldTex;
            od.box = b;
            od.a   = a;
            g_pHyprRenderer->m_renderPass.add(makeUnique<CTexPassElement>(od));
        };
        if (oldTex) {
            const CBox oldNow{-g_slideDir * slideE * slideW, 0.0, slideW, slideH};
            drawMotionGhosts(rm, CBox{-g_slideDir * g_slidePrevE * slideW, 0.0, slideW, slideH}, oldNow, 1.0f, drawOld);
            drawOld(oldNow, 1.0f);
        }
        // The page's wallpaper smears with it (drawn below, at `g_emitShift`).
        drawMotionGhosts(rm, CBox{shiftWas, 0.0, slideW, slideH}, CBox{shiftNow, 0.0, slideW, slideH}, 1.0f, [&](const CBox& b, float a) {
            g_emitShift = Vector2D{b.x, 0.0};
            drawBackdrop(rm, a);
        });
        g_emitShift   = Vector2D{shiftNow, 0.0};
        g_slidePrevE  = slideE;
    }

    // Zoom transform: scale about zoomTile's top-left so at p=0 that tile becomes
    // the full monitor; mix an arbitrary rest-rect toward its zoomed rect by p.
    // Separate x/y scales: inset tiles (see computeTiles) are not quite monitor
    // aspect, and the close must land exactly full-screen (the ~2% stretch while
    // animating is imperceptible; a 2% pop at the hand-off is not).
    const double mw = m->m_transformedSize.x;
    const double mh = m->m_transformedSize.y;
    const Rect&  az = tiles[zoomTile];
    const double sx = mw / az.w, sy = mh / az.h;
    auto         dispRect = [&](const CBox& r) -> CBox {
        const double zx = (r.x - az.x) * sx, zy = (r.y - az.y) * sy;
        const double zw = r.w * sx, zh = r.h * sy;
        return CBox{mix(zx, r.x, p), mix(zy, r.y, p), mix(zw, r.w, p), mix(zh, r.h, p)};
    };

    // The single wallpaper backdrop, filling the whole monitor.
    drawBackdrop(rm, 1.0f);

    // Windows never draw into the bar strip: during a page flip the outgoing
    // page's tiles slide up and used to peek through the bar's transparent
    // areas (Max saw page 1's bottoms on page 2). The clip relaxes with the
    // zoom (p→0 = a workspace filling the whole monitor, bar strip included).
    // Another screen's page also keeps inside its own fitted screen, so its
    // second vertical page never shows under the first.
    const Vector2D slideShift = g_emitShift;
    g_emitShift               = {}; // the clip is worked out at rest, then moved with the page
    const double clipTop = topInset(rm) * p;
    CBox         stripClip{0.0, clipTop, rm->m_transformedSize.x, rm->m_transformedSize.y - clipTop};
    if (fit.on) {
        const double lTop = topInset(m) * p;
        stripClip         = stripClip.intersection(fitBox(fit, CBox{0.0, lTop, m->m_transformedSize.x, m->m_transformedSize.y - lTop}));
    }
    const CBox restClip = stripClip; // (the ghost's: it keeps to the hand, not to the sliding page)
    stripClip.x += slideShift.x;
    g_emitShift = slideShift;
    g_emitFit = fit;
    // The windows' curve (radius AND power), read once a frame: every mini,
    // ring and the drag ghost wear it (design standard 0.1, D1).
    const SWindowCurve curve = windowCurve();
    // `uvTL/uvBR`: the content's sub-rect within the texture (a card's, or the
    // whole thing) — see CapWin::uv.
    auto drawTex = [&](SP<Render::ITexture> tex, const CBox& b, int round, float a = 1.0f, Vector2D uvTL = {0.0, 0.0},
                       Vector2D uvBR = {1.0, 1.0}) {
        CTexPassElement::SRenderData td;
        td.tex           = tex;
        td.a             = a;
        td.box           = fitBox(g_emitFit, b);
        td.round         = fitRound(g_emitFit, round);
        td.roundingPower = curve.power;
        td.clipBox       = stripClip;
        // COVER, never stretch: when the box's aspect drifts from the
        // capture's (a sibling gliding to its split half, the ghost morphing
        // toward its destination), crop the source centrally in UV space —
        // the window's pixels keep their aspect and the box edges cut into
        // them, reading like a real resize instead of rubber-banding.
        const Vector2D uvSize = uvBR - uvTL;
        const double   th     = tex->m_size.y * uvSize.y;
        const double   ta     = th > 0.0 ? (tex->m_size.x * uvSize.x) / th : 1.0;
        const double   ba     = b.h > 0.0 ? b.w / b.h : ta;
        Vector2D       tl{0.0, 0.0}, br{1.0, 1.0}; // within the sub-rect
        bool           cover = false;
        if (std::abs(ba - ta) > 0.01 * ta) {
            cover = true;
            if (ba > ta) { // box relatively wider: crop top/bottom
                const double f = ta / ba;
                tl.y           = (1.0 - f) / 2.0;
                br.y           = 1.0 - tl.y;
            } else { // box relatively taller: crop left/right
                const double f = ba / ta;
                tl.x           = (1.0 - f) / 2.0;
                br.x           = 1.0 - tl.x;
            }
        }
        if (cover || uvTL != Vector2D{0.0, 0.0} || uvBR != Vector2D{1.0, 1.0}) {
            const Vector2D ftl{uvTL.x + tl.x * uvSize.x, uvTL.y + tl.y * uvSize.y};
            const Vector2D fbr{uvTL.x + br.x * uvSize.x, uvTL.y + br.y * uvSize.y};
            g_pHyprRenderer->m_renderPass.add(makeUnique<CUVTexElement>(std::move(td), ftl, fbr));
            return;
        }
        g_pHyprRenderer->m_renderPass.add(makeUnique<CTexPassElement>(td));
    };
    // A rounded border around the window mini. CONSTANT width matching the
    // desktop's borders — never proportional (small windows used to get thin
    // halos).
    //
    // Drawn with the compositor's OWN border pass, from the live
    // `general:col.active_border` gradient, so an overview ring is the same
    // paint as the ring around the real window — gradient, stops and angle
    // included. `renderBorder` grows the box outward by borderSize (and
    // scales that by the monitor scale itself, so it takes the LOGICAL
    // width), leaving the interior for the thumbnail: same footprint the old
    // filled-rect halo had.
    //
    // Without a readable gradient, fall back to that old halo in flat amber:
    // a filled rounded rect *behind* the window, the texture covering its
    // interior and leaving a ring.
    auto haloBorder = [&](const CBox& box, int round) { haloAround(m, box, round, true, curve.power); };

    const auto hoverW = g_hoverWin.lock();
    // Only treat it as a drag once the cursor has left the click slop — before that
    // a press is still a potential click, so the window stays put in its tile.
    // For the WHOLE gesture (held AND committed): the window is hidden from
    // the tiles — a committed slot shows as a live HOLE among the really
    // squeezed siblings — and the ghost stays on the cursor, so the hand
    // never appears to lose it.
    const auto dragW  = g_dragMoved ? g_dragWin.lock() : PHLWINDOW{};

    // NO rest-shrink (per Max, round 3): windows draw at their true mapped
    // size — a maximized/smart-gaps window touches its tile edges exactly
    // like it touches the screen, and every visible gap comes from the real
    // desktop gaps miniaturized. NO tile/space frames either (also per
    // Max): borders live on WINDOWS only — empty views stay bare wallpaper
    // (they're still clickable jump targets; the cursor is the affordance).

    // Window boxes in three passes so identical desktop twins stay
    // identical in the overview (per-window heuristics broke that —
    // Max's ws5 twins rendered unequal):
    //   A) map each window into its tile (usable-area space) and SNAP
    //      edges near the tile bound flush to it (no outer gaps, ever);
    //   B) PAIRWISE SEAM CENTERING: every adjacent pair shares its seam
    //      at the midpoint between them, each side giving exactly half
    //      the design gap — symmetric by construction;
    //   C) lerp real→target by `p` (pixel-exact close) and draw.
    struct MiniBox {
        double x0, y0, x1, y1;
    };
    std::vector<MiniBox> real(g_wins.size()), tgt(g_wins.size());
    std::vector<bool>    ok(g_wins.size(), false);
    // SHARED DESKS: each tile's desk is mapped from the screen it is on, into
    // the tile's SEAT — the tile itself for the map's own screen, else the
    // part of it that has the other screen's shape (no stretching).
    Rect       seats[N_TILES];
    SUsable    tus[N_TILES];
    PHLMONITOR tmons[N_TILES];
    for (int i = 0; i < N_TILES; ++i) {
        tmons[i] = tileMon(i);
        if (!tmons[i])
            tmons[i] = m;
        tus[i]   = usableArea(tmons[i]);
        seats[i] = tileSeat(m, tiles[i], tmons[i]);
    }
    for (size_t i = 0; i < g_wins.size(); ++i) {
        auto& cw = g_wins[i];
        const SUsable&    u  = tus[cw.tile];
        const PHLMONITOR& tm = tmons[cw.tile];
        Rect  mini;
        waveview_map_window(seats[cw.tile].x, seats[cw.tile].y, seats[cw.tile].w, seats[cw.tile].h, u.x, u.y, u.w, u.h,
                            cw.logical.x, cw.logical.y, cw.logical.w, cw.logical.h, &mini);
        if (mini.w <= 0.0 || mini.h <= 0.0) {
            cw.screen = CBox{};
            continue;
        }
        // The LANDING seat: the same window mapped against the FULL MONITOR.
        // dispRect at p=0 inverts exactly that mapping, so the close's last
        // frame IS the desktop, pixel for pixel. Mapping only against the
        // usable area (the grid's space, which excludes the bar strip)
        // landed every mini ~2% high and small — the windows then JUMPED to
        // their resting point at the overlay drop (Max, 2026-09-16). The
        // grid keeps the usable mapping (tgt); the landing keeps this (real);
        // the layout blend travels between the two spaces continuously.
        // Opening over the stage, act 1 starts where the STAGE had it.
        const Rect& src = (cw.hasFrom && g_animTarget >= 0.5f) ? cw.from : cw.logical;
        Rect        land;
        waveview_map_window(seats[cw.tile].x, seats[cw.tile].y, seats[cw.tile].w, seats[cw.tile].h, tm->m_position.x,
                            tm->m_position.y, tm->m_size.x, tm->m_size.y, src.x, src.y, src.w, src.h, &land);
        ok[i]           = true;
        real[i]         = {land.x, land.y, land.x + land.w, land.y + land.h};
        tgt[i]          = {mini.x, mini.y, mini.x + mini.w, mini.y + mini.h};
        if (cw.spread) {
            // The TARGET is the collage seat; `real` stays the true box, so
            // the layout blend genuinely travels true↔slot: the tile opens
            // as a literal mini-desktop, composes into the collage as pl→1,
            // and the close's landing act walks it home — no jump at the
            // overlay drop. No bound-snapping, no seam-solving here: a
            // collage keeps its own margins and gaps.
            Rect smini;
            waveview_map_window(seats[cw.tile].x, seats[cw.tile].y, seats[cw.tile].w, seats[cw.tile].h, u.x, u.y, u.w,
                                u.h, cw.slot.x, cw.slot.y, cw.slot.w, cw.slot.h, &smini);
            // The seat lives in the USABLE area, but at p=0 the zoom shows the
            // tile as the FULL monitor — mapped only against the usable space,
            // act 1's full-size spread landed ~2% off the level-1 spread's
            // seats and the escalation between them jumped. Blend the two
            // mappings with the zoom: exact full-screen at p=0, exact grid at 1.
            Rect sfull;
            waveview_map_window(seats[cw.tile].x, seats[cw.tile].y, seats[cw.tile].w, seats[cw.tile].h,
                                tm->m_position.x, tm->m_position.y, tm->m_size.x, tm->m_size.y, cw.slot.x, cw.slot.y,
                                cw.slot.w, cw.slot.h, &sfull);
            if (smini.w > 0.0 && smini.h > 0.0 && sfull.w > 0.0 && sfull.h > 0.0)
                tgt[i] = {mix(sfull.x, smini.x, p), mix(sfull.y, smini.y, p), mix(sfull.x + sfull.w, smini.x + smini.w, p),
                          mix(sfull.y + sfull.h, smini.y + smini.h, p)};
            else if (smini.w > 0.0 && smini.h > 0.0)
                tgt[i] = {smini.x, smini.y, smini.x + smini.w, smini.y + smini.h};
        } else {
            const Rect&  t    = seats[cw.tile];
            const double thrX = t.w * 0.02, thrY = t.h * 0.02;
            tgt[i].x0 = (tgt[i].x0 - t.x < thrX) ? t.x : tgt[i].x0;
            tgt[i].y0 = (tgt[i].y0 - t.y < thrY) ? t.y : tgt[i].y0;
            tgt[i].x1 = (t.x + t.w - tgt[i].x1 < thrX) ? t.x + t.w : tgt[i].x1;
            tgt[i].y1 = (t.y + t.h - tgt[i].y1 < thrY) ? t.y + t.h : tgt[i].y1;
        }
    }
    // Pass B: SEAM LINES. Pairwise mutation was order-dependent (an edge
    // facing two neighbours got re-centred twice, so identical twins
    // diverged — measured 12.7px on Max's ws5). Instead: per tile, per
    // axis, cluster all non-bound edges that fall near a common line; the
    // line sits at the cluster mean and EVERY closing edge becomes
    // line - g/2, every opening edge line + g/2. Deterministic, and
    // columns/rows align by construction.
    {
        struct EdgeRef {
            double coord;
            size_t win;
            bool   closing; // true = x1/y1 (left/top side of the seam)
        };
        auto solveAxis = [&](int tile, bool xAxis) {
            const Rect&          t   = seats[tile];
            const double         eps = std::max(t.w, t.h) * 0.03;
            const double         g   = DSN_WIN_GAP * (xAxis ? t.w : t.h);
            const double         lo  = xAxis ? t.x : t.y;
            const double         hi  = xAxis ? t.x + t.w : t.y + t.h;
            std::vector<EdgeRef> edges;
            for (size_t i = 0; i < g_wins.size(); ++i) {
                if (!ok[i] || g_wins[i].tile != tile || g_wins[i].spread)
                    continue;
                const double e0 = xAxis ? tgt[i].x0 : tgt[i].y0;
                const double e1 = xAxis ? tgt[i].x1 : tgt[i].y1;
                if (e0 > lo + 0.5) // bound-snapped edges are final
                    edges.push_back({e0, i, false});
                if (e1 < hi - 0.5)
                    edges.push_back({e1, i, true});
            }
            std::sort(edges.begin(), edges.end(), [](const EdgeRef& a, const EdgeRef& b) { return a.coord < b.coord; });
            // Seam lines: cluster means where BOTH sides have windows.
            std::vector<double> lines;
            for (size_t s = 0; s < edges.size();) {
                size_t e   = s + 1;
                double sum = edges[s].coord;
                bool   opn = !edges[s].closing, cls = edges[s].closing;
                while (e < edges.size() && edges[e].coord - edges[s].coord < eps) {
                    sum += edges[e].coord;
                    opn |= !edges[e].closing;
                    cls |= edges[e].closing;
                    ++e;
                }
                if (opn && cls)
                    lines.push_back(sum / (double)(e - s));
                s = e;
            }
            if (lines.empty())
                return;
            // Piecewise redistribution: content between lines compresses by
            // one uniform factor and EXACTLY g is inserted at every line —
            // uniform seams, aligned columns, flush bounds; sizes stay
            // proportional to their between-lines share.
            const size_t        k     = lines.size();
            const double        span  = hi - lo;
            const double        scale = std::max(0.0, span - (double)k * g) / span;
            std::vector<double> is(k + 2), ns(k + 2); // interval starts: old, new
            is[0] = lo;
            ns[0] = lo;
            for (size_t j = 1; j <= k; ++j) {
                is[j] = lines[j - 1];
                ns[j] = ns[j - 1] + (is[j] - is[j - 1]) * scale + g;
            }
            is[k + 1] = hi;
            ns[k + 1] = hi + g; // sentinel; unused beyond interval math
            auto remap = [&](double v, bool closing) -> double {
                if (v <= lo + 0.5)
                    return lo;
                if (v >= hi - 0.5)
                    return hi;
                for (size_t j = 0; j < k; ++j)
                    if (std::abs(v - lines[j]) < eps / 2.0)
                        return closing ? ns[j + 1] - g : ns[j + 1]; // line: -g/2 side handled by ns offset
                // inside an interval: linear map within it
                size_t j = 0;
                while (j < k && v > lines[j])
                    ++j;
                const double a0 = is[j], n0 = ns[j];
                return n0 + (v - a0) * scale;
            };
            for (size_t i = 0; i < g_wins.size(); ++i) {
                if (!ok[i] || g_wins[i].tile != tile)
                    continue;
                if (xAxis) {
                    tgt[i].x0 = remap(tgt[i].x0, false);
                    tgt[i].x1 = remap(tgt[i].x1, true);
                } else {
                    tgt[i].y0 = remap(tgt[i].y0, false);
                    tgt[i].y1 = remap(tgt[i].y1, true);
                }
            }
        };
        bool tileSeen[N_TILES] = {};
        for (size_t i = 0; i < g_wins.size(); ++i) {
            if (!ok[i] || tileSeen[g_wins[i].tile])
                continue;
            tileSeen[g_wins[i].tile] = true;
            solveAxis(g_wins[i].tile, true);
            solveAxis(g_wins[i].tile, false);
        }
    }
    // Resolve every window's drawn box first (hit-testing uses the REAL
    // slots), then apply the live swap preview before drawing. `pl` is the
    // LAYOUT blend, on its own clock (see onRender): opening it lags the
    // zoom; closing it stays 1 through the whole zoom and only then glides
    // home at flat scale — the close's second act.
    std::vector<CBox> boxes(g_wins.size());
    ssize_t           dragIdx = -1, swapIdx = -1;
    for (size_t i = 0; i < g_wins.size(); ++i) {
        if (!ok[i])
            continue;
        const double x0 = mix(real[i].x0, tgt[i].x0, pl), y0 = mix(real[i].y0, tgt[i].y0, pl);
        const double x1 = mix(real[i].x1, tgt[i].x1, pl), y1 = mix(real[i].y1, tgt[i].y1, pl);
        boxes[i]        = dispRect(CBox{x0, y0, std::max(1.0, x1 - x0), std::max(1.0, y1 - y0)});
        g_wins[i].screen = boxes[i]; // hit-testing tracks the real slot
        if (dragW && g_wins[i].win.lock() == dragW)
            dragIdx = (ssize_t)i;
    }
    // Live SPLIT preview (matching the real drop semantics): while the drag
    // hovers any window, that window GLIDES to the half it will keep —
    // vacating the half the dropped window will take (dwindle insert).
    // Glides home when the drag moves off.
    if (dragIdx >= 0) {
        for (size_t i = g_wins.size(); i-- > 0;) {
            if (!ok[i] || (ssize_t)i == dragIdx)
                continue;
            if (boxes[i].w > 0.0 && boxes[i].containsPoint(g_dragCursor)) {
                swapIdx = (ssize_t)i;
                break;
            }
        }
    }
    bool previewMoving = false;
    // The ghost keeps the window's own shape — destination previews are
    // REAL commits now, so it never morphs (and never hits the aspect-
    // mismatch draw path that rendered so badly).
    if (dragIdx >= 0) {
        g_ghostWantW = boxes[dragIdx].w;
        g_ghostWantH = boxes[dragIdx].h;
        const double k = std::min(1.0, (double)g_frameDt * PREVIEW_RATE);
        g_ghostW += (g_ghostWantW - g_ghostW) * k;
        g_ghostH += (g_ghostWantH - g_ghostH) * k;
        if (std::abs(g_ghostW - g_ghostWantW) > 0.5 || std::abs(g_ghostH - g_ghostWantH) > 0.5)
            previewMoving = true;
    }
    // The DRAW-SIDE GLIDE: mapped slots come from spring goals and move
    // exactly once per commit; each drawn box chases its slot at full frame
    // rate. The capture cadence now only refreshes CONTENT — motion no
    // longer samples at 20fps next to a 165Hz ghost. Zoom and page flips
    // own the motion themselves: while they run, the chase snaps.
    {
        const bool settled = p >= 0.999f && g_scrollProg >= 1.0f;
        // ⭐ THE SLOW-MOTION ENDING (Max, 2026-09-25: *"the animations still
        // finish on slow motion"*; the trace caught it: at the zoom's last
        // frame the minis were still 236–746px from their seats and this
        // chase crept them home over ~500ms). The chase is for RE-LAYOUTS
        // while settled; on the frame an animation ARRIVES it must take the
        // final box outright, or it swallows the curve's last step (large
        // now that the curves land firmly) and plays it as an exponential creep.
        const bool arriving = settled && !g_ovWasSettled;
        g_ovWasSettled      = settled;
        double     chaseMax = 0.0; // 🔬 how far the settled glide still has to go (the "slow motion" hunt)
        for (size_t i = 0; i < g_wins.size(); ++i) {
            auto& cw = g_wins[i];
            if (!ok[i])
                continue;
            if (!settled || arriving || cw.drawCur.w <= 0.0) {
                cw.drawCur = boxes[i];
                continue;
            }
            chaseMax = std::max(chaseMax, std::abs(cw.drawCur.x - boxes[i].x) + std::abs(cw.drawCur.y - boxes[i].y) +
                                              std::abs(cw.drawCur.w - boxes[i].w) + std::abs(cw.drawCur.h - boxes[i].h));
            const double kc = std::min(1.0, (double)g_frameDt * PREVIEW_RATE);
            cw.drawCur       = CBox{cw.drawCur.x + (boxes[i].x - cw.drawCur.x) * kc,
                                    cw.drawCur.y + (boxes[i].y - cw.drawCur.y) * kc,
                                    cw.drawCur.w + (boxes[i].w - cw.drawCur.w) * kc,
                                    cw.drawCur.h + (boxes[i].h - cw.drawCur.h) * kc};
            if (std::abs(cw.drawCur.x - boxes[i].x) + std::abs(cw.drawCur.y - boxes[i].y) +
                    std::abs(cw.drawCur.w - boxes[i].w) + std::abs(cw.drawCur.h - boxes[i].h) >
                1.0)
                previewMoving = true;
            boxes[i] = cw.drawCur;
        }
        if (chaseMax > 1.0 && !g_ovChasing)
            trace("ov CHASE start %.0fpx", chaseMax);
        else if (chaseMax <= 1.0 && g_ovChasing)
            trace("ov CHASE end");
        g_ovChasing = chaseMax > 1.0;
    }
    if (previewMoving) {
        g_pHyprRenderer->damageMonitor(rm);
        g_pCompositor->scheduleFrameForMonitor(rm);
    }
    const int round = (int)std::lround(curve.radius * m->m_scale * p); // same corners everywhere, incl. the ghost
    // The picked window (closing) is drawn LAST — it is already on top of the
    // real desktop it lands on.
    const auto          pickW = g_animTarget < 0.5f ? g_ovPick.lock() : PHLWINDOW{};
    std::vector<size_t> order;
    order.reserve(g_wins.size());
    ssize_t pickIdx = -1;
    for (size_t i = 0; i < g_wins.size(); ++i) {
        if (pickW && g_wins[i].win.lock() == pickW)
            pickIdx = (ssize_t)i;
        else
            order.push_back(i);
    }
    if (pickIdx >= 0)
        order.push_back((size_t)pickIdx);
    for (const size_t i : order) {
        auto& cw = g_wins[i];
        if (!ok[i])
            continue;
        const auto tex = capTex(cw);
        if (!tex)
            continue;
        const CBox& box = boxes[i];
        const auto  w   = cw.win.lock();

        if (w && w == dragW)
            continue; // the dragged window is drawn last, under the cursor

        // Rings are an affordance for AIMING — gone the moment a window is
        // called (Max, 2026-09-25: *"the border… still there even when the
        // windows land. i want it gone as soon as i call a window"*). The pick
        // lands focused in its own picture (settleFocusLook), real border and all.
        const bool closing = g_animTarget < 0.5f;
        if (!closing && ((w && w == hoverW) || (ssize_t)i == swapIdx))
            haloBorder(box, round); // ring: hover, or the pending drop target

        // THE CHROME FADES IN (close, act 2): the card solo — bar and
        // border baked — drawn under the content at rising alpha while the
        // window glides home, reaching full strength exactly at the overlay
        // drop. Content stays bar-less through grid and zoom (level 2's
        // rule); the desktop's chrome no longer pops into existence (Max,
        // 2026-09-16: "i think is about the bars coming back").
        //
        // THE OPEN, mirrored: the same card under the content fading OUT —
        // with the spread (act 1: the bars leave as the windows part), or,
        // escalated from a live spread whose cards wear their bars, with the
        // zoom. A fresh window (parked on the stage) fades in, chrome and all.
        const bool  opening = g_animTarget >= 0.5f;
        const float fadeIn  = (opening && cw.fresh) ? pl : 1.0f;
        const float chromeA = !opening ? 1.0f - pl : (g_openFromSpread ? 1.0f - p : 1.0f - pl) * fadeIn;
        if (cw.cardTex && w && chromeA > 0.001f) { // the same texture, drawn WHOLE: the card around the content
            double top = 0.0, side = 0.0;
            cardExtents(w, top, side);
            const CBox   swb = w->getWindowMainSurfaceBox();
            const double sc2 = swb.w > 0.0 ? box.w / swb.w : 0.0; // the mini's current scale
            CTexPassElement::SRenderData cd;
            cd.tex = tex;
            cd.box = fitBox(g_emitFit, CBox{box.x - side * sc2, box.y - top * sc2, box.w + 2.0 * side * sc2, box.h + (top + side) * sc2});
            cd.a   = chromeA;
            g_pHyprRenderer->m_renderPass.add(makeUnique<CTexPassElement>(cd));
        }

        // Act 1 holds the zoom at the desktop, where the overview's corner
        // (the curve's radius·p) is ~0 — square windows parting at full size.
        // Wear the window's own rounding there, handing over to the grid's with p.
        int wround = round;
        if (opening && w) {
            const CBox   swb = w->getWindowMainSurfaceBox();
            const double k   = swb.w > 0.0 ? box.w / swb.w : 0.0;
            wround = (int)std::lround(mix(w->rounding() * k, curve.radius * m->m_scale, p));
        }
        CBox was = cw.blurPrev; // last frame's box, seen from where the sliding page stands now
        if (was.w > 0.0)
            was.x += (shiftWas - shiftNow) / (fit.on ? fit.k : 1.0);
        drawMotionGhosts(rm, was, box, fadeIn, [&](const CBox& b, float a) { drawTex(tex, b, wround, a, cw.uvTL, cw.uvBR); });
        cw.blurPrev = box;
        drawTex(tex, box, wround, fadeIn, cw.uvTL, cw.uvBR);
    }

    // The dragged window rides on top, following the cursor. (Not on a page
    // photographed to slide away: the hand keeps it, it does not leave.)
    // The pointer is not on a sliding page: the ghost keeps to the hand.
    const Vector2D heldShift = g_emitShift;
    const CBox     heldClip  = stripClip;
    g_emitShift              = {};
    stripClip                = restClip;
    if (dragW && !g_snapshotting) {
        bool ghosted = false;
        for (auto& cw : g_wins) {
            if (cw.win.lock() != dragW)
                continue;
            const auto tex = capTex(cw);
            if (!tex)
                break;
            ghosted = true;
            // Shapeshifting ghost: eased dims previewing the destination
            // slot, anchored by the grab point as a fraction of the box.
            // The WINDOW ITSELF morphs (per Max — the frosted-plate stand-in
            // read as an abstract colored shape). drawTex's cover-crop keeps
            // its pixels undistorted while the box changes shape — same
            // treatment as the sibling halves gliding beneath it.
            CBox b{g_dragCursor.x - g_grabFracX * g_ghostW, g_dragCursor.y - g_grabFracY * g_ghostH, g_ghostW,
                   g_ghostH};
            haloBorder(b, round);
            drawTex(tex, b, round, 1.0f, cw.uvTL, cw.uvBR);
            break;
        }
        // Carried onto a page that does not hold it: from the picture it
        // brought along (see `g_dragCarry`).
        if (!ghosted && g_dragCarry.fb && g_dragCarry.win.lock() == dragW)
            if (const auto tex = g_dragCarry.fb->getTexture()) {
                CBox b{g_dragCursor.x - g_grabFracX * g_ghostW, g_dragCursor.y - g_grabFracY * g_ghostH, g_ghostW, g_ghostH};
                haloBorder(b, round);
                drawTex(tex, b, round, 1.0f, g_dragCarry.uvTL, g_dragCarry.uvBR);
            }
    }
    g_emitShift = heldShift;
    stripClip   = heldClip;

    // ── THE STAGE'S DIM, PAINTED OVER THE MAP ────────────────────────────────
    //
    // Everything OUTSIDE the tile we are flying into goes dark the instant the
    // stage is back, so the dim lands as one step together with the picture —
    // Max, 2026-09-17: *"the dimming should happen at the same time that the
    // windows start coming, it comes too late."*
    //
    // ⭐ Why the plugin has to paint it at all: `dim_around` is drawn around the
    // staged window ON ITS OWN WORKSPACE, so a capture can only ever carry it in
    // ONE tile. Re-photographing every tile does not help — the other tiles and
    // the wallpaper backdrop have no window to dim around, so they stay bright
    // and the darkness still has to GROW with the zoom tile. That growth is the
    // "200ms to dim" and the "BG becomes dimmed after i land". Only something
    // covering the whole overlay can make it a step.
    //
    // A hole is left for the zoom tile because its own picture already carries
    // the real dim (verified: a staged capture is 27% darker in RGB than the same
    // capture with dim off). At p=0 that hole IS the whole monitor, so this draws
    // nothing at the hand-off and the last frame stays pixel-identical to the
    // desktop — the property the linger depends on.
    if (g_stageDimPaint) {
        // ⭐ The hole is the staged WINDOW's rect, never the tile's. The desktop
        // dims everything AROUND the window, so at p=0 this has to be exactly
        // that shape or the hand-off steps. Holing the whole tile instead meant
        // the painted dim vanished as the tile filled the screen, leaving the
        // last frames bright before the dimmed desktop appeared — the
        // *"dimm well, then it goes bright, and dimm again"* (Max, 2026-09-17).
        CBox hole{0.0, 0.0, mw, mh};
        if (const auto w = Desktop::focusState()->window(); w && w->m_isMapped) {
            const auto   wb = w->getWindowMainSurfaceBox();
            const double sc = m->m_scale;
            const double wx = (wb.x - m->m_position.x) * sc, wy = (wb.y - m->m_position.y) * sc;
            // Into the tile's rest space, then through the very same zoom
            // transform every tile uses — so the hole tracks the window as it
            // flies, and lands on its real box.
            hole = dispRect(CBox{az.x + wx / mw * az.w, az.y + wy / mh * az.h, wb.w * sc / mw * az.w,
                                 wb.h * sc / mh * az.h});
        }
        const double x0 = hole.x, y0 = hole.y, x1 = hole.x + hole.w, y1 = hole.y + hole.h;
        const CHyprColor dim{0.0, 0.0, 0.0, GOLEM_STAGE_DIM};
        auto             band = [&](double bx, double by, double bw, double bh) {
            if (bw > 0.5 && bh > 0.5)
                renderRect(CBox{bx, by, bw, bh}, dim);
        };
        band(0.0, 0.0, mw, std::max(0.0, y0));                      // above
        band(0.0, std::min(mh, y1), mw, std::max(0.0, mh - y1));    // below
        band(0.0, std::max(0.0, y0), std::max(0.0, x0), std::max(0.0, std::min(mh, y1) - std::max(0.0, y0)));
        band(std::min(mw, x1), std::max(0.0, y0), std::max(0.0, mw - x1),
             std::max(0.0, std::min(mh, y1) - std::max(0.0, y0)));  // right
    }

    // SHARED DESKS: with more than one screen, each desk on show wears the
    // name of the screen showing it (part of the page: it slides with it).
    if (p >= 0.6f) {
        int screens = 0;
        for (const auto& mon : g_pCompositor->m_monitors)
            screens += mon && mon->m_enabled && !mon->m_name.starts_with("FALLBACK");
        const double sc = rm->m_scale;
        const float  ta = std::clamp((p - 0.6f) / 0.4f, 0.0f, 1.0f);
        for (const auto& mon : g_pCompositor->m_monitors) {
            if (screens < 2 || !mon || !mon->m_enabled || mon->m_name.starts_with("FALLBACK"))
                continue;
            const int t = tileFor(mon->activeWorkspaceID());
            if (t < 0)
                continue;
            const auto it  = g_screenNames.find(screenRuleKey(mon));
            const auto tex = wordTexture(it != g_screenNames.end() ? it->second : mon->m_name, CHyprColor(0.94, 0.93, 0.97, 1.0), (int)std::lround(10.0 * sc), false);
            if (!tex || tex->m_size.x < 1)
                continue;
            const double padX = 8.0 * sc, padY = 4.0 * sc, in = 8.0 * sc;
            // On the desk's own corner: a desk of another shape (a turned
            // screen's, standing in a wide tile) is a seat in the middle of
            // its tile, and a word at the tile's corner stood in the void.
            const Rect   seat = tileSeat(m, tiles[t], tileMon(t) ? tileMon(t) : m);
            const CBox   plate{seat.x + in, seat.y + in, tex->m_size.x + 2.0 * padX, tex->m_size.y + 2.0 * padY};
            renderRect(plate, CHyprColor(0.0, 0.0, 0.0, 0.45 * ta), (int)std::lround(plate.h / 2.0));
            CTexPassElement::SRenderData td;
            td.tex     = tex;
            td.box     = fitBox(g_emitFit, CBox{plate.x + padX, plate.y + padY, tex->m_size.x, tex->m_size.y});
            td.a       = ta;
            td.clipBox = stripClip;
            g_pHyprRenderer->m_renderPass.add(makeUnique<CTexPassElement>(td));
        }
    }

    g_emitFit   = {}; // the page words and the fade are this screen's own
    g_emitShift = {};
    if (g_snapshotting)
        return; // the page alone: the words stay on screen while it slides away
    drawPageFade(rm);
    drawPageWords(rm, p);
}

// Photograph the page shown, as it was last drawn (without the words or a
// carried window), for it to slide away (see THE SLIDE). Outside a render pass.
static bool snapshotForSlide(PHLMONITOR d) {
    if (!d || !g_bgFB || g_capturing)
        return false;
    const CBox monbox{0.0, 0.0, d->m_pixelSize.x, d->m_pixelSize.y};
    if (!g_slideFb)
        g_slideFb = g_pHyprRenderer->createFB("waveview-slide");
    prepCapture(g_slideFb, monbox.w, monbox.h, d);
    if (!g_slideFb->isAllocated())
        return false;
    Render::GL::g_pHyprOpenGL->makeEGLCurrent();
    g_capturing   = true; // our render hook must not paint the map into it a second time
    g_snapshotting = true;
    CRegion fakeDamage{0, 0, INT16_MAX, INT16_MAX};
    g_pHyprRenderer->beginRender(d, fakeDamage, Render::RENDER_MODE_FULL_FAKE, nullptr, g_slideFb);
    glClearColor(0.0F, 0.0F, 0.0F, 1.0F);
    glClear(GL_COLOR_BUFFER_BIT);
    drawOverview(d, g_lastDrawP, g_lastDrawPl, g_zoomTile);
    g_pHyprRenderer->m_renderData.blockScreenShader = true;
    g_pHyprRenderer->endRender();
    turnUpright(g_slideFb, d);
    g_snapshotting = false;
    g_capturing    = false;
    return true;
}

// While the overview is open, re-capture thumbnails on a timer so they stay live.
// Fires outside the render pass (so beginRender is safe) and re-arms itself.
static void onLiveTimer(SP<CEventLoopTimer> self, void*) {
    checkFloatWatch(); // float-leak watch outlives the overview (leaks show on the desktop)
    // The deferred VRAM free: the desktop has been settled for ~450ms, the
    // driver can absorb the release without a texture dropping out of a
    // frame (the blink). A reopen in the meantime cleared the flag.
    if (g_freePending && !g_active && !g_spreadActive) {
        g_freePending = false;
        freeCaptures();
        freeSpread();
    }
    if (g_spreadActive && !g_active) {
        const auto m = g_spreadMon.lock();
        if (!m) { // the monitor is gone: no render pass will ever move the glide, and the keyboard is ours until it lands
            snapCloseSpread();
            return;
        }
        // Never recapture mid-glide — a capture stalls a frame (the
        // overview's own hitch lesson). Poll quickly until it settles.
        if (g_spreadAnim != g_spreadTarget || !g_minFlies.empty()) {
            self->updateTimeout(std::chrono::milliseconds(50));
            return;
        }
        refreshSpread(m);
        damageAll();
        if (!g_spreadActive)
            return; // the refresh folded it; finishSpreadClose disarmed the timer
        self->updateTimeout(REFRESH_MS);
        return;
    }
    if (!g_active) {
        if (g_watchWin.lock())
            self->updateTimeout(std::chrono::milliseconds(100)); // keep watching ≤3s past close
        return; // disarmed on close; don't re-arm
    }
    // Never recapture mid-animation: snapshotting 18 workspaces stalls a
    // frame, which reads as a hitch in the page-flip / zoom / landing glide.
    // Poll quickly until the motion settles, then catch up. A CLOSING
    // overview never captures at all — the tiles are about to be freed, and
    // a capture firing in the tick between touchdown and disengage blocked
    // the loop at the exact frame of the hand-off (the blink race).
    if (g_scrollProg < 1.0f || g_slideProg < 1.0f || g_anim != g_animTarget || g_animTarget < 0.5f || g_openBlend < 1.0f || !g_minFlies.empty()) {
        self->updateTimeout(std::chrono::milliseconds(50));
        return;
    }
    if (const auto d = g_captureMon.lock()) {
        if (tickEdgeHold()) { // a held drag turned the page (and photographed it)
            self->updateTimeout(std::chrono::milliseconds(50));
            return;
        }
        // DIRTY-DRIVEN (see scanWindowChanges): only the tiles whose windows
        // changed since their last photograph, plus a full pass every
        // FULL_PASS_EVERY ticks as the net. Nothing dirty → no photograph and
        // no damage: the compositor idles. Boost ticks keep their dirty set
        // across ticks so a springing re-tile is tracked for the whole boost.
        const bool boosting = Time::steadyNow() < g_boostUntil;
        // The pages are counted every tick (a handful of rule lookups): a page
        // emptied from elsewhere goes, and one whose screen came or went is
        // shown from where its workspaces are now.
        if (!g_dragWin.lock()) {
            computePages(d);
            if (pageIndex(g_base) < 0) { // emptied from elsewhere: the page goes, ours comes back
                showPage(screenBase(d));
                self->updateTimeout(REFRESH_MS);
                return;
            }
            if (resyncPage()) {
                self->updateTimeout(REFRESH_MS);
                return;
            }
        }
        const auto m = ovLay();
        if (!m)
            return;
        g_dirtyTiles |= scanWindowChanges(m);
        const bool full = !boosting && ++g_ticksSinceFullPass >= FULL_PASS_EVERY;
        if (full)
            g_ticksSinceFullPass = 0;
        const TileMask mask = full ? ALL_TILES : g_dirtyTiles;
        if (mask)
            captureWorkspaces(m, mask);
        else
            keepClientsPainting(m); // no photograph, but the clients must keep painting or nothing ever changes
        if (!boosting)
            g_dirtyTiles = 0;
        healLostDrag(); // a key Hyprland handled may have dropped our drag
        maybeCommit(m); // the dwell can expire with the cursor at rest
        if (mask || (g_dragWin.lock() && g_dragMoved))
            damageAll();
    }
    // While a live commit's real re-tile is springing, capture at ~20fps so
    // the tiles show the actual animation — that's the point of committing.
    // …and while a drag is held at an edge, so the hold turns the page on time.
    self->updateTimeout(Time::steadyNow() < g_boostUntil || g_edgeHold != EDGE_NONE ? std::chrono::milliseconds(50) : REFRESH_MS);
}

// Global cursor position expressed in draw space (whole monitor = [0,0,transformedSize]).
static Vector2D cursorOn(PHLMONITOR m) {
    const Vector2D g     = g_pInputManager->getMouseCoordsInternal();
    const Vector2D local = g - m->m_position;
    return Vector2D(local.x * m->m_transformedSize.x / m->m_size.x, local.y * m->m_transformedSize.y / m->m_size.y);
}
// The fit when `m` is the screen of a page shown on another (the pointer is
// on THAT one), else off.
static SFit fitFor(PHLMONITOR m) {
    if (!g_active || !m || m == g_captureMon.lock() || m != ovLay())
        return {};
    return pageFit();
}
// In `m`'s draw space. For the screen of a page shown on another, the pointer
// on the overview's screen is taken back through the fit into the page's own
// space, where its grid lives.
static Vector2D cursorDrawSpace(PHLMONITOR m) {
    if (const SFit f = fitFor(m); f.on)
        if (const auto d = g_captureMon.lock())
            return unfitPoint(f, cursorOn(d));
    return cursorOn(m);
}

// The inverse: a draw-space point back to a global cursor position, so we can
// put the pointer somewhere the overview drew (see the open warp).
static Vector2D drawSpaceToGlobal(PHLMONITOR m, const Vector2D& d) {
    if (const SFit f = fitFor(m); f.on)
        if (const auto dm = g_captureMon.lock()) {
            const Vector2D q = fitPoint(f, d);
            return dm->m_position + Vector2D(q.x * dm->m_size.x / dm->m_transformedSize.x, q.y * dm->m_size.y / dm->m_transformedSize.y);
        }
    return m->m_position + Vector2D(d.x * m->m_size.x / m->m_transformedSize.x, d.y * m->m_size.y / m->m_transformedSize.y);
}

// Topmost captured window whose last-drawn box contains `c`, or empty.
static PHLWINDOWREF winAt(const Vector2D& c) {
    for (auto it = g_wins.rbegin(); it != g_wins.rend(); ++it)
        if (it->screen.w > 0.0 && it->screen.containsPoint(c))
            return it->win;
    return {};
}

// Grid slot (0..8) whose rest rect contains draw-space point `c`, or -1. Uses the
// rest layout (matches interaction at p≈1, same hit test as the drag drop logic).
static int tileAt(PHLMONITOR m, const Vector2D& c) {
    Rect tiles[N_TILES];
    if (computeTiles(m, tiles) != N_TILES)
        return -1;
    for (int i = 0; i < N_TILES; ++i)
        if (CBox{tiles[i].x, tiles[i].y, tiles[i].w, tiles[i].h}.containsPoint(c))
            return i;
    return -1;
}

// True if no captured window sits in `tile` — i.e. that workspace is empty.
static bool tileEmpty(int tile) {
    for (auto& cw : g_wins)
        if (cw.tile == tile)
            return false;
    return true;
}

// Whether the window's layout target sits in a space. The fork's
// LayoutManager::resizeTarget AND setTargetGeom dereference target->space()
// unchecked, and a spaceless target (group-membership transitions leave
// them behind) is a null CSpace — the 2026-08-30 18:46 SIGSEGV. The core's
// own DragController refuses these ("no workspace"); every direct layout
// call of ours must match it.
static bool inLayoutSpace(const PHLWINDOW& w) {
    const auto t = w ? w->layoutTarget() : nullptr;
    return t && t->space();
}

// The resize gesture is stateless beyond its grab: sizes applied live are
// final, so ending is just bookkeeping + a settle capture.
static void endRealResize() {
    if (!g_resizing)
        return;
    g_resizing   = false;
    sendOverviewSize(nullptr, true); // clear the topbar's live readout
    const auto w = g_resizeWin.lock();
    g_resizeWin.reset();
    if (!w)
        return;
    trace("resize end ws=%d", (int)w->workspaceID());
    markDirty(w->workspaceID());
    boostCaptures();
    if (const auto m = ovLay())
        captureWorkspaces(m, g_dirtyTiles);
    damageAll();
}

// Cursor motion while open: update the hovered window, or the drag/resize —
// then SWALLOW the event. Cancelling is safe in this fork: PointerManager::move
// runs before the hook fires (verified in InputManager.cpp::onMouseMoved), so
// the sprite keeps moving; what cancelling stops is focus-follows-mouse and
// surface motion reaching the desktop underneath — which used to leak (windows
// refocused, the dock revealed, topbar pills lit while the overview was open).
// The first uncancelled motion after close re-focuses under the cursor.
static void onMouseMove(Vector2D, Event::SCallbackInfo& info) {
    if (sessionLocked()) { // the lock screen's input (see `sessionLocked`)
        if (g_active || g_spreadActive)
            foldForLock();
        return;
    }
    checkResizeDrag(); // resize-drag watch runs desktop-side too (cheap)
    checkPlaceDrag();
    if (g_spreadActive && !g_active) {
        const auto m = g_spreadMon.lock();
        if (!m)
            return;
        // The OPTIONS strip stays the bar's, exactly like the overview.
        if (inTopbarStrip(m)) {
            if (g_spreadHover.lock()) {
                g_spreadHover.reset();
                damageAll();
            }
            return;
        }
        info.cancelled   = true; // motion must not refocus the desktop underneath
        const Vector2D c = cursorDrawSpace(m);
        PHLWINDOWREF   hov;
        for (auto it = g_spreadWins.rbegin(); it != g_spreadWins.rend(); ++it)
            if (it->screen.w > 0.0 && it->screen.containsPoint(c)) {
                hov = it->win;
                break;
            }
        if (hov.lock() != g_spreadHover.lock()) {
            g_spreadHover = hov;
            damageAll();
        }
        return;
    }
    if (!g_active || g_animTarget < 0.5f)
        return;
    const auto d = g_captureMon.lock(); // the overview's screen: the bar strip is its
    const auto m = ovLay();             // the page's screen: the grid is laid out in its space
    if (!d || !m)
        return;
    // The compositor's motion handling already ran (it precedes this hook) and
    // may have re-applied its border icon from the invisible desktop windows
    // underneath — undo that before any shape decision below.
    reassertOverviewCursor();
    // Hand the OPTIONS strip back to the bar (mid-gesture events stay ours,
    // so a drag or resize that wanders under the bar isn't interrupted).
    if (!g_busy && !g_resizing && !g_dragWin.lock() && inTopbarStrip(d)) {
        if (g_hoverWin.lock()) {
            g_hoverWin.reset();
            sendOverviewHover(nullptr); // left the grid: pill drops the title
            damageAll();
        }
        return; // NOT cancelled — the bar's pills get hover + clicks
    }
    info.cancelled   = true;
    if (g_busy)
        return; // the machinery's own cursor warps must not feed back into it
    if (g_dragWin.lock())
        keepPointerOn(d); // a carried window stays on the map's screen (see `tickEdgeHold`)
    // The hand is already driving: drop the open warp rather than yank the
    // pointer out from under a gesture the user has started.
    if (g_warpPending) {
        const double moved = (g_pInputManager->getMouseCoordsInternal() - g_warpFromCursor).size();
        if (moved > WARP_CANCEL_SLOP) {
            if (g_swipeLive || Time::steadyNow() - g_swipeEndAt < SWIPE_SETTLE) {
                // Finger-lift jitter from the swipe that opened us: not aiming.
                trace("open warp: rebaseline (moved=%.0f, swipe)", moved);
                g_warpFromCursor = g_pInputManager->getMouseCoordsInternal();
            } else {
                trace("open warp: CANCELLED (moved=%.0f, flick)", moved);
                g_warpPending = false;
                g_warpWin.reset();
                endWarpHide(); // a moving pointer must be visible, immediately
            }
        }
    }
    if (g_resizing) {
        const auto rw = g_resizeWin.lock();
        if (!rw || rw->isFullscreen() || !inLayoutSpace(rw)) {
            if (rw && !inLayoutSpace(rw))
                trace("resize DROP mid-gesture: ws=%d target lost its space", (int)rw->workspaceID());
            endRealResize(); // window died / went fullscreen / left the layout mid-gesture
            return;
        }
        const Vector2D c = cursorDrawSpace(m);
        const Vector2D d{(c.x - g_resizeLast.x) * g_resizeScale.x * g_resizeMask.x, (c.y - g_resizeLast.y) * g_resizeScale.y * g_resizeMask.y};
        g_resizeLast     = c;
        if (d.x != 0.0 || d.y != 0.0) {
            g_layoutManager->resizeTarget(d, rw->layoutTarget(), g_resizeCorner);
            markDirty(rw->workspaceID());
            g_boostUntil = Time::steadyNow() + BOOST_MS; // captures track the live resize
            sendOverviewSize(rw, false); // live numbers on the topbar pill
            damageAll();
        }
        return;
    }
    updateHoverAt(m, cursorDrawSpace(m));
}

// Focus hops with every commit (dwindle needs the split target focused), and
// the dim / border-fade / alpha transitions it triggers keep animating across
// several captures — reading as glows ("lightnings") on OTHER tiles while a
// window is being moved somewhere else. All of these are compositor-side
// cosmetics with no client-redraw dependency (unlike geometry — the
// freeze-frame lesson), so snapping them everywhere is safe.
static void warpFocusFx() {
    for (auto& w : g_pCompositor->m_windows) {
        if (!w || !w->m_isMapped)
            continue;
        w->m_alpha.warp();
        w->m_dimPercent->warp();
        w->m_borderFadeAnimationProgress->warp();
        w->m_realShadowColor->warp();
        w->m_realGlowColor->warp();
    }
}

// Begin the compositor's own drag for `dw` at GRAB time: the layout floats
// the window out and re-tiles the siblings immediately (the live thumbnails
// show it — no hole). The cursor warps to the window's desktop centre to
// seed the drag, then returns; our motion-swallow mutes the side effects.
static void beginRealDrag(PHLWINDOW dw, bool capture) {
    if (g_dragReal || !dw || dw->isFullscreen())
        return;
    const SBusyScope busy;
    const CBox     wb = dw->getWindowMainSurfaceBox();
    const Vector2D home{wb.x + wb.w / 2.0, wb.y + wb.h / 2.0};
    const Vector2D saved = g_pInputManager->getMouseCoordsInternal();
    g_dragHomeCenter     = home;
    g_pCompositor->warpCursorTo(home, true);
    g_layoutManager->beginDragTarget(dw->layoutTarget(), MBIND_MOVE);
    // The controller can reject the grab (no target kept). Claiming
    // g_dragReal anyway means the release later ends a drag the
    // compositor never held — dragEnd() derefs null and crashes. The
    // begin may still have floated the window before rejecting: undo it.
    if (!g_layoutManager->dragController()->target()) {
        trace("grab REJECT ws=%d float=%d", (int)dw->workspaceID(), (int)dw->m_isFloating);
        restoreFloatState(dw);
        g_pCompositor->warpCursorTo(saved, true);
        return;
    }
    trace("grab ws=%d float=%d dragTiled=%d", (int)dw->workspaceID(), (int)dw->m_isFloating,
          (int)g_layoutManager->dragController()->draggingTiled());
    g_layoutManager->moveMouse(home + Vector2D(3, 3)); // trip the drag threshold
    g_layoutManager->moveMouse(home);
    // Park the float far offscreen for the drag's duration: it floats at
    // its old spot on the REAL workspace, so the live captures were baking
    // its pixels into the re-tiled siblings' textures ("the grabbed
    // window's image gets printed on the reacting one"). The end-drag
    // recomputes position from the begin anchor, so parking is invisible
    // to the drop math; our cursor ghost is the only visual.
    if (inLayoutSpace(dw)) // setTargetGeom derefs target->space() unchecked
        g_layoutManager->setTargetGeom(CBox{-20000.0, -20000.0, wb.w, wb.h}, dw->layoutTarget());
    g_pCompositor->warpCursorTo(saved, true);
    g_dragReal = true;
    warpFocusFx(); // grab/regrab focus churn must not glow through captures
    markDirty(dw->workspaceID()); // the pull-out re-tiled this view
    // A re-commit passes capture=false: it re-inserts immediately after and
    // captures THEN — snapshotting the pulled-out intermediate made every
    // re-placement read as a double bounce. (NO geometry warping here: a
    // warped capture freezes client buffers that haven't redrawn at their
    // new sizes — that was v0.9's "content all mixed between windows".)
    if (capture)
        if (const auto m = ovLay())
            captureWorkspaces(m, g_dirtyTiles); // show the re-tile right away
}

// The grab floats the window out of the layout; endDragTarget() re-tiles
// it. Every guarded path that SKIPS the end (dead drag target — the crash
// guards) leaks that float ("i grabbed a window and it became floating").
// Called after every end attempt: restores whatever the window was when
// the gesture started, and no-ops when the end completed normally.
static void restoreFloatState(PHLWINDOW dw) {
    if (dw && dw->m_isMapped && !dw->isFullscreen() && dw->m_isFloating != g_origFloating) {
        trace("floatnet TOGGLE ws=%d float %d->%d", (int)dw->workspaceID(), (int)dw->m_isFloating,
              (int)g_origFloating);
        g_layoutManager->changeFloatingMode(dw->layoutTarget());
    }
}

// Arm the deferred float watch for the window a gesture just released.
static void armFloatWatch(PHLWINDOW dw) {
    if (!dw)
        return;
    g_watchWin         = dw;
    g_watchFloatExpect = g_origFloating;
    g_watchSince       = Time::steadyNow();
}

// One-shot leak report: fires if the watched window's float state diverges
// from the gesture's promise any time within 3s of the release.
static void checkFloatWatch() {
    const auto w = g_watchWin.lock();
    if (!w)
        return;
    const double ms = std::chrono::duration<double, std::milli>(Time::steadyNow() - g_watchSince).count();
    if (w->m_isMapped && !w->isFullscreen() && w->m_isFloating != g_watchFloatExpect) {
        trace("FLOAT-LEAK +%.0fms ws=%d float=%d expected=%d", ms, (int)w->workspaceID(), (int)w->m_isFloating,
              (int)g_watchFloatExpect);
        g_watchWin.reset(); // log once per gesture
        return;
    }
    if (ms > 3000.0)
        g_watchWin.reset(); // clean for 3s = no leak this gesture
}

// A FLOATING window carried to another workspace stands THERE where it stood
// HERE (Max, 2026-10-12: *"i want the windows to remember their position in
// the other workspace and be on the new space on the same position… right
// now… it just randomly fall into that new workspace"*) — but NOT YET while
// the map is up (same day, of the first cut, which seated it at the drop:
// *"viaja mucho… en overview: agarrarla, dejarla en otro WS, y que quede donde
// la dejo, y cuando entro al WS la ventana esta en su lugar"*). So there are
// two places:
//  · ON THE MAP it lies where it was dropped — centred under the pointer,
//    put there outright (`seatFloat` warps: a float sprung in from its old
//    spot is the travel he was objecting to);
//  · ITS OWN PLACE — where it stood when it was first picked up
//    (`g_origHome`), carried over by the offset between the two monitors'
//    origins — is owed (`g_seatLater`) and paid when the map closes
//    (`seatOwed`, first thing in `startClose`), under the map and before the
//    zoom, so the desktop he lands on already has it.
// A float has no slot to be inserted into, which is why neither the split
// insert the tiles use (`placeAt`) nor the pointer says where it belongs.
// The debt is per window and keeps the FIRST origin: carried on from B to C
// in the same visit to the map, it still goes to the place it had on A.
// Dropped back on the workspace it came from, it owes nothing — there the
// drop itself is the move.
// NO WINDOW IS PINNED WHILE THE MAP IS UP (Max, 2026-10-13: *"disable pin
// windows on overview, and pin them back when i close the overview"*). A
// pinned window is on every workspace and drawn on the showing one, which on
// a map of workspaces is a window that can be in two tiles at once and taken
// to none. So the map unpins what it finds pinned as it opens — each stays on
// the workspace it was showing on, an ordinary window to pick up and carry —
// and pins the same windows back as it closes (`startClose`: under the map,
// before the zoom), whichever workspace they were left on: pinned, they are
// on the one being landed on, as they always are.
static std::vector<PHLWINDOWREF> g_mapUnpinned;

static void unpinForMap() {
    for (auto& w : g_pCompositor->m_windows) {
        if (!w || !w->m_isMapped || !w->m_pinned)
            continue;
        golemUnpin(w);
        if (!w->m_pinned) {
            g_mapUnpinned.emplace_back(w);
            trace("map unpin ws=%d", (int)w->workspaceID());
        }
    }
}

// `photograph`: re-capture the tiles that changed (the close's own call);
// false on the paths that are tearing the map down anyway.
static void repinAfterMap(bool photograph) {
    if (g_mapUnpinned.empty())
        return;
    TileMask changed = 0;
    for (auto& ref : g_mapUnpinned) {
        const auto w = ref.lock();
        if (!w || !w->m_isMapped || w->m_pinned || !w->m_isFloating || w->isFullscreen())
            continue; // closed, tiled or made fullscreen meanwhile: it is no longer a window that can be pinned
        const int was = tileFor(w->workspaceID());
        golemPin(w);
        const int now = tileFor(w->workspaceID());
        trace("map repin ws=%d pinned=%d", (int)w->workspaceID(), (int)w->m_pinned);
        for (const int t : {was, now})
            if (t >= 0) {
                changed |= TileMask{1} << t;
                g_dirtyTiles |= TileMask{1} << t;
            }
    }
    g_mapUnpinned.clear();
    if (photograph && changed)
        if (const auto m = ovLay())
            captureWorkspaces(m, changed);
}

struct SSeatLater {
    PHLWINDOWREF win;
    Vector2D     centre; // of the window's main surface, where it was first picked up
    Vector2D     monPos; // that monitor's origin
    int          ws = -1; // the workspace it was first picked up on
    Vector2D      size;   // its size there…
    PHLMONITORREF mon;    // …and that screen: on another one it takes the same SHARE (`floatOnScreen`)
};
static std::vector<SSeatLater> g_seatLater;

static SSeatLater* seatDebt(const PHLWINDOW& dw) {
    for (auto& e : g_seatLater)
        if (e.win.lock() == dw)
            return &e;
    return nullptr;
}

// Put a float's main surface centred on `centre`, outright (no spring), at
// `size` if one is given (else the size it has). False for anything it does
// not apply to: a tile, a fullscreen window, a window outside the layout.
static bool seatFloat(PHLWINDOW dw, const Vector2D& centre, const Vector2D& size) {
    if (!dw || !dw->m_isMapped || !dw->m_isFloating || dw->isFullscreen() || !inLayoutSpace(dw))
        return false;
    const SBusyScope busy;
    CBox             wb = dw->getWindowMainSurfaceBox();
    if (size.x >= 1.0 && size.y >= 1.0) {
        wb.w = size.x;
        wb.h = size.y;
    }
    g_layoutManager->setTargetGeom(CBox{centre.x - wb.w / 2.0, centre.y - wb.h / 2.0, wb.w, wb.h}, dw->layoutTarget());
    dw->m_realPosition->warp();
    dw->m_realSize->warp();
    return true;
}

// Where a float let go with the pointer at `c` (draw space) on tile `t` is
// seated: HELD BY THE POINT IT WAS GRABBED BY, as the ghost is. The ghost
// hangs from the pointer at the grab's fraction of its box (`g_grabFracX/Y`),
// so a window seated CENTRED under the pointer jumped by its distance from
// that point the moment it was let go — nothing, grabbed by the middle; half
// a window, grabbed by a corner.
static Vector2D deskAt(PHLMONITOR m, const Rect& t, const Vector2D& c); // below, with the drop signatures
// The screen the desk of tile `t` (one of `computeTiles(m)`'s) is on.
static PHLMONITOR tileScreen(PHLMONITOR m, const Rect& t) {
    Rect tiles[N_TILES];
    if (computeTiles(m, tiles) == N_TILES)
        for (int i = 0; i < N_TILES; ++i)
            if (tiles[i].x == t.x && tiles[i].y == t.y)
                if (const auto tm = tileMon(i))
                    return tm;
    return m;
}
//
// …and kept ON the screen: a tile is a third of the desktop, so a pointer a
// few pixels from its edge is a window half out of sight, and one dropped at
// the top of a tile stood above the screen with nothing left to take it by
// (2026-10-13: a picture-in-picture let go there landed at y = −144). The
// whole window stays inside the usable area when it fits; its top-left
// corner does when it does not.
static Vector2D floatDropCentre(PHLMONITOR m, const Rect& t, const Vector2D& c, PHLWINDOW dw, const Vector2D& size = {}) {
    CBox fb = dw->getWindowMainSurfaceBox();
    if (size.x >= 1.0 && size.y >= 1.0) { // (the size it is about to be given there)
        fb.w = size.x;
        fb.h = size.y;
    }
    const SUsable u  = usableArea(tileScreen(m, t)); // (the desk's own screen: SHARED DESKS)
    Vector2D      tl = deskAt(m, t, c) - Vector2D{g_grabFracX * fb.w, g_grabFracY * fb.h};
    double top = 0.0, side = 0.0;
    cardExtents(dw, top, side); // its title bar stands above the surface box and must stay in reach too
    tl.x = std::max(u.x + side, std::min(tl.x, u.x + u.w - fb.w - side));
    tl.y = std::max(u.y + top, std::min(tl.y, u.y + u.h - fb.h - side));
    return tl + Vector2D{fb.w / 2.0, fb.h / 2.0};
}

// The place AND SIZE the gesture's window had at its start (for a cancel: a
// landing on another screen's desk had resized it).
static bool seatAtOrigin(PHLWINDOW dw) {
    if (!dw || !g_origFloating)
        return false;
    const auto     mon = dw->m_monitor.lock();
    const Vector2D off = mon ? mon->m_position - g_origMonPos : Vector2D{};
    return seatFloat(dw, g_origHome + off, g_origSize);
}

// The box (global) a float that stood centred on `centre` at `size` on screen
// `from` takes on screen `to`: the same share of it. `remember`: see `floatOnScreen`.
static CBox floatShare(const PHLWINDOW& w, const Vector2D& centre, const Vector2D& size, PHLMONITOR from, PHLMONITOR to, bool remember) {
    const SUsable uf = usableArea(from);
    return floatOnScreen(w, CBox{centre.x - size.x / 2.0 - uf.x, centre.y - size.y / 2.0 - uf.y, size.x, size.y}, from, to, remember);
}

// Pay every debt: each float still away from the workspace it was first
// picked up on goes to the place it had there. Called as the map starts to
// close; re-photographs what moved so the zoom flies into the real desktop.
static void seatOwed() {
    if (g_seatLater.empty())
        return;
    TileMask moved = 0;
    for (auto& e : g_seatLater) {
        const auto w = e.win.lock();
        if (!w || !w->m_isMapped || w->workspaceID() == e.ws)
            continue;
        const auto mon  = w->m_workspace && w->m_workspace->m_monitor.lock() ? w->m_workspace->m_monitor.lock() : w->m_monitor.lock();
        const auto home = e.mon.lock();
        Vector2D   to   = e.centre + (mon ? mon->m_position - e.monPos : Vector2D{});
        Vector2D   size = e.size;
        // On another screen than the one it was picked up on: the same share of it.
        if (mon && home && home != mon && movableFloat(w)) {
            const CBox b = floatShare(w, e.centre, e.size, home, mon, true);
            to           = {b.x + b.w / 2.0, b.y + b.h / 2.0};
            size         = {b.w, b.h};
        }
        if (!seatFloat(w, to, size))
            continue;
        trace("seat-owed ws=%d (from ws %d) centre=(%.0f,%.0f) size=%.0fx%.0f", (int)w->workspaceID(), e.ws, to.x, to.y, size.x, size.y);
        markDirty(w->workspaceID());
        const int t = tileFor((int)w->workspaceID());
        if (t >= 0)
            moved |= TileMask{1} << t;
    }
    g_seatLater.clear();
    if (moved)
        if (const auto m = ovLay())
            captureWorkspaces(m, moved);
}

// A clean synthetic re-place: begin+end a whole drag around a KNOWN static
// window state, splitting `under` at `desk` (dwindle insert). Used after a
// cross-workspace move — running the positional insert while the original
// grab-drag was still alive made moves and inserts fight over the space.
static void placeAt(PHLWINDOW dw, const Vector2D& desk, PHLWINDOW under) {
    if (!dw || dw->isFullscreen())
        return;
    const SBusyScope busy;
    const Vector2D saved = g_pInputManager->getMouseCoordsInternal();
    g_pCompositor->warpCursorTo(desk, true);
    if (under)
        Desktop::focusState()->fullWindowFocus(under, Desktop::FOCUS_REASON_DESKTOP_STATE_CHANGE);
    g_layoutManager->beginDragTarget(dw->layoutTarget(), MBIND_MOVE);
    // The begin can silently reject (the controller keeps no target); ending
    // a targetless drag segfaults inside dragEnd() — compositor down.
    if (g_layoutManager->dragController()->target()) {
        g_layoutManager->moveMouse(desk + Vector2D(3, 3));
        g_layoutManager->moveMouse(desk);
        // The drag motion itself can drop the target (the controller aborts
        // mid-drag); the earlier check is stale by now. Re-check or crash.
        if (g_layoutManager->dragController()->target())
            g_layoutManager->endDragTarget();
        else
            trace("placeAt DEAD-TARGET(moved)");
    } else
        trace("placeAt REJECT");
    trace("placeAt at=(%.0f,%.0f) ws=%d float=%d", desk.x, desk.y, (int)dw->workspaceID(),
          (int)dw->m_isFloating);
    restoreFloatState(dw);
    g_pCompositor->warpCursorTo(saved, true);
}

// End the running real drag at `at` (desktop coords) — the dwindle insert
// splits whatever is under that point — or back at home when cancelled.
// `splitTarget`: dwindle's use_active_for_splits keys the insert off the
// FOCUSED window; on the desktop focus-follows-mouse focuses the drop
// target during the drag, but the overview swallows motion, leaving focus
// stale (the insert then fell to a default slot — "it goes back home").
// Focusing the target first restores the invariant the machinery expects.
static void endRealDrag(std::optional<Vector2D> at, PHLWINDOW splitTarget) {
    if (!g_dragReal)
        return;
    const SBusyScope busy;
    g_dragReal = false;
    // The compositor's drag target can die while we hold the grab (the
    // window closes mid-drag); dragEnd() dereferences it without a check
    // and takes Hyprland down. No live target → nothing to end — but the
    // grab already floated the window out, so undo that much.
    if (!g_layoutManager->dragController()->target()) {
        trace("end DEAD-TARGET(top)");
        // The grab parked the window at -20000 (beginRealDrag); a float that
        // never got its drop would stay there. Seat it back at its home.
        if (const auto dw = g_dragWin.lock(); dw && dw->m_isFloating && inLayoutSpace(dw)) {
            const CBox wb = dw->getWindowMainSurfaceBox();
            g_layoutManager->setTargetGeom(CBox{g_dragHomeCenter.x - wb.w / 2.0, g_dragHomeCenter.y - wb.h / 2.0, wb.w, wb.h}, dw->layoutTarget());
        }
        restoreFloatState(g_dragWin.lock());
        return;
    }

    const Vector2D dest  = at.value_or(g_dragHomeCenter);
    const Vector2D saved = g_pInputManager->getMouseCoordsInternal();
    // The window in hand: ours, or — when a path already let go of g_dragWin —
    // the compositor's own target, so a float is never ended where it is
    // parked (at -20000: "disappears", 2026-11-18).
    PHLWINDOW held = g_dragWin.lock();
    if (!held)
        held = g_layoutManager->dragController()->target()->window();
    g_pCompositor->warpCursorTo(dest, true);
    if (splitTarget)
        Desktop::focusState()->fullWindowFocus(splitTarget, Desktop::FOCUS_REASON_DESKTOP_STATE_CHANGE);
    // Un-park BEFORE ending: the float sat at -20000 for the drag's
    // duration, and now that captures run live through the settle, the
    // landing spring would visibly fly it in from offscreen ("laggy").
    // Re-seated at the drop point, the spring is short and reads as a drop.
    if (const auto dw = held; dw && inLayoutSpace(dw) && g_layoutManager->dragController()->target()) { // setTargetGeom derefs target->space() unchecked
        const CBox wb = dw->getWindowMainSurfaceBox();
        g_layoutManager->setTargetGeom(CBox{dest.x - wb.w / 2.0, dest.y - wb.h / 2.0, wb.w, wb.h}, dw->layoutTarget());
    }
    g_layoutManager->moveMouse(dest);
    // The check at the top is stale by now: the focus change and the drag
    // motion at the drop point both run through the controller and can drop
    // the target themselves (this exact gap took the compositor down twice
    // on 2026-08-30 — dragEnd() on a target freed during moveMouse).
    if (g_layoutManager->dragController()->target())
        g_layoutManager->endDragTarget();
    else
        trace("end DEAD-TARGET(moved)");
    if (const auto dw2 = g_dragWin.lock())
        trace("end at=(%.0f,%.0f) ws=%d float=%d", dest.x, dest.y, (int)dw2->workspaceID(),
              (int)dw2->m_isFloating);
    restoreFloatState(held);
    g_pCompositor->warpCursorTo(saved, true);
}

// ---- Live commit ("the life reaction") -------------------------------------
// The drag previews nothing with stale textures any more: after a short dwell
// on a target the window is REALLY inserted there (actual dwindle split,
// actual cross-view move), the affected workspaces re-tile for real, and the
// live captures show true re-rendered content — the tiles AND the grabbed
// window. Hovering elsewhere pulls it back out (re-grab) and the next dwell
// commits anew. Release on the committed target keeps it; anywhere else falls
// back to the classic drop; outside every view — and on cancel/close — the
// window returns to its ORIGINAL workspace and spot.
// The discrete side of a would-be insert (0 L, 1 R, 2 T, 3 B), mirroring
// dwindle's precise_mouse_move: the cursor's slope from the target's center
// picks the seam — flat side triangles (|dy|/|dx| < h/w) cut side-by-side,
// the steep top/bottom triangles stack.
static int quadrantSide(const CBox& b, const Vector2D& c) {
    const double dx = c.x - (b.x + b.w / 2.0);
    const double dy = c.y - (b.y + b.h / 2.0);
    if (std::abs(dy) * b.w < std::abs(dx) * b.h)
        return dx > 0.0 ? 1 : 0;
    return dy > 0.0 ? 3 : 2;
}

// Draw-space point c mapped to desktop logical coords within tile t
// (inverse of the tile mapping; same math as the drop handler).
static Vector2D deskAt(PHLMONITOR m, const Rect& t, const Vector2D& c) {
    // SHARED DESKS: the tile's desk may be on another screen — its usable
    // area, through the tile's seat (kept inside it: the rest of the tile is
    // not a place on that desk).
    const auto    tm = tileScreen(m, t);
    const SUsable u  = usableArea(tm);
    const Rect    st = tileSeat(m, t, tm);
    Vector2D      at{u.x + (c.x - st.x) * u.w / st.w, u.y + (c.y - st.y) * u.h / st.h};
    if (tm != m)
        at = Vector2D{std::clamp(at.x, u.x + 1.0, u.x + u.w - 1.0), std::clamp(at.y, u.y + 1.0, u.y + u.h - 1.0)};
    return at;
}

// Translate the INTENT — "split `under` on `side`, as seen in the tiles" —
// into a desktop point that makes dwindle's precise_mouse_move pick exactly
// that side against the window's REAL layout geometry. The displayed boxes
// are the committed preview (squeezed halves); mapping the raw cursor onto
// the pulled-out real layout picked the wrong axis ("the axis reordering is
// not working well"). Quarter-points sit safely inside the flat/steep
// triangles for any box aspect, so the choice is deterministic. Goal-based,
// like the mapping: the layout tree moves instantly, pixels lag.
static Vector2D dropPointFor(PHLWINDOW under, int side) {
    const CBox     wb = under->getWindowMainSurfaceBox();
    const Vector2D dp = under->m_realPosition->goal() - under->m_realPosition->value();
    const Vector2D ds = under->m_realSize->goal() - under->m_realSize->value();
    const CBox     b{wb.x + dp.x, wb.y + dp.y, wb.w + ds.x, wb.h + ds.y};
    switch (side) {
        case 0: return {b.x + b.w * 0.25, b.y + b.h * 0.50}; // left of it
        case 1: return {b.x + b.w * 0.75, b.y + b.h * 0.50}; // right of it
        case 2: return {b.x + b.w * 0.50, b.y + b.h * 0.25}; // above it
        default: return {b.x + b.w * 0.50, b.y + b.h * 0.75}; // below it
    }
}

// What a commit at cursor `c` would be: the tile, the window under the
// cursor (if any), and the quadrant side of the would-be insert.
static LiveCommit signatureAt(PHLMONITOR m, const Vector2D& c, PHLWINDOW dw) {
    LiveCommit s;
    Rect       tiles[N_TILES];
    if (computeTiles(m, tiles) != N_TILES)
        return s;
    for (int i = 0; i < N_TILES; ++i)
        if (CBox{tiles[i].x, tiles[i].y, tiles[i].w, tiles[i].h}.containsPoint(c)) {
            s.active = true;
            s.tile   = i;
            break;
        }
    if (!s.active)
        return s;
    for (auto it = g_wins.rbegin(); it != g_wins.rend(); ++it) {
        if (it->screen.w <= 0.0 || !it->screen.containsPoint(c))
            continue;
        if (auto w2 = it->win.lock(); w2 && w2 != dw) {
            s.under = it->win;
            s.side  = quadrantSide(it->screen, c);
            break;
        }
    }
    // No window under the cursor (a gap between tiles, the margin around a
    // desk's lone framed tile): a TILED window still goes beside the tile
    // nearest the spot, on the side facing it. Without one the drop reached
    // the layout with no aim at all — the map is not the desk, so Hyprland
    // read the cursor's place over the MAP, or the desk's last-used window,
    // and always put it right of that one: dropped above or below a lone
    // framed window, it went to its right (2026-11-19).
    if (!s.under && !g_origFloating) {
        double best = -1.0;
        for (const auto& cw : g_wins) {
            if (cw.tile != s.tile || cw.screen.w <= 0.0 || cw.screen.h <= 0.0)
                continue;
            const auto w2 = cw.win.lock();
            if (!w2 || w2 == dw || w2->m_isFloating || w2->isFullscreen())
                continue;
            const double dx = std::max({cw.screen.x - c.x, 0.0, c.x - (cw.screen.x + cw.screen.w)});
            const double dy = std::max({cw.screen.y - c.y, 0.0, c.y - (cw.screen.y + cw.screen.h)});
            const double d  = dx * dx + dy * dy;
            if (best < 0.0 || d < best) {
                best    = d;
                s.under = cw.win;
                s.side  = quadrantSide(cw.screen, c);
            }
        }
    }
    return s;
}

static bool sameCommit(const LiveCommit& a, const LiveCommit& b) {
    return a.active == b.active && a.tile == b.tile && a.under.lock() == b.under.lock() && a.side == b.side;
}

// Land `dw` at draw-space `c` per signature `sig` — the ONE placement
// machinery, shared by the live commit and the classic release-drop (they
// used to be clones and drifted). Same view: end the grab-drag right at the
// mapped point (the dwindle insert splits `under` exactly like the
// desktop). Cross-view: NEVER move a workspace while the drag is alive
// (they fight over the space — empty-view drops silently failed); close
// the drag, move, then a clean synthetic re-place (an empty view needs no
// re-place: sole window = full view). Returns false if nothing was placed.
static bool landAt(PHLMONITOR m, const Vector2D& c, PHLWINDOW dw, const LiveCommit& sig) {
    if (!sig.active)
        return false;
    const SBusyScope busy;
    Rect             tiles[N_TILES];
    if (computeTiles(m, tiles) != N_TILES)
        return false;
    // Stale-signature net: if the aim point no longer sits in the signature's
    // tile, the mapping would extrapolate to nonsense coordinates — abort and
    // let the caller re-read the world.
    if (!CBox{tiles[sig.tile].x, tiles[sig.tile].y, tiles[sig.tile].w, tiles[sig.tile].h}.containsPoint(c))
        return false;
    const auto     under = sig.under.lock();
    const Vector2D desk  = under ? dropPointFor(under, sig.side) : deskAt(m, tiles[sig.tile], c);
    trace("land tile=%d side=%d under=%p ws=%d desk=(%.0f,%.0f)", sig.tile, sig.side, (void*)under.get(),
          (int)dw->workspaceID(), desk.x, desk.y);
    markDirty(dw->workspaceID());
    g_dirtyTiles |= (TileMask{1} << sig.tile);
    // A FLOAT lies where it is dropped while the map is up, and owes its own
    // place on any workspace but the one it was first picked up on — see
    // `g_seatLater`. (Every landing on a tile comes through here: the live
    // commit when the pointer dwells, each re-commit as it crosses onto
    // another thumbnail, and the release itself.)
    if (g_origFloating) {
        const auto debt = seatDebt(dw);
        const int  from = debt ? debt->ws : g_origWS;
        // Its size on that tile's screen: the same share of it as it had of
        // the screen it was first picked up on (its own size, on that one).
        Vector2D   size = debt ? debt->size : g_origSize;
        const auto home = debt ? debt->mon.lock() : g_origMon.lock();
        if (const auto ts = tileScreen(m, tiles[sig.tile]); home && ts && ts != home && !dw->m_pinned) {
            const CBox b = floatShare(dw, debt ? debt->centre : g_origHome, size, home, ts, false);
            size         = {b.w, b.h};
        }
        if (dw->m_pinned)
            size = {};
        const Vector2D here = floatDropCentre(m, tiles[sig.tile], c, dw, size);
        // A PINNED window is not given to a workspace: it is on all of
        // them, and belongs to whichever is showing. Moved to another one it
        // was on two at once — its own, and the showing one it is drawn on
        // for being pinned (Max, 2026-10-13, of a picture-in-picture: *"is on
        // the WS 5 and 6 at the same time"*). Dropped on any tile it only
        // takes the place the pointer shows, and stays where it lives.
        const bool pinned = dw->m_pinned;
        if (pinned || dw->workspaceID() == wsFor(sig.tile))
            endRealDrag(here, nullptr);
        else {
            endRealDrag(std::nullopt);
            auto ws = g_pCompositor->getWorkspaceByID(wsFor(sig.tile));
            if (!ws)
                ws = g_pCompositor->createNewWorkspace(wsFor(sig.tile), m->m_id);
            if (!ws)
                return false;
            g_pCompositor->moveWindowToWorkspaceSafe(dw, ws);
            dw->m_alpha.warp(); // no arrival-fade blink in the captures
        }
        seatFloat(dw, here, size);
        if (pinned || wsFor(sig.tile) == from)
            std::erase_if(g_seatLater, [&](const SSeatLater& e) { return e.win.lock() == dw; });
        else if (!debt)
            g_seatLater.push_back(SSeatLater{dw, g_origHome, g_origMonPos, g_origWS, g_origSize, g_origMon});
        trace("land float ws=%d at=(%.0f,%.0f) owes=%d", (int)dw->workspaceID(), here.x, here.y, (int)(wsFor(sig.tile) != from));
        return true;
    }
    if (dw->workspaceID() == wsFor(sig.tile)) {
        if (g_dragReal)
            endRealDrag(desk, under);
        else if (under)
            placeAt(dw, desk, under); // the drag was folded (a key Hyprland handled): the aimed split, placed outright
    } else {
        endRealDrag(std::nullopt);
        auto ws = g_pCompositor->getWorkspaceByID(wsFor(sig.tile));
        if (!ws)
            ws = g_pCompositor->createNewWorkspace(wsFor(sig.tile), m->m_id);
        if (!ws)
            return false;
        g_pCompositor->moveWindowToWorkspaceSafe(dw, ws);
        // The arrival fade would blink through the live captures (the
        // window shows half-transparent for several snapshots — "traces").
        // Alpha warps clean: no client redraw depends on it.
        dw->m_alpha.warp();
        if (under)
            placeAt(dw, desk, under);
    }
    return true;
}

// Really place the held window at `c` — the same machinery as the drop —
// then capture fast so the tiles show the actual re-tile springing with
// clients re-rendering at their true new sizes. The landed window itself is
// HIDDEN from the tile draws for the whole gesture (a live HOLE marks the
// spot) and the ghost stays on the cursor: the workspaces react to the
// intention, the hand never loses the window.
static void commitAt(PHLMONITOR m, const Vector2D& c, PHLWINDOW dw, const LiveCommit& sig) {
    if (!g_dragReal)
        return;
    const SBusyScope busy;
    if (!landAt(m, c, dw, sig))
        return;
    g_commit     = sig;
    g_lastCommit = Time::steadyNow();
    boostCaptures();
    warpFocusFx();
    captureWorkspaces(m, g_dirtyTiles);
    damageAll();
}

// The hover left the committed spot: pull the window back out of its slot.
// beginRealDrag floats it out and the siblings re-tile back. No synchronous
// capture — a re-commit inserts (and captures) right behind this, and the
// boosted timer covers the pulled-out case within 50ms.
static void regrab(PHLWINDOW dw) {
    if (!g_commit.active)
        return;
    const SBusyScope busy;
    trace("regrab ws=%d", (int)dw->workspaceID());
    g_commit = {};
    beginRealDrag(dw, false);
    boostCaptures();
    damageAll();
}

// Hyprland ends ITS drag on any key it handles itself, behind our back
// (KeybindManager::onKeyEvent → ensureMouseBindState → MBIND_INVALID):
// Super alone, Super+R's tour, a media key. g_dragReal then names a drag
// the compositor no longer holds; the float stays parked at -20000, and
// the drag-end window-placed told waverunner's window memory THAT as the
// app's place (2026-11-18). Fold it like a dead target: back from the park,
// our flag down. Returns true when it folded.
static bool foldLostDrag() {
    if (!g_dragReal || g_layoutManager->dragController()->target())
        return false;
    const SBusyScope busy;
    trace("drag LOST to the compositor (a key it handled): folded");
    g_dragReal = false;
    if (const auto dw = g_dragWin.lock(); dw && dw->m_isFloating && inLayoutSpace(dw)) {
        const CBox wb = dw->getWindowMainSurfaceBox();
        g_layoutManager->setTargetGeom(CBox{g_dragHomeCenter.x - wb.w / 2.0, g_dragHomeCenter.y - wb.h / 2.0, wb.w, wb.h}, dw->layoutTarget());
    }
    restoreFloatState(g_dragWin.lock());
    return true;
}

// From the live timer only (outside every compositor call): a drag lost to
// a key Hyprland handled is folded, and — still held — taken hold of again
// from where the window now really is. A lost drag is only ever the
// uncommitted state (a commit ends the real drag itself).
static void healLostDrag() {
    const auto dw = g_dragWin.lock();
    if (!foldLostDrag() || !dw || !g_buttonHeld || !g_dragMoved)
        return;
    const SBusyScope busy;
    g_commit = {};
    trace("drag TAKEN AGAIN after the compositor dropped it");
    beginRealDrag(dw, false);
}

// Dwell logic, fed by every drag motion AND the live timer (the dwell can
// expire with the cursor at rest). Commit when the signature has been
// stable for DWELL and differs from what's already placed.
static void maybeCommit(PHLMONITOR m) {
    const auto dw = g_dragWin.lock();
    if (!dw || !g_dragMoved)
        return;
    // (A drag the compositor dropped behind our back is healed by the live
    // timer — `healLostDrag` — never from here: this also runs from motion,
    // and a synthetic motion can arrive INSIDE Hyprland's own dragEnd.)
    // Hovering the committed window's OWN slot means "stay put" — the
    // insert it would preview is the one already made (signatureAt skips
    // dw, so this reads as an empty-area signature and would re-commit).
    if (g_commit.active && winAt(g_dragCursor).lock() == dw)
        return;
    const auto sig = signatureAt(m, g_dragCursor, dw);
    // Empty space in the view it already occupies isn't a new placement
    // either — re-committing there just churned the layout (and a null
    // split target falls to dwindle's stale-focus default slot).
    if (g_commit.active && sig.active && !sig.under.lock() && wsFor(sig.tile) == dw->workspaceID())
        return;
    // Only a change of TARGET (tile / under-window) restarts the dwell
    // clock. The quadrant side wobbles with the cursor's slope — and with
    // the hitboxes drifting while post-commit springs settle — and
    // restarting on every wobble kept the clock from ever expiring ("it
    // gets stuck"). A side flip on the same window is deliberate (crossing
    // the diagonal) and commits at once; the cooldown absorbs jitter from
    // a cursor sitting right on the diagonal.
    if (sig.active != g_pending.active || sig.tile != g_pending.tile || sig.under.lock() != g_pending.under.lock()) {
        g_pending      = sig;
        g_pendingSince = Time::steadyNow();
        return;
    }
    g_pending.side = sig.side;
    if (Time::steadyNow() - g_pendingSince < DWELL || sameCommit(sig, g_commit))
        return;
    if (Time::steadyNow() - g_lastCommit < COMMIT_COOLDOWN)
        return;
    // Freeze the aim before the machinery runs — its warps must not move it.
    const Vector2D   at = g_dragCursor;
    const SBusyScope busy;
    if (g_commit.active)
        regrab(dw);
    if (sig.active)
        commitAt(m, at, dw, sig);
}

// Every screen shows again what it showed when the gesture began (see
// `g_origShown`). A workspace that went with nothing on it is made again.
static void reshowOrigin() {
    // Showing a desk again warps and re-focuses under the pointer: the
    // machinery's motion, which must not feed back into the drag logic.
    const SBusyScope busy;
    for (const auto& [ref, id] : g_origShown) {
        const auto mon = ref.lock();
        if (!mon || !mon->m_enabled || id < 1 || mon->activeWorkspaceID() == id)
            continue;
        auto       ws   = g_pCompositor->getWorkspaceByID(id);
        const bool made = !ws;
        if (!ws)
            ws = g_pCompositor->createNewWorkspace(id, mon->m_id);
        // (made again, it is made on the screen its page is bound to: an empty
        // desk the OTHER screen was showing came back on the wrong one, and
        // that screen was left on the desk the grab had brought up)
        if (ws && made && ws->m_monitor.lock() != mon)
            deskToScreen(ws, mon);
        if (!ws || ws->m_monitor.lock() != mon)
            continue; // it lives on another screen now: not this one's to pull over
        trace("reshow %s ws %d -> %lld", mon->m_name.c_str(), (int)mon->activeWorkspaceID(), (long long)id);
        mon->changeWorkspace(ws, false, true);
    }
    g_origShown.clear();
}

// Cancel from any state: the window goes back to the workspace and spot the
// gesture started from.
static void restoreOriginal() {
    const SBusyScope busy;
    const auto       dw = g_dragWin.lock();
    if (dw) {
        trace("restore ws=%d -> %d", (int)dw->workspaceID(), g_origWS);
        markDirty(dw->workspaceID());
        markDirty(g_origWS);
    }
    if (dw && g_commit.active)
        regrab(dw); // one mechanism: a held drag we end at the original spot
    g_commit  = {};
    g_pending = {};
    if (!g_dragReal) {
        reshowOrigin();
        return;
    }
    if (!dw) {
        endRealDrag(std::nullopt);
        reshowOrigin();
        return;
    }
    if (g_origWS >= 1 && dw->workspaceID() != g_origWS) {
        endRealDrag(std::nullopt);
        auto ws = g_pCompositor->getWorkspaceByID(g_origWS);
        if (!ws) // emptied and not on show, it went: made again where it was
            if (const auto om = g_origMon.lock(); om && om->m_enabled)
                ws = g_pCompositor->createNewWorkspace(g_origWS, om->m_id);
        if (ws) {
            g_pCompositor->moveWindowToWorkspaceSafe(dw, ws);
            dw->m_alpha.warp(); // no arrival-fade blink in the captures
            if (!seatAtOrigin(dw)) // a float goes back to its exact place
                placeAt(dw, g_origHome, nullptr);
        }
    } else
        endRealDrag(g_origHome, nullptr);
    reshowOrigin(); // after the re-place: it focuses the window too
    armFloatWatch(dw); // cancels are gesture ends too
}

// Which border zone of drawn rect `r` is `c` in? Fills the corner Hyprland's
// resize should push, the per-axis mask (edges move one axis, corners both)
// and the cursor-spec shape name. The zone hugs the INSIDE of the rect —
// outside it is the seam, or a sibling. Capped so tiny thumbnails keep a
// grabbable interior for the move gesture.
static constexpr double EDGE_ZONE   = 8.0;  // drawn px, thin band per edge
static constexpr double CORNER_ZONE = 22.0; // corners reach much further along
                                            // both edges — an 8x8 corner was
                                            // unhittable at thumbnail scale
static const char*      edgeZoneAt(const CBox& r, const Vector2D& c, Layout::eRectCorner& corner, Vector2D& mask) {
    const double dl = c.x - r.x, dr = r.x + r.w - c.x;
    const double dt = c.y - r.y, db = r.y + r.h - c.y;
    const double cx = std::min(CORNER_ZONE, r.w / 3.0), cy = std::min(CORNER_ZONE, r.h / 3.0);
    corner          = Layout::CORNER_NONE;
    // Corners first: near two edges at once (generously) is a diagonal.
    if ((dl < cx || dr < cx) && (dt < cy || db < cy)) {
        mask   = {1.0, 1.0};
        corner = dt < cy ? (dl < cx ? Layout::CORNER_TOPLEFT : Layout::CORNER_TOPRIGHT) //
                         : (dl < cx ? Layout::CORNER_BOTTOMLEFT : Layout::CORNER_BOTTOMRIGHT);
        return (corner == Layout::CORNER_TOPLEFT || corner == Layout::CORNER_BOTTOMRIGHT) ? "nwse-resize" : "nesw-resize";
    }
    const double zx = std::min(EDGE_ZONE, r.w / 4.0), zy = std::min(EDGE_ZONE, r.h / 4.0);
    const bool   L = dl < zx, R = dr < zx;
    const bool   T = dt < zy, B = db < zy;
    if (!L && !R && !T && !B)
        return nullptr;
    mask = {L || R ? 1.0 : 0.0, T || B ? 1.0 : 0.0};
    if (T)
        corner = L ? Layout::CORNER_TOPLEFT : Layout::CORNER_TOPRIGHT;
    else if (B)
        corner = R ? Layout::CORNER_BOTTOMRIGHT : Layout::CORNER_BOTTOMLEFT;
    else
        corner = L ? Layout::CORNER_BOTTOMLEFT : Layout::CORNER_BOTTOMRIGHT;
    return mask.x == 0.0 ? "ns-resize" : "ew-resize";
}

// Leave the zone: drop hover state and give the pointer back its default.
static void resetEdgeCursor() {
    g_edgeWin.reset();
    g_edgeCorner = Layout::CORNER_NONE;
    if (!g_edgeShape.empty()) {
        setCursorName("left_ptr");
        g_edgeShape.clear();
    }
}

// Apply an overview cursor shape (nullptr = back to the plain arrow). All
// overview cursor changes go through here so exactly one place owns the
// override and the "did it change" check — the desktop must never be left
// wearing one of ours (see the resets on close/exit).
//
// `force` re-applies even when we believe the shape is already set. Needed
// during a real drag: the compositor's own drag machinery sets the cursor
// too, so our cached name goes stale and the shape silently reverts to the
// arrow while the cache still says "grabbing" (Max, 2026-09-01).
// Hyprland has its OWN cursor state for "the pointer is on a window border":
// `CInputManager::m_borderIconDirection`, applied by setCursorIconOnBorder and
// re-asserted from the compositor's own motion handling. It is not our cache
// and not the theme name we set, so setting a shape over it does nothing — the
// resize arrow simply comes back, which is why the pointer kept arriving in the
// overview still wearing it (Max, 2026-09-03, twice). Clearing the direction is
// the only thing that actually releases it.
// setBorderCursorIcon() itself is not exported from the Hyprland binary (the
// plugin failed to load with an undefined symbol), so the direction is cleared
// by writing the member — reachable through the private/public hack at the top
// of this file, and no symbol needed. Clearing it does not repaint on its own;
// it stops the compositor re-asserting, and the shape we set next is what stays.
static void clearBorderResizeIcon() {
    if (g_pInputManager)
        g_pInputManager->m_borderIconDirection = BORDERICON_NONE;
}

// The inconsistency that survived v0.43: the compositor's own motion
// processing runs BEFORE our hook (see the note on onMouseMove), and it
// computes its border icon against the REAL windows still lying under the
// overlay — invisible, but very much there. So a pointer crossing a hidden
// desktop window's border mid-overview got flipped back to ew-resize right
// after we set our shape, depending purely on what happened to be underneath
// (Max, 2026-09-03: "almost solved, with inconsistencies"). Detect exactly
// that — the direction went non-NONE while the overview owns the pointer —
// release it, and re-assert the shape the overview meant to show. A no-op
// branch when the compositor hasn't interfered, so it's safe on every
// motion and every frame.
static void reassertOverviewCursor() {
    if (!g_pInputManager || g_pInputManager->m_borderIconDirection == BORDERICON_NONE)
        return;
    static Time::steady_tp lastTrace{};
    if (Time::steadyNow() - lastTrace > std::chrono::seconds(1)) { // per motion event AND per frame otherwise
        lastTrace = Time::steadyNow();
        trace("reassert: compositor set borderIcon=%d, reapplying '%s'", (int)g_pInputManager->m_borderIconDirection,
              g_edgeShape.empty() ? "left_ptr" : g_edgeShape.c_str());
    }
    g_pInputManager->m_borderIconDirection = BORDERICON_NONE;
    setCursorName(g_edgeShape.empty() ? "left_ptr" : g_edgeShape);
}

static void setOverviewCursor(const char* shape, bool force = false) {
    // Whatever we are about to put on the pointer, the compositor's border
    // icon outranks it — drop that first or it wins the next frame.
    clearBorderResizeIcon();
    if (!shape) {
        // `force` matters here too: the cache only knows about shapes WE set,
        // so an empty cache does not mean the pointer is wearing the arrow —
        // it may still be wearing whatever the desktop left on it. Forcing is
        // how a caller says "I don't know what's on the pointer, make it the
        // arrow" (see the overview taking the pointer over).
        if (force || !g_edgeShape.empty()) {
            if (!g_edgeShape.empty())
                trace("shape '%s' -> left_ptr%s", g_edgeShape.c_str(), force ? " (forced)" : "");
            setCursorName("left_ptr");
            g_edgeShape.clear();
        }
        return;
    }
    if (force || g_edgeShape != shape) {
        if (g_edgeShape != shape)
            trace("shape '%s' -> '%s'", g_edgeShape.empty() ? "left_ptr" : g_edgeShape.c_str(), shape);
        setCursorName(shape);
        g_edgeShape = shape;
    }
}

// Hover shapes change only once the pointer has MEANT the new zone for a
// beat. The trace from a real session (2026-09-03) showed a card crossing
// flick grab → ew-resize → pointer → ew-resize → grab within 35 ms — four
// cursor repaints nobody asked for, reading as the pointer glitching
// ("keeps failing every once in a while"). A 60 ms dwell swallows transit
// flicker entirely, while a genuine rest in any zone still gets its shape
// faster than a human notices the wait. The closed hand (drag feedback) and
// the open-warp landing bypass the dwell — those must be instant.
static std::string     g_shapeWant;           // desired shape; "" = the arrow
static bool            g_shapeWantSet = false;
static Time::steady_tp g_shapeWantAt{};
static constexpr auto  SHAPE_DWELL = std::chrono::milliseconds(60);

static void settleCursor(const char* shape) {
    const std::string want = shape ? shape : "";
    if (want == g_edgeShape) { // already worn — nothing pending
        g_shapeWantSet = false;
        return;
    }
    if (!g_shapeWantSet || g_shapeWant != want) {
        g_shapeWant    = want;
        g_shapeWantSet = true;
        g_shapeWantAt  = Time::steadyNow();
        return; // keep the current shape until the new one persists
    }
    if (Time::steadyNow() - g_shapeWantAt >= SHAPE_DWELL) {
        g_shapeWantSet = false;
        setOverviewCursor(want.empty() ? nullptr : want.c_str());
    }
}

// Motion stops mid-dwell → no more events to confirm the want; the render
// loop ticks it so a rest always gets its shape.
static void tickCursorSettle() {
    if (g_shapeWantSet && Time::steadyNow() - g_shapeWantAt >= SHAPE_DWELL) {
        g_shapeWantSet = false;
        setOverviewCursor(g_shapeWant.empty() ? nullptr : g_shapeWant.c_str());
    }
}

// While dragging, re-assert the closed hand on a throttle rather than on
// every motion event (a fast mouse delivers hundreds a second, and each
// re-assert re-renders the cursor).
static std::chrono::steady_clock::time_point g_handReassert{};
static void                                  holdGrabbingCursor() {
    g_shapeWantSet = false; // a pending hover want must not overwrite the drag hand
    const auto now = std::chrono::steady_clock::now();
    if (now - g_handReassert < std::chrono::milliseconds(60)) {
        setOverviewCursor("grabbing");
        return;
    }
    g_handReassert = now;
    setOverviewCursor("grabbing", /*force=*/true);
}

// ---- TURNING THE PAGE --------------------------------------------------------
// One way to turn it, whatever asks (the wheel, a word, the tour, a dragged
// window held at an edge): to another screen's page through `showPage`, to the
// other half of this one through an eased flip. The place reached counts as
// toured. A window being carried goes along: pulled back out of any slot it
// was dropped into on the page going away (it would stay there, out of sight,
// when let go elsewhere), and its picture stays on the pointer even on a page
// that does not hold it (`g_dragCarry`).

// Eased flip to `page` (the wheel, the tour, the held drag).
static void flipToPage(int page) {
    const auto m = ovLay();
    if (!m || page == g_page)
        return;
    g_page         = page;
    g_scrollFrom   = g_scroll;
    g_scrollProg   = 0.0f;
    g_scrollTarget = g_page * pageStep(m);
    damageAll();
}

static void carryDragged(PHLWINDOW dw) {
    for (const auto& cw : g_wins) {
        if (cw.win.lock() != dw)
            continue;
        SP<Render::IFramebuffer> fb = cw.fb;
        if (cw.spread)
            if (auto* sc = soloFor(dw, false); sc && sc->fb)
                fb = sc->fb;
        if (fb)
            g_dragCarry = {cw.win, fb, cw.uvTL, cw.uvBR};
        return;
    }
}

// Page `base`, half `half`.
static void turnPage(int64_t base, int half) {
    const bool sideways = base != g_base;
    if (const auto dw = g_dragMoved ? g_dragWin.lock() : PHLWINDOW{}) {
        const SBusyScope busy;
        if (g_commit.active)
            regrab(dw);
        g_pending      = {}; // a dwell begun on the page going away must not land on this one
        g_pendingSince = Time::steadyNow();
        if (sideways)
            carryDragged(dw);
    }
    if (sideways) {
        showPage(base, false, true);
        if (half != g_page) { // straight onto that half: the page's fade is the entrance
            const auto m = ovLay();
            g_page       = half;
            g_scroll = g_scrollTarget = g_scrollFrom = m ? g_page * pageStep(m) : 0.0;
            g_scrollProg = 1.0f;
        }
    } else
        flipToPage(half);
    g_pageFlipAt = Time::steadyNow();
    noteToured();
    if (g_dragMoved && g_dragWin.lock())
        if (const auto m = ovLay())
            g_dragCursor = cursorDrawSpace(m); // the same pointer, in the new page's space
    damageAll();
}

// ---- A DRAGGED WINDOW HELD AT AN EDGE TURNS THE PAGE -------------------------
// Max, 2026-11-12: *"a way to drag and drop from a monitor to another or from a
// page to another by holding the window on the edge that takes u to the
// monitor or page."* The pages lie like the screens, so the left and right
// edges of the map's screen lead to the pages of the screens beside it; the
// bottom edge leads down to this page's second half (workspaces 10-18), the
// top edge back up. Held there for EDGE_HOLD, the page turns; held on, it
// turns again after another EDGE_HOLD while there is more that way. While a
// window is carried the pointer stays on the map's screen (`keepPointerOn`),
// so the edge toward a screen beside is a wall to hold against, not a door
// onto a desktop where the map is not drawn and the window would vanish.
// Where edge `e` leads from the page shown: a page index (left, right) or a
// half (up, down); -1 when nothing lies that way.
static int edgeLeadsTo(eEdgeHold e) {
    const int at = pageIndex(g_base);
    switch (e) {
        case EDGE_LEFT: return at > 0 ? at - 1 : -1;
        case EDGE_RIGHT: return at >= 0 && at + 1 < (int)g_pages.size() ? at + 1 : -1;
        case EDGE_UP: return g_page > 0 ? g_page - 1 : -1;
        case EDGE_DOWN: return g_page + 1 < pageCount() ? g_page + 1 : -1;
        default: return -1;
    }
}

// The edge of the map's screen the pointer holds that leads somewhere; in a
// corner the screens beside come first.
static eEdgeHold edgeUnderPointer(PHLMONITOR d) {
    const Vector2D p = g_pInputManager->getMouseCoordsInternal() - d->m_position;
    if (p.x <= EDGE_HOLD_PX && edgeLeadsTo(EDGE_LEFT) >= 0)
        return EDGE_LEFT;
    if (p.x >= d->m_size.x - 1.0 - EDGE_HOLD_PX && edgeLeadsTo(EDGE_RIGHT) >= 0)
        return EDGE_RIGHT;
    if (p.y <= EDGE_HOLD_PX && edgeLeadsTo(EDGE_UP) >= 0)
        return EDGE_UP;
    if (p.y >= d->m_size.y - 1.0 - EDGE_HOLD_PX && edgeLeadsTo(EDGE_DOWN) >= 0)
        return EDGE_DOWN;
    return EDGE_NONE;
}

// Fed by every drag motion and by the live timer (a hold expires with the
// pointer at rest). True when it turned the page.
static bool tickEdgeHold() {
    const auto      d        = g_captureMon.lock();
    const bool      carrying = d && g_dragMoved && g_dragWin.lock() && !g_resizing && g_animTarget >= 0.5f;
    const eEdgeHold e        = carrying ? edgeUnderPointer(d) : EDGE_NONE;
    const auto      now      = Time::steadyNow();
    if (e != g_edgeHold) {
        g_edgeHold      = e;
        g_edgeHoldSince = now;
        return false;
    }
    if (e == EDGE_NONE || now - g_edgeHoldSince < EDGE_HOLD || g_scrollProg < 1.0f || g_slideProg < 1.0f)
        return false;
    g_edgeHoldSince = now; // held on: the next turn after another full hold
    const int to    = edgeLeadsTo(e);
    if (to < 0)
        return false;
    trace("edge hold %d -> %d", (int)e, to);
    if (e == EDGE_LEFT || e == EDGE_RIGHT)
        turnPage(g_pages[to].base, 0);
    else
        turnPage(g_base, to);
    return true;
}

// Keep the pointer on the map's screen while a window is carried (see above).
static void keepPointerOn(PHLMONITOR d) {
    const Vector2D g  = g_pInputManager->getMouseCoordsInternal();
    const Vector2D lo = d->m_position, hi = d->m_position + d->m_size - Vector2D{1.0, 1.0};
    const Vector2D c{std::clamp(g.x, lo.x, hi.x), std::clamp(g.y, lo.y, hi.y)};
    if (c == g)
        return;
    const SBusyScope busy; // the warp's own motion is not the hand's
    g_pCompositor->warpCursorTo(c, true);
}

// Shared by motion and grid-scroll: recompute hover/drag targets at cursor `c`
// (a scroll moves the tiles under a stationary cursor, so hover must follow).
static void updateHoverAt(PHLMONITOR m, const Vector2D& c) {
    // Any pending press (window or empty tile) that leaves the slop is a drag.
    // !g_dragReal: a live real drag means the origin was already captured —
    // this block must never refire mid-gesture (it would poison g_origFloating
    // and nest a second controller drag; the busy scopes make that impossible,
    // this is the structural belt on top).
    if (!g_inFrame && (g_dragWin.lock() || g_pressTile >= 0) && !g_dragMoved && !g_dragReal && (c - g_pressPos).size() > CLICK_SLOP) {
        if (!g_buttonHeld) {
            // The press is over (its release is being handled): this motion
            // is the machinery's, never the hand's.
            trace("drag begin REFUSED: no button held (ws=%d)", g_dragWin.lock() ? (int)g_dragWin.lock()->workspaceID() : -1);
            return;
        }
        g_dragMoved = true;
        // The grab is real from frame one: the compositor pulls the window
        // out of the layout NOW, so the siblings re-tile live (the
        // thumbnails show it — no hole where the window was).
        if (const auto dw = g_dragWin.lock()) {
            // The gesture's true origin, for cancel — every later re-grab
            // overwrites g_dragHomeCenter with the last committed slot.
            g_origWS         = dw->workspaceID();
            g_origFloating   = dw->m_isFloating;
            const CBox wb    = dw->getWindowMainSurfaceBox();
            g_origHome       = {wb.x + wb.w / 2.0, wb.y + wb.h / 2.0};
            g_origSize       = {wb.w, wb.h};
            const auto omon  = dw->m_monitor.lock();
            g_origMonPos     = omon ? omon->m_position : Vector2D{};
            g_origMon        = omon;
            g_origShown.clear(); // before the grab: the grab itself can bring a workspace up
            for (const auto& mon : g_pCompositor->m_monitors)
                if (mon && mon->m_enabled)
                    g_origShown.emplace_back(mon, mon->activeWorkspaceID());
            g_pending        = {};
            g_pendingSince   = Time::steadyNow();
            beginRealDrag(dw);
        }
    }

    if (g_dragWin.lock()) {
        g_dragCursor = c;
        if (!g_inFrame) { // (inside a frame the live timer does both — see g_inFrame)
            maybeCommit(m);
            tickEdgeHold(); // held against an edge: the page that lies that way
        }
        // AFTER the commit, and every motion: each commit ends and re-begins
        // the compositor's drag, and its dragEnd unsets the "grabbing"
        // override it set — leaving the plain arrow with nothing to restore
        // it. This branch returns before the hover cursor logic below, so
        // the closed hand has to be asserted here or not at all (Max,
        // 2026-09-01: "when i start dragging, it becomes plain arrow").
        holdGrabbingCursor();
        damageAll();
        return;
    }

    // Hover: the window under the cursor gets a border. (Empty tiles are
    // still clickable jump targets — the cursor is the affordance, nothing
    // to draw or track for them.)
    PHLWINDOWREF hov = winAt(c);
    if (hov.lock() != g_hoverWin.lock()) {
        g_hoverWin = hov;
        sendOverviewHover(hov.lock()); // the topbar pill follows the pointer
        damageAll();
    }

    // Border zones: near a thumbnail's edge the pointer flips to a resize
    // shape and the next press resizes instead of moving.
    const char* shape = nullptr;
    if (const auto hw = hov.lock(); hw && !hw->isFullscreen() && inLayoutSpace(hw))
        for (auto it = g_wins.rbegin(); it != g_wins.rend(); ++it)
            if (it->win.lock() == hw && it->screen.w > 0.0) {
                shape = edgeZoneAt(it->screen, c, g_edgeCorner, g_edgeMask);
                break;
            }
    if (shape) {
        g_edgeWin = hov;
        settleCursor(shape);
        return;
    }
    g_edgeWin.reset();
    g_edgeCorner = Layout::CORNER_NONE;

    // Everywhere else the cursor states what the gesture under it WOULD do,
    // in the order the gestures themselves resolve:
    //   dragging now       → closed hand (re-asserted; see holdGrabbingCursor)
    //   over a thumbnail   → open hand: it can be picked up
    //   over an empty tile → finger: a click jumps to that workspace
    //   over the void      → plain arrow
    // (A live resize never reaches here — onMouseMove handles and returns —
    // so its edge shape is left standing rather than overwritten.)
    // (A window drag returned above; this reaches an empty-tile drag.)
    if (g_dragMoved && g_pressTile >= 0)
        holdGrabbingCursor(); // immediate: drag feedback never waits
    else if (hov.lock())
        settleCursor("grab");
    else if (tileAt(m, c) >= 0)
        settleCursor("pointer");
    else
        settleCursor(nullptr);
}

// Scroll while open flips between the two pages, clamped — never a loop.
// A mouse wheel flips per notch; a 2-finger touchpad scroll streams tiny
// deltas, so it accumulates to a travel threshold first. Swallowed either
// way so the desktop underneath never scrolls; the eased glide runs in
// onRender (dt-based).
static double           g_fingerAcc    = 0.0;
static constexpr double FINGER_FLIP_AT = 140.0; // accumulated px per page flip
static void onMouseAxis(IPointer::SAxisEvent e, Event::SCallbackInfo& info) {
    // Scrolling inside the focused window is use (desktop-side only).
    if (!g_active && !g_spreadActive)
        noteInteraction(true);
    if (g_spreadActive && !g_active) {
        const auto m = g_spreadMon.lock();
        if (m && inTopbarStrip(m))
            return; // scrolls over the bar are the bar's
        info.cancelled = true; // nothing scrolls in the spread; the desktop must not scroll beneath it
        return;
    }
    if (!g_active || g_animTarget < 0.5f)
        return;
    const auto d = g_captureMon.lock();
    if (!d)
        return;
    if (inTopbarStrip(d))
        return; // scrolls over the bar are the bar's (its boxes scroll)
    info.cancelled = true;
    if (e.axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL) {
        // Sideways: the next screen's page (see PAGES). Same notch and
        // finger rules as the vertical flip.
        if (g_pages.size() < 2 || std::chrono::duration<double>(Time::steadyNow() - g_pageFlipAt).count() < 0.3)
            return;
        int side = 0;
        if (e.source == WL_POINTER_AXIS_SOURCE_FINGER) {
            if (e.delta * g_sideAcc < 0.0)
                g_sideAcc = 0.0;
            g_sideAcc += e.delta;
            if (std::abs(g_sideAcc) < FINGER_FLIP_AT)
                return;
            side      = g_sideAcc > 0.0 ? 1 : -1;
            g_sideAcc = 0.0;
        } else
            side = e.delta > 0.0 ? 1 : e.delta < 0.0 ? -1 : 0;
        const int at = pageIndex(g_base), next = std::clamp(at + side, 0, (int)g_pages.size() - 1);
        if (at < 0 || next == at)
            return;
        turnPage(g_pages[next].base, 0);
        return;
    }
    const auto m = ovLay();
    if (e.axis != WL_POINTER_AXIS_VERTICAL_SCROLL)
        return;
    const auto now = Time::steadyNow();
    if (std::chrono::duration<double>(now - g_pageFlipAt).count() < 0.3)
        return;
    int dir = 0;
    if (e.source == WL_POINTER_AXIS_SOURCE_FINGER) {
        // Direction change discards stale travel (momentum can't fight you).
        if (e.delta * g_fingerAcc < 0.0)
            g_fingerAcc = 0.0;
        g_fingerAcc += e.delta;
        if (std::abs(g_fingerAcc) < FINGER_FLIP_AT)
            return;
        dir         = g_fingerAcc > 0.0 ? 1 : -1;
        g_fingerAcc = 0.0;
    } else {
        dir = e.delta > 0.0 ? 1 : e.delta < 0.0 ? -1 : 0;
    }
    const int next = std::clamp(g_page + dir, 0, pageCount() - 1);
    if (next == g_page || !m)
        return;
    turnPage(g_base, next); // retarget-safe: a mid-flight flip re-eases
}

// Left-click while open: press over a window picks it up; release drops it onto the
// tile under the cursor, moving it to that workspace. All left-clicks are swallowed
// so nothing leaks through to the desktop underneath.
static void onMouseButton(IPointer::SButtonEvent e, Event::SCallbackInfo& info) {
    if (sessionLocked()) { // the lock screen's input (see `sessionLocked`)
        if (g_active || g_spreadActive)
            foldForLock();
        return;
    }
    // Resize-drag watch: the press that starts a border resize is processed
    // by the compositor around our listener — check now AND shortly after,
    // so a click-and-hold shows the size before any movement.
    checkResizeDrag();
    if (g_dragCheckTimer)
        g_dragCheckTimer->updateTimeout(std::chrono::milliseconds(30));
    // Clicking INTO the focused window is use (desktop-side only).
    if (!g_active && !g_spreadActive && e.state == WL_POINTER_BUTTON_STATE_PRESSED)
        noteInteraction(true);
    const bool pressed = e.state == WL_POINTER_BUTTON_STATE_PRESSED;
    if (g_spreadActive && !g_active) {
        if (e.button != BTN_LEFT)
            return;
        const auto m = g_spreadMon.lock();
        if (!m)
            return;
        if (inTopbarStrip(m)) { // NOT cancelled — the bar handles the click
            if (!pressed)
                ownInput(g_ownedButtons, e.button, false); // a card press released over the strip: forgotten, not acted on
            return;
        }
        if (pressed) {
            info.cancelled = true;
            ownInput(g_ownedButtons, e.button, true);
            return; // the release decides — there are no drags in the spread
        }
        if (!ownInput(g_ownedButtons, e.button, false))
            return; // a press from before the spread: its release is the compositor's to pair, never ours to swallow
        info.cancelled = true;
        const Vector2D c = cursorDrawSpace(m);
        PHLWINDOW      w;
        for (auto it = g_spreadWins.rbegin(); it != g_spreadWins.rend(); ++it)
            if (it->screen.w > 0.0 && it->screen.containsPoint(c)) {
                w = it->win.lock();
                break;
            }
        if (w)
            pickSpread(w); // this window, on top, focused
        else
            closeSpread(); // the space itself: home, untouched
        return;
    }
    if (!g_active || g_animTarget < 0.5f)
        return;
    const auto d = g_captureMon.lock(); // the overview's screen: the bar strip is its
    const auto m = ovLay();             // the page's screen: the grid is laid out in its space
    if (!d || !m)
        return;
    const bool gesture = g_resizing || g_dragReal || g_dragWin.lock() || g_pressTile >= 0 || g_dragMoved;
    if (e.button != BTN_LEFT) {
        // Other buttons are consumed while a gesture is in flight: passed to
        // the compositor, a stray press (a two-finger tap) would end ITS drag
        // behind our back (`ensureMouseBindState`) with the window still parked
        // off-screen. Otherwise they pass, release included.
        if (gesture || (!pressed && ownInput(g_ownedButtons, e.button, false))) {
            if (pressed)
                ownInput(g_ownedButtons, e.button, true);
            info.cancelled = true;
        }
        return;
    }
    // A press on the OPTIONS strip belongs to the bar (its X closes us); a
    // release mid-gesture stays ours so a drag — or an empty-tile press —
    // that ended up under the bar still lands.
    if (!gesture && inTopbarStrip(d)) {
        if (!pressed)
            ownInput(g_ownedButtons, e.button, false);
        return; // NOT cancelled — the bar handles the click
    }
    if (pressed)
        ownInput(g_ownedButtons, e.button, true);
    else if (!ownInput(g_ownedButtons, e.button, false))
        return; // a press from before we opened (or the bar's): its release is the compositor's to pair, never ours to swallow
    info.cancelled = true;

    const Vector2D c = cursorDrawSpace(m);
    if (pressed) {
        if (g_resizing)
            return; // already mid-resize (stray second press)
        // A second left press while a gesture is in flight — another pointing
        // device (the touchpad while the mouse drags): never a new gesture.
        // It overwrote the press on record mid-drag, its release then closed
        // the map with the held window still parked at -20000 (2026-11-18).
        if (g_dragWin.lock() || g_dragReal || g_pressTile >= 0) {
            ++g_extraPresses;
            trace("SECOND press during a gesture: swallowed (%d)", g_extraPresses);
            return;
        }
        // The hand is aiming: the opening's warp (still owed while the zoom
        // lands) must not move the pointer out from under a press.
        if (g_warpPending) {
            trace("open warp: CANCELLED (a press)");
            g_warpPending = false;
            g_warpWin.reset();
            endWarpHide();
        }
        // Border press: the pointer sits on a resize zone — this gesture
        // resizes. The interior grab below moves.
        if (const auto ew = g_edgeWin.lock(); ew && !ew->isFullscreen() && inLayoutSpace(ew) && !g_dragWin.lock()) {
            Rect      tiles[N_TILES];
            const int t = tileFor(ew->workspaceID());
            if (t >= 0 && computeTiles(m, tiles) == N_TILES && tiles[t].w > 0.0 && tiles[t].h > 0.0) {
                const auto    rtm = tileMon(t);
                const SUsable u   = usableArea(rtm ? rtm : m);
                const Rect    rst = tileSeat(m, tiles[t], rtm);
                g_resizing     = true;
                g_resizeWin    = ew;
                g_resizeLast   = c;
                g_resizeCorner = g_edgeCorner;
                g_resizeMask   = g_edgeMask;
                g_resizeScale  = {u.w / rst.w, u.h / rst.h};
                g_watchWin.reset(); // dwindle ratio pushes are not float leaks
                trace("resize grab ws=%d corner=%d mask=(%.0f,%.0f) class=%s", (int)ew->workspaceID(), (int)g_resizeCorner, g_resizeMask.x, g_resizeMask.y, ew->fetchClass().c_str());
                boostCaptures();
                return;
            }
        }
        if (const int64_t word = pageWordAt(c); word >= 0) {
            if (word != g_base)
                turnPage(word, 0); // (its release finds no gesture and only re-hovers)
            return;
        }
        g_pressPos   = c;
        g_buttonHeld = true;
        g_dragMoved  = false;
        g_pressTile  = -1;
        g_dragCarry = {};
        g_origShown.clear();
        g_watchWin.reset(); // a fresh gesture takes over: the grab's own
                            // float-out must not read as a leak
        if (const auto w = winAt(c).lock()) {
            g_dragWin    = w;
            g_dragCursor = c;
            // grab offset from the window's drawn top-left, so it tracks naturally
            for (auto& cw : g_wins)
                if (cw.win.lock() == w) {
                    const Vector2D grab{c.x - cw.screen.x, c.y - cw.screen.y};
                    g_grabFracX = cw.screen.w > 0.0 ? std::clamp(grab.x / cw.screen.w, 0.0, 1.0) : 0.5;
                    g_grabFracY = cw.screen.h > 0.0 ? std::clamp(grab.y / cw.screen.h, 0.0, 1.0) : 0.5;
                    g_ghostW = g_ghostWantW = cw.screen.w;
                    g_ghostH = g_ghostWantH = cw.screen.h;
                    break;
                }
            // The hand takes hold on the PRESS, not on the first movement:
            // open for a beat, then closed (see onHandTimer).
            setOverviewCursor("grab", /*force=*/true);
            if (g_handTimer)
                g_handTimer->updateTimeout(std::chrono::milliseconds(HAND_CLOSE_MS));
            damageAll();
        } else {
            const int t = tileAt(m, c);
            if (t >= 0 && tileEmpty(t))
                g_pressTile = t; // press landed on an empty workspace → candidate jump
        }
        return;
    }

    // The release of a swallowed second press is not the gesture's: swallow
    // it, and keep the button owned for the gesture's own release.
    if (g_extraPresses > 0) {
        --g_extraPresses;
        ownInput(g_ownedButtons, e.button, true);
        trace("release of a SECOND press: swallowed");
        return;
    }
    g_buttonHeld = false; // first: nothing below may begin a drag (see g_buttonHeld)
    foldLostDrag();       // a key Hyprland handled may have ended our drag: the drop below starts from the truth
    // Released mid-resize: sizes applied live are final — settle and re-read
    // the zone (the border may have moved out from under the pointer).
    if (g_resizing) {
        endRealResize();
        updateHoverAt(m, c);
        return;
    }
    // Released: a click (never left the slop) jumps — to the window, or to an empty
    // workspace; a real drag drops the window onto the tile under the cursor.
    const auto dw        = g_dragWin.lock();
    const bool moved     = g_dragMoved;
    const int  pressTile = g_pressTile;
    g_dragCarry          = {}; // the ghost goes with the release
    // g_dragWin stays set through the drop logic below: endRealDrag's
    // un-park and restoreOriginal's workspace-restore both read it.
    g_dragMoved = false;
    g_pressTile = -1;
    // Hand opens again on release; the hover pass below re-decides the shape
    // from whatever the pointer now sits on.
    setOverviewCursor(nullptr);
    if (dw && !moved) {
        g_dragWin.reset();
        jumpToWindow(dw); // click → switch to & focus that window, closing the overview
        return;
    }
    if (!dw && !moved && pressTile >= 0) {
        g_dragWin.reset();
        jumpTo(wsFor(pressTile)); // click on an empty workspace → jump there, closing the overview
        return;
    }
    if (!dw && moved) {
        g_dragWin.reset();
        endRealDrag(std::nullopt); // grabbed window died mid-drag: fold the grab, keep no state
        reshowOrigin();
        g_commit  = {};
        g_pending = {};
        return;
    }
    if (dw) {
        // Released while the intention is REALLY placed under the cursor
        // (the cursor sits on the live hole, or on the committed target):
        // reveal the window in place — nothing to end, move, or fake.
        if (g_commit.active && (winAt(c).lock() == dw || sameCommit(signatureAt(m, c, dw), g_commit))) {
            // A FLOAT is let go where the pointer IS, not where it was when
            // the commit landed it. A tile's insert is fully said by its
            // signature (which tile, under which window, which side), so the
            // pointer wandering on within one signature changes nothing; a
            // float's place IS the pointer, and the commit had seated it at
            // the first point of the tile the pointer dwelt on. Carried on
            // across the tile and let go, the ghost vanished there and the
            // window appeared back where it had entered (Max, 2026-10-13:
            // *"the windows jump a little when i drop them"*).
            if (g_origFloating) {
                Rect      tiles[N_TILES];
                // (The tile it was let go on: for a pinned window that is not
                // its workspace's — see `landAt`.)
                const int t = g_commit.tile >= 0 ? g_commit.tile : tileFor(dw->workspaceID());
                if (t >= 0 && computeTiles(m, tiles) == N_TILES && CBox{tiles[t].x, tiles[t].y, tiles[t].w, tiles[t].h}.containsPoint(c) &&
                    seatFloat(dw, floatDropCentre(m, tiles[t], c, dw))) {
                    markDirty(dw->workspaceID());
                    boostCaptures();
                    captureWorkspaces(m, g_dirtyTiles);
                }
            }
            // The one gesture end with NO net of its own (the commit's
            // endRealDrag already netted) — watch it extra closely.
            trace("release REVEAL ws=%d float=%d", (int)dw->workspaceID(), (int)dw->m_isFloating);
            reshowOrigin();
            armFloatWatch(dw);
            g_dragWin.reset();
            g_commit  = {};
            g_pending = {};
            g_origWS  = -1;
            damageAll();
            return;
        }
        if (const int64_t to = pageWordAt(c); to >= 0 && to != g_base) {
            // Onto another page's word: back where it came from first (un-
            // parked, its own float state), then over to that page.
            restoreOriginal();
            sendToPage(dw, to);
            reshowOrigin();
            g_dragWin.reset();
            g_commit  = {};
            g_pending = {};
            g_origWS  = -1;
            restoreFloatState(dw);
            armFloatWatch(dw);
            computePages(d);
            if (pageIndex(g_base) < 0)
                showPage(screenBase(d)); // that was its last window: the page goes with it
            else
                captureWorkspaces(m, ALL_TILES);
            updateHoverAt(ovLay(), cursorDrawSpace(ovLay()));
            damageAll();
            return;
        }
        if (g_commit.active)
            regrab(dw); // released elsewhere before the dwell: pull out, classic drop below
        g_pending = {};
        // The classic drop is a fresh signature landed via the SAME machinery
        // as a live commit (they used to be hand-rolled clones of each other).
        if (!landAt(m, c, dw, signatureAt(m, c, dw)))
            restoreOriginal(); // dropped outside every view: back to where it came from
        reshowOrigin(); // a drop moves the window, never what a screen shows
        // The gesture is over: the final landing is LIVE — capture now and
        // keep capturing fast while the real windows spring into place
        // (the un-park in endRealDrag keeps the spring short).
        g_dragWin.reset();
        g_commit  = {};
        g_origWS  = -1;
        restoreFloatState(dw); // last-resort net: no gesture may leak a float
        trace("release settled ws=%d float=%d", (int)dw->workspaceID(), (int)dw->m_isFloating);
        armFloatWatch(dw);
        boostCaptures();
        warpFocusFx(); // the drop's focus churn must not glow through the settle captures
        captureWorkspaces(m, g_dirtyTiles ? g_dirtyTiles : ALL_TILES);
    }
    // Re-decide the cursor for wherever the drop left the pointer (the tiles
    // just re-laid out under it).
    updateHoverAt(m, c);
    damageAll();
}

// Put the pointer on the thumbnail of the window the overview was called from
// (see the open-warp note by `g_warpWin`). Called on the first settled frame,
// when `CapWin::screen` holds the final boxes. One shot per open, whether or
// not a target is found — a warp owed forever would fire on some later frame
// after the user had moved on.
static void warpToOpeningWindow() {
    g_warpPending = false;
    const auto w  = g_warpWin.lock();
    g_warpWin.reset();
    // ALWAYS the capture monitor — never the monitor whose render pass we
    // happen to be in. onRender fires once per monitor, and on a multi-head
    // desk another head's pass usually reaches the settle first; converting
    // the thumbnail centre through THAT head's position and scale put the
    // pointer somewhere arbitrary, and the follow-up hover then dressed it
    // as resize / hand / arrow depending on what it found (Max, 2026-09-03:
    // "at any shape and supr+r will change the shape … resize/hand/plain
    // arrow"). Single-monitor test rigs never see this; his desk always did.
    const auto m = ovLay();
    if (!w || !m)
        return;
    for (const auto& cw : g_wins) {
        if (cw.win.lock() != w || cw.screen.w <= 0.0)
            continue;
        const Vector2D centre{cw.screen.x + cw.screen.w / 2.0, cw.screen.y + cw.screen.h / 2.0};
        {
            const SBusyScope busy; // our own warp must not feed the hover machinery
            g_pCompositor->warpCursorTo(drawSpaceToGlobal(m, centre), true);
        }
        // The pointer arrives wearing whatever the DESKTOP last put on it — an
        // ew-resize from a window edge, a text caret, a client's own cursor
        // (Max, 2026-09-03: "if im resizing and i call overview, the pointer
        // goes to the window but on resize shape"). Wipe it to the arrow and
        // drop the cache with it, so the hover logic below cannot look at a
        // cache that says "nothing of ours is set" and conclude there is
        // nothing to change.
        const int borderIconWas = g_pInputManager ? (int)g_pInputManager->m_borderIconDirection : -1;
        setOverviewCursor(nullptr, /*force=*/true);
        // Land fully arrived: the hover border, the topbar pill and the cursor
        // shape all describe where the pointer now is, not where it came from.
        // Hover from the point we just warped TO, not from a re-read of the
        // mouse coords — the warp may not have propagated back through the
        // input stack yet, and hovering the OLD point put the plain arrow on a
        // pointer sitting squarely on a thumbnail (should be the open hand).
        updateHoverAt(m, centre);
        tickCursorSettle(); // the landing shape is applied NOW, not a dwell later
        if (g_shapeWantSet) {
            g_shapeWantSet = false;
            setOverviewCursor(g_shapeWant.empty() ? nullptr : g_shapeWant.c_str());
        }
        endWarpHide(); // shown only now — with the right shape, in the right place
        damageAll();
        // Traced together because they are one story: what the desktop had put
        // on the pointer, and what the overview decided instead.
        trace("open warp -> ws=%d borderIconWas=%d shape='%s' hover=%d", (int)w->workspaceID(), borderIconWas,
              g_edgeShape.empty() ? "left_ptr" : g_edgeShape.c_str(), (int)(g_hoverWin.lock() != nullptr));
        return;
    }
    // No thumbnail for it (fullscreen, a special workspace, off-grid): leave
    // the pointer where the user put it rather than guess — but show it again.
    endWarpHide();
    trace("open warp: focused window has no tile; pointer left alone");
}

// Logical layout coords → this monitor's draw space (whole monitor =
// [0,0,transformedSize]) — where the spread's cards are drawn and hit-test.
static CBox logicalToDraw(PHLMONITOR m, const Rect& r) {
    const double sx = m->m_transformedSize.x / m->m_size.x;
    const double sy = m->m_transformedSize.y / m->m_size.y;
    return CBox{(r.x - m->m_position.x) * sx, (r.y - m->m_position.y) * sy, r.w * sx, r.h * sy};
}

// Draw the spread: the wallpaper backdrop covering the real desktop, then
// every card mixed home→slot by `p`. At p=0 each card sits EXACTLY over its
// real window — same box, same corner radius and power, scaled with the card
// — so the open is seamless and the pile visibly exhales from where it stood.
static void drawSpread(PHLMONITOR m, float p) {
    if (const auto bg = g_bgFB ? g_bgFB->getTexture() : nullptr) {
        CTexPassElement::SRenderData td;
        td.tex = bg;
        td.box = CBox{0.0, 0.0, m->m_transformedSize.x, m->m_transformedSize.y};
        g_pHyprRenderer->m_renderPass.add(makeUnique<CTexPassElement>(td));
    }

    const auto hoverW  = g_spreadHover.lock();
    const auto pickW   = g_spreadPick.lock();
    const bool settled = p >= 0.999f && g_spreadTarget >= 0.5f;
    // Arrival takes the final box outright — see the overview's twin note
    // (the chase crept the curve's last 33–112px home over ~500ms).
    const bool spreadArriving = settled && !g_spreadWasSettled;
    g_spreadWasSettled        = settled;
    bool       moving  = false;

    // In passes, bottom to top: everyone, then the picked card — it ends on
    // top of the real stack, so it glides home on top of the cards too — and
    // then the PINNED windows, above even that: on the desktop a pinned
    // window is drawn over every other, focused or not, so a picked card
    // gliding home over it was a card that the landing then put back UNDER
    // it (Max, 2026-10-13: the focused window *"viene adelante"* and the
    // pinned one *"salta adelante después… la ventana piñada siempre queda
    // al frente, nunca pase adelante la enfocada"*). A pinned window that is
    // itself the pick goes last of all.
    const auto rankOf = [&](const PHLWINDOW& w) { return (w->m_pinned ? 2 : 0) + (pickW && w == pickW ? 1 : 0); };
    for (int pass = 0; pass < 4; ++pass) {
        for (auto& sw : g_spreadWins) {
            const auto w = sw.win.lock();
            if (!w)
                continue;
            if (rankOf(w) != pass)
                continue;
            const auto tex = sw.fb ? sw.fb->getTexture() : nullptr;
            if (!tex)
                continue;

            const CBox home = logicalToDraw(m, sw.home);
            const CBox goal = logicalToDraw(m, sw.spread);
            CBox box{mix(home.x, goal.x, p), mix(home.y, goal.y, p), std::max(1.0, mix(home.w, goal.w, p)),
                     std::max(1.0, mix(home.h, goal.h, p))};

            // Settled: chase re-layouts at frame rate (a window joining or
            // leaving mid-spread glides, the overview's draw-side lesson).
            // In motion: the mix owns the box outright.
            if (!settled || spreadArriving || sw.drawCur.w <= 0.0) {
                sw.drawCur = box;
            } else {
                const double kc = std::min(1.0, (double)g_frameDt * PREVIEW_RATE);
                sw.drawCur      = CBox{sw.drawCur.x + (box.x - sw.drawCur.x) * kc, sw.drawCur.y + (box.y - sw.drawCur.y) * kc,
                                       sw.drawCur.w + (box.w - sw.drawCur.w) * kc, sw.drawCur.h + (box.h - sw.drawCur.h) * kc};
                const double d = std::abs(sw.drawCur.x - box.x) + std::abs(sw.drawCur.y - box.y) + std::abs(sw.drawCur.w - box.w) +
                    std::abs(sw.drawCur.h - box.h);
                if (d > 1.0) {
                    moving = true;
                    static Time::steady_tp lastT;
                    if (Time::steadyNow() - lastT > std::chrono::milliseconds(40)) {
                        lastT = Time::steadyNow();
                        trace("spread CHASE %.0fpx", d);
                    }
                }
                box = sw.drawCur;
            }
            sw.screen = box;

            // The card IS the window as it looks — bar, border, corners and
            // even the corner shadow are baked in the capture (Max: bars
            // stay on the spread, vanish only in the overview) — so the
            // texture draws plain, pixel-identical to the desktop at p=0.
            // The only ring WE add is the affordance: the hover, and the
            // picked card riding home (its real window lands focused).
            if (settled && hoverW && w == hoverW && !pickW) { // no ring once a card is called
                const double cs = home.w > 0.0 ? box.w / home.w : 1.0;
                haloAround(m, box, (int)std::lround(w->rounding() * m->m_scale * std::clamp(cs, 0.0, 1.0)), true,
                           (float)w->roundingPower());
            }

            CTexPassElement::SRenderData td;
            td.tex = tex;
            drawMotionGhosts(m, sw.blurPrev, box, 1.0f, [&](const CBox& b, float a) {
                CTexPassElement::SRenderData g = td;
                g.box                          = b;
                g.a                            = a;
                g_pHyprRenderer->m_renderPass.add(makeUnique<CTexPassElement>(g));
            });
            sw.blurPrev = box;
            td.box      = box;
            g_pHyprRenderer->m_renderPass.add(makeUnique<CTexPassElement>(td));
        }
    }
    if (moving) {
        g_pHyprRenderer->damageMonitor(m);
        g_pCompositor->scheduleFrameForMonitor(m);
    }
}

// The spread's slice of the render hook: advance its own clock, draw, and
// disengage at fully-closed. Mirrors the overview's flow exactly.
static void onRenderSpread(PHLMONITOR m) {
    const auto now = Time::steadyNow();
    float      dt  = std::chrono::duration<float>(now - g_spreadLastT).count();
    g_spreadLastT  = now;
    dt             = pacedDt(dt, m);
    g_frameDt        = dt;
    const float step = motionDt(dt) / SPREAD_SECONDS;
    if (g_spreadAnim < g_spreadTarget) {
        g_spreadAnim = std::min(g_spreadTarget, g_spreadAnim + step);
        if (g_spreadAnim >= g_spreadTarget)
            trace("spread open done");
    }
    else if (g_spreadAnim > g_spreadTarget)
        g_spreadAnim = std::max(g_spreadTarget, g_spreadAnim - step);

    if (g_spreadTarget <= 0.f && g_spreadAnim <= 0.f) {
        finishSpreadClose(); // cards are home; the real desktop beneath is already correct
        damageAll();
        return;
    }

    drawSpread(m, spreadProgress());

    if (g_spreadAnim != g_spreadTarget) {
        g_pHyprRenderer->damageMonitor(m);
        g_pCompositor->scheduleFrameForMonitor(m);
    }
}

// The zoom's progress curve, per DIRECTION — the same law the spread's
// spreadProgress() follows, for the same reason (Max, 2026-09-16, both rungs:
// "too aggressive"): each leg leaves fast and LANDS gently. Reusing the
// opening curve backwards is ease-in — the close crept across the grid, then
// slammed into the workspace at max velocity, straight into the hand-off
// cut. Opening: 1-(1-a)³ (fast off the workspace, soft dock onto the grid).
// Closing: a³ (fast off the grid, soft landing on the workspace). Retargets
// remap `g_anim` onto the new curve so the zoom turns around from exactly
// where it is.
// Whether this open has an act 1 — something on the zoom tile to reveal at full
// size before the zoom: an overlapped (collaged) workspace, or the stage's
// window walking aside and its parked siblings arriving.
static bool openHasAct1() {
    for (const auto& cw : g_wins)
        if (cw.tile == g_zoomTile && (cw.spread || cw.hasFrom || cw.fresh))
            return true;
    return false;
}

static float zoomProgress() {
    // The open on its own cut (act 2 of one movement, picking up act 1's speed
    // gently); every close on the shared one, ridden toward 0.
    return g_animTarget >= 0.5f ? springOpen(g_anim) : springToward0(g_anim);
}

// The minimize FLY: decorated cards sailing into (or out of) the dock. Own
// clock, per-monitor, runs with or without any overlay up; the land message
// tells the daemon exactly when to show the dock entry, so the thumbnail
// appears as the card arrives.
static void drawMinFlies(PHLMONITOR m) {
    if (g_minFlies.empty())
        return;
    // A fly whose monitor is gone can never land (only its monitor's render
    // advances it): its texture would leak, and a RESTORE's window would stay
    // invisible for good. Settle it now — window shown, dock told, texture reaped.
    bool orphaned = false;
    std::erase_if(g_minFlies, [&](MinFly& f) {
        if (const auto fm = f.mon.lock(); fm && fm->m_enabled)
            return false;
        setArrivalAlpha(f.reveal.lock(), 1.f);
        if (!f.landMsg.empty())
            sendWaverunner(f.landMsg);
        if (f.fb)
            g_minReap.push_back(f.fb);
        orphaned = true;
        return true;
    });
    if (orphaned && g_minReapTimer)
        g_minReapTimer->updateTimeout(std::chrono::milliseconds(250));
    if (g_minFlies.empty())
        return;
    const auto now  = Time::steadyNow();
    bool       mine = false;
    for (auto& f : g_minFlies) {
        if (f.mon.lock() != m)
            continue;
        mine = true;
        float dt = std::chrono::duration<float>(now - f.lastT).count();
        f.lastT  = now;
        dt       = pacedDt(dt, m);
        // Minimize and restore each ride their own dial (a restore fly carries
        // no land message).
        const bool restoring = f.landMsg.empty();
        f.t = std::min(1.0f, f.t + motionDt(dt) / (restoring ? RESTORE_SECONDS : MINIMIZE_SECONDS));
        const float p = springCurve(f.t, restoring ? g_springTableRestore : g_springTableMin);
        const CBox  box{mix(f.from.x, f.to.x, p), mix(f.from.y, f.to.y, p), std::max(1.0, mix(f.from.w, f.to.w, p)),
                        std::max(1.0, mix(f.from.h, f.to.h, p))};
        if (const auto tex = f.fb ? f.fb->getTexture() : nullptr) {
            CTexPassElement::SRenderData td;
            const SWindowCurve           curve = windowCurve();
            td.tex                             = tex;
            td.round         = g_golemSquare ? 0 : (int)std::lround(curve.radius * m->m_scale * p); // corners grow as it becomes a "tile"
            td.roundingPower = curve.power;
            drawMotionGhosts(m, f.blurPrev, box, 1.0f, [&](const CBox& b, float a) {
                CTexPassElement::SRenderData g = td;
                g.box                          = b;
                g.a                            = a;
                g_pHyprRenderer->m_renderPass.add(makeUnique<CTexPassElement>(g));
            });
            f.blurPrev = box;
            td.box     = box;
            g_pHyprRenderer->m_renderPass.add(makeUnique<CTexPassElement>(td));
        }
    }
    bool reaped = false;
    std::erase_if(g_minFlies, [&](MinFly& f) {
        if (f.t < 1.0f)
            return false;
        if (const auto rw = f.reveal.lock()) { // a restore: the window takes over from its card, same frame
            setArrivalAlpha(rw, 1.f);
            g_pHyprRenderer->damageWindow(rw);
        }
        if (!f.landMsg.empty())
            sendWaverunner(f.landMsg);
        if (f.fb) {
            g_minReap.push_back(f.fb); // freed off-frame — never in the render callback
            reaped = true;
        }
        return true;
    });
    if (reaped && g_minReapTimer)
        g_minReapTimer->updateTimeout(std::chrono::milliseconds(250));
    if (mine) {
        g_pHyprRenderer->damageMonitor(m);
        g_pCompositor->scheduleFrameForMonitor(m);
    }
}

static void onRender(eRenderStage stage) {
    if (g_capturing || stage != eRenderStage::RENDER_POST_WINDOWS)
        return;
    struct SFrameScope {
        bool prev;
        SFrameScope() : prev(g_inFrame) { g_inFrame = true; }
        ~SFrameScope() { g_inFrame = prev; }
    } const frameScope; // see g_inFrame
    if (const auto fm = g_pHyprRenderer->m_renderData.pMonitor.lock()) {
        drawPushOut(fm);  // a pushed screen's outgoing desk (the desk swipe)
        drawMinFlies(fm); // under any overlay, above the desktop
    }
    if (g_spreadActive && !g_active) {
        if (const auto m = g_pHyprRenderer->m_renderData.pMonitor.lock(); m && m == g_spreadMon.lock())
            onRenderSpread(m);
        return;
    }
    if (!g_active)
        return;
    const auto m = g_pHyprRenderer->m_renderData.pMonitor.lock();
    if (!m)
        return;
    // Only the overview's own screen shows it: every other screen goes on
    // showing its desktop, untouched. It used to get the flat schematic of
    // its own grid (Max, 2026-11-10: "i see shades of overview on the other
    // monitor"); its pages are on the overview's screen now. Its frames don't
    // step the animation either, so one screen's clock drives the visit. (The
    // overview's screen gone mid-visit: whichever is left runs it to its end.)
    if (const auto cm = g_captureMon.lock(); cm && cm != m)
        return;

    // The answer never came (waverunner gone, a daemon too old to know
    // `stage-resume`): the close was never waiting on it, so this only drops the
    // expectation — a late answer must not re-photograph into an unrelated close.
    if (g_stageClosePending && Time::steadyNow() - g_stageCloseAt > STAGE_CLOSE_WAIT)
        g_stageClosePending = false;

    // Per-frame belt to the motion-hook fix: anything that re-applied the
    // compositor's border icon between events (a refocus, a warp, a layout
    // change — not everything arrives as pointer motion) is undone within a
    // frame. Only while we own the pointer; the close animation hands it back.
    if (g_animTarget > 0.5f) {
        reassertOverviewCursor();
        tickCursorSettle(); // a rest mid-dwell still gets its shape
    }

    // Advance the zoom animation by wall-clock dt (guard first-frame / stalls).
    const auto now = Time::steadyNow();
    float      dt  = std::chrono::duration<float>(now - g_animLastT).count();
    g_animLastT    = now;
    dt             = pacedDt(dt, m);
    g_frameDt        = dt;
    // The open runs on its own clock (`OPEN_SECONDS`), every close on the shared one.
    const float step = motionDt(dt) / (g_animTarget >= 0.5f ? OPEN_SECONDS : MOTION_SECONDS);
    // The open's acts: hold everything while the stage's real picture is on
    // its way; then act 1 (the spread, full size) leads and the zoom waits for
    // its cue.
    const bool opening = g_animTarget >= 0.5f;
    if (opening && g_openHold && Time::steadyNow() - g_openHoldAt > OPEN_HOLD_MAX) {
        g_openHold = false;
        trace("open: stage picture never came — revealing what we have");
    }
    // The zoom joins once act 1 has SHOWN a quarter of its travel — at half,
    // the open ran ~0.42s against the close's 0.33s and read slower (Max,
    // 2026-09-25).
    const bool act1Quarter = springOpen(g_openBlend) >= 0.25f;
    // FROM THE STAGE the order flips (Max, 2026-09-25: *"only on stage… i want
    // the spread to happen after the overview open"*): the map opens first —
    // the stage's picture (its one window, the parked ones still invisible)
    // shrinking into its tile — and only once it has arrived do the windows
    // walk aside / fade in / spread inside the tile. The desktop keeps
    // spread-then-zoom.
    const bool zoomHeld = opening && (g_openHold || (!g_openedFromStage && openHasAct1() && !act1Quarter));
    if (g_anim < g_animTarget && !zoomHeld) {
        g_anim = std::min(g_animTarget, g_anim + step);
        if (g_anim >= g_animTarget)
            trace("ov open ZOOM done (blend %.2f)", g_openBlend);
    }
    else if (g_anim > g_animTarget)
        g_anim = std::max(g_animTarget, g_anim - step);

    // The close's layout blend runs WITH the zoom (see `g_landAnim`).
    if (g_animTarget < 0.5f && g_landAnim > 0.f)
        g_landAnim = std::max(0.0f, g_landAnim - motionDt(dt) / MOTION_SECONDS);

    // Page-flip scroll: the spring's glide (dt-based) — gentle landing, no
    // max-velocity kick on frame one. While it moves, hover retargets under
    // the stationary cursor and frames keep coming.
    if (g_scrollProg < 1.0f) {
        g_scrollProg = std::min(1.0f, g_scrollProg + motionDt(dt) / OPEN_SECONDS); // the opening's own clock and curve (Max: the slides
        g_scroll     = mix(g_scrollFrom, g_scrollTarget, springOpen(g_scrollProg)); // move as the overview opens; only the direction differs)
        if (m == g_captureMon.lock())
            if (const auto lm = ovLay())
                updateHoverAt(lm, cursorDrawSpace(lm));
        g_pHyprRenderer->damageMonitor(m);
        g_pCompositor->scheduleFrameForMonitor(m);
    } else if (g_scroll != g_scrollTarget) {
        g_scroll = g_scrollTarget;
        g_pHyprRenderer->damageMonitor(m);
    }
    // The slide between screens' pages: the same glide.
    if (g_slideProg < 1.0f) {
        g_slideProg = std::min(1.0f, g_slideProg + motionDt(dt) / OPEN_SECONDS); // as the vertical flip: the opening's clock
        g_pHyprRenderer->damageMonitor(m);
        g_pCompositor->scheduleFrameForMonitor(m);
    }

    // Fully closed: LINGER two frames, then disengage. The overlay at rest
    // (pl = 0, chrome at full) is pixel-identical to the desktop, so holding
    // it while the desktop beneath composes a couple of full frames makes
    // the hand-off unable to catch a half-painted frame — the BLINK was a
    // racy one-frame black gap where the wallpaper region hadn't repainted
    // at the swap (caught on video, 2026-09-16; absent on clean runs).
    if (g_animTarget <= 0.f && g_anim <= 0.f && g_landAnim <= 0.f) {
        if (g_closeLinger > 0) {
            if (g_stageDimAsk) {
                g_stageDimAsk = false;
                sendWaverunner("stage-dim\n");
            }
            // The stage's dim goes back on HERE — under the overlay, which is
            // still covering the whole screen for these linger frames, so the
            // change itself is never seen. Told at the disengage instead, the
            // daemon's round trip (plus its own work on that path) left two or
            // three frames of UNDIMMED desktop on screen: Max, 2026-09-17,
            // *"i see the brighter bg settle on the stage"*. The linger is
            // lengthened for a stage close precisely to cover this round trip.
            --g_closeLinger;
            drawOverview(m, 0.0f, 0.0f, g_zoomTile);
            g_pHyprRenderer->damageMonitor(m);
            g_pCompositor->scheduleFrameForMonitor(m);
            return;
        }
        trace("close DISENGAGE");
        // The last net: whatever way the map closed, no real compositor drag
        // or resize may outlive it (a window parked at -20000 for good, and
        // g_dragReal stuck set: no drag could ever begin again).
        // (DISENGAGE runs INSIDE a frame: the cancel — captures, workspace
        // changes, cursor warps — is deferred out of it; see g_inFrame.)
        if (g_dragReal || g_resizing) {
            trace("close NET: a gesture outlived the map (dragReal=%d resizing=%d)", (int)g_dragReal, (int)g_resizing);
            g_closeNetLock = g_pEventLoopManager->doLaterLock([] {
                if (g_dragReal || g_resizing)
                    cancelGesture();
            });
        }
        g_layMon.reset();
        repinAfterMap(false); // a net: every close comes through `startClose`, which has done it
        g_ovPick.reset();
        g_ownedButtons.clear(); // a release still to come pairs with a press the compositor never saw: it drops it itself
        g_ownedKeys.clear();
        notifyWaverunner(false);
        g_active            = false;
        g_stageClosePending = false; // and a late answer must not fire into the next one
        g_stageDimPaint     = false;
        g_freePending = true; // captures outlive the hand-off; the timer frees them once the desktop has settled
        g_hoverWin.reset();
        g_dragWin.reset();
        g_resizing = false;
        g_resizeWin.reset();
        resetEdgeCursor();
        g_pressTile     = -1;
        g_buttonHeld    = false; // a release still to come is not ours (see g_ownedButtons)
        g_extraPresses  = 0;
        if (g_liveTimer)
            g_liveTimer->updateTimeout(std::chrono::milliseconds(450)); // one last tick: the deferred VRAM free
        damageAll();
        return;
    }

    // The layout blend rides its own clock: opening, the windows drift into
    // their seats while shrinking; closing, it holds the arrangement through the
    // zoom and only then glides home, flat.
    //
    // ⭐ OPENING, the spread runs on a clock of its OWN (`g_motion->openSpread`),
    // not on the zoom's. Tied to `zoomProgress` it could only ever finish when
    // the zoom did — and with the open down to 0.14s that crammed the whole
    // reveal into 140ms whatever curve it was given. Its own clock is the only
    // way it can be asked to go SLOWER than the map opens (Max, 2026-09-17,
    // after asking twice for faster and once for slower — the two requests are
    // only compatible if these are separate clocks). It keeps drifting after the
    // map has settled, which is what reads as the windows easing apart rather
    // than snapping. **The dial.**
    float pl;
    if (g_animTarget >= 0.5f) {
        // FROM THE STAGE there is no reveal at all (Max, 2026-09-25: *"lets
        // have no spread… when the user calls overview, the windows are
        // already spreaded"* — the reveal after the zoom was tried first and
        // disliked). Once the real picture is in, the tile is AT its
        // arrangement and only the zoom moves.
        if (g_openedFromStage && !g_openHold)
            g_openBlend = 1.0f;
        else if (!g_openHold)
            g_openBlend = std::min(1.0f, g_openBlend + motionDt(dt) / OPEN_SECONDS);
        pl = springOpen(g_openBlend);
    } else {
        pl = springToward0(g_landAnim);
    }
    drawOverview(m, zoomProgress(), pl, g_zoomTile);

    // The zoom has landed and every thumbnail now has its final box: put the
    // pointer on the one we came from. (The warp resolves the CAPTURE monitor
    // itself — `m` here is whichever head is currently rendering.)
    // …and every window has reached its seat: from the stage the reveal plays
    // AFTER the zoom, and a warp at the zoom's landing aimed at a pre-spread box.
    // Right AFTER this frame, never inside it: the warp moves the pointer and
    // dresses it (see g_inFrame — on a hardware cursor, doing it here killed
    // the compositor). Queued once however many frames see it owed; a press or
    // a close in between has already dropped `g_warpPending`.
    if (g_warpPending && !g_warpLaterArmed && g_anim >= g_animTarget && (g_openBlend >= 1.0f || !openHasAct1()) && g_pEventLoopManager) {
        g_warpLaterArmed = true;
        g_warpLaterLock  = g_pEventLoopManager->doLaterLock([] {
            g_warpLaterArmed = false;
            if (g_warpPending)
                warpToOpeningWindow();
        });
    }

    // Keep frames coming while the zoom — or the landing glide, or the open's
    // reveal (which outlives the zoom from the stage) — still moves.
    if (g_anim != g_animTarget || (g_animTarget < 0.5f && g_landAnim > 0.f) || (g_animTarget >= 0.5f && g_openBlend < 1.0f)) {
        g_pHyprRenderer->damageMonitor(m);
        g_pCompositor->scheduleFrameForMonitor(m);
    }
}

// Fire-and-forget a control verb to waverunner (the dock/topbar daemon)
// over its socket on a detached thread; a dead daemon = nothing to tell.
// Takes the message BY VALUE and moves it into the thread: callers build
// verbs with payloads (titles, sizes) in temporaries, and a captured
// `const char*` into one of those would dangle before the write.
// Not static: Golem's titlebars (src/hyprbars/) send through it too — a button
// there is a Golem action, so it goes to the daemon rather than to the
// compositor.
//
// ONE sender thread with a queue (it was a detached thread per message). Two
// things that design could not promise: ORDER — an off/on pair on two threads
// could land swapped, which several hand-offs below were built to survive —
// and a clean unload: a thread still inside this .so when PLUGIN_EXIT returned
// would run unmapped code. The queue keeps every message in order, and is
// drained and joined at exit.
static std::mutex              g_sendMx;
static std::condition_variable g_sendCv;
static std::deque<std::string> g_sendQ;
static std::thread             g_sender;
static bool                    g_sendQuit = false;
static void deliverWaverunner(const std::string& msg) {
    const char* rt = getenv("XDG_RUNTIME_DIR");
    if (!rt)
        return;
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/waverunner.sock", rt);
    const timeval tv{0, 200000}; // a wedged daemon must not wedge the queue
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0)
        (void)!write(fd, msg.data(), msg.size());
    close(fd);
}
static void senderLoop() {
    for (;;) {
        std::string msg;
        {
            std::unique_lock lk(g_sendMx);
            g_sendCv.wait(lk, [] { return g_sendQuit || !g_sendQ.empty(); });
            if (g_sendQ.empty())
                return; // told to quit, and drained
            msg = std::move(g_sendQ.front());
            g_sendQ.pop_front();
        }
        deliverWaverunner(msg);
    }
}
void sendWaverunner(std::string msg) {
    {
        std::lock_guard lk(g_sendMx);
        if (g_sendQuit)
            return;
        g_sendQ.push_back(std::move(msg));
    }
    g_sendCv.notify_one();
}

// Tell waverunner the overview state, so it conceals its surfaces while we
// own the screen. Every open/close path funnels through here, so this is
// also where the topbar-pill overrides are forgotten (the daemon drops them
// on overview-off; we drop our "already sent" memory to match).
static void notifyWaverunner(bool on) {
    resetOverviewPill();
    sendWaverunner(on ? "overview-on\n" : "overview-off\n");
}

// Tell waverunner's STAGE it may put its shape back — sent the moment a close
// STARTS, not at the touchdown `notifyWaverunner(false)` above.
//
// The map lifts the stage's concealment while it is up (un-maximized, floats
// unparked) so it can show the whole workspace to pick from. Told only at the
// disengage, waverunner rebuilt the stage AFTER the hand-off: the close landed
// on the bare desktop and the stage snapped in a beat later — "it goes to
// normal, and then focus the window and go to stage" (Max, 2026-09-17). Sent
// here, the rebuild happens behind the still-covering overlay and the close
// lands on the stage.
//
// Deliberately NOT an earlier `overview-off`: that one waits for touchdown on
// purpose, because the dock popping back mid-animation reads as aggressive.
// This is one extra word, for the stage alone, and the daemon ignores it unless
// the map actually suspended the stage.
//
// Only while the stage owns the screen, so an ordinary overview close says
// nothing new. Call it once the pick's focus is applied — waverunner stages
// whatever the map left focused.
static void tellStageResume() {
    if (stagedOn(g_captureMon.lock()))
        sendWaverunner("stage-resume\n");
}

// Tell waverunner when a window RESIZE drag begins/ends (a border click, or
// Super+RMB), so the topbar can show the live size from the CLICK onward.
// The compositor emits no drag events, but the drag controller's state is
// public — this is a cheap read + bool compare, called from mouse events.
// The overview's own grid drags run MBIND_MOVE (and its live resize calls
// resizeTarget directly, no drag state), so neither false-triggers.
static bool g_resizeDragSent = false;
static void checkResizeDrag() {
    const auto& dc   = g_layoutManager->dragController();
    const auto  mode = dc->mode();
    const bool on   = dc->target() &&
        (mode == MBIND_RESIZE || mode == MBIND_RESIZE_BLOCK_RATIO || mode == MBIND_RESIZE_FORCE_RATIO);
    if (on == g_resizeDragSent)
        return;
    g_resizeDragSent = on;
    sendWaverunner(on ? "resize-drag-on\n" : "resize-drag-off\n");
}

// And when ANY drag of a window ends — a move or a resize, by Super+drag, a
// border or the title bar — tell waverunner which window just landed, so its
// window memory notes the new size and place at once instead of on its next
// slow re-read (Max, 2026-10-01: "can't we trigger using the pointer?").
static std::string g_placeDragAddr;
static void checkPlaceDrag() {
    const auto& dc = g_layoutManager->dragController();
    const auto  t  = dc->target();
    if (t) {
        if (const auto w = t->window()) {
            // …and when it BEGINS: the window's card (waverunner's shelf)
            // goes away while the window is in hand and comes back where it
            // is put down (Max, 2026-10-08).
            const auto addr = windowAddr(w);
            if (addr != g_placeDragAddr)
                sendWaverunner("card lifted " + addr + "\n");
            g_placeDragAddr = addr;
        }
        return;
    }
    if (g_placeDragAddr.empty())
        return;
    // Never report a window put down while it is parked off-screen (a drag of
    // the map's that the compositor ended behind our back): waverunner's window
    // memory would take -20000,-20000 as that app's place, and its next windows
    // would open there. It is reported once it is really put down — in the
    // map, at the RELEASE: each live commit ends a compositor drag too, and a
    // re-grab parks the window again before the daemon may have read it.
    if (g_active && g_dragWin.lock() && g_buttonHeld)
        return;
    if (const auto w = windowByAddr(g_placeDragAddr)) {
        const CBox wb = w->getWindowMainSurfaceBox();
        if (wb.x < -10000.0 || wb.y < -10000.0)
            return;
    }
    sendWaverunner("window-placed " + g_placeDragAddr + "\n");
    g_placeDragAddr.clear();
}

static void onDragCheckTimer(SP<CEventLoopTimer> self, void*) {
    checkResizeDrag();
    checkPlaceDrag();
}

static void onHandTimer(SP<CEventLoopTimer> self, void*) {
    if (g_active && (g_dragWin.lock() || g_pressTile >= 0))
        setOverviewCursor("grabbing", /*force=*/true);
}

// Free finished fly textures between frames (see g_minReap): a big GL free
// inside the render callback blinks the wallpaper.
static void onMinReapTimer(SP<CEventLoopTimer>, void*) {
    for (auto& fb : g_minReap)
        if (fb)
            fb->release();
    g_minReap.clear();
}

// --- A dock restart replays the minimized set ------------------------------
// The dock's tiles for minimized windows live in the daemon's memory; the
// windows themselves sit on special:minimized, known here. A dock that
// restarts mid-session (a switch that changed its unit, a crash) came back
// knowing none of them, and the windows stranded until `restore_min`
// (parity P17, both laptops 2026-09-30). The dock binds a NEW socket file
// when it starts: once a second the socket's identity (inode + birth time —
// tmpfs hands the SAME inode number straight back, measured) is compared
// with the last one seen, and a new socket after a known one means a new
// dock: every minimized window is announced to it again (`min-add` is
// idempotent on the dock side; the thumbnail is still on disk).
static SP<CEventLoopTimer> g_dockWatchTimer;
static std::pair<ino_t, int64_t> g_dockSockId{0, 0}; // {0,0} until a dock has been seen at all
// ONE TOKEN for the class and ONE LINE for the title in a `min-add` (the night
// audit, 2026-12-18): the dock splits the line on spaces, so a class with a space
// shifted its fields (it took the next word as the picture's path — the dock now
// builds that path itself), and a title with a line break wrote a second command
// into the dock's socket.
static std::string minToken(std::string s) {
    for (auto& c : s)
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
            c = '_';
    return s.empty() ? "?" : s;
}
static std::string minLine(std::string s) {
    for (auto& c : s)
        if (c == '\n' || c == '\r')
            c = ' ';
    return s;
}
static std::string         minAddLine(const MinRec& r, PHLWINDOW w) {
    const Vector2D sz     = w->m_realSize->goal();
    const double   aspect = sz.y > 0.0 ? sz.x / sz.y : 1.6;
    const auto     cls    = w->fetchClass();
    return std::format("min-add {} {} {:.4f} {} {}/{}.rgba {}\n", r.addr, r.ws, aspect, minToken(cls), minThumbDir(), r.addr, minLine(w->m_title));
}
static void onDockWatchTimer(SP<CEventLoopTimer> self, void*) {
    struct stat                st{};
    std::pair<ino_t, int64_t>  id{0, 0};
    if (const char* rt = getenv("XDG_RUNTIME_DIR"); rt && stat((std::string(rt) + "/waverunner.sock").c_str(), &st) == 0)
        id = {st.st_ino, (int64_t)st.st_ctim.tv_sec * 1000000000LL + st.st_ctim.tv_nsec};
    if (id.first != 0 && id != g_dockSockId) {
        if (g_dockSockId.first != 0) {
            size_t n = 0;
            for (auto& r : g_minimized)
                if (const auto w = r.win.lock()) {
                    sendWaverunner(minAddLine(r, w));
                    ++n;
                }
            trace("dock restarted (socket %llu/%lld -> %llu/%lld): replayed %zu minimized", (unsigned long long)g_dockSockId.first, (long long)g_dockSockId.second,
                  (unsigned long long)id.first, (long long)id.second, n);
        }
        g_dockSockId = id;
    }
    self->updateTimeout(std::chrono::milliseconds(1000));
}

// --- Overview → topbar (waverunner draws the bar over the overview) --------
// The current-task pill follows the POINTER while we own the screen: it
// shows the hovered thumbnail's title, plus the live size while a thumbnail
// is being resized. Both are fire-and-forget verbs; the resize stream is
// throttled because it rides pointer motion (one socket write per motion
// event would be one detached thread per event).
static std::string                                 g_sentHoverLine;
static bool                                        g_sentHoverValid = false;
static std::string                                 g_sentSize;
static std::chrono::steady_clock::time_point       g_sizeSentAt{};
static constexpr std::chrono::milliseconds         SIZE_SEND_EVERY{50};

static void sendOverviewHover(PHLWINDOW w) {
    // The ADDRESS rides in front of the title. The pill only ever needed the
    // words, but the daemon needs to know which window they belong to: entering
    // the stage from the map stages the one under the pointer, and by then the
    // map is closing and there is nothing left to ask.
    const std::string payload =
        w ? std::format("0x{:x} {}", (uintptr_t)w.get(), w->m_title) : std::string{};
    if (g_sentHoverValid && payload == g_sentHoverLine)
        return;
    g_sentHoverLine  = payload;
    g_sentHoverValid = true;
    // Titles can hold anything except our line terminator; strip newlines.
    std::string line = "overview-hover " + payload;
    for (auto& c : line)
        if (c == '\n' || c == '\r')
            c = ' ';
    line += '\n';
    sendWaverunner(std::move(line));
}

// `w == nullptr` ends the readout.
static void sendOverviewSize(PHLWINDOW w, bool force) {
    std::string size;
    if (w) {
        const auto s = w->m_realSize->goal();
        size = std::format("{}x{}", (int)s.x, (int)s.y);
    }
    if (size == g_sentSize)
        return;
    const auto now = std::chrono::steady_clock::now();
    if (!force && !size.empty() && now - g_sizeSentAt < SIZE_SEND_EVERY)
        return; // throttle the motion-driven stream
    g_sentSize   = size;
    g_sizeSentAt = now;
    sendWaverunner(size.empty() ? std::string("overview-resize\n") : "overview-resize " + size + "\n");
}

// Opening/closing forgets what the pill was last told, so the next hover
// always re-sends (the daemon drops both overrides when the overview ends).
static void resetOverviewPill() {
    g_sentHoverValid = false;
    g_sentHoverLine.clear();
    g_sentSize.clear();
}

// --- Interaction watch (feeds waverunner's focus-cycle frecency) ------------
// One "interacted" per window-visit: the FIRST key/click/scroll the user aims
// at the focused window tells the daemon "this window is being used" — it
// commits an in-flight focus walk and earns the window its usage point.
// Super-chords never count (they're binds — the Super+Tab that drives the
// cycle must not commit it), and clicks/scrolls only count with the cursor
// inside the focused window's box (a click on the topbar pill is the cycle
// itself, not window use). Keyboard counts wherever the pointer rests —
// typing with the mouse parked on the pill is still working in the window.
static const void* g_interactEpisode = nullptr; // focused window the last notify was for
static bool        g_interactSent = false;

static void noteInteraction(bool pointer) {
    const auto w = Desktop::focusState()->window();
    if (!w) {
        // A SCREEN WITH NO WINDOW (Super+` walks the screens and commits on
        // use, 2026-11-15): a key, a click or a scroll there is still the
        // owner using that screen. Once per visit of the screen, as for a
        // window; the daemon reads it as the screen's, with no window to
        // credit (v2.37).
        const auto mon = Desktop::focusState()->monitor();
        if (!mon)
            return;
        if (pointer && g_pCompositor->getMonitorFromCursor() != mon)
            return; // aimed at another screen
        if (mon.get() != g_interactEpisode) {
            g_interactEpisode = mon.get();
            g_interactSent    = false;
        }
        if (g_interactSent)
            return;
        g_interactSent = true;
        sendWaverunner("interacted\n");
        return;
    }
    if (pointer) {
        const auto c = g_pInputManager->getMouseCoordsInternal();
        const auto p = w->m_realPosition->value();
        const auto s = w->m_realSize->value();
        if (c.x < p.x || c.y < p.y || c.x > p.x + s.x || c.y > p.y + s.y)
            return; // aimed at a layer or another window, not this one
    }
    if (w.get() != g_interactEpisode) {
        g_interactEpisode = w.get();
        g_interactSent    = false;
    }
    if (g_interactSent)
        return;
    g_interactSent = true;
    sendWaverunner("interacted\n");
}

// Whether block `base`'s half `half` (0 = workspaces 1-9, 1 = 10-18) holds a
// window, whichever screen its workspaces are on, shown or not.
static bool blockHalfHasWindows(int64_t base, int half) {
    for (const auto& w : g_pCompositor->m_windows) {
        if (!w || !w->m_isMapped || w->isHidden())
            continue;
        const int64_t i = w->workspaceID() - base - 1 - (int64_t)half * 9;
        if (i >= 0 && i < 9)
            return true;
    }
    return false;
}

// THE TOUR's next place (see `g_toured`): the first not yet shown this visit
// that holds a window, in the order the hand would go: this page's other half
// first, then the pages of the screens beside, rightward as they stand (round
// to the left end), each top half first. False when none is left: the press
// closes.
static bool tourNext() {
    const int n  = (int)g_pages.size();
    const int at = std::max(0, pageIndex(g_base));
    for (int k = 0; k < std::max(n, 1); ++k) {
        const int64_t base = n ? g_pages[(at + k) % n].base : g_base;
        for (int half = 0; half < pageCount(); ++half)
            if (!toured(base, half) && blockHalfHasWindows(base, half)) {
                trace("tour -> page %lld half %d", (long long)base, half);
                turnPage(base, half);
                return true;
            }
    }
    return false;
}

// Close unconditionally (Escape's path — no touring).
// Put the close on its curve. The zoom flies into `g_zoomTile`, so whatever that
// tile's snapshot holds is what the user watches grow to fill the screen.
static void beginCloseZoom() {
    // From exactly the current POSITION (the open's cut and the close's differ,
    // so the progress is remapped): a close mid-open turns around where it
    // stands. The layout blend rides along with the zoom. The daemon is told
    // OFF when the close has LANDED (the disengage in onRender), never now —
    // the dock popping back mid-animation was part of the "still aggressive"
    // (the spread always had this right: off on touchdown).
    if (g_animTarget >= 0.5f)
        g_anim = 1.0f - invSpringCurve(1.0f - springOpen(g_anim));
    // The layout blend turns around from the position IT shows too (a close
    // mid-open: the reveal may be half-way — jumping it to the collage first
    // popped the minis).
    g_landAnim    = 1.0f - invSpringCurve(1.0f - springOpen(g_openBlend));
    g_closeLinger = 2;
    g_animTarget  = 0.0f;
    g_animLastT   = Time::steadyNow();
    damageAll();
}

// The stage's way back: a SHORT zoom, and nothing else.
//
// The instant cut it replaced (`snapCloseNow`, dropped at the graduation; history
// in ccca877) was right in substance — no flicker, no mismatch, no workspace
// step — and wrong in manner: *"too aggressive… too snappy… i click a window, on
// overview, it jumps in front… is good, but too fast"* (Max, 2026-09-17). This is
// that same arrival, given time to be seen.
//
// Motion is only safe here because of what now happens FIRST: `luaStageReady`
// re-photographs the zoom tile, so this flies into a picture of the STAGE. Every
// earlier animated attempt flew out of the bare workspace, which is what made
// them all read the same — the journey itself was the workspace step.
//
// No landing glide (`g_landAnim = 0`): that second act walks a tile's windows
// home from their collage arrangement, and the stage is one window already at
// home, so it would add a third of a second of nothing.
static void beginStageCloseZoom() {
    if (g_animTarget >= 0.5f)
        g_anim = 1.0f - invSpringCurve(1.0f - springOpen(g_anim));
    g_landAnim    = 0.0f;
    g_closeLinger = 5; // must outlast one round trip: the real dim lands under these
    g_animTarget  = 0.0f;
    g_animLastT   = Time::steadyNow();
    damageAll();
}

// Begin closing — and over Golem's STAGE, hold, then arrive (see `beginStageCloseZoom`).
//
// Max, 2026-09-17: *"i want it to go from overview direct to stage. no workspace
// step."* The map lifts the stage's concealment while it is up, so any zoom home
// flies into a picture of the BARE WORKSPACE and the stage can only arrive at the
// end of it. Three shapes of that were tried and all three were the same to him —
// rebuild behind the animation, hold-then-fly, morph mid-flight — because they
// all kept a journey whose start is the workspace. *"the coming back to stage is
// so bad that i dont care about the overview open."*
//
// So over the stage there is no journey: the map holds, unchanged, while
// waverunner rebuilds the stage (`stage-resume`), and its answer (`stage_ready`,
// ~60ms) CUTS to it. One frame the grid, the next the stage.
//
// Nothing animates here, so nothing can disagree at the hand-off, and nothing
// changes under the pointer before it (the held map keeps the picture it had —
// the re-photograph happens in the same breath as the cut).
//
// Call it with the pick's focus already applied: waverunner stages whatever the
// map left focused.
static void startClose() {
    // Every close comes through here, outside a frame: no gesture may ride
    // a close (closeOverview and jumpTo cancel first; this is the net).
    if (g_dragReal || g_resizing || g_dragWin.lock() || g_pressTile >= 0) {
        trace("close CANCELS a gesture in flight (dragReal=%d resizing=%d pressTile=%d)", (int)g_dragReal, (int)g_resizing, g_pressTile);
        cancelGesture();
    }
    // The close zooms into the workspace this screen shows, so that page has
    // to be the one up: after turning to another page and leaving without a
    // pick, or after picking on another connected screen's page (the pick
    // shows on THAT screen; this one stays as it was).
    if (const auto d = g_captureMon.lock()) {
        const int64_t here = blockOf(d->activeWorkspaceID());
        if (here != g_base || ovLay() != d)
            showPage(here, true);
    }
    seatOwed(); // floats carried to another workspace take their own place now, under the map
    repinAfterMap(true); // …and what the map unpinned is pinned again
    if (stagedOn(g_captureMon.lock())) {
        g_stageClosePending = true;
        g_stageCloseAt      = Time::steadyNow();
        tellStageResume();
        // NOT held. Holding let the map sit at full grid while waverunner worked,
        // and both of the things that then changed the picture were visible as a
        // rebuild: the live timer re-capturing every 150ms, and our own
        // re-photograph popping the tile from six windows to one BEFORE any
        // motion. Flying immediately means the picture only ever changes while
        // it is already moving — and while it moves, the live timer holds off by
        // itself (it never captures mid-animation).
        beginStageCloseZoom();
        return;
    }
    beginCloseZoom();
}

// A gesture in flight is cancelled — the held window back where it came
// from (a live commit undone, the screens reshown), a live resize settled,
// no drag left dangling in the compositor — before the map closes or jumps.
// Escape always did this; a JUMP while a window was held (a digit, Super+N
// = bring(), with the window over the gap between two desks, where it sits
// in a real compositor drag) closed the map without it: the window stayed
// parked at -20000,-20000 and g_dragReal stayed set, so no drag could ever
// begin again until the plugin was reloaded (found 2026-11-18, hunting the
// family of v2.38's ghost drag).
static void cancelGesture() {
    endRealResize();   // sizes applied live are final; just settle
    resetEdgeCursor(); // the desktop must not inherit a resize pointer
    restoreOriginal(); // never leave a real drag dangling; a commit is undone (and the screens reshown)
    g_dragWin.reset();
    g_dragMoved  = false;
    g_dragCarry  = {};
    g_pressTile     = -1;    // a press on record would outlive a reopen mid-close
    g_buttonHeld    = false; // …and its release, if it comes, is not ours
    g_extraPresses  = 0;
}

static void closeOverview() {
    if (g_animTarget < 0.5f)
        return;
    // Closed before the zoom ever settled (Escape on the way in): drop the
    // warp we still owe and give the pointer back. Nothing may leave this
    // function with a hidden cursor.
    g_warpPending  = false;
    g_shapeWantSet = false; // no dwelled shape may land after the close
    g_warpWin.reset();
    endWarpHide();
    cancelGesture();
    // Escape / gesture / toggle: nothing was picked, so the stage comes back on
    // whatever is focused — which is where it already was.
    startClose();
}

// Whether Golem's STAGE owns the screen — waverunner sets it over
// `hl.plugin.waveview.set_stage(...)` as it enters and leaves.
//
// It no longer bars the overview: Max asked for the map to be reachable from
// inside the stage (2026-09-12), so `toggle()` is open to every route again and
// this flag only says who owns the TRACKPAD — the deck's border takes the
// horizontal swipes while the stage is up, and the workspace swipe must not run
// underneath it. (Defined with the spread globals near the top — the spread
// refuses to open over the stage.)

// THE GAME'S SCREEN (2026-12-10, Max playing Counter-Strike 2 on his TCL: the
// overview opened over the game six times, and each time the game lost the
// pointer). waverunner says which screen a game fills — its boost's judging,
// `hl.plugin.waveview.game("DP-1")`, "" when none — and on that screen nothing
// opens over it: no swipe (the desks' or the overview's), no Super+R, no
// Mission Control key, no spread. Super+F11 (Game Mode) is the way out. What
// is already open still closes.
static std::string g_gameScreen;
static bool        g_gameSwipe = false; // this swipe began on the game's screen: ignored whole
static bool        gameHere() {
    if (g_gameScreen.empty())
        return false;
    const auto m = g_pCompositor->getMonitorFromCursor();
    return m && m->m_name == g_gameScreen;
}
// Something of ours is UP (open, not on its way out): a key or a swipe then
// closes or steps it as before. Closed — or closing: the overview stays
// g_active through its whole closing zoom — nothing opens over a game (review
// of 2.48: Super+R pressed during the close turned it round over the game).
static bool oursUp() {
    return (g_active && g_animTarget >= 0.5f) || (g_spreadActive && g_spreadTarget >= 0.5f);
}

static void toggle() {
    if (sessionLocked())
        return;
    // A game fills this screen: nothing opens over it (see gameHere).
    if (!oursUp() && gameHere()) {
        trace("toggle: a game has %s; nothing opens over it", g_gameScreen.c_str());
        return;
    }
    // The key (and the second swipe) names its destination: the overview.
    // A spread on screen folds instantly underneath it — the overview's
    // open-zoom starts from the current workspace anyway, so the hand-off
    // reads as one continued zoom-out. The daemon is NOT told off here: the
    // overview's own overview-on keeps the conceal seamless.
    // Escalating from a live spread: its act 1 is already on screen — the
    // overview must pick the arrangement up where it stands, not re-pile the
    // windows and spread them a second time (the pop at the second swipe).
    // (The spread and act 1 ride different cuts of the spring: hand over the
    // POSITION, mapped onto act 1's cut.)
    if (!g_active && !g_spreadActive)
        syncEasySpring(); // only from rest: never re-cut the curves under a motion in flight
    const float spreadWas = !(g_spreadActive && g_spreadTarget >= 0.5f)
        ? 0.0f
        : invSpringCurve(springCurve(g_spreadAnim, g_springTableSpread), g_springTableOpen);
    if (g_spreadActive) {
        snapCloseSpread(false);
        freeSpreadCards(); // the map allocates its own solos for these windows; the cards would idle until its close
    }
    const bool opening = g_animTarget < 0.5f; // currently closed/closing -> open
    // THE TOUR: pressed while open, the next place holding windows this
    // visit has not shown (this page's other half, then the screens beside)
    // instead of closing. Closes when none is left. See `g_toured`.
    if (!opening && tourNext())
        return;
    if (!opening) {
        closeOverview(); // one close path: drag/resize/cursor cleanup included
        return;
    }
    // Reopened (perhaps mid-close, before DISENGAGE): a press of the last
    // visit whose release went elsewhere is not on record any more — left
    // there, every later press read as a SECOND press and was swallowed.
    if (!g_dragReal && !g_resizing) {
        g_pressTile     = -1;
        g_buttonHeld    = false;
        g_extraPresses  = 0;
    }
    // Reopened mid-close: pick the zoom up from the POSITION it shows, mapped
    // onto the open's cut, so it turns around in place.
    float openBlendFrom = 0.0f;
    if (g_animTarget < 0.5f) { // …and so does the layout blend: the minis stay where they are, no pop to the pile
        g_anim        = invSpringCurve(springToward0(g_anim), g_springTableOpen);
        openBlendFrom = invSpringCurve(springToward0(g_landAnim), g_springTableOpen);
    }
    g_landAnim        = 0.0f; // an open never lands; a stale glide must not hold the close condition
    // (Over the stage only when the map opens on its screen: under the pointer.)
    const bool overStage = stagedOn(g_pCompositor->getMonitorFromCursor());
    g_openedFromStage    = overStage; // held until the next open
    g_openBlend       = std::max(spreadWas, openBlendFrom); // the reveal starts from bunched — or from the spread / the blend on screen
    g_openFromSpread = spreadWas > 0.0f;
    g_ovPick.reset();
    g_ovWasSettled = g_ovChasing = false;
    for (auto& cw : g_wins)
        cw.blurPrev = CBox{}; // no smear from a previous visit's last frame
    g_openHold       = overStage;          // the stage's real picture is still to come (`luaRecapture`)
    g_openHoldAt     = Time::steadyNow();
    g_stageDimPaint = false;
    g_stageDimAsk   = false;
    g_closeLinger = 0;
    g_freePending = false; // reopened before the deferred free: the captures are live again
    g_animTarget  = 1.0f;
    notifyWaverunner(true);
    g_animLastT  = Time::steadyNow();
    {
        g_active         = true;
        unpinForMap(); // see `g_mapUnpinned`
        const auto m     = g_pCompositor->getMonitorFromCursor();
        g_captureMon     = m; // the overview's screen, for this whole visit
        g_layMon.reset();     // …on its own page: the workspace it shows is in it
        g_base           = m ? blockOf(m->activeWorkspaceID()) : 0; // a gone screen's workspace shown here opens ITS page
        computePages(m);
        g_pageShownAt = {}; // no page fade on open: the zoom is the entrance
        g_sideAcc     = 0.0;
        const int  at    = tileFor(m ? m->activeWorkspaceID() : -1);
        g_zoomTile       = at >= 0 ? at : 0;
        // Open on the page holding the active workspace, already settled
        // (no flip animation on open — the zoom pivots on-screen).
        g_page       = g_zoomTile / 9;
        g_scroll     = g_scrollTarget = m ? g_page * pageStep(m) : 0.0;
        g_scrollFrom = g_scroll;
        g_scrollProg = 1.0f; // open lands settled — no flip animation
        g_toured.clear();
        g_origShown.clear(); // nothing held: nothing to give back
        noteToured(); // the place it opens on is shown
        g_dragCarry = {};
        g_edgeHold  = EDGE_NONE;
        // Remember where we were called from; the warp itself happens on the
        // first settled frame, once that window has a drawn box.
        // "The window I'm calling it from" is the one under the POINTER, not
        // the one holding keyboard focus. This desktop runs follow_mouse = 2,
        // where focus moves only on CLICK — so the focused window is merely
        // the last one clicked, often a different window, sometimes a
        // different workspace, and the warp dutifully went there. Every
        // landing in the trace was mechanically perfect and humanly wrong
        // (Max, 2026-09-03: "well.. its not working"). Keyboard focus is only
        // the fallback for a pointer over nothing (the void, a layer).
        const auto underPtr = g_pCompositor->vectorToWindowUnified(
            g_pInputManager->getMouseCoordsInternal(),
            Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS | Desktop::View::ALLOW_FLOATING);
        g_warpWin        = underPtr ? underPtr : Desktop::focusState()->window();
        g_warpPending    = g_warpWin.lock() != nullptr;
        g_warpFromCursor = g_pInputManager->getMouseCoordsInternal();
        // The one silent way to get no warp at all is opening with nothing
        // under the pointer AND nothing focused — name it in the log so "it
        // didn't move" is always attributable.
        trace("open: warp %s via %s (swipeLive=%d)",
              g_warpPending ? "armed" : "SKIPPED - no window",
              underPtr ? "pointer" : "focus fallback", (int)g_swipeLive);
        captureWorkspaces(m); // snapshot on open, outside the render pass
        // The pointer must exist over the overview: the capture's workspace
        // juggling can leave the cursor surfaceless (shouldRenderCursor
        // needs one), and the motion-cancel delays the natural re-arm —
        // "overview opens sometimes with no pointer". Unhide and pin the
        // default arrow for the overview's lifetime.
        cursorOutsideFrame([] { g_pHyprRenderer->setCursorHidden(false); });
        // Through the one owner, forced: the overview is taking the pointer
        // over, and whatever shape the desktop had on it (a resize arrow from
        // a window edge, a client's caret) is not ours and must not survive
        // into the grid.
        setOverviewCursor(nullptr, /*force=*/true);
        // …and then hide it again for exactly as long as it is being moved, so
        // the relocation is never seen. Ordered after the unhide above on
        // purpose: that call is what guarantees there IS a cursor to show when
        // `endWarpHide` runs.
        if (g_warpPending) {
            g_warpHidCursor = true;
            cursorOutsideFrame([] { g_pHyprRenderer->setCursorHidden(true); });
        }
        if (g_liveTimer)
            g_liveTimer->updateTimeout(REFRESH_MS);
    }
    damageAll();
}

static bool g_cardAway = false; // this swipe sent waverunner's card away (see onSwipeBegin)
// THE DESK SWIPE is ours (see it, with SHARED DESKS): these drive it.
extern bool   g_ownSwipe;
static void   deskSwipeBegin();
static void   deskSwipeUpdate(double delta);
static void   deskSwipeEnd();
static bool   g_deskSwiping = false; // this gesture is walking the desks
static bool   g_deskClaimed = false; // …for good (no swipe up can take it back)
static double g_deskTravel  = 0.0;   // its sideways travel (the fingers')
static bool   ownsSwipe(int fingers) {
    return g_ownSwipe && (fingers == 3 || fingers == 4);
}

// A trackpad swipe begins: remember the finger count and reset the accumulator.
// While the overview is open the whole gesture stream is consumed so the
// compositor's workspace-swipe never engages underneath (a sideways 3/4-finger
// swipe would drag the real workspaces behind the overview).
static void onSwipeBegin(IPointer::SSwipeBeginEvent e, Event::SCallbackInfo& info) {
    if (sessionLocked()) { // the lock screen's input (see `sessionLocked`)
        if (g_active || g_spreadActive)
            foldForLock();
        return;
    }
    // A game fills this screen: the whole gesture is nobody's — not the
    // overview's, not the desks', not Hyprland's (see gameHere).
    g_gameSwipe = (e.fingers == 3 || e.fingers == 4) && !oursUp() && gameHere();
    if (g_gameSwipe) {
        info.cancelled = true;
        // (Nothing of an earlier gesture is left standing for this one.)
        g_swipeFingers   = e.fingers;
        g_swipeAcc       = Vector2D(0.0, 0.0);
        g_swipeFired     = false;
        g_swipeLive      = false;
        g_stageGesture   = false;
        g_stageSwipe     = false;
        g_stageSwipeDx   = 0.0;
        g_stageSwipeSent = 0.0;
        trace("SWIPE begin f=%d on %s, a game's: ignored", (int)e.fingers, g_gameScreen.c_str());
        return;
    }
    g_swipeFingers = e.fingers;
    g_swipeAcc     = Vector2D(0.0, 0.0);
    g_swipeFired   = false;
    g_swipeLive    = true; // motion until the fingers leave belongs to the gesture
    // STAGE mode eats every swipe, in BOTH axes. Vertical would open the
    // overview from here; horizontal is passed through untouched below and the
    // compositor's own `hl.gesture` turns it into a workspace change — and that
    // gesture cannot be unregistered from Lua at all (no unregister exists,
    // re-registering is refused, `action = "none"` is rejected). Consuming it
    // here is the only place either can actually be stopped.
    // The stage's own gesture: 3 or 4 fingers, the same counts the config gives
    // the workspace swipe, so the hand does what it already knew — it just
    // travels the deck instead of the workspaces while the stage is up.
    // (The stage's own screen only: a swipe on another screen is that screen's.)
    g_stageGesture   = stagedOn(g_pCompositor->getMonitorFromCursor());
    g_stageSwipe     = g_stageGesture && (e.fingers == 3 || e.fingers == 4);
    g_stageSwipeDx   = 0.0;
    g_stageSwipeSent = 0.0;
    if (g_active || g_stageGesture || g_spreadActive || ownsSwipe(e.fingers))
        info.cancelled = true; // (ours: Hyprland's own workspace swipe never starts)
    g_deskSwiping = false;
    g_deskTravel  = 0.0;
    // Out on the desktop a 3/4-finger swipe is about to slide the workspaces
    // (or open the overview): waverunner's card, which is a layer and would
    // stay put over the sliding windows, goes away at once (Max, 2026-10-08:
    // *"i want the card to hide instantly when i swipe through workspaces"*)
    // and comes back when the fingers have left and the slide has settled.
    g_cardAway = !g_active && !g_stageGesture && !g_spreadActive && (e.fingers == 3 || e.fingers == 4);
    if (g_cardAway)
        sendWaverunner("card away\n");
    trace("SWIPE begin f=%d active=%d spread=%d stage=%d consumed=%d", (int)e.fingers, (int)g_active, (int)g_spreadActive,
          (int)g_stageMode, (int)info.cancelled);
}

// Whether a swipe has travelled far enough, vertically enough, to mean it. Every
// vertical gesture asks the same question, so they ask it here.
static bool decisiveVertical() {
    return std::abs(g_swipeAcc.y) >= SWIPE_TRIGGER && std::abs(g_swipeAcc.y) > std::abs(g_swipeAcc.x);
}

// Sideways travel that hands the whole gesture to whatever owns horizontal —
// the compositor's workspace swipe out on the desktop, the deck's border while
// staged.
//
// Well under SWIPE_TRIGGER, because the compositor starts sliding the
// workspaces on the first few millimetres: by the time this much has gone by
// the user is watching a slide, and lifting the fingers afterwards is the hand
// coming off the pad, not a new instruction. Without it a swipe that went
// sideways and then up opened the stage *mid-slide*, halfway between two
// workspaces (Max, 2026-09-12).
static constexpr double SWIPE_CLAIM_X = 40.0;

// Whether this gesture has already been claimed by its horizontal owner.
// Our own desk swipe takes the gesture at this much sideways travel: the
// desks move from the first millimetres, as Hyprland's do.
static constexpr double DESK_SWIPE_CLAIM = 5.0; // (Hyprland's own: the axis is read at 5 px of travel)
static bool claimedSideways() {
    return std::abs(g_swipeAcc.x) >= SWIPE_CLAIM_X && std::abs(g_swipeAcc.x) > std::abs(g_swipeAcc.y);
}

// Accumulate the swipe; act once per gesture on a decisive vertical move.
// libinput reports fingers-up as negative dy.
//
// It is the FINGER COUNT that says which room you are asking for, and UP that
// asks for it (Max, 2026-09-12 — the direction carried both at first, and the
// count reads better: two places, two hands, one motion):
//
//   3 UP    — the overview. Same ladder as Super+R: open, tour every place
//             holding windows (this page's other half, the screens beside),
//             close.
//   3 DOWN  — out of the overview (its long-standing Escape). Nothing when it
//             is not up.
//   4 UP    — Golem's STAGE. Also the way back out of it, and it works from
//             inside the overview too — the daemon shuts that on its way in.
//   4 DOWN  — out of the stage. Nothing when it is not up.
//
// So each room is opened by a count and left by the same count, with down as
// the extra "out" for whichever one you are in.
//
// A gesture that went SIDEWAYS first belongs to whoever owns that axis and is
// latched away from all of this — see [`claimedSideways`].
static void onSwipeUpdate(IPointer::SSwipeUpdateEvent e, Event::SCallbackInfo& info) {
    if (sessionLocked()) { // the lock screen's input (see `sessionLocked`)
        if (g_active || g_spreadActive)
            foldForLock();
        return;
    }
    if (g_gameSwipe) {
        info.cancelled = true;
        return;
    }
    if (g_active || g_spreadActive)
        info.cancelled = true; // overview/spread owns the trackpad while open
    // The stage owns the trackpad — but only while it is the thing on screen.
    // With the overview open OVER it, the map owns the gestures and they run the
    // ordinary path below (which is where its own ladder and Escape live).
    if (g_stageGesture && !g_active) {
        info.cancelled = true; // no workspace swipe underneath the stage
        g_swipeAcc += e.delta;
        // A gesture is one axis or the other, and the first one to be decisive
        // takes it. Sideways first means the deck has it: the border is already
        // walking, and lifting the fingers away at the end must not also throw
        // you out of the mode.
        if (!g_swipeFired && claimedSideways())
            g_swipeFired = true; // the deck's, for the rest of this gesture
        // Vertical first wins outright and takes the gesture OFF the deck, so a
        // swipe out of the mode cannot leave a half-finished tile selection
        // behind it.
        if (!g_swipeFired && decisiveVertical()) {
            g_swipeFired = true;
            g_stageSwipe = false;
            // FOUR fingers leave, either direction: the count that opened the
            // stage is the count that closes it, and down is the extra way out.
            // THREE still means the overview, which now opens over the stage
            // rather than being refused — the map is how you find the task you
            // want to put on it. Down does nothing here: the overview is not up
            // (this branch only runs when it isn't), so there is nothing to
            // escape from.
            if (g_swipeFingers == 4)
                sendWaverunner("stage-toggle\n");
            else if (g_swipeAcc.y < 0.0)
                toggle(); // 3 up: the overview, over the stage
            return;
        }
        if (g_stageSwipe) {
            g_stageSwipeDx += e.delta.x;
            // The TOTAL is sent, never the step: messages go out on their own
            // threads, so one arriving late (or not at all) must not be able to
            // leave the border out of step with the fingers.
            if (std::abs(g_stageSwipeDx - g_stageSwipeSent) >= STAGE_SWIPE_GRAIN) {
                g_stageSwipeSent = g_stageSwipeDx;
                sendWaverunner(std::format("stage-swipe {:.1f}\n", g_stageSwipeDx));
            }
        }
        return;
    }
    bool vertical = false; // a desk swipe just given up for a swipe up or down
    if (ownsSwipe(g_swipeFingers)) {
        info.cancelled = true;
        // Walking the desks: the fingers' sideways travel, the way Hyprland
        // counts it (its `workspace_swipe_invert`, on by default: the desks
        // follow the fingers).
        static auto PSWIPEINV = CConfigValue<Config::INTEGER>("gestures:workspace_swipe_invert");
        if (g_deskSwiping) {
            g_swipeAcc += e.delta;
            g_deskTravel += e.delta.x;
            // A swipe UP that began a little sideways is still a swipe up, as
            // it always was (Hyprland's slide began at 5 px, yet the overview
            // opened when the travel turned out vertical): until the desks
            // have it for good (`claimedSideways`), a decisive vertical takes
            // the gesture back — the desks return at once.
            if (!g_deskClaimed && claimedSideways())
                g_deskClaimed = true;
            if (!g_deskClaimed && decisiveVertical()) {
                deskSwipeUpdate(0.0);
                deskSwipeEnd();
                g_deskSwiping = false;
                g_swipeFired  = false;
                vertical      = true; // (the travel is counted: straight to the decision below)
            } else {
                deskSwipeUpdate(*PSWIPEINV ? -g_deskTravel : g_deskTravel);
                return;
            }
        }
        if (!vertical && !g_swipeFired && !g_active && !g_spreadActive) {
            const Vector2D acc = g_swipeAcc + e.delta;
            if (std::abs(acc.x) >= DESK_SWIPE_CLAIM && std::abs(acc.x) > std::abs(acc.y)) {
                g_swipeAcc    = acc;
                g_swipeFired  = true; // this gesture's one decision: the desks
                g_deskSwiping = true;
                g_deskClaimed = false;
                g_deskTravel  = acc.x;
                deskSwipeBegin();
                deskSwipeUpdate(*PSWIPEINV ? -g_deskTravel : g_deskTravel);
                return;
            }
        }
    }
    if ((g_swipeFingers != 3 && g_swipeFingers != 4) || g_swipeFired)
        return;
    if (!vertical)
        g_swipeAcc += e.delta;
    // The workspace swipe has it: the compositor is already sliding, and this
    // gesture is theirs to finish. Latched — NOT consumed, since they still need
    // the events — so a lift at the end cannot open the stage halfway between
    // two workspaces. (Only when the swipe was handed back to Hyprland: ours
    // is claimed above, from its first millimetres.)
    if (!vertical && claimedSideways()) {
        g_swipeFired = true;
        return;
    }
    if (!decisiveVertical())
        return; // not yet decisive, or dominantly horizontal

    const bool up    = g_swipeAcc.y < 0.0;
    bool       acted = true;
    if (g_swipeFingers == 3) {
        if (up) {
            // The reveal ladder, bottom rung first: on a workspace hiding
            // windows the first UP spreads THEM (level 1); the next UP —
            // toggle() folds the spread on its way — escalates to the
            // overview (level 2). Nothing hidden here → straight to the
            // overview, exactly as before the spread existed.
            if (!g_active && !g_spreadActive && g_animTarget < 0.5f) {
                const auto mm = g_pCompositor->getMonitorFromCursor();
                if (wsNeedsSpread(mm)) {
                    openSpread(mm);
                } else
                    toggle();
            } else
                toggle(); // the ladder above the rung (spread → overview → tour → close)
        } else if (g_spreadActive && !g_active)
            closeSpread(); // down in the spread: home, untouched
        else if (g_animTarget >= 0.5f)
            closeOverview(); // down, with the overview showing: Escape out of it
        else
            acted = false; // down on a bare desktop: nothing to leave
    } else if (up) {
        // Four up is the stage wherever you are. From inside the overview it
        // still means the stage — the daemon closes that on its way in.
        sendWaverunner("stage-toggle\n");
    } else {
        acted = false; // four down with no stage up: nothing to leave
    }
    // Latched either way: one gesture makes one decision, so a hand that drifts
    // back the other way mid-swipe cannot fire the opposite one behind it.
    g_swipeFired = true;
    if (acted)
        info.cancelled = true; // consume so no built-in gesture also reacts
}

static void onSwipeEnd(IPointer::SSwipeEndEvent, Event::SCallbackInfo& info) {
    if (sessionLocked()) { // the lock screen's input (see `sessionLocked`)
        if (g_active || g_spreadActive)
            foldForLock();
        return;
    }
    if (g_gameSwipe) {
        g_gameSwipe   = false;
        info.cancelled = true;
        return;
    }
    if (g_active || g_stageGesture || g_spreadActive || ownsSwipe(g_swipeFingers))
        info.cancelled = true;
    if (g_deskSwiping) {
        g_deskSwiping = false;
        deskSwipeEnd();
    }
    trace("SWIPE end f=%d acc=(%.0f,%.0f) fired=%d active=%d spread=%d stage=%d stageSwipe=%d consumed=%d", g_swipeFingers,
          g_swipeAcc.x, g_swipeAcc.y, (int)g_swipeFired, (int)g_active, (int)g_spreadActive, (int)g_stageMode, (int)g_stageSwipe,
          (int)info.cancelled);
    // The fingers left: waverunner stages whatever the border reached. The final
    // travel rides along, so this message alone decides where that is.
    if (g_stageSwipe) {
        sendWaverunner(std::format("stage-swipe-end {:.1f}\n", g_stageSwipeDx));
        g_stageSwipe = false;
    }
    if (g_cardAway) {
        sendWaverunner("card back\n");
        g_cardAway = false;
    }
    g_swipeFingers = 0;
    g_swipeFired   = false;
    g_swipeLive    = false;
    g_swipeEndAt   = Time::steadyNow(); // the settle grace runs from here
}

// ---- SHARED DESKS -----------------------------------------------------------
// Max, 2026-11-12: *"if im on a screen and on that screen i call the overview,
// go to another page or another screen and click on a window, that WS is called
// to the current screen … so from the overview i always land on the WS i
// click"*. Desks keep their PAGE (the block a screen's rules gave them) but
// any screen can show any desk: picking one BRINGS IT HERE. If another screen
// was showing it, that screen goes ONE DESK FURTHER, away from this one (the
// screens stand side by side on the page's strip of desks; they never show
// the same desk).
//
// Hyprland binds a desk to its rule's screen and sends every desk home when
// ANY screen connects (`ensureWorkspacesOnAssignedMonitors`), so where the
// user PUT a desk is remembered here (`g_deskPut`, by screen key) and given
// back after a connect (`restoreDesks`). A desk that only left because its
// screen went away is in no record: it goes home by Hyprland's own rule.
static std::unordered_map<int64_t, std::string> g_deskPut; // desk -> the screen it was put on (when not its rule's)
static void noteDeskPut(int64_t id, PHLMONITOR on) {
    if (!on)
        return;
    const auto key   = screenRuleKey(on);
    const auto bound = Config::workspaceRuleMgr()->getBoundMonitorStringForWS(std::to_string(id));
    // A desk no rule binds to a screen (one grid for every screen, 2026-12-05)
    // has no home to be sent back to, so there is nothing to give back: a
    // record would only move it, on a connect, off a screen showing it now.
    if (bound.empty() || bound == key)
        g_deskPut.erase(id);
    else
        g_deskPut[id] = key;
}
// Whether a screen other than `a` and `b` is showing desk `id`.
static bool shownElsewhere(int64_t id, PHLMONITOR a, PHLMONITOR b) {
    for (const auto& mon : g_pCompositor->m_monitors)
        if (mon && mon->m_enabled && mon != a && mon != b && mon->activeWorkspaceID() == id)
            return true;
    return false;
}
// A FLOAT LOOKS THE SAME ON EVERY SCREEN (Max, 2026-11-13: "we want the
// windows to look the same position and size on different screens"). The
// screens differ in size and scale, so a float brought to another screen
// takes the same SHARE of it: the same fraction across, the same fraction
// down, the same fraction of its width and height (a window that filled the
// laptop fills the TV; one moved or resized on the TV comes back to the
// laptop moved and resized the same). A first cut remembered a rectangle per
// screen instead: a change made on one screen never reached the other, and
// an old bad spot came back for ever.
//
// Only the round trip is remembered, so that there and back is exact (shares
// round, and a terminal snaps its size to whole cells): a float that comes
// back untouched gets the very rectangle it left with.
struct SFloatTrip {
    PHLWINDOWREF win;
    std::string  home, away; // screen keys: where it came from, where it was put
    CBox         atHome;     // its box on `home`, relative to that screen's usable corner
    CBox         atAway;     // the box it was given on `away`, likewise
};
static std::vector<SFloatTrip> g_floatTrips;
static SFloatTrip&             floatTrip(const PHLWINDOW& w) {
    std::erase_if(g_floatTrips, [](const SFloatTrip& f) { return f.win.expired(); });
    for (auto& f : g_floatTrips)
        if (f.win.lock() == w)
            return f;
    g_floatTrips.push_back({PHLWINDOWREF{w}, {}, {}, {}, {}});
    return g_floatTrips.back();
}
static bool movableFloat(const PHLWINDOW& w) {
    return w && w->m_isMapped && w->m_isFloating && !w->isFullscreen() && inLayoutSpace(w);
}
static CBox floatRel(const PHLWINDOW& w, const SUsable& u) {
    const Vector2D pos = w->m_realPosition->goal(), size = w->m_realSize->goal();
    return CBox{pos.x - u.x, pos.y - u.y, size.x, size.y};
}
// The box (global) float `w`, which stood at `rel` on screen `from`, takes on screen `to`.
// `remember`: note the trip (false for a size only asked about, while a window is being carried).
static CBox floatOnScreen(const PHLWINDOW& w, const CBox& rel, PHLMONITOR from, PHLMONITOR to, bool remember) {
    const SUsable     uf = usableArea(from), u = usableArea(to);
    const std::string keyFrom = screenRuleKey(from), keyTo = screenRuleKey(to);
    auto&             trip = floatTrip(w);
    // (untouched since it was put here: a cell of slack on the size, the client rounds it)
    const bool back = trip.away == keyFrom && trip.home == keyTo && std::abs(rel.x - trip.atAway.x) <= 2 && std::abs(rel.y - trip.atAway.y) <= 2 &&
        std::abs(rel.w - trip.atAway.w) <= 32 && std::abs(rel.h - trip.atAway.h) <= 32;
    CBox b;
    if (back)
        b = trip.atHome;
    else {
        const double sx = u.w / uf.w, sy = u.h / uf.h;
        b = CBox{std::round(rel.x * sx), std::round(rel.y * sy), std::round(rel.w * sx), std::round(rel.h * sy)};
    }
    // (never larger than the screen, never off it)
    b.w = std::clamp(b.w, 1.0, u.w);
    b.h = std::clamp(b.h, 1.0, u.h);
    b.x = std::clamp(b.x, 0.0, u.w - b.w);
    b.y = std::clamp(b.y, 0.0, u.h - b.h);
    if (remember) {
        trip.home   = keyFrom;
        trip.atHome = rel;
        trip.away   = keyTo;
        trip.atAway = b;
    }
    return CBox{u.x + b.x, u.y + b.y, b.w, b.h};
}
// Desk `ws` to screen `to`, its windows at rest there at once (no spring from
// the other screen's geometry: the pictures taken next must be the real thing).
static void deskToScreen(PHLWORKSPACE ws, PHLMONITOR to) {
    if (!ws || !to || ws->m_monitor.lock() == to)
        return;
    const auto from = ws->m_monitor.lock();
    // (before the move: Hyprland shifts the floats by the screens' offset)
    std::vector<std::pair<PHLWINDOW, CBox>> floats;
    if (from) {
        const SUsable uf = usableArea(from);
        for (const auto& w : g_pCompositor->m_windows)
            if (w && w->m_workspace == ws && movableFloat(w))
                floats.emplace_back(w, floatRel(w, uf));
    }
    g_pCompositor->moveWorkspaceToMonitor(ws, to, true);
    // Laid out for its new screen NOW, on show there or not (Hyprland lays a
    // hidden desk out only when it comes up: a desk sliding in under the
    // fingers would still be at the other screen's place and size).
    ws->m_space->recheckWorkArea();
    ws->m_space->recalculate();
    g_layoutManager->recalculateMonitor(to);
    for (const auto& [w, rel] : floats)
        if (w->m_workspace == ws && movableFloat(w))
            g_layoutManager->setTargetGeom(floatOnScreen(w, rel, from, to), w->layoutTarget());
    for (const auto& w : g_pCompositor->m_windows)
        if (w && w->m_isMapped && w->m_workspace == ws) {
            w->m_realPosition->warp();
            w->m_realSize->warp();
        }
    noteDeskPut(ws->m_id, to);
}
// The desk screen `from` goes to when `id`, which it shows, is taken by `to`:
// one further along the page, away from `to`; if the page ends there, the
// other way. -1: none free (every other desk of the page is on show).
static int64_t deskFurther(int64_t id, PHLMONITOR from, PHLMONITOR to) {
    const int64_t base = blockOf(id);
    const int     away = from->m_position.x >= to->m_position.x ? 1 : -1;
    for (const int dir : {away, -away})
        for (int64_t n = id + dir; n > base && n <= base + N_TILES; n += dir)
            if (!shownElsewhere(n, from, to))
                return n;
    return -1;
}
// Bring desk `id` to screen `to` and show it there. True when it is on show
// there afterwards.
static bool bringHere(int64_t id, PHLMONITOR to) {
    if (!to || id < 1)
        return false;
    // The stage's desk stays on the stage's screen: asked for from another
    // screen, the keyboard goes over to it there instead (as Hyprland's own
    // "go to that desk" does for a desk another screen shows).
    if (stageDesk(id) && to->m_name != g_stageMon) {
        trace("bring %lld: the stage's desk stays on %s", (long long)id, g_stageMon.c_str());
        if (const auto ws = g_pCompositor->getWorkspaceByID(id))
            if (const auto w = ws->getLastFocusedWindow())
                Desktop::focusState()->fullWindowFocus(w, Desktop::FOCUS_REASON_OTHER);
        return false;
    }
    auto ws = g_pCompositor->getWorkspaceByID(id);
    if (!ws)
        ws = g_pCompositor->createNewWorkspace(id, to->m_id); // (an unknown desk is made on its rule's screen)
    if (!ws)
        return false;
    const auto from = ws->m_monitor.lock();
    if (from && from != to) {
        const bool    shown   = from->m_activeWorkspace == ws;
        const int64_t further = shown ? deskFurther(id, from, to) : -1;
        const int64_t toWas   = to->activeWorkspaceID();
        trace("bring %lld: %s -> %s (shown=%d, %s goes on to %lld)", (long long)id, from->m_name.c_str(), to->m_name.c_str(), (int)shown,
              from->m_name.c_str(), (long long)further);
        deskToScreen(ws, to); // (a desk on show: Hyprland puts another of that screen's up meanwhile)
        if (to->m_activeWorkspace != ws)
            to->changeWorkspace(ws, false, true);
        if (shown && further >= 1) {
            auto nws = g_pCompositor->getWorkspaceByID(further);
            if (!nws)
                nws = g_pCompositor->createNewWorkspace(further, from->m_id);
            if (nws) {
                deskToScreen(nws, from); // (it may be the desk `to` just left)
                if (from->m_activeWorkspace != nws)
                    from->changeWorkspace(nws, false, true, true);
            }
        }
        (void)toWas;
        return to->m_activeWorkspace == ws;
    }
    if (to->m_activeWorkspace != ws)
        to->changeWorkspace(ws, false, true);
    return to->m_activeWorkspace == ws;
}
// The record, read back from how things stand (the plugin just loaded: a
// reload forgets it): a desk on a screen that is not its rule's, while its
// rule's screen is connected, can only have been put there.
static SP<CEventLoopTimer> g_seedTimer;
static void                seedDeskPut();
static void                onSeedTimer(SP<CEventLoopTimer>, void*) {
    seedDeskPut();
}
static void seedDeskPut() {
    for (const auto& ws : g_pCompositor->getWorkspaces()) {
        const auto on = ws ? ws->m_monitor.lock() : nullptr;
        if (!on || ws->m_isSpecialWorkspace || ws->m_id < 1)
            continue;
        const auto bound = Config::workspaceRuleMgr()->getBoundMonitorStringForWS(std::to_string(ws->m_id));
        trace("seed: desk %d on '%s', rule '%s' (connected %d)", (int)ws->m_id, screenRuleKey(on).c_str(), bound.c_str(), (int)screenConnected(bound));
        if (!bound.empty() && bound != screenRuleKey(on) && screenConnected(bound))
            g_deskPut[ws->m_id] = screenRuleKey(on);
    }
    trace("desks put elsewhere, as found: %zu", g_deskPut.size());
}
// After a screen connected (Hyprland has sent every desk to its rule's
// screen): the desks the user had put elsewhere go back where they were put.
static void restoreDesks() {
    for (auto it = g_deskPut.begin(); it != g_deskPut.end();) {
        const auto ws = g_pCompositor->getWorkspaceByID(it->first);
        if (!ws) { // emptied and gone: nothing is put anywhere
            it = g_deskPut.erase(it);
            continue;
        }
        PHLMONITOR want;
        for (const auto& mon : g_pCompositor->m_monitors)
            if (mon && mon->m_enabled && screenRuleKey(mon) == it->second)
                want = mon;
        if (want && ws->m_monitor.lock() != want) {
            trace("restore desk %lld -> %s", (long long)it->first, want->m_name.c_str());
            const auto key = it->second;
            g_pCompositor->moveWorkspaceToMonitor(ws, want, true);
            g_layoutManager->recalculateMonitor(want);
        }
        ++it;
    }
}

// ---- THE DESK SWIPE (SHARED DESKS) -------------------------------------------
// The 3/4-finger sideways swipe is the plugin's now. Hyprland's own cannot walk
// a page whose desks are another screen's by rule, or reach a desk another
// screen holds (its `r±1` skips both), so this is its swipe re-told with the
// page's rules — same distances, same thresholds, same offsets on the same
// workspace animation, so it feels the same:
//   • it walks the PAGE of the desk on show: from a desk with windows to the
//     raw neighbour (one empty desk is reachable), from an empty one to the
//     next desk with windows (Golem's one-empty swipe), never off the page;
//   • a neighbour hidden on another screen is brought to this one as the swipe
//     heads for it;
//   • a neighbour ANOTHER SCREEN IS SHOWING is PUSHED: it comes here under the
//     fingers while that screen slides one desk further, live, the two halves
//     of one movement (Max, 2026-11-12: "ill see a double slide"). The desk
//     really moves here at once (its windows take this screen's size while
//     still off its edge); the other screen slides a PICTURE of it out
//     (`g_pushOut`), in step with the real desk coming in beside it.
//     Slid back or let go short, everything returns. When that screen has
//     no desk further on (the page ends there), the two screens TRADE desks,
//     the same double slide (Max, 2026-11-13: "i want double swipe to both
//     sides"): this screen's desk really goes there at once, and a picture
//     of it slides out here.
// `hl.plugin.waveview.own_swipe(false)` hands the swipe back to Hyprland.
bool g_ownSwipe = true;
struct SDeskSwipe {
    bool            live = false;
    PHLMONITORREF   mon;
    PHLWORKSPACEREF begin;
    double          delta = 0.0;
    float           avgSpeed = 0.f;
    int             speedPoints = 0, initialDir = 0;
    int             dir = 0;       // the side made ready (0: none)
    int64_t         targetId = -1; // the desk on that side (-1: none, the wall)…
    PHLWORKSPACEREF target;        // …on `mon` now, if there is such a desk yet (an empty one is only
                                   // made when the swipe lands on it: Hyprland drops empty hidden desks)
    int64_t         beginId = -1;
    bool            swap = false;   // a push where the other screen takes `begin` (the page ends past it)
    bool            pushed = false; // it was taken from a screen showing it…
    PHLMONITORREF   other;          // …that one
    PHLWORKSPACEREF further;        // …which shows this meanwhile
};
static SDeskSwipe g_ds;
// The pushed screen's side: a picture of the desk it gave, drawn beside the
// desk coming in for as long as that one is still sliding (its render offset
// IS the clock, during the fingers and after them).
struct SPushOut {
    PHLMONITORREF            mon;
    PHLWORKSPACEREF          in;     // the desk coming in there
    int64_t                  gaveId = -1; // the desk it gave
    SP<Render::IFramebuffer> fb;     // its picture
    int                      dir = 0;
    bool                     revert = false; // let go short: when the slide is back, the desk goes home
    bool                     finishing = false;
};
static SPushOut g_pushOut;
static SPushOut g_pushOut2; // a trade's other half: this screen's own desk, sliding out as a picture

static void pushOutDrop() {
    for (auto* po : {&g_pushOut, &g_pushOut2}) {
        if (po->fb)
            po->fb->release();
        *po = {};
    }
}
// The desk `ws` (on show on `o`) as a picture: its windows alone, no wallpaper.
static SP<Render::IFramebuffer> deskPicture(PHLMONITOR o, PHLWORKSPACE ws) {
    auto fb = g_pHyprRenderer->createFB("waveview-push");
    prepCapture(fb, o->m_pixelSize.x, o->m_pixelSize.y, o);
    if (!fb->isAllocated())
        return nullptr;
    Render::GL::g_pHyprOpenGL->makeEGLCurrent();
    const bool wasCapturing                  = g_capturing;
    g_capturing                              = true;
    g_pHyprRenderer->m_bBlockSurfaceFeedback = true;
    CRegion fakeDamage{0, 0, INT16_MAX, INT16_MAX};
    g_pHyprRenderer->beginRender(o, fakeDamage, Render::RENDER_MODE_FULL_FAKE, nullptr, fb);
    glClearColor(0.0F, 0.0F, 0.0F, 0.0F);
    glClear(GL_COLOR_BUFFER_BIT);
    for (const auto& w : g_pCompositor->m_windows)
        if (w && w->m_isMapped && !w->isHidden() && w->m_workspace == ws)
            g_pHyprRenderer->renderWindow(w, o, Time::steadyNow(), true, Render::RENDER_PASS_ALL);
    g_pHyprRenderer->m_renderData.blockScreenShader = true;
    g_pHyprRenderer->endRender();
    turnUpright(fb, o);
    g_pHyprRenderer->m_bBlockSurfaceFeedback = false;
    g_capturing                              = wasCapturing;
    return fb;
}
// Give the pushed desk back to the screen it came from (a push undone).
static void pushUndo(PHLMONITOR o, int64_t gaveId, PHLWORKSPACE in) {
    if (!o || gaveId < 1)
        return;
    auto gave = g_pCompositor->getWorkspaceByID(gaveId);
    if (!gave) // an empty desk: it went when its screen left it
        gave = g_pCompositor->createNewWorkspace(gaveId, o->m_id);
    if (!gave)
        return;
    trace("push undo: %d back to %s", (int)gave->m_id, o->m_name.c_str());
    gave->m_renderOffset->setValueAndWarp(Vector2D{});
    gave->m_forceRendering = false;
    deskToScreen(gave, o);
    if (o->m_activeWorkspace != gave)
        o->changeWorkspace(gave, false, true, true);
    gave->m_renderOffset->setValueAndWarp(Vector2D{});
    gave->m_alpha->setValueAndWarp(1.f);
    if (in) {
        in->m_renderOffset->setValueAndWarp(Vector2D{});
        in->m_forceRendering = false;
    }
    g_pHyprRenderer->damageMonitor(o);
}
// A push's end: one let go short gives its desks back; the pictures go.
static void pushSettle() {
    if (g_pushOut.revert) {
        pushUndo(g_pushOut.mon.lock(), g_pushOut.gaveId, g_pushOut.in.lock());
        if (g_pushOut2.gaveId >= 1)
            pushUndo(g_pushOut2.mon.lock(), g_pushOut2.gaveId, g_pushOut2.in.lock());
    }
    pushOutDrop();
}
// Drawn on the pushed screen, every frame while its incoming desk slides.
static void drawPushOut(PHLMONITOR fm) {
    for (auto* po : {&g_pushOut, &g_pushOut2}) {
        if (po->gaveId < 1 || po->mon.lock() != fm)
            continue;
        const auto in = po->in.lock();
        if (!in) {
            // The desk coming in is gone (its workspace destroyed mid-slide).
            // IN THE FRAME: a framebuffer released here rebinds GL_FRAMEBUFFER
            // to 0 and the rest of the pass draws into the wrong place (a
            // blink) — the pictures are parked for the reaper, as the
            // minimize's are (2.51).
            for (auto* p : {&g_pushOut, &g_pushOut2}) {
                if (p->fb)
                    g_minReap.push_back(p->fb);
                *p = {};
            }
            if (g_minReapTimer)
                g_minReapTimer->updateTimeout(std::chrono::milliseconds(250));
            return;
        }
        const double W  = fm->m_size.x + *CConfigValue<Config::INTEGER>("general:gaps_workspaces");
        const double ox = in->m_renderOffset->value().x - po->dir * W; // beside the desk coming in
        if (const auto tex = po->fb ? po->fb->getTexture() : nullptr) { // (an empty desk has no picture)
            CTexPassElement::SRenderData td;
            td.tex = tex;
            td.box = CBox{ox * fm->m_scale, 0.0, fm->m_transformedSize.x, fm->m_transformedSize.y};
            td.a   = 1.0f;
            g_pHyprRenderer->m_renderPass.add(makeUnique<CTexPassElement>(td));
        }
        // The slide over (fingers gone, the desk at rest): the pictures go — and a
        // push let go short gives the desks back. Outside the render pass.
        if (!g_ds.live && !in->m_renderOffset->isBeingAnimated() && !g_pushOut.finishing) {
            g_pushOut.finishing = true;
            g_pushSettleLock = g_pEventLoopManager->doLaterLock([] {
                pushSettle();
                damageAll();
            });
        } else if (!g_pushOut.finishing) {
            g_pHyprRenderer->damageMonitor(fm);
            g_pCompositor->scheduleFrameForMonitor(fm);
        }
    }
}

// The desk a swipe from `begin` heads for on side `dir`; -1: none (the wall).
static int64_t deskSwipeTarget(PHLWORKSPACE begin, int dir) {
    const int64_t base = blockOf(begin->m_id);
    auto          on   = [&](int64_t n) { return n > base && n <= base + N_TILES; };
    // (The stage's desk is not there for another screen: stepped over.)
    if (begin->getWindows() > 0) {
        int64_t n = begin->m_id + dir;
        while (on(n) && stageDesk(n))
            n += dir;
        return on(n) ? n : -1;
    }
    for (int64_t n = begin->m_id + dir; on(n); n += dir)
        if (const auto ws = g_pCompositor->getWorkspaceByID(n); ws && ws->getWindows() > 0 && !stageDesk(n))
            return n;
    return -1;
}
// Undo what was made ready on the side the fingers have left.
static void deskSwipeUnready() {
    const auto t = g_ds.target.lock();
    if (g_ds.pushed) {
        pushUndo(g_ds.other.lock(), g_ds.targetId, g_ds.further.lock());
        if (g_ds.swap) { // …and this screen's own desk comes home
            pushUndo(g_ds.mon.lock(), g_ds.beginId, t);
            g_ds.begin = g_pCompositor->getWorkspaceByID(g_ds.beginId);
            g_ds.swap  = false;
        }
        pushOutDrop();
    } else if (t) {
        t->m_renderOffset->setValueAndWarp(Vector2D{});
        t->m_forceRendering = false;
        t->m_alpha->setValueAndWarp(0.f);
    }
    g_ds.target.reset();
    g_ds.targetId = -1;
    g_ds.other.reset();
    g_ds.further.reset();
    g_ds.pushed = false;
    g_ds.dir    = 0;
}
// Make side `dir` ready: its desk on this screen (brought, or pushed over).
static void deskSwipeReady(int dir) {
    deskSwipeUnready();
    g_ds.dir         = dir;
    const auto m     = g_ds.mon.lock();
    const auto begin = g_ds.begin.lock();
    if (!m || !begin)
        return;
    const int64_t id = deskSwipeTarget(begin, dir);
    if (id < 1)
        return;
    const auto ws = g_pCompositor->getWorkspaceByID(id);
    if (!ws) { // an empty desk nobody shows: made when the swipe lands on it
        g_ds.targetId = id;
        return;
    }
    const auto where = ws->m_monitor.lock();
    if (where && where != m) {
        if (where->m_activeWorkspace == ws) {
            // PUSH: that screen goes one further the same way, or it is a wall.
            const int64_t base = blockOf(id), fid = id + dir;
            if (fid <= base || fid > base + N_TILES || shownElsewhere(fid, where, m)) {
                // No desk further on for that screen: the two TRADE. Both
                // desks really change screens now; each screen slides a
                // picture of the one it gave out beside the one coming in.
                const int64_t bid  = begin->m_id;
                auto          picG = ws->getWindows() > 0 ? deskPicture(where, ws) : nullptr;
                auto          picB = begin->getWindows() > 0 ? deskPicture(m, begin) : nullptr;
                auto          put  = [](int64_t n, PHLMONITOR on) { // (an empty desk goes the moment its screen leaves it: made again)
                    auto d = g_pCompositor->getWorkspaceByID(n);
                    if (!d)
                        d = g_pCompositor->createNewWorkspace(n, on->m_id);
                    if (d) {
                        deskToScreen(d, on);
                        if (on->m_activeWorkspace != d)
                            on->changeWorkspace(d, false, true, true);
                    }
                    return d;
                };
                deskToScreen(ws, m); // (on show there: Hyprland puts another of that screen's up meanwhile)
                const auto t = put(id, m);
                const auto b = put(bid, where);
                if (!t || !b || m->m_activeWorkspace != t || where->m_activeWorkspace != b) {
                    trace("swipe TRADE failed (%lld <-> %lld)", (long long)id, (long long)bid);
                    put(id, where);
                    g_ds.begin = put(bid, m);
                    return;
                }
                const double XM = m->m_size.x + *CConfigValue<Config::INTEGER>("general:gaps_workspaces");
                const double XO = where->m_size.x + *CConfigValue<Config::INTEGER>("general:gaps_workspaces");
                t->m_renderOffset->setValueAndWarp(Vector2D{dir * XM, 0.0});
                t->m_alpha->setValueAndWarp(1.f);
                b->m_renderOffset->setValueAndWarp(Vector2D{dir * XO, 0.0});
                b->m_alpha->setValueAndWarp(1.f);
                pushOutDrop();
                g_pushOut     = SPushOut{where, b, id, picG, dir, false, false};
                g_pushOut2    = SPushOut{m, t, bid, picB, dir, false, false};
                g_ds.begin    = b;
                g_ds.swap     = true;
                g_ds.pushed   = true;
                g_ds.other    = where;
                g_ds.further  = b;
                g_ds.targetId = id;
                g_ds.target   = t;
                trace("swipe TRADE: %lld from %s, which takes %lld", (long long)id, where->m_name.c_str(), (long long)bid);
                return;
            }
            auto fws = g_pCompositor->getWorkspaceByID(fid);
            if (!fws)
                fws = g_pCompositor->createNewWorkspace(fid, where->m_id);
            if (!fws)
                return;
            const bool empty = ws->getWindows() == 0; // (it goes the moment its screen leaves it)
            auto       pic   = empty ? nullptr : deskPicture(where, ws);
            deskToScreen(fws, where);
            where->changeWorkspace(fws, false, true, true);
            const double WO = where->m_size.x + *CConfigValue<Config::INTEGER>("general:gaps_workspaces");
            fws->m_renderOffset->setValueAndWarp(Vector2D{dir * WO, 0.0});
            fws->m_alpha->setValueAndWarp(1.f);
            pushOutDrop();
            g_pushOut     = SPushOut{where, fws, id, pic, dir, false, false};
            g_ds.pushed   = true;
            g_ds.other    = where;
            g_ds.further  = fws;
            g_ds.targetId = id;
            trace("swipe PUSH: %lld from %s, which goes on to %lld", (long long)id, where->m_name.c_str(), (long long)fid);
            if (empty)
                return;
        }
        deskToScreen(ws, m);
    }
    g_ds.targetId = id;
    g_ds.target   = ws;
}
static void deskSwipeBegin() {
    if (g_ds.live || g_pSessionLockManager->isSessionLocked())
        return;
    const auto m = Desktop::focusState()->monitor();
    if (!m || !m->m_activeWorkspace)
        return;
    if (g_pushOut.gaveId >= 1) // a push still settling: its end now
        pushSettle();
    g_ds         = {};
    g_ds.live    = true;
    g_ds.mon     = m;
    g_ds.begin   = m->m_activeWorkspace;
    g_ds.beginId = m->m_activeWorkspace->m_id;
    if (m->m_activeWorkspace->m_hasFullscreenWindow)
        for (auto const& ls : m->m_layerSurfaceLayers[2])
            *ls->m_alpha = 1.f;
    trace("desk swipe begin on %s from %d", m->m_name.c_str(), (int)m->activeWorkspaceID());
}
// `delta`: the fingers' whole travel so far (Hyprland's units).
static void deskSwipeUpdate(double delta) {
    const auto m     = g_ds.mon.lock();
    const auto begin = g_ds.begin.lock();
    if (!g_ds.live || !m || !begin)
        return;
    static auto PSWIPEDIST             = CConfigValue<Config::INTEGER>("gestures:workspace_swipe_distance");
    static auto PSWIPEDIRLOCK          = CConfigValue<Config::INTEGER>("gestures:workspace_swipe_direction_lock");
    static auto PSWIPEDIRLOCKTHRESHOLD = CConfigValue<Config::INTEGER>("gestures:workspace_swipe_direction_lock_threshold");
    static auto PWORKSPACEGAP          = CConfigValue<Config::INTEGER>("general:gaps_workspaces");
    const double DIST = std::max<int64_t>(1, *PSWIPEDIST);
    const double XD   = m->m_size.x + *PWORKSPACEGAP;
    const double d    = g_ds.delta - delta;
    g_ds.delta        = std::clamp(delta, -DIST, DIST);
    g_ds.avgSpeed     = (g_ds.avgSpeed * g_ds.speedPoints + std::abs(d)) / (g_ds.speedPoints + 1);
    g_ds.speedPoints++;
    begin->m_forceRendering = true;
    if (*PSWIPEDIRLOCK) {
        if (g_ds.initialDir != 0 && g_ds.initialDir != (g_ds.delta < 0 ? -1 : 1))
            g_ds.delta = 0;
        else if (g_ds.initialDir == 0 && std::abs(g_ds.delta) > *PSWIPEDIRLOCKTHRESHOLD)
            g_ds.initialDir = g_ds.delta < 0 ? -1 : 1;
    }
    const int dir = g_ds.delta < 0 ? -1 : g_ds.delta > 0 ? 1 : 0;
    if (dir != g_ds.dir) {
        if (dir == 0)
            deskSwipeUnready();
        else
            deskSwipeReady(dir);
    }
    const auto t = g_ds.target.lock();
    if (g_ds.targetId < 1) { // nothing that way: the wall
        g_ds.delta = 0;
        begin->m_renderOffset->setValueAndWarp(Vector2D{});
        g_pHyprRenderer->damageMonitor(m);
        return;
    }
    const double off = (-g_ds.delta / DIST) * XD;
    if (t) { // (an empty desk not made yet: only this one slides away, as Hyprland's swipe has it)
        t->m_forceRendering = true;
        t->m_alpha->setValueAndWarp(1.f);
        t->m_renderOffset->setValueAndWarp(Vector2D{off + dir * XD, 0.0});
        t->updateWindowDecos();
    }
    if (!g_ds.swap) { // (traded away, it is the other screen's incoming desk: below)
        begin->m_renderOffset->setValueAndWarp(Vector2D{off, 0.0});
        begin->updateWindowDecos();
    }
    g_pHyprRenderer->damageMonitor(m);
    if (g_ds.pushed)
        if (const auto o = g_ds.other.lock())
            if (const auto f = g_ds.further.lock()) {
                const double WO = o->m_size.x + *PWORKSPACEGAP;
                f->m_renderOffset->setValueAndWarp(Vector2D{(-g_ds.delta / DIST) * WO + dir * WO, 0.0});
                f->updateWindowDecos();
                g_pHyprRenderer->damageMonitor(o);
            }
}
static void deskSwipeEnd() {
    const auto m     = g_ds.mon.lock();
    const auto begin = g_ds.begin.lock();
    if (!g_ds.live)
        return;
    g_ds.live = false;
    if (!m || !begin) {
        deskSwipeUnready();
        return;
    }
    static auto PSWIPEPERC    = CConfigValue<Config::FLOAT>("gestures:workspace_swipe_cancel_ratio");
    static auto PSWIPEDIST    = CConfigValue<Config::INTEGER>("gestures:workspace_swipe_distance");
    static auto PSWIPEFORC    = CConfigValue<Config::INTEGER>("gestures:workspace_swipe_min_speed_to_force");
    static auto PWORKSPACEGAP = CConfigValue<Config::INTEGER>("general:gaps_workspaces");
    static auto PFOLLOWMOUSE  = CConfigValue<Config::INTEGER>("input:follow_mouse");
    const double DIST = std::max<int64_t>(1, *PSWIPEDIST);
    const double XD   = m->m_size.x + *PWORKSPACEGAP;
    auto         t    = g_ds.target.lock();
    const int    dir  = g_ds.dir;
    const auto   o    = g_ds.other.lock();
    const auto   f    = g_ds.further.lock();
    const double WO   = o ? o->m_size.x + *PWORKSPACEGAP : 0.0;
    PHLWORKSPACE switchedTo = begin;
    const bool   shortOf    = (std::abs(g_ds.delta) < DIST * *PSWIPEPERC && (*PSWIPEFORC == 0 || g_ds.avgSpeed < *PSWIPEFORC)) || std::abs(g_ds.delta) < 2;
    if (g_ds.targetId < 1 || shortOf) {
        // back
        if (g_ds.targetId >= 1 && std::abs(g_ds.delta) >= 2) {
            if (t)
                *t->m_renderOffset = Vector2D{dir * XD, 0.0};
            if (!g_ds.swap)
                *begin->m_renderOffset = Vector2D{};
            if (g_ds.pushed && f) {
                *f->m_renderOffset = Vector2D{dir * WO, 0.0};
                g_pushOut.revert   = true; // the desk goes home when the slide is back (see drawPushOut)
            }
        } else {
            begin->m_renderOffset->setValueAndWarp(Vector2D{});
            deskSwipeUnready();
        }
        trace("desk swipe back (delta %.0f)", g_ds.delta);
    } else {
        const Vector2D mid = begin->m_renderOffset->value();
        Vector2D       at  = t ? t->m_renderOffset->value() : Vector2D{mid.x + dir * XD, 0.0};
        if (!t) { // the empty desk, made now (on its rule's screen: brought here)
            t = g_pCompositor->createNewWorkspace(g_ds.targetId, m->m_id);
            if (t)
                deskToScreen(t, m);
        }
        if (!t) {
            begin->m_renderOffset->setValueAndWarp(Vector2D{});
            deskSwipeUnready();
            begin->m_forceRendering = false;
            return;
        }
        if (g_ds.swap) { // (on show here since the trade was made ready: only the slide and the focus are left)
            *t->m_renderOffset = Vector2D{};
            if (const auto last = t->getLastFocusedWindow(); last && last->m_isMapped && last->m_workspace == t)
                Desktop::focusState()->fullWindowFocus(last, Desktop::FOCUS_REASON_DESKTOP_STATE_CHANGE);
        } else {
            m->changeWorkspace(t);
            t->m_renderOffset->setValue(at);
            t->m_alpha->setValueAndWarp(1.f);
            begin->m_renderOffset->setValue(mid);
            *begin->m_renderOffset = Vector2D{-dir * XD, 0.0};
            begin->m_alpha->setValueAndWarp(1.f);
        }
        if (g_ds.pushed && f) {
            *f->m_renderOffset = Vector2D{};
            if (o)
                trace("desk swipe PUSHED %s on to %d", o->m_name.c_str(), (int)f->m_id);
        }
        g_pInputManager->unconstrainMouse();
        switchedTo = t;
        trace("desk swipe to %d", (int)t->m_id);
    }
    g_pHyprRenderer->damageMonitor(m);
    if (o)
        g_pHyprRenderer->damageMonitor(o);
    if (t)
        t->m_forceRendering = false;
    begin->m_forceRendering = false;
    // (hyprland-swipe-end-focus.patch: the desk arrived at has focused its own
    // window; only the pointer's focus is brought up to date then.)
    const auto focused = Desktop::focusState()->window();
    if (*PFOLLOWMOUSE != 1 && focused && focused->m_workspace == switchedTo)
        g_pInputManager->simulateMouseMovement();
    else
        g_pInputManager->refocus();
    for (auto const& ls : m->m_layerSurfaceLayers[2])
        *ls->m_alpha = switchedTo->m_hasFullscreenWindow && switchedTo->m_fullscreenMode == FSMODE_FULLSCREEN ? 0.f : 1.f;
    g_ds.target.reset();
    g_ds.targetId = -1;
    g_ds.dir      = 0;
    g_ds.swap     = false;
}

// Jump to workspace `wsId` (1..9) and close the overview by zooming into that
// workspace's tile. Switching workspace happens under the still-covering
// overview; the close animation then flies into the chosen tile, so releasing
// the overview reveals the workspace we just switched to — seamless.
static void jumpTo(int wsId, bool startTheClose) {
    if (!g_active)
        return;
    const int t = tileFor(wsId);
    if (t < 0)
        return;
    // A window still held (a digit or Super+N mid-drag): let go of it first,
    // exactly as Escape does — see `cancelGesture`.
    if (g_dragReal || g_dragWin.lock() || g_resizing || g_pressTile >= 0) {
        trace("jump CANCELS a gesture in flight (dragReal=%d resizing=%d pressTile=%d)", (int)g_dragReal, (int)g_resizing, g_pressTile);
        cancelGesture();
    }

    g_zoomTile = t; // close animation pivots on (zooms into) the chosen tile

    // The workspace switch happens FIRST now, still under the covering map, so
    // that the close we start below is decided against the workspace we are
    // actually landing on — over the stage, `startClose` hands this moment to
    // waverunner, which stages whatever is focused by then.
    // SHARED DESKS: the desk comes to THIS screen, wherever it was; one taken
    // from a screen that showed it sends that screen one desk further. What
    // moved changed size: photographed again before the close flies into it.
    if (const auto d = g_captureMon.lock()) {
        const auto ws    = g_pCompositor->getWorkspaceByID(wsId);
        const bool moved = ws && ws->m_monitor.lock() != d;
        bringHere(wsId, d);
        if (moved)
            captureWorkspaces(d, ALL_TILES);
    }
    // `jumpToWindow` passes false and closes itself, once it has focused the
    // exact window that was clicked — from here the focus is still the old one,
    // and over the stage that would stage the window we are leaving.
    if (startTheClose)
        startClose();
    damageAll();
}

// Clicking a window: jump to its workspace (same seamless zoom-into-tile close as
// digit-jump) and focus that specific window, so releasing the overview lands on
// exactly the window that was clicked — not just its workspace's last focus.
static void jumpToWindow(PHLWINDOW w) {
    if (!w)
        return;
    jumpTo(static_cast<int>(w->workspaceID()), false); // switch workspace, hold the close
    // THE SPREAD'S PICK (Max, 2026-09-25: *"when i click on a window that is
    // behind another, the ws is called and after that the window gets called
    // on top, i want the animation of clicking on a window on spread"*): the
    // desktop is made right UNDER the map at click time — a fullscreen sibling
    // dropped, the pick raised — so the landing glides home over an
    // already-correct desktop. Not over the stage: it owns its own shape (a
    // window of another screen than the stage's is ordinary).
    const bool staged = stagedOn(w->m_monitor.lock());
    if (!staged) {
        for (auto& o : g_pCompositor->m_windows)
            if (o && o != w && o->m_isMapped && o->workspaceID() == w->workspaceID() && o->isFullscreen())
                g_pCompositor->setWindowFullscreenInternal(o, FSMODE_NONE);
        g_pCompositor->changeWindowZOrder(w, true);
        g_ovPick = w;
    }
    Desktop::focusState()->fullWindowFocus(w, Desktop::FOCUS_REASON_CLICK);
    // LAND FOCUSED (Max, 2026-09-25: *"now i click a window, it lands and after
    // landing it lights up… i want it to land focused"*). Every mini is a
    // photograph from before the click: the pick still wore the unfocused look
    // (dim_inactive's tint, the inactive border and bar colour), and the real
    // window only brightened at the hand-off. So, under the cover of the map:
    // skip the focus change's fades to their end on that workspace — the pick
    // lit, the one it replaced dimmed — and re-photograph that one tile (~1ms),
    // so the landing already shows the focused desktop. Not over the stage.
    if (!staged) {
        settleFocusLook(w->workspaceID());
        if (const auto m = ovLay(); m && g_active) {
            const int t = tileFor(w->workspaceID());
            if (t >= 0)
                captureWorkspaces(m, TileMask{1} << t);
        }
    }
    // Only NOW: the stage rebuilds itself on whatever the map left focused, and
    // that is only this window once the focus above has landed.
    startClose();
}

// While the overview is open, a digit 1..9 jumps to that workspace ON THE
// CURRENT PAGE (page 2 → 10..18), Escape closes, Q closes the hovered
// window — and EVERY other key is swallowed too: keyboard focus is still on
// the last window underneath, and typing used to leak straight into it
// (Max: "focus is on the last window still"). While the overview owns the
// screen it owns the keyboard. Closed: we're transparent.
static void onKey(IKeyboard::SKeyEvent e, Event::SCallbackInfo& info) {
    // Track Super ALWAYS (even while closed — the press that precedes an
    // opening Super+R happens before we're active).
    if (e.keycode == EVDEV_LMETA || e.keycode == EVDEV_RMETA) {
        g_superHeld = e.state == WL_KEYBOARD_KEY_STATE_PRESSED;
        return;
    }
    if (sessionLocked()) { // the lock screen's input (see `sessionLocked`)
        if (g_active || g_spreadActive)
            foldForLock();
        return;
    }
    // Control keys are never ours: evdev 113 (KEY_MUTE) and up are volume,
    // mute, media, screen and keyboard brightness, the Mac's Mission Control
    // (KEY_SCALE, F3) and Launchpad (KEY_DASHBOARD, F4), none of them typing. The
    // swallow below exists so TYPING can't leak into the window underneath;
    // swallowing these too left F3 unable to walk its own spread → overview →
    // close cycle (Max, 2026-09-29: "one touch, it stays there") and muted
    // the volume keys over the overview. Escape, digits, Q and the arrows are
    // all below 113 and stay ours.
    if (e.keycode >= EVDEV_MUTE)
        return;
    // Typing into the focused window is USE (desktop-side only; keys while
    // the overview is open are ours). Super-chords are binds, not use — the
    // Super+Tab that drives the focus cycle must never commit it.
    if (!g_active && !g_spreadActive && !g_superHeld && e.state == WL_KEYBOARD_KEY_STATE_PRESSED)
        noteInteraction(false);
    // The spread owns the keyboard exactly as the overview does — focus is
    // still on a window underneath, and typing must not leak into it.
    const bool pressed = e.state == WL_KEYBOARD_KEY_STATE_PRESSED;
    if (g_spreadActive && !g_active) {
        // Super-chords are binds and pass through — Super+G's toggle() is the
        // keyboard's way up the ladder (it folds the spread on its way).
        // Digits are ours even with Super held, same as in the overview.
        if (g_superHeld) {
            if (e.keycode >= EVDEV_1 && e.keycode <= EVDEV_9) {
                if (pressed) {
                    ownInput(g_ownedKeys, e.keycode, true);
                    info.cancelled = true;
                    const int ws = (int)(screenBase(g_spreadMon.lock()) + e.keycode - EVDEV_1 + 1);
                    snapCloseSpread();
                    if (g_pKeybindManager) {
                        const auto it = g_pKeybindManager->m_dispatchers.find("workspace");
                        if (it != g_pKeybindManager->m_dispatchers.end())
                            it->second(std::to_string(ws));
                    }
                } else if (ownInput(g_ownedKeys, e.keycode, false))
                    info.cancelled = true;
            }
            return;
        }
        if (!pressed) { // a key pressed before the spread opened is released to its client, not swallowed
            if (ownInput(g_ownedKeys, e.keycode, false))
                info.cancelled = true;
            return;
        }
        ownInput(g_ownedKeys, e.keycode, true);
        info.cancelled = true;
        if (e.keycode == EVDEV_ESC) {
            closeSpread(); // Escape is the back gesture's keyboard twin
        } else if (e.keycode >= EVDEV_1 && e.keycode <= EVDEV_9) {
            // Digits mean workspaces everywhere in waveview: leave for N.
            const int ws = (int)(screenBase(g_spreadMon.lock()) + e.keycode - EVDEV_1 + 1);
            snapCloseSpread();
            if (g_pKeybindManager) {
                const auto it = g_pKeybindManager->m_dispatchers.find("workspace");
                if (it != g_pKeybindManager->m_dispatchers.end())
                    it->second(std::to_string(ws));
            }
        } else if (e.keycode == EVDEV_Q) {
            if (const auto w = g_spreadHover.lock())
                g_pXWaylandManager->sendCloseWindow(w); // the refresh re-spreads without it
        }
        return;
    }
    if (!g_active || g_animTarget < 0.5f) // only intercept while open (not mid-close)
        return;
    // Super held: digits are OURS — page-relative jump, swallowed so the
    // compositor's absolute workspace bind can't fight it. This makes the
    // one-hand chord work: Super+R, Super+R (tour), Super+3 → workspace 12.
    // Every other bind combo passes through (Super+R's toggle above all).
    if (g_superHeld) {
        if (e.keycode >= EVDEV_1 && e.keycode <= EVDEV_9) {
            if (pressed) {
                ownInput(g_ownedKeys, e.keycode, true);
                info.cancelled = true;
                jumpTo(wsFor(g_page * 9 + static_cast<int>(e.keycode - EVDEV_1)));
            } else if (ownInput(g_ownedKeys, e.keycode, false))
                info.cancelled = true;
        }
        return;
    }
    if (!pressed) { // a key pressed before we opened is released to its client, not swallowed
        if (ownInput(g_ownedKeys, e.keycode, false))
            info.cancelled = true;
        return;
    }
    ownInput(g_ownedKeys, e.keycode, true);
    info.cancelled = true; // plain typing never reaches the desktop while open

    if (e.keycode >= EVDEV_1 && e.keycode <= EVDEV_9) {
        jumpTo(wsFor(g_page * 9 + static_cast<int>(e.keycode - EVDEV_1)));
        return;
    }
    if (e.keycode == EVDEV_Q) {
        if (const auto w = g_hoverWin.lock())
            g_pXWaylandManager->sendCloseWindow(w); // live timer re-captures, so it vanishes from the grid
        return;
    }
    if (e.keycode == EVDEV_ESC)
        closeOverview(); // Escape means ESCAPE — never the tour
}

static int luaToggle(lua_State*) {
    toggle();
    return 0;
}

// `hl.plugin.waveview.game("DP-1")` — the screen a game fills now (waverunner's
// boost judging, boost.rs); "" or nothing: none (see gameHere).
static int luaGame(lua_State* L) {
    const char* s = lua_tostring(L, 1);
    g_gameScreen  = s ? s : "";
    trace("game: %s", g_gameScreen.empty() ? "no screen" : g_gameScreen.c_str());
    return 0;
}

// `hl.plugin.waveview.own_swipe(bool)` — the desk swipe ours (default) or
// handed back to Hyprland. `swipe_test("begin" | "update" | "end", travel)` —
// the desk swipe driven by hand (a test cannot make a touchpad gesture).
static int luaSeed(lua_State*) {
    seedDeskPut();
    return 0;
}
static int luaOwnSwipe(lua_State* L) {
    g_ownSwipe = lua_toboolean(L, 1);
    return 0;
}
// `gesture_test("begin", fingers)` / `("update", dx, dy)` / `("end")` — a whole
// touchpad swipe through the plugin's own handlers (the decision between the
// desks and a swipe up or down), for tests.
static int luaGestureTest(lua_State* L) {
    const char* what = lua_tostring(L, 1);
    if (!what)
        return 0;
    const std::string    w = what;
    Event::SCallbackInfo info;
    if (w == "begin") {
        IPointer::SSwipeBeginEvent e{};
        e.fingers = (uint32_t)lua_tointeger(L, 2);
        onSwipeBegin(e, info);
    } else if (w == "update") {
        IPointer::SSwipeUpdateEvent e{};
        e.fingers = (uint32_t)g_swipeFingers;
        e.delta   = Vector2D{lua_tonumber(L, 2), lua_tonumber(L, 3)};
        onSwipeUpdate(e, info);
    } else if (w == "end") {
        IPointer::SSwipeEndEvent e{};
        onSwipeEnd(e, info);
    }
    return 0;
}
static int luaSwipeTest(lua_State* L) {
    const char* what = lua_tostring(L, 1);
    if (!what)
        return 0;
    const std::string w = what;
    if (w == "begin")
        deskSwipeBegin();
    else if (w == "update")
        deskSwipeUpdate(lua_tonumber(L, 2));
    else if (w == "end")
        deskSwipeEnd();
    return 0;
}

// `hl.plugin.waveview.bring(id)` — SHARED DESKS: desk `id` to the screen you
// are on (Super+N). With the map up, it is the map's own pick.
static int luaBring(lua_State* L) {
    const int64_t id = (int64_t)lua_tointeger(L, 1);
    if (id < 1)
        return 0;
    if (g_active) {
        if (g_animTarget >= 0.5f)
            jumpTo((int)id);
        return 0;
    }
    if (g_spreadActive)
        snapCloseSpread();
    bringHere(id, Desktop::focusState()->monitor());
    return 0;
}

// ---- Deck thumbnails for Golem's STAGE mode --------------------------------
//
// waverunner draws the stage's deck in its own process, so it cannot reach
// these textures — this is the one place a capture leaves the compositor.
//
// It exists because the client-side alternatives are all worse for the job.
// `grim` can only photograph what is on screen, so a tile stayed blank until
// its task had been staged at least once, and every capture cost a subprocess
// plus a PNG encode and decode. The capture protocols
// (`hyprland_toplevel_export`, `ext_image_copy_capture`) can reach an unmapped
// window but hand back a full-resolution frame, ~95% of which is thrown away to
// fill a 256px tile. Here the GPU does the downscale as part of the blit and
// only the tile comes back — a couple of hundred KB instead of tens of MB.
//
// Called twice per visit (arrival and departure), never on a timer: the deck is
// a working surface, not a live view. That is also what makes the whole thing
// affordable — the overview, which *is* live, had to be throttled to
// REFRESH_MS with dirty-tile masking to stay smooth.
static PHLWINDOW windowByAddr(const std::string& addrStr) {
    for (auto& w : g_pCompositor->m_windows) {
        if (!w || !w->m_isMapped || w->isHidden())
            continue;
        if (std::format("0x{:x}", (uintptr_t)w.get()) == addrStr)
            return w;
    }
    return {};
}

/// Blit one already-cropped window texture down into `out` and read it back.
///
/// `out` is reused across a batch: it is the same size for every tile, so
/// allocating it per window would be pure churn — the same churn that, in the
/// overview's own capture loop, "churned the driver into a progressive mid-drag
/// slowdown".
static bool blitAndRead(PHLMONITOR m, SP<Render::IFramebuffer> src, SP<Render::IFramebuffer> out, int size,
                        double tileAspect, std::vector<uint8_t>& px, Vector2D tl = {0.0, 0.0}, Vector2D br = {1.0, 1.0}) {
    const auto srcTex = src ? src->getTexture() : nullptr;
    if (!srcTex)
        return false;

    // Mipmap the source before the blit. This is a ~12x reduction (a
    // monitor-resolution crop into a 256px tile) and plain GL_LINEAR
    // minification samples only 2x2 texels, which turns text into aliased mush —
    // that was the whole of the "quality sucks" problem, not the resolution.
    // Restored afterwards: the texture belongs to the overview, which draws it
    // at a gentler scale and wants its own filtering back.
    const GLenum prevMin = srcTex->minFilter;
    bool         mipped  = false;
    glBindTexture(GL_TEXTURE_2D, srcTex->m_texID);
    while (glGetError() != GL_NO_ERROR) {}
    glGenerateMipmap(GL_TEXTURE_2D);
    if (glGetError() == GL_NO_ERROR) {
        mipped            = true;
        srcTex->minFilter = GL_LINEAR_MIPMAP_LINEAR;
        srcTex->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    }
    glBindTexture(GL_TEXTURE_2D, 0);

    // The atlas layer is square and the tile stretches it back out to the tile's
    // aspect. Filling the whole square therefore makes EVERY window come out
    // looking like the tile's shape, whatever shape it actually is: a staged
    // window (1.84) came out 15% too wide, and a tall half-screen window (0.82)
    // came out nearly 2:1 wrong. That is the "broken thumbnail".
    //
    // So the window is drawn into a sub-rect of the square whose aspect is
    // `source / tile` — after the tile's stretch that lands back at the source's
    // true aspect. What is left over stays transparent and the tile's own dark
    // body shows through, which is the right backdrop anyway.
    // A turned screen's `src` is its turned picture, `tl`–`br` the upright part
    // wanted (see `turnUpright`): the shape is that part's, as seen.
    const double srcA = screenTurned(m) ? ((br.x - tl.x) * m->m_transformedSize.x) / std::max(1.0, (br.y - tl.y) * m->m_transformedSize.y) :
        srcTex->m_size.y > 0            ? (double)srcTex->m_size.x / (double)srcTex->m_size.y :
                                          1.0;
    const double want  = tileAspect > 0.0 ? srcA / tileAspect : 1.0;
    double       destW = size, destH = size;
    if (want >= 1.0)
        destH = (double)size / want;
    else
        destW = (double)size * want;
    const CBox dest{(size - destW) / 2.0, (size - destH) / 2.0, destW, destH};

    CRegion fakeDamage{0, 0, INT16_MAX, INT16_MAX};
    // A TURNED screen: a render pass on it draws turned. The part wanted is cut
    // out upright first (same format, same colour description), then drawn into
    // `out` by an UPRIGHT screen's pass, which converts its colours to sRGB as
    // for any other screen (an HDR screen's picture is not sRGB). No upright
    // screen at all: copied straight in, colours as they are.
    SP<Render::IFramebuffer> upright;
    PHLMONITOR               drawOn  = m;
    auto                     drawTex = srcTex;
    if (screenTurned(m)) {
        for (const auto& mon : g_pCompositor->m_monitors)
            if (mon && mon->m_enabled && !screenTurned(mon) && !mon->m_name.starts_with("FALLBACK")) {
                drawOn = mon;
                break;
            }
        const int uw = std::max(1, (int)std::lround((br.x - tl.x) * m->m_transformedSize.x));
        const int uh = std::max(1, (int)std::lround((br.y - tl.y) * m->m_transformedSize.y));
        if (drawOn != m) {
            upright = g_pHyprRenderer->createFB("waveview-deck-upright");
            if (prepCapture(upright, uw, uh, m) && copyTurned(srcTex, tl, br, m->m_transform, upright, uw, uh)) {
                mipmapFB(upright);
                drawTex = upright->getTexture();
            } else {
                upright->release();
                upright.reset();
                drawOn = m;
            }
        }
    }
    if (drawOn == m && screenTurned(m)) {
        copyTurned(srcTex, tl, br, m->m_transform, out, size, size, &dest);
    } else if (drawOn != m) {
        g_pHyprRenderer->beginRender(drawOn, fakeDamage, Render::RENDER_MODE_FULL_FAKE, nullptr, out, true);
        glClearColor(0.0F, 0.0F, 0.0F, 0.0F);
        glClear(GL_COLOR_BUFFER_BIT);
        Render::GL::CHyprOpenGLImpl::STextureRenderData td;
        Render::GL::g_pHyprOpenGL->renderTexture(drawTex, dest, td);
        g_pHyprRenderer->m_renderData.blockScreenShader = true;
        g_pHyprRenderer->endRender();
        if (upright)
            upright->release();
    } else {
        // SIMPLE: straight into `out`, converted into what it says it is (sRGB). The
        // full fake render goes through the screen's work buffer and copies it raw:
        // on an HDR screen that is linear 16-bit, read back as if sRGB.
        g_pHyprRenderer->beginRender(m, fakeDamage, Render::RENDER_MODE_FULL_FAKE, nullptr, out, true);
        glClearColor(0.0F, 0.0F, 0.0F, 0.0F);
        glClear(GL_COLOR_BUFFER_BIT);
        Render::GL::CHyprOpenGLImpl::STextureRenderData td;
        Render::GL::g_pHyprOpenGL->renderTexture(srcTex, dest, td);
        g_pHyprRenderer->m_renderData.blockScreenShader = true;
        // endRender first: the render pass is not submitted until it runs, so
        // anything read before it is the cleared framebuffer, not the blit.
        g_pHyprRenderer->endRender();
    }

    if (mipped) {
        srcTex->minFilter = prevMin;
        glBindTexture(GL_TEXTURE_2D, srcTex->m_texID);
        srcTex->setTexParameter(GL_TEXTURE_MIN_FILTER, prevMin);
        glBindTexture(GL_TEXTURE_2D, 0);
    }

    // Then read through an FBO of our own, wrapping the result texture. Going
    // via the framebuffer's own binding after endRender fails with
    // GL_INVALID_FRAMEBUFFER_OPERATION — by then Hyprland has torn its binding
    // down — and this owes nothing to that lifecycle.
    px.assign((size_t)size * size * 4, 0);
    Render::GL::g_pHyprOpenGL->makeEGLCurrent();
    const auto tex = out->getTexture();
    GLuint     fbo = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex ? tex->m_texID : 0, 0);
    while (glGetError() != GL_NO_ERROR) {} // drop errors left by earlier passes, so the one below is ours
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status == GL_FRAMEBUFFER_COMPLETE)
        glReadPixels(0, 0, size, size, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    const GLenum glErr = glGetError();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    if (status != GL_FRAMEBUFFER_COMPLETE || glErr != GL_NO_ERROR) {
        trace("deck-capture: readback failed status=0x%x glErr=0x%x", status, glErr);
        return false;
    }
    return true;
}

/// Written to a temp and renamed, so a reader can never open a half-written
/// file — it looks for the path rather than being signalled.
static bool writeRaw(const std::string& path, const std::vector<uint8_t>& px) {
    const std::string tmp = path + ".part";
    FILE*             f   = fopen(tmp.c_str(), "wb");
    if (!f)
        return false;
    const bool ok = fwrite(px.data(), 1, px.size(), f) == px.size();
    fclose(f);
    if (!ok || rename(tmp.c_str(), path.c_str()) != 0) {
        unlink(tmp.c_str());
        return false;
    }
    return true;
}

/// Capture a whole set of windows in **one** workspace pass.
///
/// This is the point of the batch form. `captureWorkspaces` renders every tile
/// in its mask together and `captureWindows` then crops all of them, so asking
/// for eight tiles costs about what asking for one does — whereas eight separate
/// `capture_window` calls pay the monitor-resolution workspace render eight
/// times over. Filling the deck when the mode opens is only affordable this way.
///
/// Each window is written to `<dir>/<addr>.rgba`. Returns how many landed.
// ─────────────────────────── Titlebar colour sampling ───────────────────────────
//
// The bar takes the colour of the content it sits on, the way the OPTIONS bar
// takes a flush window's (Max, 2026-09-26: *"i want the title bars to sample
// the color of the window as the option bar does (same color / one thing)"*).
// The daemon has to screencopy the screen for that; here the window's own
// texture is in hand, so the sample is a direct read of its top rows — the
// rows right under the seam, which is what the strip has to continue.
//
// Reads the top `rows` logical px of `w`'s surfaces — the main surface AND its
// subsurfaces, composited in their stacking order at their offsets — squeezed
// into a small framebuffer: the DOMINANT colour as sRGB 0..1 in `out[0..2]`, and
// its pixels' mean alpha in `out[3]` — the content's own translucency (a
// terminal with a see-through background), which the strip has to share to be
// the same thing (Max, 2026-09-26: *"make it also the same opacity"*).
//
// ⭐ SUBSURFACES (2026-09-30, the Seam webapps). Firefox draws a web page into
// its own opaque subsurface over the main surface, and leaves a HOLE in the main
// surface under it. Reading the main surface alone gave a Seam webapp window
// (the page right under the seam, no toolbar) a strip of alpha 0.007: the
// wallpaper showed through, a light bar on YouTube's black. What the strip has
// to continue is what the eye sees at the window's top edge, which is every
// surface of the window stacked; decorations (this strip, the border) are not
// surfaces, so they never feed back into the sample. Popups are not subsurfaces
// either and stay out.
//
// Dominant, not mean: the rows under the seam carry text and glyph edges, and
// a mean drifts a level or two off the background with every change of text
// (Max, 2026-09-26: *"its not the same color. is super close but its not"*).
// The pixels are bucketed coarsely, the fullest bucket wins, and exactly its
// pixels are averaged — that is the background the strip continues, to the
// level, and it only moves when the app's own background does. Clear pixels
// (a CSD app's corners) are left out. Runs on the event loop only (its own
// begin/endRender, like every capture here) — never from inside a render pass.
static SP<Render::IFramebuffer> g_barSampleFB;

bool golemSampleWindowTop(PHLWINDOW w, double rows, float out[4]) {
    if (!w || !w->m_isMapped || !w->wlSurface() || !w->wlSurface()->resource())
        return false;
    const auto root = w->wlSurface()->resource();
    const auto tex  = root->m_current.texture;
    if (!tex || tex->m_size.x < 1 || tex->m_size.y < 1)
        return false;
    const auto m = w->m_monitor.lock();
    if (!m)
        return false;
    // The strip is laid over the main surface's logical box; every surface of
    // the window is placed in it by its logical offset.
    const Vector2D rootSize = root->m_current.size;
    if (rootSize.x < 1 || rootSize.y < 1)
        return false;

    constexpr int W = 128, H = 8; // 1024 samples across the strip's width
    Render::GL::g_pHyprOpenGL->makeEGLCurrent(); // context first — see captureDeckToDir
    if (!g_barSampleFB)
        g_barSampleFB = g_pHyprRenderer->createFB("waveview-bar-sample");
    if (!g_barSampleFB->isAllocated()) {
        if (!g_barSampleFB->alloc(W, H, DRM_FORMAT_ABGR8888) || !g_barSampleFB->isAllocated()) {
            trace("bar-sample: alloc failed");
            return false;
        }
        // ⭐ READ IN sRGB. A render targets the compositor's WORK BUFFER colour
        // space by default, so the readback was the window's colour converted
        // once — and the strip, drawn from it, was converted again on screen:
        // a mid grey came back 123 for 128 and the strip sat a shade dark
        // (Max, 2026-09-26: *"its not the same color. is super close but its
        // not"*). Declaring this framebuffer sRGB makes the render an identity
        // copy: sRGB in, sRGB out, the strip converted exactly once like the
        // content.
        g_barSampleFB->setImageDescription(NColorManagement::getDefaultImageDescription());
    }

    // `rows` is logical; never past the window's bottom. The framebuffer's W x H
    // pixels stand for the logical box (0, 0) .. (rootSize.x, rowsL).
    const double rowsL = std::clamp(rows, 1.0, rootSize.y);
    const double sx = (double)W / rootSize.x, sy = (double)H / rowsL;

    CRegion fakeDamage{0, 0, INT16_MAX, INT16_MAX};
    // SIMPLE: the windows straight into the sRGB framebuffer, converted once. A
    // full fake render goes through the screen's work buffer and is copied raw,
    // which on an HDR screen is linear 16-bit read back as sRGB: every title bar
    // took a wrong colour (2026-12-03).
    g_pHyprRenderer->beginRender(m, fakeDamage, Render::RENDER_MODE_FULL_FAKE, nullptr, g_barSampleFB, true);
    glClearColor(0.0F, 0.0F, 0.0F, 0.0F);
    glClear(GL_COLOR_BUFFER_BIT);
    // Stacked bottom to top (the walk visits a parent before its children), each
    // surface whole at its logical rect: the framebuffer keeps only the strip.
    // A viewport source crop is honoured, so a cropped buffer lands as the app
    // shows it.
    int layers = 0;
    root->breadthfirst(
        [&](SP<CWLSurfaceResource> s, const Vector2D& off, void*) {
            if (!s)
                return;
            const auto stex = s->m_current.texture;
            const auto ssz  = s->m_current.size;
            if (!stex || stex->m_size.x < 1 || stex->m_size.y < 1 || ssz.x < 1 || ssz.y < 1)
                return;
            if (off.y >= rowsL || off.y + ssz.y <= 0.0 || off.x >= rootSize.x || off.x + ssz.x <= 0.0)
                return; // nowhere near the top edge
            Render::GL::CHyprOpenGLImpl::STextureRenderData td;
            td.allowCustomUV               = true;
            td.primarySurfaceUVTopLeft     = Vector2D(0, 0);
            td.primarySurfaceUVBottomRight = Vector2D(1, 1);
            const auto& vp                 = s->m_current.viewport;
            const auto  bsz                = s->m_current.bufferSize;
            if (vp.hasSource && bsz.x > 0 && bsz.y > 0) {
                td.primarySurfaceUVTopLeft     = Vector2D(vp.source.x / bsz.x, vp.source.y / bsz.y);
                td.primarySurfaceUVBottomRight = Vector2D((vp.source.x + vp.source.w) / bsz.x, (vp.source.y + vp.source.h) / bsz.y);
            }
            Render::GL::g_pHyprOpenGL->renderTexture(stex, CBox{off.x * sx, off.y * sy, ssz.x * sx, ssz.y * sy}, td);
            ++layers;
        },
        nullptr);
    g_pHyprRenderer->m_renderData.blockScreenShader = true;
    g_pHyprRenderer->endRender(); // the pass is submitted here; nothing is readable before it
    if (layers == 0)
        return false;

    // Read through an FBO of our own — Hyprland's own binding is gone after
    // endRender (see blitAndRead).
    std::vector<uint8_t> px((size_t)W * H * 4, 0);
    Render::GL::g_pHyprOpenGL->makeEGLCurrent();
    const auto ftex = g_barSampleFB->getTexture();
    GLuint     fbo  = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ftex ? ftex->m_texID : 0, 0);
    while (glGetError() != GL_NO_ERROR) {}
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status == GL_FRAMEBUFFER_COMPLETE)
        glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    const GLenum glErr = glGetError();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    if (status != GL_FRAMEBUFFER_COMPLETE || glErr != GL_NO_ERROR) {
        trace("bar-sample: readback failed status=0x%x glErr=0x%x", status, glErr);
        return false;
    }

    // Premultiplied in the framebuffer: un-premultiply each pixel to its exact
    // 8-bit colour, count the exact colours, and take the most frequent one —
    // a solid background is one exact value and wins outright, reproduced to
    // the level (a bucket MEAN pulled in near-background glyph edges and sat a
    // level off). Only when no single colour carries the strip (a gradient, a
    // picture) does it fall back to the mean of a coarse 5-bit bucket.
    struct SBucket {
        double r = 0, g = 0, b = 0, a = 0;
        int    n = 0;
    };
    std::unordered_map<uint32_t, SBucket> exact, coarse;
    for (int i = 0; i < W * H; ++i) {
        const double pa = px[i * 4 + 3] / 255.0;
        if (pa <= 0.0)
            continue;
        const double r = std::clamp(px[i * 4 + 0] / 255.0 / pa, 0.0, 1.0), g = std::clamp(px[i * 4 + 1] / 255.0 / pa, 0.0, 1.0),
                     b = std::clamp(px[i * 4 + 2] / 255.0 / pa, 0.0, 1.0);
        const uint32_t r8 = (uint32_t)std::lround(r * 255.0), g8 = (uint32_t)std::lround(g * 255.0), b8 = (uint32_t)std::lround(b * 255.0);
        for (auto* map : {&exact, &coarse}) {
            const uint32_t key = map == &exact ? ((r8 << 16) | (g8 << 8) | b8) : (((r8 >> 3) << 10) | ((g8 >> 3) << 5) | (b8 >> 3));
            auto&          bk  = (*map)[key];
            bk.r += r;
            bk.g += g;
            bk.b += b;
            bk.a += pa;
            bk.n++;
        }
    }
    const SBucket* best = nullptr;
    for (const auto& [k, bk] : exact)
        if (!best || bk.n > best->n)
            best = &bk;
    if (!best)
        return false; // fully clear rows: nothing to be the colour of
    if (best->n < (W * H) / 8) { // no dominant exact colour: the coarse bucket's mean
        best = nullptr;
        for (const auto& [k, bk] : coarse)
            if (!best || bk.n > best->n)
                best = &bk;
    }
    out[0] = (float)(best->r / best->n);
    out[1] = (float)(best->g / best->n);
    out[2] = (float)(best->b / best->n);
    out[3] = (float)(best->a / best->n);
    // Traced only when it moves — a blinking cursor re-samples every commit.
    static std::unordered_map<const void*, std::array<float, 4>> lastTraced;
    auto&                                                        lt = lastTraced[w.get()];
    if (std::abs(lt[0] - out[0]) > 0.002F || std::abs(lt[1] - out[1]) > 0.002F || std::abs(lt[2] - out[2]) > 0.002F || std::abs(lt[3] - out[3]) > 0.002F) {
        lt = {out[0], out[1], out[2], out[3]};
        trace("bar-sample %s: %d %d %d a=%.3f (mode %d/%d, %d layer%s)", w->m_title.c_str(), (int)std::lround(out[0] * 255.F), (int)std::lround(out[1] * 255.F),
              (int)std::lround(out[2] * 255.F), out[3], best->n, W * H, layers, layers == 1 ? "" : "s");
    }
    return true;
}

/// The plugin's trace file, for the bar code (main.cpp's `trace` is static).
void golemTrace(const std::string& line) {
    trace("%s", line.c_str());
}

/// Release the sampler's framebuffer — a GL resource that must not outlive
/// the plugin. Called from Bars::shutdown.
void golemSampleRelease() {
    if (g_barSampleFB) {
        Render::GL::g_pHyprOpenGL->makeEGLCurrent();
        g_barSampleFB->release();
        g_barSampleFB.reset();
    }
}

static int captureDeckToDir(const std::string& addrsCsv, int size, double tileAspect, const std::string& dir) {
    if (size <= 0 || size > 1024)
        return 0;

    struct Want {
        std::string addr;
        PHLWINDOW   win;
    };
    std::vector<Want> wants;
    PHLMONITOR        m;
    for (size_t at = 0; at <= addrsCsv.size();) {
        const size_t end  = std::min(addrsCsv.find(',', at), addrsCsv.size());
        const auto   addr = addrsCsv.substr(at, end - at);
        at                = end + 1;
        if (addr.empty())
            continue;
        const auto w = windowByAddr(addr);
        if (!w)
            continue;
        const auto wm = g_pCompositor->getMonitorFromID(w->monitorID());
        if (!wm)
            continue;
        // One monitor per pass: the workspace snapshots are rendered for a
        // specific output and a tile is only valid on that one.
        if (!m)
            m = wm;
        else if (m != wm)
            continue;
        wants.push_back({addr, w});
    }
    if (wants.empty() || !m)
        return 0;

    // Context first: allocating a framebuffer is a GL call, and doing it before
    // the context is current leaves it unallocated — which then shows up much
    // later as GL_INVALID_FRAMEBUFFER_OPERATION on the read, not at the alloc.
    Render::GL::g_pHyprOpenGL->makeEGLCurrent();
    auto out = g_pHyprRenderer->createFB("waveview-deck");
    if (!out->alloc(size, size, DRM_FORMAT_ABGR8888) || !out->isAllocated()) {
        trace("deck-capture: alloc %dx%d failed", size, size);
        return 0;
    }
    // The picture is sRGB (a PNG): said, so the blit into it converts (blitAndRead).
    out->setImageDescription(NColorManagement::getDefaultImageDescription());
    // One scratch framebuffer for the whole batch, resized as windows differ.
    auto scratch = g_pHyprRenderer->createFB("waveview-deck-src");

    std::vector<uint8_t> px;
    int                  done = 0;
    for (const auto& want : wants) {
        // Render the WINDOW, not a slice of its workspace.
        //
        // The overview's per-window crops are cut out of a whole-workspace
        // snapshot, which cannot work here: while the stage is up a task's
        // siblings are covered by the maximized staged window, so their pixels
        // in that snapshot are the *staged* window's. `captureWindows` knows
        // this and deliberately keeps the last clean crop for an overlapped
        // window — the overview then cover-crops it when drawing, but a
        // thumbnail blitted straight from it comes out at the wrong scale and
        // offset. That was the "uncentered and too big" tile: a stale crop of a
        // window that had since changed size.
        //
        // Rendering the window on its own has no such problem, needs no
        // workspace snapshot at all (so no monitor-resolution framebuffer per
        // workspace), and works for a window on any workspace — including one
        // the grid does not map.
        const auto box = want.win->getWindowMainSurfaceBox();
        const int  pw  = (int)std::round(box.w * m->m_scale);
        const int  ph  = (int)std::round(box.h * m->m_scale);
        if (pw < 1 || ph < 1)
            continue;
        // A turned screen draws a render pass turned: the window goes at the
        // upright top left of a whole-screen picture, cut out upright after.
        const bool turned = screenTurned(m);
        if (!prepCapture(scratch, turned ? m->m_pixelSize.x : pw, turned ? m->m_pixelSize.y : ph, m))
            continue;

        CRegion fakeDamage{0, 0, INT16_MAX, INT16_MAX};
        g_pHyprRenderer->m_bBlockSurfaceFeedback = true; // a thumbnail must not drive the client's frame clock
        g_pHyprRenderer->beginRender(m, fakeDamage, Render::RENDER_MODE_FULL_FAKE, nullptr, scratch);
        glClearColor(0.0F, 0.0F, 0.0F, 0.0F);
        glClear(GL_COLOR_BUFFER_BIT);
        // `ignorePosition` puts it at the origin rather than wherever it lives,
        // and `standalone` leaves off the border and shadow — a tile draws its
        // own frame.
        g_pHyprRenderer->renderWindow(want.win, m, Time::steadyNow(), false, Render::RENDER_PASS_MAIN, true, true);
        g_pHyprRenderer->m_renderData.blockScreenShader = true;
        g_pHyprRenderer->endRender();
        g_pHyprRenderer->m_bBlockSurfaceFeedback = false;

        const Vector2D cutBR = turned ? Vector2D{std::min(1.0, pw / m->m_transformedSize.x), std::min(1.0, ph / m->m_transformedSize.y)} : Vector2D{1.0, 1.0};
        if (turned && getenv("WAVEVIEW_DUMP_DECK")) { // (rigs: the whole upright picture the window was cut from)
            std::vector<uint8_t> whole;
            if (blitAndRead(m, scratch, out, size, m->m_transformedSize.x / m->m_transformedSize.y, whole))
                writeRaw(dir + "/whole-" + want.addr + ".rgba", whole);
        }
        if (!blitAndRead(m, scratch, out, size, tileAspect, px, {0.0, 0.0}, cutBR))
            continue;
        if (writeRaw(dir + "/" + want.addr + ".rgba", px))
            ++done;
    }
    scratch->release();
    out->release();
    return done;
}

// ---- Minimize-to-dock machinery (see the MinFly globals up top) ---------------

// Where a minimized card lands: the dock's right side, macOS's spot for
// minimized windows. Draw-space box, sized to the window's aspect; falls
// back to a bottom centre-right guess when the dock's layer isn't up.
static CBox dockTargetBox(PHLMONITOR m, double aspect) {
    CBox dock{};
    bool found = false;
    for (int lvl = 0; lvl < 4 && !found; ++lvl)
        for (auto& ref : m->m_layerSurfaceLayers[lvl])
            if (const auto ls = ref.lock(); ls && ls->m_namespace == "waverunner-deck") {
                dock  = ls->m_geometry;
                found = true;
                break;
            }
    if (!found)
        dock = CBox{m->m_position.x + m->m_size.x * 0.25, m->m_position.y + m->m_size.y - 96.0, m->m_size.x * 0.5, 84.0};
    if (aspect <= 0.05 || aspect > 20.0)
        aspect = 1.6;
    double tw = 96.0, th = tw / aspect;
    if (th > dock.h - 12.0) { // a tall window's card still fits inside the dock band
        th = std::max(24.0, dock.h - 12.0);
        tw = th * aspect;
    }
    const double cx = dock.x + dock.w * 0.78, cy = dock.y + dock.h * 0.5;
    return logicalToDraw(m, Rect{cx - tw / 2.0, cy - th / 2.0, tw, th});
}

// The window's decorated card (bar + border baked, the spread's look) as its
// own texture, plus its draw-space box. Runs OUTSIDE any render pass (button
// press / Lua call context), same rules as every capture here.
static SP<Render::IFramebuffer> captureCardFly(PHLWINDOW w, PHLMONITOR m, CBox& cardDraw) {
    const CBox wb = w->getWindowMainSurfaceBox();
    if (wb.w <= 1.0 || wb.h <= 1.0)
        return nullptr;
    Render::GL::g_pHyprOpenGL->makeEGLCurrent();
    const CBox monbox{0.0, 0.0, m->m_pixelSize.x, m->m_pixelSize.y};
    g_pHyprRenderer->m_bBlockSurfaceFeedback = true;
    g_capturing                              = true;
    m->m_solitaryClient.reset();
    if (!g_spreadSrcFB)
        g_spreadSrcFB = g_pHyprRenderer->createFB("waveview-spread-src");
    prepCapture(g_spreadSrcFB, monbox.w, monbox.h, m);

    const bool covered = w->effectiveAlpha() <= 0.001F; // covered by a fullscreen sibling → render bare, else it is skipped
    CRegion    fakeDamage{0, 0, INT16_MAX, INT16_MAX};
    g_pHyprRenderer->beginRender(m, fakeDamage, Render::RENDER_MODE_FULL_FAKE, nullptr, g_spreadSrcFB);
    glClearColor(0.0F, 0.0F, 0.0F, 0.0F);
    glClear(GL_COLOR_BUFFER_BIT);
    SP<Render::IFramebuffer> fb;
    double                   top = 0.0, side = 0.0;
    cardExtents(w, top, side);
    const CBox cb{wb.x - side, wb.y - top, wb.w + 2.0 * side, wb.h + top + side};
    const auto crop = renderWindowForCrop(w, m, cb, covered);
    g_pHyprRenderer->m_renderData.blockScreenShader = true;
    g_pHyprRenderer->endRender();
    endWindowCrop(w, crop);
    const CBox cc = crop.box;

    const double u0 = std::clamp((cc.x - m->m_position.x) / m->m_size.x, 0.0, 1.0);
    const double v0 = std::clamp((cc.y - m->m_position.y) / m->m_size.y, 0.0, 1.0);
    const double u1 = std::clamp((cc.x + cc.w - m->m_position.x) / m->m_size.x, 0.0, 1.0);
    const double v1 = std::clamp((cc.y + cc.h - m->m_position.y) / m->m_size.y, 0.0, 1.0);
    if (const auto srcTex = g_spreadSrcFB->getTexture(); srcTex && u1 - u0 > 0.0 && v1 - v0 > 0.0) {
        const int fbw = std::max(1, (int)std::lround(cb.w * m->m_scale));
        const int fbh = std::max(1, (int)std::lround(cb.h * m->m_scale));
        fb            = g_pHyprRenderer->createFB("waveview-minfly");
        if (screenTurned(m) && prepCapture(fb, fbw, fbh, m)) {
            copyTurned(srcTex, {u0, v0}, {u1, v1}, m->m_transform, fb, fbw, fbh); // (upright: see `turnUpright`)
        } else if (prepCapture(fb, fbw, fbh, m)) {
            g_pHyprRenderer->beginRender(m, fakeDamage, Render::RENDER_MODE_FULL_FAKE, nullptr, fb);
            glClearColor(0.0F, 0.0F, 0.0F, 0.0F);
            glClear(GL_COLOR_BUFFER_BIT);
            Render::GL::CHyprOpenGLImpl::STextureRenderData td;
            td.allowCustomUV               = true;
            td.primarySurfaceUVTopLeft     = Vector2D(u0, v0);
            td.primarySurfaceUVBottomRight = Vector2D(u1, v1);
            Render::GL::g_pHyprOpenGL->renderTexture(srcTex, CBox{0.0, 0.0, (double)fbw, (double)fbh}, td);
            g_pHyprRenderer->m_renderData.blockScreenShader = true;
            g_pHyprRenderer->endRender();
        } else {
            fb->release();
            fb.reset();
        }
    }
    g_capturing                              = false;
    g_pHyprRenderer->m_bBlockSurfaceFeedback = false;
    // On a bare desktop the monitor-sized scratch has no other user: reap it
    // off-frame (like the fly's own texture) instead of holding 25 MB until
    // the next overview close.
    if (!g_active && !g_spreadActive && g_spreadSrcFB) {
        g_minReap.push_back(g_spreadSrcFB);
        g_spreadSrcFB.reset();
        if (g_minReapTimer)
            g_minReapTimer->updateTimeout(std::chrono::milliseconds(250));
    }
    cardDraw = logicalToDraw(m, Rect{cb.x, cb.y, cb.w, cb.h});
    return fb;
}

static void runDispatcher(const std::string& name, const std::string& arg) {
    if (!g_pKeybindManager)
        return;
    const auto it = g_pKeybindManager->m_dispatchers.find(name);
    if (it != g_pKeybindManager->m_dispatchers.end())
        it->second(arg);
}

// The orange button's action. Card capture + thumbnail first (the window
// must still be on screen for both), then the park and the fly.
void golemMinimize(PHLWINDOW w) {
    if (!w || g_active || g_spreadActive)
        return;
    if (g_minFlies.empty())
        syncEasySpring(); // the one spring, from rest only (see there)
    const auto m = g_pCompositor->getMonitorFromID(w->monitorID());
    if (!m)
        return;
    const std::string addr = windowAddr(w);
    // NEVER minimize a window that is already minimized, or any window on a
    // special workspace. Max, 2026-09-16: the orange button on a Chrome that
    // was already parked (special:minimized, id -98) fired minimize THREE
    // times in a row — the special ws was showing, so the window still looked
    // present, he re-clicked, and each re-minimize recorded a bogus special
    // return ws and churned focus until nothing could be focused. Both guards
    // make a re-minimize a no-op.
    if (w->workspaceID() < 0)
        return;
    for (const auto& r : g_minimized)
        if (r.addr == addr)
            return;
    // A PINNED window cannot be parked (the compositor refuses to move one to
    // a special workspace): the minimize unpins it, and it comes back unpinned.
    golemUnpin(w);
    const std::string dir  = minThumbDir();
    mkdir(dir.c_str(), 0700);
    // Capture the dock thumbnail at the window's OWN aspect: blitAndRead
    // letterboxes by source/tileAspect, so passing the window's aspect makes
    // it FILL the square (want = 1) at full resolution. The daemon then
    // un-stretches that square to the same aspect — the tile carries the
    // window's SHAPE, macOS-style (Max, 2026-09-16), no padding, no squish.
    const CBox   wb     = w->getWindowMainSurfaceBox(); // content box (captureDeckToDir renders standalone, no deco)
    const double aspect = wb.h > 0.0 ? wb.w / wb.h : 1.6;
    captureDeckToDir(addr, MIN_THUMB_SIZE, aspect, dir);

    CBox       from{};
    const auto fb = captureCardFly(w, m, from);
    const CBox to = dockTargetBox(m, aspect);

    const int64_t     ws  = w->workspaceID(); // the return ws (recorded pre-move)
    const bool        hadFocus = Desktop::focusState()->window() == w; // …and whether the keyboard was on it
    const std::string cls = w->fetchClass();

    // PARK FIRST, then VERIFY — the dock tile is only committed once the
    // window has actually left the workspace. `movetoworkspacesilent`
    // occasionally does not take (Max, 2026-09-16: "the windows were on the
    // WS and on the dock at the same time"); if the window is still on a
    // normal ws afterwards, abort cleanly — release the card, drop the
    // thumbnail, send NOTHING to the daemon — so the button is a harmless
    // no-op the user can retry, never a tile for a window that's still there.
    runDispatcher("movetoworkspacesilent", "special:minimized,address:" + addr);
    if (w->workspaceID() >= 0) {
        trace("minimize ABORT: %s still on ws %d after move", addr.c_str(), (int)w->workspaceID());
        if (fb)
            fb->release();
        unlink((dir + "/" + addr + ".rgba").c_str());
        return;
    }
    // The park must be INVISIBLE: if moving the window left special:minimized
    // showing on the monitor (it overlays with the window and its titlebar,
    // so the app "is there but isn't"), hide it. Only our own special ws,
    // never a scratchpad the user opened.
    if (const auto sw = m->m_activeSpecialWorkspace; sw && sw->m_name == "special:minimized")
        m->setSpecialWorkspace(nullptr);
    // THE LAST WINDOW OF ITS WORKSPACE takes nobody's place. The silent move
    // hands the keyboard to another window of the workspace when there is
    // one; when there is none it can leave it ON THE WINDOW JUST PARKED (it
    // does whenever the pointer is on a layer — the bar's minimize pill, the
    // dock — rather than over the bare desktop): typing went to a window in
    // the dock, no focus event was sent, and the OPTIONS bar kept naming the
    // window, its controls and all (Max, 2026-10-12: *"when i minimize all
    // the windows on a WS the pills stay stuck on the last minimized one.
    // they should disapear. (nothing focused"*). Nothing is focused then —
    // said through the compositor, so the event goes out.
    //
    // …and "none" is decided HERE, not assumed: the same silent move that
    // leaves the keyboard on the parked window does so whether or not the
    // workspace has another window to take it. Clearing it outright blanked
    // the bar with a window standing right there (Max, 2026-10-13, minimizing
    // the window beside a picture-in-picture: *"the picture in picture does
    // not gets focuces, the task pill hides"*). The successor is the window
    // the workspace last had focused before this one, else its topmost.
    // (Asked whenever the window had the keyboard and no OTHER window has it
    // now: left on the parked one, or dropped altogether — which is what the
    // compositor does when the only other window there is a pinned one.)
    if (const auto f = Desktop::focusState()->window(); hadFocus && (!f || f == w)) {
        PHLWINDOW  next;
        const auto alive = [&](const PHLWINDOW& o) { return o && o != w && o->m_isMapped && !o->isHidden() && o->workspaceID() == ws; };
        if (const auto wsp = g_pCompositor->getWorkspaceByID(ws)) {
            if (const auto last = wsp->getLastFocusedWindow(); alive(last))
                next = last;
        }
        if (!next)
            for (auto& o : g_pCompositor->m_windows) // bottom to top: the last one standing is the topmost
                if (alive(o))
                    next = o;
        trace("minimize: the keyboard had no window to go to (%s) -> %s", f ? "left on the parked one" : "dropped", next ? windowAddr(next).c_str() : "none");
        Desktop::focusState()->fullWindowFocus(next, Desktop::FOCUS_REASON_DESKTOP_STATE_CHANGE);
    }

    // The app's class rides along so the daemon can badge the tile with the
    // small app icon — resolved by class, like running apps match .desktop.
    const std::string land =
        std::format("min-add {} {} {:.4f} {} {}/{}.rgba {}\n", addr, ws, aspect, minToken(cls), dir, addr, minLine(w->m_title));
    if (fb) {
        MinFly f{fb, from, to, 0.0f, m, land};
        f.lastT = Time::steadyNow();
        g_minFlies.push_back(std::move(f));
    } else
        sendWaverunner(land); // no card, no fly — the entry just appears
    std::erase_if(g_minimized, [&](const MinRec& r) { return r.addr == addr; });
    g_minimized.push_back(MinRec{addr, ws, w});
    trace("minimize %s ws=%d fly=%d", addr.c_str(), (int)ws, (int)(bool)fb);
    damageAll();
}

// `hl.plugin.waveview.minimize("0x…")` — the button's action from a script
// (the daemon, a bind, or a debug shell). Empty/missing address = the
// focused window.
static int luaMinimize(lua_State* L) {
    const char* a = lua_tostring(L, 1);
    PHLWINDOW   w = a && *a ? windowByAddr(a) : Desktop::focusState()->window();
    golemMinimize(w);
    return 0;
}

// `hl.plugin.waveview.restore_min("0x…")` — the dock thumbnail's click. The
// window returns to its workspace, the screen follows, the card flies back
// out of the dock onto it.
static int luaRestoreMin(lua_State* L) {
    const char* a = lua_tostring(L, 1);
    if (!a || !*a)
        return 0;
    if (g_active || g_spreadActive) // the dock is concealed under an overlay; a bind's restore would fly under the map
        return 0;
    if (g_minFlies.empty())
        syncEasySpring(); // the one spring, from rest only (see there)
    const std::string addr = a;
    int64_t           ws   = -1;
    PHLWINDOW         w;
    for (const auto& r : g_minimized)
        if (r.addr == addr) {
            ws = r.ws;
            w  = r.win.lock();
            break;
        }
    if (!w)
        w = windowByAddr(addr); // plugin reloaded since the minimize: the record is gone, the window isn't
    const std::string thumb = minThumbDir() + "/" + addr + ".rgba";
    if (!w) { // the window died while minimized and the destroy path missed it
        std::erase_if(g_minimized, [&](const MinRec& r) { return r.addr == addr; });
        sendWaverunner("min-del " + addr + "\n");
        unlink(thumb.c_str());
        return 0;
    }
    // The window comes to WHERE YOU ARE, not back to where it was minimized
    // (Max, 2026-09-16: "the windows have to come back on the WS im on"). The
    // dock is a per-monitor thing; a click means "give me this window here",
    // so the target is the CURRENT monitor's active workspace, and there is
    // no workspace switch — you don't travel to the window, it travels to
    // you. (`ws` from the record is now unused for placement.)
    (void)ws;
    const auto curMon = g_pCompositor->getMonitorFromCursor();
    const auto here   = curMon ? curMon->activeWorkspaceID() : (w ? w->workspaceID() : 1);
    runDispatcher("movetoworkspacesilent", std::to_string(here) + ",address:" + addr);
    // PARK-VERIFY, the minimize's own rule mirrored: if the move did not take,
    // the window is still parked — keep its record AND its tile (the click is a
    // harmless no-op to retry) rather than un-list a window that is not here.
    if (w->workspaceID() < 0) {
        trace("restore ABORT: %s still on ws %d after move", addr.c_str(), (int)w->workspaceID());
        return 0;
    }
    std::erase_if(g_minimized, [&](const MinRec& r) { return r.addr == addr; });
    Desktop::focusState()->fullWindowFocus(w, Desktop::FOCUS_REASON_CLICK);

    if (const auto m = curMon ? curMon : g_pCompositor->getMonitorFromID(w->monitorID())) {
        // The move just started Hyprland's own arrival fade (0 → 1). Stop it
        // WHOLE for the photograph (a window at alpha 0 renders bare — no bar),
        // then HIDE it: the card is the only thing moving until it lands, and
        // the window appears exactly under it on that frame — one animation.
        setArrivalAlpha(w, 1.f);
        CBox       home{};
        const auto fb = captureCardFly(w, m, home);
        if (fb) {
            const CBox wb = w->getWindowMainSurfaceBox();
            MinFly f{fb, dockTargetBox(m, wb.h > 0.0 ? wb.w / wb.h : 1.6), home, 0.0f, m, ""};
            f.lastT  = Time::steadyNow();
            f.reveal = w;
            setArrivalAlpha(w, 0.f);
            g_minFlies.push_back(std::move(f));
        }
    }
    sendWaverunner("min-del " + addr + "\n");
    unlink(thumb.c_str());
    trace("restore %s -> ws=%d (current)", addr.c_str(), (int)here);
    damageAll();
    return 0;
}

/// Capture a set of whole WORKSPACES, one file each.
///
/// The deck's other half. In Golem's per-workspace stage a tile stands for a
/// desk rather than a window, so its picture has to be the workspace as the user
/// built it — every window where they put it — which is a different render from
/// `captureDeckToDir`'s standalone window, not a crop of it.
///
/// It is the overview's own workspace snapshot (`captureWorkspaces`) reduced to
/// what a thumbnail needs: no tile grid, no backdrop, no per-window crops, and
/// written out instead of kept. The delicate parts are copied from there because
/// they were learned the hard way — the solitary-client reset, hiding the live
/// workspace so its windows do not bleed into every tile, and snapping each
/// workspace's windows on-screen before rendering it.
///
/// Each workspace is written to `<dir>/ws-<id>.rgba`. Returns how many landed.
static int captureDesksToDir(const std::string& wsCsv, int size, double tileAspect, const std::string& dir) {
    if (size <= 0 || size > 1024)
        return 0;

    std::vector<PHLWORKSPACE> wants;
    PHLMONITOR                m;
    for (size_t at = 0; at <= wsCsv.size();) {
        const size_t end = std::min(wsCsv.find(',', at), wsCsv.size());
        const auto   tok = wsCsv.substr(at, end - at);
        at               = end + 1;
        if (tok.empty())
            continue;
        int id = 0;
        try {
            id = std::stoi(tok);
        } catch (...) { continue; }
        const auto ws = g_pCompositor->getWorkspaceByID((WORKSPACEID)id);
        // (A desk of the grid only: a special workspace — a negative id — was
        // made invisible here with nothing to show it again while it stayed
        // active; the night audit, 2026-12-18.)
        if (!ws || id < 1 || ws->m_isSpecialWorkspace)
            continue;
        // The monitor comes from a window on the workspace, the way the window
        // capture takes it from the window itself: one monitor per pass, since a
        // snapshot is rendered for a specific output and is only valid there.
        PHLMONITOR wm;
        for (auto& w : g_pCompositor->m_windows) {
            if (w && w->m_isMapped && !w->isHidden() && w->workspaceID() == ws->m_id) {
                wm = g_pCompositor->getMonitorFromID(w->monitorID());
                break;
            }
        }
        if (!wm)
            continue; // an empty desk has no tile, so nothing is owed one
        if (!m)
            m = wm;
        else if (m != wm)
            continue;
        wants.push_back(ws);
    }
    if (wants.empty() || !m)
        return 0;

    Render::GL::g_pHyprOpenGL->makeEGLCurrent();
    auto out = g_pHyprRenderer->createFB("waveview-desk");
    if (!out->alloc(size, size, DRM_FORMAT_ABGR8888) || !out->isAllocated()) {
        trace("desk-capture: alloc %dx%d failed", size, size);
        return 0;
    }
    // The picture is sRGB (a PNG): said, so the blit into it converts (blitAndRead).
    out->setImageDescription(NColorManagement::getDefaultImageDescription());
    // One monitor-resolution scratch for the whole batch: every workspace
    // renders at exactly this size, so it is allocated once.
    const CBox monbox{0.0, 0.0, m->m_pixelSize.x, m->m_pixelSize.y};
    auto       scratch = g_pHyprRenderer->createFB("waveview-desk-src");
    if (!prepCapture(scratch, monbox.w, monbox.h, m)) {
        out->release();
        return 0;
    }

    const auto startedOn = m->m_activeWorkspace;
    g_pHyprRenderer->m_bBlockSurfaceFeedback = true; // a thumbnail must not drive the client's frame clock
    g_capturing                              = true; // suppress our own render hook
    m->m_solitaryClient.reset(); // else renderWorkspace draws only the one fullscreen window
    if (startedOn)
        startedOn->m_visible = false; // the live workspace's windows would bleed into every tile

    std::vector<uint8_t> px;
    int                  done = 0;
    for (const auto& ws : wants) {
        CRegion fakeDamage{0, 0, INT16_MAX, INT16_MAX};
        g_pHyprRenderer->beginRender(m, fakeDamage, Render::RENDER_MODE_FULL_FAKE, nullptr, scratch);
        glClearColor(0.0F, 0.0F, 0.0F, 0.0F);
        glClear(GL_COLOR_BUFFER_BIT);
        m->m_activeWorkspace = ws; // renderWorkspace draws the monitor's active ws
        // Non-active workspaces are parked offscreen; without this snap the
        // render captures nothing of them. instant=true so the real desktop
        // does not visibly animate.
        g_pDesktopAnimationManager->startAnimation(ws, CDesktopAnimationManager::ANIMATION_TYPE_IN, true, true);
        ws->m_visible = true;
        g_pHyprRenderer->renderWorkspace(m, ws, Time::steadyNow(), monbox);
        ws->m_visible = false;
        g_pDesktopAnimationManager->startAnimation(ws, CDesktopAnimationManager::ANIMATION_TYPE_OUT, false, true);
        g_pHyprRenderer->m_renderData.blockScreenShader = true;
        g_pHyprRenderer->endRender();

        if (!blitAndRead(m, scratch, out, size, tileAspect, px))
            continue;
        if (writeRaw(dir + "/ws-" + std::to_string((int)ws->m_id) + ".rgba", px))
            ++done;
    }

    g_capturing                              = false;
    g_pHyprRenderer->m_bBlockSurfaceFeedback = false;
    m->m_activeWorkspace                     = startedOn;
    if (startedOn) {
        startedOn->m_visible = true;
        g_pDesktopAnimationManager->startAnimation(startedOn, CDesktopAnimationManager::ANIMATION_TYPE_IN, true, true);
    }
    scratch->release();
    out->release();
    return done;
}

// `hl.plugin.waveview.capture_desks(workspaces, size, tile_aspect, dir)` —
// `workspaces` is a comma-separated list of ids; each lands at
// `<dir>/ws-<id>.rgba` as `size`×`size` raw RGBA. Returns how many were written.
// Best effort by contract, exactly like `capture_deck`.
static int luaCaptureDesks(lua_State* L) {
    const char*  wss    = lua_tostring(L, 1);
    const int    size   = (int)lua_tointeger(L, 2);
    const double aspect = lua_tonumber(L, 3);
    const char*  dir    = lua_tostring(L, 4);
    int          n      = 0;
    if (wss && dir)
        n = captureDesksToDir(wss, size, aspect, dir);
    lua_pushinteger(L, n);
    return 1;
}

// `hl.plugin.waveview.capture_deck(addrs, size, tile_aspect, dir)` — `addrs` is a
// comma-separated list of window addresses; each lands at `<dir>/<addr>.rgba` as
// `size`×`size` raw RGBA. Returns how many were written. Best effort by
// contract: the deck falls back to a title-only tile, never to an error.
static int luaCaptureDeck(lua_State* L) {
    const char* addrs = lua_tostring(L, 1);
    const int   size  = (int)lua_tointeger(L, 2);
    const double aspect = lua_tonumber(L, 3);
    const char*  dir    = lua_tostring(L, 4);
    int          n      = 0;
    if (addrs && dir)
        n = captureDeckToDir(addrs, size, aspect, dir);
    lua_pushinteger(L, n);
    return 1;
}

// `hl.plugin.waveview.close()` — shut the overview if it is up, and do nothing
// if it is not.
//
// A toggle cannot serve as a close, and this is where that bit: waverunner shuts
// the map as it opens the stage, and `set_stage` below shuts it too. Through
// `toggle()` the second call REOPENED it, so opening the stage from inside the
// overview left the overview on screen (Max, 2026-09-12). `closeOverview` is
// idempotent by construction — it returns early unless the map is actually up.
static int luaClose(lua_State* L) {
    closeOverview();
    snapCloseSpread(); // "close" means everything of ours off the screen, now
    return 0;
}

// `hl.plugin.waveview.stage_ready()` — waverunner has finished rebuilding the
// STAGE after our `stage-resume`, so the close it was holding may now run.
//
// This is the second beat of `startClose`: the tile we are about to fly into
// still holds a picture of the bare workspace (the map lifted the stage's
// concealment when it opened), so it is RE-PHOTOGRAPHED here — just that one
// tile, the only one the rebuild changed, because a full pass stalls a frame
// and we are about to animate. The zoom then flies into the stage and lands on
// the stage it already shows: no workspace step (Max, 2026-09-17).
//
// waverunner answers whether or not it actually had a stage to rebuild, so the
// ordinary paths (the daemon shutting the map as it opens the stage) cost one
// socket round-trip and not the fallback wait.
// `hl.plugin.waveview.set_veil(a)` — the Lighting veil's strength (0..1),
// laid over the wallpaper the overview floats on (see `g_veil`).
static int luaSetVeil(lua_State* L) {
    g_veil = std::clamp(static_cast<float>(lua_tonumber(L, 1)), 0.0f, 0.9f);
    return 0;
}

// `hl.plugin.waveview.recapture()` — waverunner has just changed the desktop
// under an OPEN map and wants it photographed NOW.
//
// The live timer refuses to capture mid-animation, so opening over a stage used
// to show the STAGE picture for the whole zoom and only pop to the real
// workspace once it settled — the windows "moving out of the way" arrived after
// the map had finished opening, which is what reads as slow no matter how fast
// the zoom is (Max, 2026-09-17, twice). This is the open's half of the close's
// mid-flight morph: same cost, 1-4ms, and the spread then plays ON the zoom.
static int luaRecapture(lua_State*) {
    if (!g_active)
        return 0;
    // Opening over the stage: the picture we opened on had the staged window
    // maximized and its siblings parked. Remember it, so act 1 can WALK the
    // staged window from there and fade the siblings in, instead of the new
    // picture replacing the old in one frame.
    const bool revealing = g_animTarget >= 0.5f && g_openBlend <= 0.0f;
    std::vector<std::pair<PHLWINDOWREF, Rect>> before;
    if (revealing)
        for (const auto& cw : g_wins)
            if (cw.tile == g_zoomTile)
                before.emplace_back(cw.win, cw.logical);
    if (const auto m = ovLay())
        captureWorkspaces(m, ALL_TILES);
    if (revealing) {
        for (auto& cw : g_wins) {
            if (cw.tile != g_zoomTile)
                continue;
            const auto it = std::find_if(before.begin(), before.end(),
                                         [&](const auto& b) { return b.first.lock() && b.first.lock() == cw.win.lock(); });
            if (it == before.end())
                cw.fresh = true;
            else if (std::abs(it->second.x - cw.logical.x) + std::abs(it->second.y - cw.logical.y) +
                         std::abs(it->second.w - cw.logical.w) + std::abs(it->second.h - cw.logical.h) >
                     1.0) {
                cw.from    = it->second;
                cw.hasFrom = true;
            }
        }
    }
    if (g_openHold)
        trace("open: stage picture in after %.0fms (act1=%d)",
              std::chrono::duration<double, std::milli>(Time::steadyNow() - g_openHoldAt).count(), (int)openHasAct1());
    g_openHold = false; // act 1 may begin
    damageAll();
    return 0;
}

static int luaStageReady(lua_State*) {
    if (!g_stageClosePending)
        return 0;
    g_stageClosePending = false;
    // The arrival is already in flight (`startClose`). Re-photograph MID-MOTION —
    // exactly where the open does it, and exactly why the open reads well: its
    // tile morphs while it zooms OUT, and nobody sees a rebuild, they see one
    // movement. Doing it before the motion is what Max saw as *"the rebuilding"*.
    //
    // ONE tile — the one we fly into. The dim is back on the desktop by now and
    // would be baked into whatever we photograph; re-shooting every tile once
    // landed it everywhere as one step (Max, 2026-09-17: *"the dimming should
    // happen at the same time that the windows start coming"*), but the dim is
    // PAINTED over the map instead (`g_stageDimPaint`, same frame, one step),
    // so only the zoom tile needs its new picture: a single-tile pass, ~1 ms.
    if (const auto m = ovLay(); m && g_zoomTile >= 0 && g_zoomTile < N_TILES)
        captureWorkspaces(m, TileMask{1} << g_zoomTile);
    g_stageDimPaint = true; // same frame as the morph: one step, not a growth
    g_stageDimAsk   = true;
    damageAll();
    return 0;
}

// `hl.plugin.waveview.cycle()` — the Mac's Mission Control key (F3). A
// three-press cycle (Max, 2026-09-29: "spread on the first touch, overview the
// second time, close the third time"), unlike Super+R (`toggle`), whose next
// presses tour the places holding windows before closing (see `g_toured`).
// The first press is the spread only where the workspace HIDES something, as
// the gesture's ladder decides it (`wsNeedsSpread`): it used to be the spread
// wherever a window stood, and on the MacBook (Max, 2026-12-26) one window
// answered the key with nothing at all — openSpread refuses a lone window —
// and two tiled ones only went blurred, with the overview a second press away.
//   closed          → the spread where windows hide one another or hang off the
//                     screen; the overview otherwise (a lone window, a tiled desk)
//   spread up       → the overview (the same escalation as the second swipe)
//   overview up     → close
static int luaCycle(lua_State*) {
    if (sessionLocked())
        return 0;
    if (!oursUp() && gameHere()) {
        trace("cycle: a game has %s; nothing opens over it", g_gameScreen.c_str());
        return 0;
    }
    if (g_active && g_animTarget >= 0.5f) {
        closeOverview();
        return 0;
    }
    if (g_spreadActive && g_spreadTarget >= 0.5f) {
        toggle();
        return 0;
    }
    if (!g_active) {
        const auto m = g_pCompositor->getMonitorFromCursor();
        if (m && wsNeedsSpread(m)) {
            openSpread(m);
            if (g_spreadActive) // (a spread that did not open leaves the key to the overview)
                return 0;
        }
    }
    toggle();
    return 0;
}

// `hl.plugin.waveview.spread()` — the 3-up decision without a trackpad (a
// swipe cannot be faked from a script; this is the spread's debug/CLI route,
// same idiom as the toggle dispatch trick). Walks the ladder exactly like the
// gesture: spread when this workspace hides windows, escalate when the spread
// is up, the overview otherwise.
// `hl.plugin.waveview.spread_app("<class>")`: the spread of ONE app's
// windows, from every workspace (waverunner's lone-app "Show all"). An open
// spread gives way to it; over the overview or the stage it does nothing.
static int luaSpreadApp(lua_State* L) {
    const char* cls = lua_tostring(L, 1);
    if (!cls || !*cls || g_active || stagedOn(g_pCompositor->getMonitorFromCursor()))
        return 0;
    // (Over a game: nothing — the spread would take its pointer, gameHere.)
    if (gameHere()) {
        trace("spread_app: a game has %s; nothing opens over it", g_gameScreen.c_str());
        return 0;
    }
    if (g_spreadActive)
        snapCloseSpread(false);
    std::string c = cls;
    std::transform(c.begin(), c.end(), c.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });
    g_spreadApp = c;
    openSpread(g_pCompositor->getMonitorFromCursor());
    trace("spread_app class=%s open=%d wins=%zu", c.c_str(), (int)g_spreadActive, g_spreadWins.size());
    if (!g_spreadActive)
        g_spreadApp.clear();
    return 0;
}

static int luaSpread(lua_State*) {
    if (!oursUp() && gameHere()) {
        trace("spread: a game has %s; nothing opens over it", g_gameScreen.c_str());
        return 0;
    }
    if (!g_active && !g_spreadActive && g_animTarget < 0.5f) {
        const auto m = g_pCompositor->getMonitorFromCursor();
        if (wsNeedsSpread(m)) {
            openSpread(m);
            return 0;
        }
    }
    toggle();
    return 0;
}

// Who holds the keyboard right now — a window's address, a layer's namespace,
// or "none" (the stranded state `kb_focus` exists to repair).
static std::string keyboardHolder() {
    const auto kb = g_pSeatManager->m_state.keyboardFocus.lock();
    if (!kb)
        return "none";
    for (auto& w : g_pCompositor->m_windows)
        if (w && w->wlSurface() && w->wlSurface()->resource() == kb)
            return windowAddr(w);
    for (auto& m : g_pCompositor->m_monitors)
        for (auto& lvl : m->m_layerSurfaceLayers)
            for (auto& ref : lvl)
                if (const auto ls = ref.lock(); ls && ls->wlSurface() && ls->wlSurface()->resource() == kb)
                    return "layer:" + ls->m_namespace;
    return "surface?";
}

// `hl.plugin.waveview.kb_focus("0x…")` — give the KEYBOARD to a window: the
// dock's launcher and the OPTIONS boxes handing it back when their layer lets
// go of it (Max, 2026-09-26: *"when i leave options or menubox the focus has to
// go, with KB focus, to the last focused window on the current workspace"*).
//
// The daemon cannot do this with the `focus` dispatcher. Hyprland 0.55.4 keeps
// remembering the window it had focused while a layer holds the keyboard, and
// when the layer lets go the keyboard lands on NOTHING — and a focus of that
// remembered window is thrown away by `rawWindowFocus`'s first line
// (`pWindow == m_focusWindow && surface == m_focusSurface`: both surfaces are
// null — FocusState.cpp:98; fixed upstream in 0.56, 271b0d1eb4). Naming the
// window's SURFACE makes that comparison false, so the focus goes through —
// the upstream fix's effect, from here, without patching the compositor. No
// pointer warp (the dispatcher's), no bounce through a neighbour (which only
// worked when a second window shared the workspace, and raised it).
//
// The DAEMON chooses the window — the last focused one of the workspace the
// user is on at close time — so a box closed after travelling never yanks back.
// While the map or the spread is up it owns focus; nothing is done.
//
// No window (`kb_focus("")`, a box closed on an empty workspace): forget the
// remembered one instead. Left in place it swallows the NEXT plain focus of it
// too — going back to its workspace would leave the keyboard on nothing again.
static int luaKbFocus(lua_State* L) {
    const char* a = lua_tostring(L, 1);
    if (!a)
        a = "";
    if (g_active || g_spreadActive) {
        trace("kb_focus %s: skipped (the map owns focus)", a);
        return 0;
    }
    if (!*a) {
        Desktop::focusState()->fullWindowFocus(nullptr, Desktop::FOCUS_REASON_OTHER);
        trace("kb_focus: none (stale focus cleared)");
        return 0;
    }
    const auto w = windowByAddr(a);
    if (!w || !w->m_isMapped || w->isHidden() || !w->m_workspace || !w->wlSurface() || !w->wlSurface()->resource()) {
        trace("kb_focus %s: no such window", a);
        return 0;
    }
    const auto surf = w->wlSurface()->resource();
    Desktop::focusState()->fullWindowFocus(w, Desktop::FOCUS_REASON_OTHER, surf);
    // A window on a hidden workspace: that call only switched to it, and the
    // switch's own focus of the window can be swallowed the same way — once
    // it is visible, name the surface again.
    if (g_pSeatManager->m_state.keyboardFocus.lock() != surf)
        Desktop::focusState()->fullWindowFocus(w, Desktop::FOCUS_REASON_OTHER, surf);
    trace("kb_focus %s -> keyboard on %s", a, keyboardHolder().c_str());
    return 0;
}

// `hl.plugin.waveview.move_snapped("0x…", x, y)` — move a floating window to
// (x, y) (its box's top-left, global logical px) THROUGH THE COMPOSITOR'S OWN
// SNAP, exactly as a pointer drag of its title bar does (DragController: the
// new position, `performSnap`, set, warp). The dock's pill drags the window by
// steps of its own; with a snap of its own it was not the same magnetism —
// 24 px, screen edges only, the title bar tucked under the top bar (Max,
// 2026-10-14: "it is not the same when i drag a window from the pill than
// from the titlebar"). Returns the position it landed on.
static int luaMoveSnapped(lua_State* L) {
    const char* a = lua_tostring(L, 1);
    const double x = lua_tonumber(L, 2);
    const double y = lua_tonumber(L, 3);
    // (Finite numbers only: a NaN kept in the window's box later aborted the
    // compositor in the spread's layout — the night audit, 2026-12-18.)
    if (!std::isfinite(x) || !std::isfinite(y)) {
        lua_pushnil(L);
        return 1;
    }
    const auto w = a && *a ? windowByAddr(a) : nullptr;
    const auto t = w && w->m_isMapped ? w->layoutTarget() : nullptr;
    if (!t) {
        lua_pushnil(L);
        return 1;
    }
    static auto SNAPENABLED = CConfigValue<Config::INTEGER>("general:snap:enabled");
    Vector2D    newPos{x, y};
    Vector2D    newSize = t->position().size();
    if (*SNAPENABLED && w->m_isFloating)
        g_layoutManager->performSnap(newPos, newSize, t, MBIND_MOVE, -1, newSize);
    newPos = newPos.round();
    t->setPositionGlobal({newPos, newSize});
    t->warpPositionSize();
    lua_pushnumber(L, newPos.x);
    lua_pushnumber(L, newPos.y);
    return 2;
}

// `hl.plugin.waveview.resize_snapped("0x…", x, y, w, h)` — set a floating
// window's box (global logical px) THROUGH THE COMPOSITOR'S OWN SNAP, as a
// border resize does (DragController: clamp to the window's limits,
// `performSnap` in resize mode, clamp again, set, warp). The dock's pinch
// grows a window about its centre, so all four corners are moving and each
// edge may stick (Max, 2026-10-14: "make pinch resize snap like the border
// resize").
static int luaResizeSnapped(lua_State* L) {
    const char* a = lua_tostring(L, 1);
    // (Finite numbers only, and a size no screen needs past 16384 logical px:
    // a NaN kept in the window's box aborted the compositor in the spread's
    // layout, a huge one made its captures too big for the GPU — the night
    // audit, 2026-12-18.)
    for (int i = 2; i <= 5; i++) {
        if (!std::isfinite(lua_tonumber(L, i)))
            return 0;
    }
    if (lua_tonumber(L, 4) > 16384 || lua_tonumber(L, 5) > 16384)
        return 0;
    const auto  w = a && *a ? windowByAddr(a) : nullptr;
    const auto  t = w && w->m_isMapped ? w->layoutTarget() : nullptr;
    if (!t)
        return 0;
    static auto    SNAPENABLED = CConfigValue<Config::INTEGER>("general:snap:enabled");
    const Vector2D MINSIZE     = t->minSize().value_or(Vector2D{MIN_WINDOW_SIZE, MIN_WINDOW_SIZE});
    const Vector2D MAXSIZE     = t->maxSize().value_or(Math::VECTOR2D_MAX);
    const Vector2D begin       = t->position().size();
    Vector2D       newSize     = Vector2D{lua_tonumber(L, 4), lua_tonumber(L, 5)}.clamp(MINSIZE, MAXSIZE);
    // Centred on what was asked, whatever size the limits allowed.
    Vector2D newPos = Vector2D{lua_tonumber(L, 2), lua_tonumber(L, 3)} + (Vector2D{lua_tonumber(L, 4), lua_tonumber(L, 5)} - newSize) / 2.0;
    if (*SNAPENABLED && w->m_isFloating) {
        g_layoutManager->performSnap(newPos, newSize, t, MBIND_RESIZE, Layout::CORNER_TOPLEFT | Layout::CORNER_TOPRIGHT | Layout::CORNER_BOTTOMLEFT | Layout::CORNER_BOTTOMRIGHT, begin);
        newSize = newSize.clamp(MINSIZE, MAXSIZE);
    }
    CBox wb = {newPos, newSize};
    wb.round();
    t->setPositionGlobal(wb);
    t->warpPositionSize();
    return 0;
}

// `hl.plugin.waveview.debug_state()` — every sticky flag, to the trace. For the
// moment something feels stuck (a swipe that bounces back, a pointer that stays
// hidden): dump it BEFORE reloading — a reload throws the evidence away (the
// 2026-09-26 swipe bounce died with an unload, twice, unexplained).
// `hl.plugin.waveview.turn_debug(k)` — which of the square's symmetries a
// quarter turn takes (rigs calibrating `turnedOf`); -1 = the built-in one.
static int luaTurnDebug(lua_State* L) {
    g_turnMap = (int)lua_tointeger(L, 1);
    trace("turn: map %d", g_turnMap);
    return 0;
}

static int luaDebugState(lua_State*) {
    const auto& dc  = g_layoutManager->dragController();
    const auto  foc = Desktop::focusState()->window();
    trace("STATE grid: pages=%d screenPages=%zu page=%d", pageCount(), g_pages.size(), g_page);
    trace("STATE ov: active=%d anim=%.2f>%.2f land=%.2f blend=%.2f hold=%d fromStage=%d fromSpread=%d linger=%d base=%lld page=%d toured=%zu edge=%d scroll=%.2f "
          "| spread=%d %.2f>%.2f | stage=%d closePending=%d stageSwipe=%d | busy=%d resizing=%d resizeWin=%d dragWin=%d dragReal=%d "
          "dragMoved=%d pressTile=%d hover=%d pick=%d warpPending=%d warpHid=%d watch=%d | swipeLive=%d fired=%d fingers=%d "
          "| flies=%zu minimized=%zu freePending=%d resizeDragSent=%d captureMon=%d | hypr: dragTarget=%d mode=%d focused=%s ws=%d",
          (int)g_active, g_anim, g_animTarget, g_landAnim, g_openBlend, (int)g_openHold, (int)g_openedFromStage,
          (int)g_openFromSpread, g_closeLinger, (long long)g_base, g_page, g_toured.size(), (int)g_edgeHold, g_scrollProg, (int)g_spreadActive, g_spreadAnim, g_spreadTarget,
          (int)g_stageMode, (int)g_stageClosePending, (int)g_stageSwipe, (int)g_busy, (int)g_resizing, (int)(bool)g_resizeWin.lock(),
          (int)(bool)g_dragWin.lock(), (int)g_dragReal, (int)g_dragMoved, g_pressTile, (int)(bool)g_hoverWin.lock(),
          (int)(bool)g_ovPick.lock(), (int)g_warpPending, (int)g_warpHidCursor, (int)(bool)g_watchWin.lock(), (int)g_swipeLive,
          (int)g_swipeFired, (int)g_swipeFingers, g_minFlies.size(), g_minimized.size(), (int)g_freePending, (int)g_resizeDragSent,
          (int)(bool)g_captureMon.lock(), (int)(bool)dc->target(), (int)dc->mode(), foc ? windowAddr(foc).c_str() : "none",
          foc ? (int)foc->workspaceID() : 0);
    // The map's tiles in GLOBAL LOGICAL coordinates (what `hl.dsp.cursor.move`
    // takes), so a test can aim at a tile instead of guessing the grid. The
    // page shown: another screen's is fitted onto this one's.
    if (const auto m = g_active ? ovLay() : g_captureMon.lock()) {
        Rect        tiles[N_TILES];
        const int   n = computeTiles(m, tiles);
        std::string out;
        for (int i = 0; i < n && i < pageCount() * TILES_PER_PAGE; ++i) {
            const Vector2D tl = drawSpaceToGlobal(m, Vector2D{tiles[i].x, tiles[i].y});
            const Vector2D br = drawSpaceToGlobal(m, Vector2D{tiles[i].x + tiles[i].w, tiles[i].y + tiles[i].h});
            out += std::format("{}:{:.0f},{:.0f},{:.0f},{:.0f} ", i + 1, tl.x, tl.y, br.x - tl.x, br.y - tl.y);
        }
        trace("STATE tiles: %s", out.c_str());
    }
    trace("STATE bars: %s", Bars::debugState().c_str());
    trace("STATE keyboard: %s (focused window %s)", keyboardHolder().c_str(),
          Desktop::focusState()->window() ? windowAddr(Desktop::focusState()->window()).c_str() : "none");
    return 0;
}

// `hl.plugin.waveview.set_stage(true|false)` — waverunner tells us when Golem's
// STAGE mode owns the screen. Entering also shuts the overview if it happens to
// be open, so the stage never comes up underneath it.
static int luaSetStage(lua_State* L) {
    g_stageMode           = lua_toboolean(L, 1) != 0;
    const char* const mon = lua_gettop(L) >= 2 ? lua_tostring(L, 2) : nullptr;
    g_stageMon            = g_stageMode && mon ? mon : "";
    trace("stage %s on '%s'", g_stageMode ? "on" : "off", g_stageMon.c_str());
    if (g_stageMode && g_active && stagedOn(g_captureMon.lock()))
        closeOverview();
    if (g_stageMode && stagedOn(g_pCompositor->getMonitorFromCursor()))
        snapCloseSpread(); // the stage takes the whole screen; nothing to glide over
    return 0;
}

// `hl.plugin.waveview.staged_here()` — whether the stage is on the screen with
// the keyboard (Golem's Super+[1-9]: the deck's N-th there, a desk elsewhere).
static int luaStagedHere(lua_State* L) {
    lua_pushboolean(L, stagedOn(Desktop::focusState()->monitor()));
    return 1;
}

// THE STAGE'S INSET ON ONE SCREEN. `hl.plugin.waveview.stage_gaps("<screen>",
// top, side, bottom, desk)` adds the stage's workspace rules for that screen
// alone — the smart-gaps selectors (one tiled window, one fullscreen one) for a
// task, and every workspace of the screen for a desk — and `stage_gaps("")`
// takes them away. A rule declared through the config can be overridden but
// never removed, so from waverunner the inset could only ever be every
// screen's; here it is added to the list and taken out of it again.
static std::vector<std::string> g_stageRuleKeys;
static void                     dropStageRules() {
    if (g_stageRuleKeys.empty())
        return;
    auto& rules = Config::workspaceRuleMgr()->m_rules;
    std::erase_if(rules, [](const Config::CWorkspaceRule& r) { return std::ranges::find(g_stageRuleKeys, r.m_workspaceString) != g_stageRuleKeys.end(); });
    g_stageRuleKeys.clear();
}
static void relayoutAll() {
    for (const auto& m : g_pCompositor->m_monitors)
        if (m && m->m_enabled)
            g_layoutManager->recalculateMonitor(m);
}
static int luaStageGaps(lua_State* L) {
    const char* const mon = lua_tostring(L, 1);
    dropStageRules();
    if (mon && *mon) {
        const int64_t top = lua_tointeger(L, 2), side = lua_tointeger(L, 3), bottom = lua_tointeger(L, 4);
        const bool    desk = lua_toboolean(L, 5) != 0;
        auto          add  = [&](const std::string& sel) {
            Config::CWorkspaceRule r;
            r.m_workspaceString = sel;
            r.m_workspaceId     = WORKSPACE_INVALID;
            r.m_enabled         = true;
            r.m_gapsOut         = Config::CCssGapData(top, side, bottom, side);
            r.m_gapsIn          = Config::CCssGapData(5);
            Config::workspaceRuleMgr()->m_rules.push_back(r);
            g_stageRuleKeys.push_back(sel);
        };
        const std::string m = mon;
        // Last in the list, so they win the merge over the config's own.
        if (desk)
            add("m[" + m + "]");
        add("m[" + m + "]w[tv1]");
        add("m[" + m + "]f[1]");
    }
    trace("stage gaps on '%s': %zu rules", mon ? mon : "", g_stageRuleKeys.size());
    relayoutAll();
    return 0;
}

// WHAT A WINDOW IS, TOLD TO WAVERUNNER (2.53). Two things Hyprland keeps to
// itself and waverunner needs:
//
//  * A window BEGAN OR STOPPED FLOATING. The event socket says nothing of a
//    float toggle (there is no `changefloatingmode` in this Hyprland), so the
//    bar's state pill went on saying "tiled" over a floating window until the
//    focus next moved, and Golem's STAGE fitted it only at its next layout
//    poll (Max's Super+Z, 2026-12-26). But Hyprland re-evaluates the window's
//    rules for it — `CWindowTarget::setFloating` → `propertiesChanged` →
//    `window.updateRules`, emitted "for plugins" — so that is heard here,
//    compared with what the window was, and told: `window-floated 0x… 1|0`.
//  * A window is a DIALOG of another (it has a parent, or is modal). The
//    clients list waverunner reads says nothing of a window's parent; its
//    tags it does say, so such a window wears `golem-transient`. On the stage
//    a dialog floats over the staged desk at its own size and does not count
//    as one of the desk's windows (stage.rs, `plan_fit`). Set on the tag
//    keeper directly, as the bars' `golem-square-top` is: nothing re-evaluates
//    rules for it, so hearing `updateRules` cannot call itself.
//
// Nothing else is asked of the plugin for either; 2.52's contract stands.
static constexpr const char*                  TRANSIENT_TAG = "golem-transient";
static std::unordered_map<const void*, bool> g_floatSeen; // window -> whether it floated when last looked at
static void                                   noteWindowKind(PHLWINDOW w, bool tell) {
    if (!w || !w->m_isMapped)
        return;
    if (w->m_ruleApplicator) {
        const bool transient = w->parent() || w->isModal();
        if (transient != w->m_ruleApplicator->m_tagKeeper.isTagged(TRANSIENT_TAG, true))
            w->m_ruleApplicator->m_tagKeeper.applyTag(std::string(transient ? "+" : "-") + TRANSIENT_TAG);
    }
    const bool floats      = w->m_isFloating;
    const auto [it, fresh] = g_floatSeen.try_emplace(w.get(), floats);
    if (fresh || it->second == floats)
        return;
    it->second = floats;
    if (tell)
        sendWaverunner(std::format("window-floated 0x{:x} {}\n", (uintptr_t)w.get(), floats ? 1 : 0));
}

// THE STAGE BORROWS A DESK (2.52). `hl.plugin.waveview.stage_desk(id,
// "<screen>", show)` — desk `id` goes to `<screen>`, laid out there at once,
// and NOTHING ELSE MOVES: the keyboard stays where it is, and a screen that was
// showing the desk shows an EMPTY one meanwhile — never another of its own
// desks, never one taken from a third screen (`bringHere`'s "one desk
// further" is for a desk the owner asked for; here the owner asked for
// nothing on that screen, so nothing else may appear there). `show`: the desk
// is put on show on `<screen>`, again without the keyboard — how a borrowed
// desk goes back to being what its screen shows (the empty one it leaves goes
// by itself). True when the desk is on `<screen>` afterwards.
//
// The whole contract with waverunner for another screen's desk on Golem's
// STAGE (Max, 2026-12-26: "todas las ventanas (de todas las pantallas)"):
// waverunner says which desk, where, and whether it is shown there; WHAT MUST
// BE UNDONE — the desk's own screen, whether it was on show, where each
// floating window of it stood — is waverunner's record, kept in its
// breadcrumb (stage.rs, `Loan`), so a plugin reloaded mid-stage owes nothing.
// A desk on show on the screen it leaves is the one case this must not be
// called in from the stage's own screen with the keyboard on it: waverunner
// puts that screen on a desk of its own first.
static int luaStageDesk(lua_State* L) {
    const int64_t     id   = (int64_t)lua_tointeger(L, 1);
    const char* const name = lua_tostring(L, 2);
    const bool        show = lua_toboolean(L, 3) != 0;
    PHLMONITOR        to;
    if (name && *name)
        for (const auto& mon : g_pCompositor->m_monitors)
            if (mon && mon->m_enabled && mon->m_name == name)
                to = mon;
    const auto ws = id >= 1 ? g_pCompositor->getWorkspaceByID(id) : nullptr;
    if (!to || !ws || ws->m_isSpecialWorkspace) {
        trace("stage desk %lld -> '%s': no such desk or screen", (long long)id, name ? name : "");
        lua_pushboolean(L, false);
        return 1;
    }
    const auto from = ws->m_monitor.lock();
    if (from && from != to) {
        if (from->m_activeWorkspace == ws) {
            // The first desk nobody has (and no rule gives to another
            // screen): made on the screen the borrowed one leaves, and put
            // on show there BEFORE the move — a desk that is not on show
            // moves without Hyprland choosing what its screen shows next.
            const auto key = screenRuleKey(from);
            int64_t    spare = 1;
            for (; spare < 100000; ++spare) {
                const auto bound = Config::workspaceRuleMgr()->getBoundMonitorStringForWS(std::to_string(spare));
                if (!g_pCompositor->getWorkspaceByID(spare) && (bound.empty() || bound == key || bound == from->m_name))
                    break;
            }
            if (const auto empty = g_pCompositor->createNewWorkspace(spare, from->m_id))
                from->changeWorkspace(empty, false, true, true);
            trace("stage desk %lld: %s shows the empty desk %lld meanwhile", (long long)id, from->m_name.c_str(), (long long)spare);
        }
        deskToScreen(ws, to);
    }
    // (2.54) Shown only once it IS on `<screen>`. A desk with no screen of
    // its own (`from` null: its screen went, and nothing has carried it yet)
    // is not moved above, and a move can be refused — and `changeWorkspace`
    // was then called on `<screen>` for a desk that stood on another, or on
    // none: that screen put on a desk that is not its own.
    const bool there = ws->m_monitor.lock() == to;
    if (show && there && to->m_activeWorkspace != ws)
        to->changeWorkspace(ws, false, true, true);
    trace("stage desk %lld -> %s (show=%d): %s", (long long)id, to->m_name.c_str(), (int)show, there ? "there" : "NOT there");
    lua_pushboolean(L, there);
    return 1;
}

// `hl.plugin.waveview.card("0x…"|"*", true|false)` — waverunner says which
// windows its card is on for; their title bars' card button shows it.
static int luaCard(lua_State* L) {
    const char* a = lua_tostring(L, 1);
    if (a && *a)
        Bars::setCard(a, lua_toboolean(L, 2) != 0);
    return 0;
}

// `hl.plugin.waveview.bars(floating, tiled, right, colors)` — waverunner tells
// us the owner's choice of title bars (Controls → Tiles): a bar on the
// floating windows, on the windows in the layout, the three discs at the
// right, in colour. Asked for as the bars start (`title-bars`).
static int luaBars(lua_State* L) {
    Bars::setOptions(SGolemBarOptions{
        .floating = lua_toboolean(L, 1) != 0,
        .tiled    = lua_toboolean(L, 2) != 0,
        .right    = lua_toboolean(L, 3) != 0,
        .colors   = lua_toboolean(L, 4) != 0,
    });
    return 0;
}

// `hl.plugin.waveview.corners(square)` — waverunner tells us the owner's
// windows are square (Controls → Rounded corners), or round again: the bars'
// buttons, the overview's and the spread's cards and the minimize's flight
// follow. Sent with the bars' choice when the bars ask, and at every change.
static int luaCorners(lua_State* L) {
    Bars::setSquare(lua_toboolean(L, 1) != 0);
    // An overview or a spread up now is drawn again at its next frame.
    for (auto& m : g_pCompositor->m_monitors)
        if (m)
            g_pHyprRenderer->damageMonitor(m);
    return 0;
}

APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    {
        std::lock_guard lk(g_sendMx);
        g_sendQuit = false;
    }
    g_sender = std::thread(senderLoop);
    PHANDLE = handle;
    // Entry point for the keybind. This Lua-config Hyprland routes `hyprctl
    // dispatch` through hl.dispatch(), which only accepts built-in hl.dsp.*
    // dispatchers — plugin dispatchers (addDispatcherV2) never surface there. So
    // a Lua function is the ONLY reachable trigger; bind it deferred so the lookup
    // happens at keypress (plugin loads after config eval):
    //   hl.bind(mainMod .. " + G", function() hl.plugin.waveview.toggle() end)
    HyprlandAPI::addLuaFunction(handle, "waveview", "toggle", luaToggle);
    HyprlandAPI::addLuaFunction(handle, "waveview", "game", luaGame);
    HyprlandAPI::addLuaFunction(handle, "waveview", "bring", luaBring);
    HyprlandAPI::addLuaFunction(handle, "waveview", "own_swipe", luaOwnSwipe);
    HyprlandAPI::addLuaFunction(handle, "waveview", "seed_desks", luaSeed);
    HyprlandAPI::addLuaFunction(handle, "waveview", "swipe_test", luaSwipeTest);
    HyprlandAPI::addLuaFunction(handle, "waveview", "gesture_test", luaGestureTest);
    HyprlandAPI::addLuaFunction(handle, "waveview", "close", luaClose);
    HyprlandAPI::addLuaFunction(handle, "waveview", "stage_ready", luaStageReady);
    HyprlandAPI::addLuaFunction(handle, "waveview", "recapture", luaRecapture);
    HyprlandAPI::addLuaFunction(handle, "waveview", "set_veil", luaSetVeil);
    HyprlandAPI::addLuaFunction(handle, "waveview", "debug_state", luaDebugState);
    HyprlandAPI::addLuaFunction(handle, "waveview", "turn_debug", luaTurnDebug);
    HyprlandAPI::addLuaFunction(handle, "waveview", "kb_focus", luaKbFocus);
    HyprlandAPI::addLuaFunction(handle, "waveview", "move_snapped", luaMoveSnapped);
    HyprlandAPI::addLuaFunction(handle, "waveview", "resize_snapped", luaResizeSnapped);
    HyprlandAPI::addLuaFunction(handle, "waveview", "spread", luaSpread);
    HyprlandAPI::addLuaFunction(handle, "waveview", "spread_app", luaSpreadApp);
    HyprlandAPI::addLuaFunction(handle, "waveview", "cycle", luaCycle);
    HyprlandAPI::addLuaFunction(handle, "waveview", "minimize", luaMinimize);
    HyprlandAPI::addLuaFunction(handle, "waveview", "restore_min", luaRestoreMin);
    HyprlandAPI::addLuaFunction(handle, "waveview", "set_stage", luaSetStage);
    HyprlandAPI::addLuaFunction(handle, "waveview", "staged_here", luaStagedHere);
    HyprlandAPI::addLuaFunction(handle, "waveview", "stage_gaps", luaStageGaps);
    HyprlandAPI::addLuaFunction(handle, "waveview", "stage_desk", luaStageDesk);
    HyprlandAPI::addLuaFunction(handle, "waveview", "card", luaCard);
    HyprlandAPI::addLuaFunction(handle, "waveview", "bars", luaBars);
    HyprlandAPI::addLuaFunction(handle, "waveview", "corners", luaCorners);
    HyprlandAPI::addLuaFunction(handle, "waveview", "capture_deck", luaCaptureDeck);
    HyprlandAPI::addLuaFunction(handle, "waveview", "capture_desks", luaCaptureDesks);
    g_renderListener = Event::bus()->m_events.render.stage.listen([](eRenderStage s) { onRender(s); });
    g_keyListener    = Event::bus()->m_events.input.keyboard.key.listen(onKey);
    g_moveListener   = Event::bus()->m_events.input.mouse.move.listen(onMouseMove);
    g_buttonListener = Event::bus()->m_events.input.mouse.button.listen(onMouseButton);
    g_axisListener   = Event::bus()->m_events.input.mouse.axis.listen(onMouseAxis);
    // (A beat after loading: the load's own config reload is rebuilding the
    // workspace rules right now, and with none every desk looks at home.)
    // ⛔ REMOVED IN PLUGIN_EXIT like every timer: one left with the event loop
    // is destroyed by it AFTER this library is unmapped, and its callback's
    // destructor lives here — that took the compositor down on 2026-11-13
    // (the unload of the build that first had this timer, as a function-local
    // static never removed).
    g_seedTimer = makeShared<CEventLoopTimer>(std::chrono::milliseconds(1500), onSeedTimer, nullptr);
    g_pEventLoopManager->addTimer(g_seedTimer);
    g_monitorAddedListener = Event::bus()->m_events.monitor.added.listen([](PHLMONITOR) {
        learnScreenNames();
        // Hyprland sends every desk to its rule's screen once the connect is
        // through (queued at the top of CMonitor::onConnect): ours after it.
        g_restoreDesksLock = g_pEventLoopManager->doLaterLock([] { restoreDesks(); });
    });
    learnScreenNames();
    g_swipeBeginListener  = Event::bus()->m_events.gesture.swipe.begin.listen(onSwipeBegin);
    g_swipeUpdateListener = Event::bus()->m_events.gesture.swipe.update.listen(onSwipeUpdate);
    g_swipeEndListener    = Event::bus()->m_events.gesture.swipe.end.listen(onSwipeEnd);
    // Golem's titlebars for floating windows (src/hyprbars/, a stripped fork of
    // hyprbars — see PROVENANCE.md there). They live in this plugin rather than
    // beside it so there is ONE thing to keep in ABI lockstep with Hyprland.
    Bars::init(handle);
    // The bars have just been made and know nothing of the card: ask
    // waverunner which windows it is on for (it answers through
    // `hl.plugin.waveview.card`, once this load has returned). Without
    // this a reloaded plugin's card buttons all read "off".
    sendWaverunner("card bars\n");
    g_windowOpenListener = Event::bus()->m_events.window.open.listen([](PHLWINDOW w) {
        golemNavForget(w); // a new webapp window starts with no arrows (golemBar.cpp)
        Bars::onWindowOpen(w);
        watchWindowCommits(w);
        noteWindowKind(w, false); // as it opens: what it is, nothing to tell yet
        if (w)
            markDirty(w->workspaceID());
    });
    for (auto& w : g_pCompositor->m_windows) { // the windows that were here before us
        watchWindowCommits(w);
        noteWindowKind(w, false);
    }
    g_windowRulesListener = Event::bus()->m_events.window.updateRules.listen([](PHLWINDOW w) { noteWindowKind(w, true); });
    g_windowPinListener = Event::bus()->m_events.window.pin.listen([](PHLWINDOW w) {
        // The bar draws its pushpin from the window's own state, so all a
        // pin from elsewhere needs is a repaint.
        if (w)
            g_pHyprRenderer->damageWindow(w);
    });
    g_windowTitleListener = Event::bus()->m_events.window.title.listen([](PHLWINDOW w) {
        if (w)
            markDirty(w->workspaceID());
    });
    g_focusDiagListener = Event::bus()->m_events.window.active.listen([](PHLWINDOW w, Desktop::eFocusReason r) {
        const auto m = g_pCompositor->getMonitorFromCursor();
        trace("FOCUS %s ws=%d reason=%d (monitor on ws %d) swipeLive=%d", w ? windowAddr(w).c_str() : "none", w ? (int)w->workspaceID() : 0,
              (int)r, m ? (int)m->activeWorkspaceID() : 0, (int)g_swipeLive);
    });
    g_wsDiagListener = Event::bus()->m_events.workspace.active.listen(
        [](PHLWORKSPACE ws) { trace("WS ACTIVE %d swipeLive=%d", ws ? (int)ws->m_id : 0, (int)g_swipeLive); });
    // A window that dies while minimized must leave the dock too — and its
    // record must go, because Hyprland REUSES window pointer addresses.
    g_windowDestroyListener = Event::bus()->m_events.window.destroy.listen([](PHLWINDOW w) {
        unwatchWindow(w);
        g_floatSeen.erase(w.get()); // (Hyprland hands the address out again)
        if (w)
            markDirty(w->workspaceID());
        const std::string addr = windowAddr(w);
        const bool        had  = std::erase_if(g_minimized, [&](const MinRec& r) { return r.addr == addr; }) > 0;
        if (had) {
            sendWaverunner("min-del " + addr + "\n");
            unlink((minThumbDir() + "/" + addr + ".rgba").c_str());
        }
    });
    g_liveTimer      = makeShared<CEventLoopTimer>(std::nullopt, onLiveTimer, nullptr);
    g_pEventLoopManager->addTimer(g_liveTimer);
    g_dragCheckTimer = makeShared<CEventLoopTimer>(std::nullopt, onDragCheckTimer, nullptr);
    g_pEventLoopManager->addTimer(g_dragCheckTimer);
    g_handTimer = makeShared<CEventLoopTimer>(std::nullopt, onHandTimer, nullptr);
    g_pEventLoopManager->addTimer(g_handTimer);
    g_minReapTimer = makeShared<CEventLoopTimer>(std::nullopt, onMinReapTimer, nullptr);
    g_pEventLoopManager->addTimer(g_minReapTimer);
    g_dockWatchTimer = makeShared<CEventLoopTimer>(std::chrono::milliseconds(1000), onDockWatchTimer, nullptr);
    g_pEventLoopManager->addTimer(g_dockWatchTimer);
    // Bump on every behavior change: crash reports print this, and it's the
    // only way to tell a stale loaded .so from the freshly built one.
    return {"waveview", "Live 3x3 workspace overview (Rust brain + C++ shim)", "max", "2.54"};
}

APICALL EXPORT void PLUGIN_EXIT() {
    // (Both listeners let go here, as every other one: only their static
    // destructors at dlclose did it — the night audit, 2026-12-18.)
    g_axisListener.reset();
    g_monitorAddedListener.reset();
    if (g_traceFile) {
        fclose(g_traceFile);
        g_traceFile = nullptr;
    }
    // The stage's rules for one screen are ours to take away: left behind, that
    // screen would keep the stage's inset with nothing to end it.
    if (!g_stageRuleKeys.empty()) {
        dropStageRules();
        relayoutAll();
    }
    // Unloading while the overview draws is how the 2026-08-30 crash happened:
    // our CUVTexElement/CUVResetElement vtables live in this .so, and Hyprland
    // clears the PREVIOUS frame's pass at the START of the next one
    // (CRenderPass::clear() is beginRender's first call) — so a hot-unload
    // mid-draw leaves queued elements whose virtual dtors point into unmapped
    // memory. Hard-close first, then flush the pass while we're still mapped.
    if (g_active) {
        restoreOriginal(); // ends a live drag; float + workspace restored
        notifyWaverunner(false);
    } else if (g_spreadActive)
        notifyWaverunner(false); // the dock must come back when we go
    // Unloaded mid-open-warp: hand the pointer back before our code is gone,
    // or the session is left with an invisible cursor and no one to restore it.
    g_shapeWantSet = false;
    g_warpPending  = false;
    g_warpWin.reset();
    endWarpHide();
    // Nothing of ours may run after we are gone: what a frame noted for the
    // pointer is done now, and the queued calls (our code) are taken back.
    flushCursorLater();
    g_cursorLaterLock.reset();
    g_warpLaterLock.reset();
    g_warpLaterArmed = false;
    g_closeNetLock.reset();
    g_pushSettleLock.reset();
    g_restoreDesksLock.reset();
    g_active     = false;
    repinAfterMap(false); // unloaded with the map up: nothing may stay unpinned behind us
    g_animTarget = 0.0f;
    g_landAnim   = 0.0f;
    g_closeLinger = 0;
    g_freePending = false; // PLUGIN_EXIT frees synchronously below
    g_spreadActive = false;
    g_spreadTarget = 0.0f;
    g_spreadHover.reset();
    g_spreadPick.reset();
    g_spreadMon.reset();
    g_dragWin.reset();
    g_hoverWin.reset();
    g_watchWin.reset();
    g_resizing = false;
    g_resizeWin.reset();
    resetEdgeCursor();
    g_commit  = {};
    g_pending = {};
    // The bars hold per-window decorations and their own listeners; drop them
    // while this .so is still mapped, for the same reason the render pass is
    // flushed above.
    g_windowOpenListener.reset();
    g_windowDestroyListener.reset();
    g_windowRulesListener.reset();
    g_floatSeen.clear();
    g_windowPinListener.reset();
    g_windowTitleListener.reset();
    g_commitListeners.clear();
    g_winSigs.clear();
    g_focusDiagListener.reset();
    g_wsDiagListener.reset();
    for (auto& f : g_minFlies) // a restore cut short by the unload must not leave its window invisible
        setArrivalAlpha(f.reveal.lock(), 1.f);
    for (auto& f : g_minFlies) // fly textures die with the .so; the minimized RECORDS stay meaningful to a reload via windowByAddr
        if (f.fb)
            f.fb->release();
    g_minFlies.clear();
    for (auto& fb : g_minReap)
        if (fb)
            fb->release();
    g_minReap.clear();
    if (g_minReapTimer) {
        g_pEventLoopManager->removeTimer(g_minReapTimer);
        if (g_dockWatchTimer)
            g_pEventLoopManager->removeTimer(g_dockWatchTimer);
        g_dockWatchTimer.reset();
        g_minReapTimer.reset();
    }
    Bars::shutdown();
    g_renderListener.reset();
    g_keyListener.reset();
    g_moveListener.reset();
    g_buttonListener.reset();
    g_swipeBeginListener.reset();
    g_swipeUpdateListener.reset();
    g_swipeEndListener.reset();
    if (g_liveTimer) {
        g_pEventLoopManager->removeTimer(g_liveTimer);
        g_liveTimer.reset();
    }
    if (g_seedTimer) {
        g_pEventLoopManager->removeTimer(g_seedTimer);
        g_seedTimer.reset();
    }
    // The desk swipe's and the push's state: nothing of ours may be left
    // half-way, and no picture kept.
    g_ds = {};
    pushOutDrop();
    g_dragCarry = {};
    g_floatTrips.clear();
    if (g_resizeDragSent) {
        g_resizeDragSent = false;
        sendWaverunner("resize-drag-off\n");
    }
    if (g_dragCheckTimer) {
        g_pEventLoopManager->removeTimer(g_dragCheckTimer);
        g_dragCheckTimer.reset();
    }
    if (g_handTimer) {
        g_pEventLoopManager->removeTimer(g_handTimer);
        g_handTimer.reset();
    }
    freeCaptures();
    freeSpread();
    // Destroy any of OUR queued pass elements now, not next frame. Stock
    // elements die a frame early with them: harmless, the pass rebuilds.
    g_pHyprRenderer->m_renderPass.clear();
    damageAll();
    g_ownedButtons.clear();
    g_ownedKeys.clear();
    // LAST: drain and join the sender — no thread of ours may outlive the .so.
    {
        std::lock_guard lk(g_sendMx);
        g_sendQuit = true;
    }
    g_sendCv.notify_one();
    if (g_sender.joinable())
        g_sender.join();
}
