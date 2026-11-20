#define WLR_USE_UNSTABLE

#include <algorithm>
#include <cmath>
#include <format>
#include <optional>
#include <string>
#include <any>
#include <chrono>
#include <functional>
#include <memory>
#include <sstream>
#include <unordered_map>
#include <variant>
#include <vector>

#define private   public
#define protected public
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/SceneResources.hpp>
#include <hyprland/src/render/scene/SceneSelection.hpp>
#include <hyprland/src/render/pass/TexPassElement.hpp>
#include <hyprland/src/render/pass/ClearPassElement.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>
#include <hyprland/src/animation/WorkspaceAnimationController.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/ipc/s2/S2.hpp>
#include <hyprland/src/config/ConfigManager.hpp>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/config/values/types/IntValue.hpp>
#include <hyprland/src/config/values/types/FloatValue.hpp>
#include <hyprland/src/helpers/time/Time.hpp>
#include <hyprland/src/desktop/state/GlobalWindowController.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopManager.hpp>
#include <hyprland/src/state/workspace/State.hpp>
#undef private
#undef protected

#include <hyprland/src/plugins/PluginAPI.hpp>
#include <lua.hpp>

using namespace Render;
namespace WsAnim = Animation::Workspace;

inline HANDLE PHANDLE = nullptr;

using FnStartAnim = void (*)(PHLWORKSPACE, WsAnim::eAnimationType, bool, bool, std::optional<std::string>);
using FnWindows   = void (*)(void*, CRenderContext&, PHLMONITOR, PHLWORKSPACE, const Time::steady_tp&, eSceneMode);

static CFunctionHook* g_startAnimHook  = nullptr;
static CFunctionHook* g_windowsHook    = nullptr;
static CFunctionHook* g_fullscreenHook = nullptr;

// One page turning away and the next one turning in, around the planet's centre
struct SPage {
    PHLWORKSPACEREF     workspace;
    SP<IFramebuffer>    fb;
    bool                ready = false;
};

// A turn plays on its own after a key, follows the fingers while they're down, then glides
// on to the next page or back to where it started
enum eTurnMode : uint8_t {
    TURN_SPIN,
    TURN_HELD,
    TURN_GLIDE,
};

struct STurn {
    bool            active = false;
    eTurnMode       mode   = TURN_SPIN;
    PHLMONITORREF   monitor;
    SPage           from, to;
    double          distance = 0; // radians, positive turns clockwise
    double          duration = 0; // ms
    Time::steady_tp start;
    int             frames    = 0;
    double          held      = 0; // how far the fingers have turned it, 0 to 1
    double          glideFrom = 0, glideTo = 0;
};

// The fingers on the touchpad, as the shell's gesture hands them over
struct SSwipe {
    bool            down      = false;
    double          swiped    = 0; // in Hyprland's swipe units
    double          speed     = 0; // units per second, smoothed
    int             direction = 0; // +1 towards the next page, -1 the previous one
    int             target    = 0;
    Time::steady_tp last;
};

static STurn           g_turn;
static SSwipe          g_swipe;
static bool            g_switching = false; // the switch at the end of a swipe is ours, no new turn for it
static PHLWORKSPACEREF g_leaving; // the page Hyprland just let go of, waiting for its successor
static Hyprutils::Signal::CHyprSignalListener g_preRender;
static std::optional<Time::steady_tp>         g_stillSince; // a shell asked for the next switch to happen without us

static Config::INTEGER optInt(const char* name) {
    static std::unordered_map<std::string, CConfigValue<Config::INTEGER>> cache;
    return *cache.try_emplace(name, name).first->second;
}

static Config::FLOAT optFloat(const char* name) {
    static std::unordered_map<std::string, CConfigValue<Config::FLOAT>> cache;
    return *cache.try_emplace(name, name).first->second;
}

// Same easing as the shell's spin
static double inOutCubic(double t) {
    return t < 0.5 ? 4 * t * t * t : 1 - std::pow(-2 * t + 2, 3) / 2;
}

// Same as the shell's glide
static double outCubic(double t) {
    return 1 - std::pow(1 - t, 3);
}

static double msSince(const Time::steady_tp& t) {
    return std::chrono::duration<double, std::milli>(Time::steadyNow() - t).count();
}

static double progress() {
    return g_turn.duration <= 0 ? 1.0 : std::clamp(msSince(g_turn.start) / g_turn.duration, 0.0, 1.0);
}

// How much of the way between the two pages the planet has turned, 0 to 1
static double turned() {
    switch (g_turn.mode) {
        case TURN_HELD: return g_turn.held;
        case TURN_GLIDE: return g_turn.glideFrom + (g_turn.glideTo - g_turn.glideFrom) * outCubic(progress());
        default: return inOutCubic(progress());
    }
}

static void damage() {
    if (const auto MON = g_turn.monitor.lock()) {
        g_pHyprRenderer->damageMonitor(MON);
        MON->scheduleFrame();
    }
}

// Hyprland suspends windows on hidden pages, and most apps then stop drawing
static void wake(const PHLWORKSPACEREF& ws) {
    for (auto const& w : Desktop::windowState()->windows()) {
        if (w->mapped() && !w->isHidden() && w->m_workspace == ws)
            w->setSuspended(false);
    }
}

static void endTurn() {
    const double ELAPSED = std::chrono::duration<double>(Time::steadyNow() - g_turn.start).count();
    // Tells the shell the turn is over, with how many frames it took
    IPC::Socket2::sock()->postEvent({.event = "orbitdone", .data = std::format("{},{:.3f}", g_turn.frames, ELAPSED)});
    g_turn.active = false;
    Desktop::globalWindowController()->updateSuspendedStates();
    g_turn.from   = {};
    g_turn.to     = {};
    damage();
}

// Pages are numbered round the planet, so the shortest way is at most half a turn
static int stepsBetween(const PHLWORKSPACE& from, const PHLWORKSPACE& to, bool left) {
    const auto PAGES = std::max<Config::INTEGER>(2, optInt("plugin:orbit:pages"));
    const auto A = from->numberedID(), B = to->numberedID();
    if (!A || !B)
        return left ? 1 : -1;

    const int half  = PAGES / 2;
    const int steps = std::clamp((int)*B - (int)*A, -half, half);
    return steps == 0 ? (left ? 1 : -1) : steps;
}

static void beginTurn(PHLWORKSPACE from, PHLWORKSPACE to, bool left) {
    const auto MON = to->m_monitor.lock();
    if (!MON)
        return;

    const int    STEPS = stepsBetween(from, to, left);
    const double PAGES = std::max<Config::INTEGER>(2, optInt("plugin:orbit:pages"));
    const double SPIN  = optInt("plugin:orbit:duration");

    g_turn.active         = true;
    g_turn.mode           = TURN_SPIN;
    g_turn.monitor        = MON;
    g_turn.from           = {.workspace = from};
    g_turn.to             = {.workspace = to};
    g_turn.distance       = STEPS * 2 * M_PI / PAGES;
    g_turn.duration       = SPIN * (0.75 + 0.25 * std::abs(STEPS));
    g_turn.start          = Time::steadyNow();
    g_turn.frames         = 0;

    // Lets the shell turn its planet on the same clock
    IPC::Socket2::sock()->postEvent({.event = "orbit",
                                     .data  = std::format("{},{},{},{:.0f}", from->addressableName(), to->addressableName(), STEPS, g_turn.duration)});
    damage();
}

// Hyprland's own slide is replaced: both pages land at once, and we draw the turn on top
static void hkStartAnimation(PHLWORKSPACE ws, WsAnim::eAnimationType type, bool left, bool instant, std::optional<std::string> style) {
    const auto ORIGINAL = (FnStartAnim)g_startAnimHook->m_original;

    // The end of a swipe: the planet is already on its way there
    if (g_switching) {
        ORIGINAL(ws, type, left, true, style);
        if (type == WsAnim::ANIMATION_TYPE_IN && g_turn.active)
            g_turn.to.workspace = ws;
        return;
    }

    // A shell drawing its own transition over this switch: hands off, just this once
    if (g_stillSince && Time::steadyNow() - *g_stillSince < std::chrono::seconds(1)) {
        if (type == WsAnim::ANIMATION_TYPE_IN)
            g_stillSince.reset();
        g_leaving.reset();
        ORIGINAL(ws, type, left, instant, style);
        return;
    }

    const bool TURNABLE = optInt("plugin:orbit:enabled") && ws && ws->type() == Workspace::eWorkspaceType::NORMAL;
    if (!TURNABLE || instant) {
        if (type == WsAnim::ANIMATION_TYPE_IN)
            g_leaving.reset();
        ORIGINAL(ws, type, left, instant, style);
        return;
    }

    ORIGINAL(ws, type, left, true, style);

    if (type == WsAnim::ANIMATION_TYPE_OUT) {
        g_leaving = ws;
        return;
    }

    const auto FROM = g_leaving.lock();
    g_leaving.reset();
    if (FROM && FROM != ws && FROM->m_monitor == ws->m_monitor)
        beginTurn(FROM, ws, left);
}

// hl.plugin.orbit.still(): the next workspace switch goes through untouched
static int luaStill(lua_State* L) {
    g_stillSince = Time::steadyNow();
    return 0;
}

// A numbered page, if Hyprland has it yet: an empty one only exists once you're on it
static PHLWORKSPACE numberedPage(int id) {
    for (const auto& ws : State::Workspace::state()->workspacesCopy()) {
        const auto ID = ws ? ws->numberedID() : std::nullopt;
        if (ID && (int)*ID == id)
            return ws;
    }
    return nullptr;
}

static double pageStep() {
    return 2 * M_PI / std::max<Config::INTEGER>(2, optInt("plugin:orbit:pages"));
}

// Let go: on to the next page, or back where it started, at the speed the fingers had
static void glide(bool commit) {
    const double SPIN = optInt("plugin:orbit:duration");
    g_turn.glideFrom  = g_turn.held;
    g_turn.glideTo    = commit ? 1.0 : 0.0;
    g_turn.duration   = std::max(140.0, SPIN * 0.8 * std::abs(g_turn.glideTo - g_turn.held));
    g_turn.start      = Time::steadyNow();
    g_turn.mode       = TURN_GLIDE;

    IPC::Socket2::sock()->postEvent({.event = "orbitglide", .data = std::format("{},{:.0f}", commit ? 1 : 0, g_turn.duration)});

    // Hyprland changes page once we're out of the gesture's own call
    if (commit)
        g_pEventLoopManager->doLater([id = g_swipe.target] {
            g_switching = true;
            HyprlandAPI::invokeHyprctlCommand("dispatch", std::format("hl.dsp.focus({{ workspace = {} }})", id));
            g_switching = false;
        });
}

static void swipeStart() {
    g_swipe = {};
    if (!optInt("plugin:orbit:enabled") || !optInt("plugin:orbit:swipe") || g_turn.active)
        return;
    g_swipe.down = true;
    g_swipe.last = Time::steadyNow();
}

// The first clear move picks the way, fingers to the left go to the next page
static void swipeMove(double dx) {
    if (!g_swipe.down)
        return;

    const double DT      = std::max(8.0, msSince(g_swipe.last));
    g_swipe.swiped += dx;
    g_swipe.speed = g_swipe.speed * 0.7 + dx / DT * 1000 * 0.3;
    g_swipe.last  = Time::steadyNow();

    if (g_swipe.direction == 0 && std::abs(g_swipe.swiped) > 14) {
        const auto MON  = Desktop::focusState()->monitor();
        const auto FROM = MON ? MON->m_activeWorkspace : nullptr;
        const auto ID   = FROM ? FROM->numberedID() : std::nullopt;
        const int  WAY  = g_swipe.swiped < 0 ? 1 : -1;
        const int  LAST = optInt("plugin:orbit:last_page");
        if (!ID || (int)*ID + WAY < 1 || (LAST > 0 && (int)*ID + WAY > LAST) || g_turn.active) {
            g_swipe.down = false;
            return;
        }

        g_swipe.direction = WAY;
        g_swipe.target    = (int)*ID + WAY;

        g_turn          = {};
        g_turn.active   = true;
        g_turn.mode     = TURN_HELD;
        g_turn.monitor  = MON;
        g_turn.from.workspace = FROM;
        g_turn.to.workspace = numberedPage(g_swipe.target);
        g_turn.distance = WAY * pageStep();
        g_turn.start    = Time::steadyNow();

        IPC::Socket2::sock()->postEvent({.event = "orbitswipe", .data = std::format("{},{},{}", FROM->addressableName(), g_swipe.target, WAY)});
    }

    if (g_swipe.direction != 0 && g_turn.active && g_turn.mode == TURN_HELD) {
        g_turn.held = std::clamp(-g_swipe.swiped * g_swipe.direction / 620.0, 0.0, 1.0);
        IPC::Socket2::sock()->postEvent({.event = "orbitmove", .data = std::format("{:.4f}", g_turn.held)});
        damage();
    }
}

// Far enough, or flicked that way: go. Fingers that stopped before letting go aren't flicking.
static void swipeEnd(bool cancelled) {
    if (!g_swipe.down)
        return;
    g_swipe.down = false;
    if (g_swipe.direction == 0 || !g_turn.active || g_turn.mode != TURN_HELD)
        return;

    const double FLICK  = msSince(g_swipe.last) > 90 ? 0 : -g_swipe.speed * g_swipe.direction;
    const bool   COMMIT = !cancelled && (g_turn.held > 0.33 || (FLICK > 1400 && g_turn.held > 0.08));
    glide(COMMIT);
}

// hl.plugin.orbit.swipe("start" | "move", dx | "end", cancelled), from a gesture's callbacks
static int luaSwipe(lua_State* L) {
    const std::string STEP = luaL_checkstring(L, 1);
    if (STEP == "start")
        swipeStart();
    else if (STEP == "move")
        swipeMove(luaL_optnumber(L, 2, 0));
    else if (STEP == "end")
        swipeEnd(lua_toboolean(L, 2));
    return 0;
}

// Film one page's windows flat. They use the screen's own blur of the world behind them,
// already worked out, so see-through windows keep their glass while they turn.
static void film(const PHLMONITOR& mon, SPage& page) {
    page.ready      = false;
    const auto WS   = page.workspace.lock();
    auto*      R    = g_pHyprRenderer.get();
    const auto SIZE = mon->m_transformedSize;

    if (!WS || R->m_context.active())
        return;

    if (!page.fb)
        page.fb = R->createFB("orbit page");
    if (page.fb->m_size != SIZE) {
        page.fb->release();
        if (!page.fb->alloc(SIZE.x, SIZE.y, DRM_FORMAT_ARGB8888))
            return;
    }
    page.fb->setImageDescription(mon->workBufferImageDescription());

    // That blur must not be worked out again from this picture, which has no world in it
    const bool BLURDIRTY = mon->m_blurFBDirty;
    mon->m_blurFBDirty   = false;

    CRegion fakeDamage{0, 0, sc<int>(SIZE.x), sc<int>(SIZE.y)};
    if (R->beginRender(mon, fakeDamage, RENDER_MODE_FULL_FAKE, nullptr, page.fb, true)) {
        R->draw(R->m_context, CClearPassElement::SClearData{CHyprColor(0, 0, 0, 0)});
        R->startRenderPass(R->m_context);
        R->renderWorkspace(R->m_context, WS, Time::steadyNow(), eSceneMode::WORKSPACE_WINDOWS);
        R->endRender();
        page.ready = true;
    }

    mon->m_blurFBDirty = mon->m_blurFBDirty || BLURDIRTY;

    // Nothing else draws these windows meanwhile, so they need their frame callbacks from us
    R->sendFrameEventsToWorkspace(mon, WS, Time::steadyNow());
}

static void onPreRender(PHLMONITOR mon) {
    if (!g_turn.active || g_turn.monitor != mon)
        return;

    // Fingers that went quiet without letting go: roll back rather than hang there
    if (g_turn.mode == TURN_HELD && msSince(g_swipe.last) > 4000) {
        g_swipe.down = false;
        glide(false);
    }

    // An empty page is dropped as soon as you leave it, and one you haven't reached yet
    // doesn't exist: the turn goes on without them
    if (g_turn.mode != TURN_HELD && progress() >= 1.0) {
        endTurn();
        return;
    }

    wake(g_turn.from.workspace);
    wake(g_turn.to.workspace);
    film(mon, g_turn.from);
    film(mon, g_turn.to);
    g_turn.frames++;
    damage();
}

// The whole screen swings rigidly around the pivot: its centre goes round, and it tilts by the same angle
static void lay(CRenderContext& ctx, const PHLMONITOR& mon, const SPage& page, double angle) {
    if (!page.ready || !page.fb)
        return;

    const auto   SIZE  = mon->m_transformedSize;
    const double PIVOT = SIZE.y * (1.0 - optFloat("plugin:orbit:terrain_height")) + optFloat("plugin:orbit:terrain_curve") * SIZE.x / 1600.0;
    const double REACH = PIVOT - SIZE.y / 2.0;
    const double ROT   = angle * (optInt("plugin:orbit:invert") ? -1 : 1);

    CTexPassElement::SRenderData data;
    data.tex = page.fb->getTexture();
    data.box = CBox{SIZE.x / 2.0 + REACH * std::sin(ROT) - SIZE.x / 2.0, PIVOT - REACH * std::cos(ROT) - SIZE.y / 2.0, SIZE.x, SIZE.y};
    data.box.rot = ROT;
    data.a       = 1.F;

    IHyprRenderer::addPassElement(ctx, makeUnique<CTexPassElement>(std::move(data)));
}

static bool drawsTurn(const PHLMONITOR& mon, const PHLWORKSPACE& ws, eSceneMode mode) {
    return g_turn.active && mode == eSceneMode::MONITOR && g_turn.monitor == mon && ws && (g_turn.to.workspace == ws || g_turn.from.workspace == ws);
}

static void drawTurn(CRenderContext& ctx, const PHLMONITOR& mon) {
    const double TRAVEL = g_turn.distance * turned();
    lay(ctx, mon, g_turn.from, -TRAVEL);
    lay(ctx, mon, g_turn.to, g_turn.distance - TRAVEL);
}

static void hkWindows(void* self, CRenderContext& ctx, PHLMONITOR mon, PHLWORKSPACE ws, const Time::steady_tp& t, eSceneMode mode) {
    if (drawsTurn(mon, ws, mode))
        return drawTurn(ctx, mon);
    ((FnWindows)g_windowsHook->m_original)(self, ctx, mon, ws, t, mode);
}

static void hkFullscreen(void* self, CRenderContext& ctx, PHLMONITOR mon, PHLWORKSPACE ws, const Time::steady_tp& t, eSceneMode mode) {
    if (drawsTurn(mon, ws, mode))
        return drawTurn(ctx, mon);
    ((FnWindows)g_fullscreenHook->m_original)(self, ctx, mon, ws, t, mode);
}

// Overloads share a name, so match the mangled one that takes a scene mode
static CFunctionHook* hookByName(const std::string& name, const std::string& mangled, const std::string& mustEndWith, void* dest) {
    for (const auto& fn : HyprlandAPI::findFunctionsByName(PHANDLE, name)) {
        if (!fn.signature.contains(mangled) || !fn.signature.ends_with(mustEndWith))
            continue;
        auto* hook = HyprlandAPI::createFunctionHook(PHANDLE, fn.address, dest);
        if (hook && hook->hook())
            return hook;
    }
    throw std::runtime_error(std::format("[orbit] could not hook {}", name));
}

static void fail(const std::string& why) {
    HyprlandAPI::addNotification(PHANDLE, "[orbit] " + why, CHyprColor{1.0, 0.2, 0.2, 1.0}, 6000);
    throw std::runtime_error("[orbit] " + why);
}

APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    PHANDLE = handle;

    if (std::string{__hyprland_api_get_hash()} != __hyprland_api_get_client_hash())
        fail("built against other Hyprland headers than the running one");

    const auto addValue = [](SP<Config::Values::IValue> v) { Config::mgr()->registerPluginValue(PHANDLE, v); };
    addValue(makeShared<Config::Values::CIntValue>("plugin:orbit:enabled", "turn pages around the planet", 1));
    addValue(makeShared<Config::Values::CIntValue>("plugin:orbit:pages", "pages round the planet", 8));
    addValue(makeShared<Config::Values::CIntValue>("plugin:orbit:duration", "spin for one page, ms", 380));
    addValue(makeShared<Config::Values::CFloatValue>("plugin:orbit:terrain_height", "ground share of the screen height", 0.089F));
    addValue(makeShared<Config::Values::CFloatValue>("plugin:orbit:terrain_curve", "planet radius on a 1600 wide screen", 3600.F));
    addValue(makeShared<Config::Values::CIntValue>("plugin:orbit:invert", "turn the other way", 0));
    addValue(makeShared<Config::Values::CIntValue>("plugin:orbit:swipe", "follow the fingers when a gesture hands them over", 1));
    addValue(makeShared<Config::Values::CIntValue>("plugin:orbit:last_page", "highest page a swipe can reach, 0 for none", 0));

    try {
        g_startAnimHook  = hookByName("startAnimation", "9Animation9Workspace14startAnimation", "", (void*)hkStartAnimation);
        g_windowsHook    = hookByName("renderWorkspaceWindows", "22renderWorkspaceWindowsE", "eSceneModeE", (void*)hkWindows);
        g_fullscreenHook = hookByName("renderWorkspaceWindowsFullscreen", "32renderWorkspaceWindowsFullscreenE", "eSceneModeE", (void*)hkFullscreen);
    } catch (std::exception& e) { fail(e.what()); }

    HyprlandAPI::addLuaFunction(PHANDLE, "orbit", "still", ::luaStill);
    HyprlandAPI::addLuaFunction(PHANDLE, "orbit", "swipe", ::luaSwipe);

    g_preRender = Event::bus()->m_events.render.pre.listen([](PHLMONITOR mon) { onPreRender(mon); });

    return {"orbit", "Workspaces turn around the planet", "SDcold", "0.2"};
}

APICALL EXPORT void PLUGIN_EXIT() {
    g_preRender.reset();
    if (g_turn.active)
        Desktop::globalWindowController()->updateSuspendedStates();
    g_turn = {};
    g_leaving.reset();
    g_stillSince.reset();
    g_swipe = {};
}
