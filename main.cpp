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
    SP<CSceneResources> resources;
    bool                ready = false;
};

struct STurn {
    bool            active = false;
    PHLMONITORREF   monitor;
    SPage           from, to;
    double          distance = 0; // radians, positive turns clockwise
    double          duration = 0; // ms
    Time::steady_tp start;
    int             frames = 0;
};

static STurn           g_turn;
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

static double progress() {
    const double elapsed = std::chrono::duration<double, std::milli>(Time::steadyNow() - g_turn.start).count();
    return g_turn.duration <= 0 ? 1.0 : std::clamp(elapsed / g_turn.duration, 0.0, 1.0);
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

// Film one page's windows flat, as Hyprland does for a workspace capture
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
        page.fb->setImageDescription(NColorManagement::DEFAULT_SRGB_IMAGE_DESCRIPTION);
    }

    if (!page.resources)
        page.resources = makeShared<CSceneResources>(R->createFB("orbit blur"),
                                                     SSceneBufferDescription{.format = DRM_FORMAT_ARGB8888, .imageDescription = NColorManagement::DEFAULT_SRGB_IMAGE_DESCRIPTION});

    SRenderOptions options;
    options.sceneResources = page.resources;

    CRegion fakeDamage{0, 0, sc<int>(SIZE.x), sc<int>(SIZE.y)};
    if (!R->beginRender(mon, fakeDamage, RENDER_MODE_FULL_FAKE, nullptr, page.fb, true, options))
        return;

    R->draw(R->m_context, CClearPassElement::SClearData{CHyprColor(0, 0, 0, 0)});
    R->startRenderPass(R->m_context);
    R->renderWorkspace(R->m_context, WS, Time::steadyNow(), eSceneMode::WORKSPACE_WINDOWS);
    R->endRender();

    // Nothing else draws these windows meanwhile, so they need their frame callbacks from us
    R->sendFrameEventsToWorkspace(mon, WS, Time::steadyNow());
    page.ready = true;
}

static void onPreRender(PHLMONITOR mon) {
    if (!g_turn.active || g_turn.monitor != mon)
        return;

    // An empty page is dropped as soon as you leave it: the turn goes on without it
    if (progress() >= 1.0 || !g_turn.to.workspace) {
        endTurn();
        return;
    }

    wake(g_turn.from.workspace);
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
    return g_turn.active && mode == eSceneMode::MONITOR && g_turn.monitor == mon && g_turn.to.workspace == ws;
}

static void drawTurn(CRenderContext& ctx, const PHLMONITOR& mon) {
    const double TRAVEL = g_turn.distance * inOutCubic(progress());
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

    try {
        g_startAnimHook  = hookByName("startAnimation", "9Animation9Workspace14startAnimation", "", (void*)hkStartAnimation);
        g_windowsHook    = hookByName("renderWorkspaceWindows", "22renderWorkspaceWindowsE", "eSceneModeE", (void*)hkWindows);
        g_fullscreenHook = hookByName("renderWorkspaceWindowsFullscreen", "32renderWorkspaceWindowsFullscreenE", "eSceneModeE", (void*)hkFullscreen);
    } catch (std::exception& e) { fail(e.what()); }

    HyprlandAPI::addLuaFunction(PHANDLE, "orbit", "still", ::luaStill);

    g_preRender = Event::bus()->m_events.render.pre.listen([](PHLMONITOR mon) { onPreRender(mon); });

    return {"orbit", "Workspaces turn around the planet", "cold", "0.1"};
}

APICALL EXPORT void PLUGIN_EXIT() {
    g_preRender.reset();
    if (g_turn.active)
        Desktop::globalWindowController()->updateSuspendedStates();
    g_turn = {};
    g_leaving.reset();
    g_stillSince.reset();
}
