// hypr-niri-scroll: Port of Niri's exact 2D touchpad gesture physics into Hyprland 0.57:
//   - 3-finger horizontal: Niri 1D column scroll (SwipeTracker, boundary snap filter,
//     furthest-visible focus, critically-damped spring k=800).
//   - 3-finger vertical: Niri 1D workspace switch (SwipeTracker, WORKSPACE_GESTURE_MOVEMENT=300,
//     RubberBand(0.5, 0.05), critically-damped spring k=1000, trailing empty workspace).

#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/layout/LayoutManager.hpp>
#include <hyprland/src/layout/algorithm/Algorithm.hpp>
#include <hyprland/src/layout/space/Space.hpp>
#include <hyprland/src/pointer/PointerController.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/state/workspace/State.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>

#define private public
#include <hyprland/src/layout/algorithm/tiled/scrolling/ScrollingAlgorithm.hpp>
#undef private

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <limits>
#include <optional>
#include <vector>

inline HANDLE PHANDLE = nullptr;

namespace {

// Exact constants from niri:
//   src/input/swipe_tracker.rs
//   src/layout/scrolling.rs
//   src/layout/monitor.rs
//   niri-config/src/animations.rs
constexpr double HISTORY_LIMIT_SEC                  = 0.150;
constexpr double DECELERATION_TOUCHPAD              = 0.997;
constexpr double VIEW_GESTURE_WORKING_AREA_MOVEMENT = 1200.0;
constexpr double WORKSPACE_GESTURE_MOVEMENT         = 300.0;
constexpr double WS_RUBBER_STIFFNESS                = 0.5;
constexpr double WS_RUBBER_LIMIT                    = 0.05;
constexpr double SPRING_DAMPING_RATIO               = 1.0;
constexpr double HORIZ_SPRING_STIFFNESS             = 800.0;
constexpr double VERT_SPRING_STIFFNESS              = 1000.0;
constexpr double SPRING_EPSILON                     = 0.0001;

using Clock = std::chrono::steady_clock;

static double nowSeconds() {
    return std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
}

// Exact port of niri's RubberBand (src/rubber_band.rs).
struct RubberBand {
    double stiffness = WS_RUBBER_STIFFNESS;
    double limit     = WS_RUBBER_LIMIT;

    double band(double x) const {
        return (1.0 - (1.0 / (x * stiffness / limit + 1.0))) * limit;
    }

    double derivative(double x) const {
        const double denom = stiffness * x + limit;
        return (stiffness * limit * limit) / (denom * denom);
    }

    double clamp(double lo, double hi, double x) const {
        const double clamped = std::clamp(x, lo, hi);
        const double sign    = (x < clamped) ? -1.0 : 1.0;
        const double diff    = std::abs(x - clamped);
        return clamped + sign * band(diff);
    }

    double clampDerivative(double lo, double hi, double x) const {
        if (lo <= x && x <= hi)
            return 1.0;
        const double clamped = std::clamp(x, lo, hi);
        return derivative(std::abs(x - clamped));
    }
};

// Exact port of niri's SwipeTracker (src/input/swipe_tracker.rs).
struct SwipeTracker {
    struct Event {
        double delta;
        double timestampSec;
    };

    std::deque<Event> history;
    double            pos = 0.0;

    void reset() {
        history.clear();
        pos = 0.0;
    }

    void push(double delta, double timestampSec) {
        if (!history.empty() && timestampSec < history.back().timestampSec)
            return;

        history.push_back({delta, timestampSec});
        pos += delta;
        trimHistory();
    }

    double velocity() const {
        if (history.size() < 2)
            return 0.0;

        const double totalTime = history.back().timestampSec - history.front().timestampSec;
        if (totalTime <= 0.0)
            return 0.0;

        double totalDelta = 0.0;
        for (const auto& ev : history)
            totalDelta += ev.delta;

        return totalDelta / totalTime;
    }

    double projectedEndPos() const {
        const double vel = velocity();
        return pos - vel / (1000.0 * std::log(DECELERATION_TOUCHPAD));
    }

    void trimHistory() {
        if (history.empty())
            return;

        const double latest = history.back().timestampSec;
        while (!history.empty() && latest > history.front().timestampSec + HISTORY_LIMIT_SEC)
            history.pop_front();
    }
};

// Exact port of niri's Spring (src/animation/spring.rs).
struct NiriSpring {
    double from            = 0.0;
    double to              = 0.0;
    double initialVelocity = 0.0;
    double damping         = 0.0;
    double mass            = 1.0;
    double stiffness       = HORIZ_SPRING_STIFFNESS;
    double epsilon         = SPRING_EPSILON;
    double startTimeSec    = 0.0;
    double durationSec     = 0.0;
    bool   active          = false;

    void start(double fromVal, double toVal, double initVel, double k, double unitScale = 100.0) {
        from            = fromVal;
        to              = toVal;
        initialVelocity = initVel;
        mass            = 1.0;
        stiffness       = k;
        epsilon         = SPRING_EPSILON;
        damping         = SPRING_DAMPING_RATIO * 2.0 * std::sqrt(mass * stiffness);
        startTimeSec    = nowSeconds();

        const double beta = damping / (2.0 * mass);
        if (std::abs(to - from) <= (unitScale * 0.002) && std::abs(initialVelocity) <= (unitScale * 0.01)) {
            durationSec = 0.0;
            active      = false;
            return;
        }

        const double x0    = std::abs(from - to);
        const double scale = std::max(1.0, (x0 + std::abs(initialVelocity) / beta) / unitScale);
        durationSec        = (-std::log(epsilon / scale)) / beta;
        active             = true;
    }

    double valueAt(double t) const {
        const double beta   = damping / (2.0 * mass);
        const double omega0 = std::sqrt(stiffness / mass);
        const double x0     = from - to;
        const double env    = std::exp(-beta * t);

        if (std::abs(beta - omega0) <= static_cast<double>(std::numeric_limits<float>::epsilon())) {
            return to + env * (x0 + (beta * x0 + initialVelocity) * t);
        } else if (beta < omega0) {
            const double omega1 = std::sqrt(omega0 * omega0 - beta * beta);
            return to + env * (x0 * std::cos(omega1 * t) + ((beta * x0 + initialVelocity) / omega1) * std::sin(omega1 * t));
        } else {
            const double omega2 = std::sqrt(beta * beta - omega0 * omega0);
            return to + env * (x0 * std::cosh(omega2 * t) + ((beta * x0 + initialVelocity) / omega2) * std::sinh(omega2 * t));
        }
    }
};

enum class SwipeAxis : uint8_t {
    NONE = 0,
    HORIZONTAL,
    VERTICAL,
};

struct WorkspaceSlot {
    int64_t         id = 0;
    PHLWORKSPACEREF ws; // null if trailing virtual empty slot
};

struct GestureState {
    // Active gesture tracking
    bool         activeSwipe = false;
    SwipeAxis    axis        = SwipeAxis::NONE;
    double       accumX      = 0.0;
    double       accumY      = 0.0;
    SwipeTracker tracker;
    uint32_t     firstEvtMs  = 0;
    bool         hasFirstEvt = false;

    // Horizontal (1D column scroll)
    double                            startOffsetPx     = 0.0;
    double                            pendingDragOffset = 0.0;
    double                            lastAppliedOffset = std::numeric_limits<double>::quiet_NaN();
    bool                              horizDragDirty    = false;
    WP<Layout::Tiled::SScrollingData> horizActiveData;
    PHLMONITORREF                     activeMonitor;

    NiriSpring                        horizSpring;
    WP<Layout::Tiled::SScrollingData> horizSpringData;
    WP<Layout::Tiled::SColumnData>    horizSpringFocusCol;
    PHLMONITORREF                     horizSpringMonitor;

    // Vertical (1D workspace switch)
    std::vector<WorkspaceSlot> wsSlots;
    size_t                     wsCenterIdx  = 0;
    double                     wsStartIdx   = 0.0;
    double                     wsCurrentIdx = 0.0;
    double                     wsPendingIdx = 0.0;
    bool                       wsDragDirty  = false;
    size_t                     wsTargetIdx  = 0;
    NiriSpring                 wsSpring;
    PHLMONITORREF              wsSpringMonitor;
};

static GestureState        g_state;
static CHyprSignalListener g_swipeBeginHook;
static CHyprSignalListener g_swipeUpdateHook;
static CHyprSignalListener g_swipeEndHook;
static CHyprSignalListener g_preChecksHook;
static CHyprSignalListener g_renderStageHook;

static Layout::Tiled::CScrollingAlgorithm* currentScrollingLayout() {
    const auto PMONITOR = Desktop::focusState()->monitor();
    if (!PMONITOR)
        return nullptr;

    const auto PWORKSPACE = PMONITOR->m_activeSpecialWorkspace ? PMONITOR->m_activeSpecialWorkspace : PMONITOR->m_activeWorkspace;
    if (!PWORKSPACE || !PWORKSPACE->space())
        return nullptr;

    const auto ALGORITHM = PWORKSPACE->space()->algorithm();
    if (!ALGORITHM || !ALGORITHM->tiledAlgo())
        return nullptr;

    return dynamic_cast<Layout::Tiled::CScrollingAlgorithm*>(ALGORITHM->tiledAlgo().get());
}

static void focusColumnSilently(Layout::Tiled::CScrollingAlgorithm* algo, SP<Layout::Tiled::SColumnData> col) {
    if (!algo || !col || col->targetDatas.empty())
        return;

    SP<Layout::Tiled::SScrollingTargetData> td = col->lastFocusedTarget.lock();
    if (!td || !td->target)
        td = col->targetDatas.front();

    if (!td || !td->target)
        return;

    const auto W = td->target->window();
    if (!W)
        return;

    static auto PSNAPCURSOR = CConfigValue<Config::BOOL>("gestures:scrolling:move_snap_cursor");
    const auto  PREV        = Desktop::focusState()->window();

    algo->inhibitScroll();
    Desktop::focusState()->fullWindowFocus(W, Desktop::FOCUS_REASON_FFM);
    algo->uninhibitScroll();

    if (*PSNAPCURSOR && PREV != W && Pointer::pointerController())
        Pointer::pointerController()->warpTo(W->middle());
}

static void applyOffsetImmediate(Layout::Tiled::CScrollingAlgorithm* algo, double offsetPx, bool force = false) {
    if (!algo || !algo->m_scrollingData || !algo->m_scrollingData->controller)
        return;

    if (!force && std::isfinite(g_state.lastAppliedOffset) && std::abs(offsetPx - g_state.lastAppliedOffset) < 0.05)
        return;

    g_state.lastAppliedOffset = offsetPx;
    algo->m_scrollingData->controller->setOffset(offsetPx);
    algo->m_scrollingData->recalculate(true);
}

static double eventTimeSec(uint32_t timeMs) {
    if (timeMs == 0)
        return nowSeconds();
    if (!g_state.hasFirstEvt) {
        g_state.firstEvtMs  = timeMs;
        g_state.hasFirstEvt = true;
    }
    return static_cast<double>(timeMs - g_state.firstEvtMs) / 1000.0;
}

// --- Vertical workspace helpers ---

static void cleanupWorkspaceRenderState() {
    for (const auto& slot : g_state.wsSlots) {
        if (auto ws = slot.ws.lock()) {
            ws->m_forceRendering = false;
            if (ws->m_renderOffset)
                ws->m_renderOffset->setValueAndWarp(Vector2D{0.0, 0.0});
            if (ws->m_alpha)
                ws->m_alpha->setValueAndWarp(1.0F);
        }
    }
}

static void buildWorkspaceSlots(PHLMONITOR mon) {
    g_state.wsSlots.clear();
    g_state.wsCenterIdx = 0;

    if (!mon || !mon->m_activeWorkspace)
        return;

    const auto                activeWs = mon->m_activeWorkspace;
    std::vector<PHLWORKSPACE> list;
    for (const auto& ws : State::Workspace::state()->workspacesCopy()) {
        if (!ws || ws->m_monitor.lock() != mon)
            continue;
        auto numId = ws->numberedID();
        if (!numId.has_value() || *numId < 1)
            continue;
        list.push_back(ws);
    }

    std::sort(list.begin(), list.end(), [](const PHLWORKSPACE& a, const PHLWORKSPACE& b) {
        return a->numberedID().value_or(0) < b->numberedID().value_or(0);
    });

    bool foundActive = false;
    for (const auto& ws : list) {
        if (ws == activeWs) {
            foundActive = true;
            break;
        }
    }
    if (!foundActive && activeWs->numberedID().has_value() && *activeWs->numberedID() >= 1) {
        list.push_back(activeWs);
        std::sort(list.begin(), list.end(), [](const PHLWORKSPACE& a, const PHLWORKSPACE& b) {
            return a->numberedID().value_or(0) < b->numberedID().value_or(0);
        });
    }

    for (size_t i = 0; i < list.size(); ++i) {
        g_state.wsSlots.push_back({*list[i]->numberedID(), list[i]});
        if (list[i] == activeWs)
            g_state.wsCenterIdx = i;
    }

    // Like Niri: if the last workspace has windows, append a trailing empty workspace slot.
    if (!list.empty() && list.back()->getWindowCount() > 0) {
        int64_t nextId = *list.back()->numberedID() + 1;
        auto    allWs  = State::Workspace::state()->workspacesCopy();
        while (std::any_of(allWs.begin(), allWs.end(), [&](const PHLWORKSPACE& w) {
                   return w && w->numberedID().has_value() && *w->numberedID() == nextId;
               }))
            ++nextId;
        g_state.wsSlots.push_back({nextId, {}});
    }
}

static void applyWorkspaceRenderIdx(PHLMONITOR mon, double renderIdx) {
    if (!mon || g_state.wsSlots.empty())
        return;

    const double monH = mon->m_size.y;
    if (monH <= 0.0)
        return;

    for (size_t i = 0; i < g_state.wsSlots.size(); ++i) {
        auto ws = g_state.wsSlots[i].ws.lock();
        if (!ws)
            continue;

        const double diff = static_cast<double>(i) - renderIdx;
        const bool   near = std::abs(diff) < 1.15;

        if (near) {
            ws->m_forceRendering = true;
            if (ws->m_alpha)
                ws->m_alpha->setValueAndWarp(1.0F);
            if (ws->m_renderOffset)
                ws->m_renderOffset->setValueAndWarp(Vector2D{0.0, diff * monH});
        } else {
            ws->m_forceRendering = false;
            if (ws->m_renderOffset)
                ws->m_renderOffset->setValueAndWarp(Vector2D{0.0, 0.0});
        }
    }
}

static void commitWorkspaceSwitch(PHLMONITOR mon, size_t targetIdx) {
    if (!mon || targetIdx >= g_state.wsSlots.size()) {
        cleanupWorkspaceRenderState();
        return;
    }

    const auto&  slot     = g_state.wsSlots[targetIdx];
    PHLWORKSPACE targetWs = slot.ws.lock();

    if (!targetWs && slot.id >= 1) {
        targetWs = State::Workspace::state()->createNumbered(::Workspace::SWorkspaceNumberedID(slot.id), mon, std::to_string(slot.id), true);
        if (targetWs)
            targetWs->ready();
    }

    cleanupWorkspaceRenderState();

    if (targetWs && mon->m_activeWorkspace != targetWs) {
        mon->changeWorkspace(targetWs, true /*internal*/);
        if (targetWs->m_alpha)
            targetWs->m_alpha->setValueAndWarp(1.0F);
        if (targetWs->m_renderOffset)
            targetWs->m_renderOffset->setValueAndWarp(Vector2D{0.0, 0.0});
        if (auto win = targetWs->getFocusCandidate())
            Desktop::focusState()->fullWindowFocus(win, Desktop::FOCUS_REASON_FFM);
        else
            Desktop::focusState()->rawWindowFocus(nullptr, Desktop::FOCUS_REASON_FFM);
        g_pHyprRenderer->damageMonitor(mon);
        mon->scheduleFrame();
    }
}

// --- Swipe event handlers ---

static void onSwipeBegin(IPointer::SSwipeBeginEvent e, Event::SCallbackInfo& info) {
    if (e.fingers != 3)
        return;

    const auto mon = Desktop::focusState()->monitor();
    if (!mon || mon->m_activeSpecialWorkspace)
        return;

    info.cancelled = true;

    const bool catchingVertSpring = g_state.wsSpring.active;
    double     caughtWsIdx        = g_state.wsCurrentIdx;
    if (catchingVertSpring) {
        const double t          = nowSeconds() - g_state.wsSpring.startTimeSec;
        caughtWsIdx             = g_state.wsSpring.valueAt(std::min(t, g_state.wsSpring.durationSec));
        g_state.wsSpring.active = false;
    }

    g_state.horizSpring.active = false;
    g_state.horizSpringData.reset();
    g_state.horizSpringFocusCol.reset();
    g_state.horizSpringMonitor.reset();

    g_state.activeSwipe    = true;
    g_state.axis           = SwipeAxis::NONE;
    g_state.accumX         = 0.0;
    g_state.accumY         = 0.0;
    g_state.tracker.reset();
    g_state.hasFirstEvt    = false;
    g_state.horizDragDirty = false;
    g_state.wsDragDirty    = false;
    g_state.activeMonitor  = mon;

    if (const auto ALGO = currentScrollingLayout(); ALGO && ALGO->m_scrollingData && ALGO->m_scrollingData->controller) {
        g_state.startOffsetPx     = ALGO->m_scrollingData->controller->getOffset();
        g_state.pendingDragOffset = g_state.startOffsetPx;
        g_state.lastAppliedOffset = g_state.startOffsetPx;
        g_state.horizActiveData   = ALGO->m_scrollingData;
    } else {
        g_state.horizActiveData.reset();
    }

    if (catchingVertSpring && !g_state.wsSlots.empty()) {
        g_state.wsStartIdx   = caughtWsIdx;
        g_state.wsCurrentIdx = caughtWsIdx;
        g_state.wsPendingIdx = caughtWsIdx;
    } else {
        cleanupWorkspaceRenderState();
        buildWorkspaceSlots(mon);
        g_state.wsStartIdx   = static_cast<double>(g_state.wsCenterIdx);
        g_state.wsCurrentIdx = g_state.wsStartIdx;
        g_state.wsPendingIdx = g_state.wsStartIdx;
    }
}

static void onSwipeUpdate(IPointer::SSwipeUpdateEvent e, Event::SCallbackInfo& info) {
    if (!g_state.activeSwipe)
        return;

    info.cancelled = true;

    if (g_state.axis == SwipeAxis::NONE) {
        g_state.accumX += e.delta.x;
        g_state.accumY += e.delta.y;
        if (std::hypot(g_state.accumX, g_state.accumY) < 2.0)
            return;
        g_state.axis = (std::abs(g_state.accumX) >= std::abs(g_state.accumY)) ? SwipeAxis::HORIZONTAL : SwipeAxis::VERTICAL;
    }

    const double tsSec = eventTimeSec(e.timeMs);

    if (g_state.axis == SwipeAxis::HORIZONTAL) {
        auto sdata = g_state.horizActiveData.lock();
        if (!sdata || !sdata->algorithm || !sdata->controller)
            return;

        const double usablePrimary = sdata->algorithm->primaryViewportSize();
        if (usablePrimary <= 0.0 || e.delta.x == 0.0)
            return;

        g_state.tracker.push(-e.delta.x, tsSec);

        const double normFactor   = usablePrimary / VIEW_GESTURE_WORKING_AREA_MOVEMENT;
        g_state.pendingDragOffset = g_state.startOffsetPx + g_state.tracker.pos * normFactor;
        g_state.horizDragDirty    = true;
    } else if (g_state.axis == SwipeAxis::VERTICAL) {
        if (g_state.wsSlots.empty() || e.delta.y == 0.0)
            return;

        g_state.tracker.push(-e.delta.y, tsSec);

        const double     pos = g_state.tracker.pos / WORKSPACE_GESTURE_MOVEMENT;
        const double     lo  = static_cast<double>(g_state.wsCenterIdx > 0 ? g_state.wsCenterIdx - 1 : 0);
        const double     hi  = static_cast<double>(std::min(g_state.wsCenterIdx + 1, g_state.wsSlots.size() - 1));
        const RubberBand rb{};
        g_state.wsPendingIdx = rb.clamp(lo, hi, g_state.wsStartIdx + pos);
        g_state.wsCurrentIdx = g_state.wsPendingIdx;
        g_state.wsDragDirty  = true;
    }

    if (auto mon = g_state.activeMonitor.lock()) {
        g_pHyprRenderer->damageMonitor(mon);
        mon->scheduleFrame();
    }
}

static void finishHorizontalSwipe(const IPointer::SSwipeEndEvent& e) {
    auto sdata = g_state.horizActiveData.lock();
    g_state.horizActiveData.reset();
    if (!sdata || !sdata->algorithm || !sdata->controller)
        return;

    auto* const  ALGO          = sdata->algorithm;
    auto&        controller    = *sdata->controller;
    const auto   usable        = ALGO->usableArea();
    const double usablePrimary = ALGO->primaryViewportSize();
    const size_t nCols         = std::min(controller.stripCount(), sdata->columns.size());

    if (nCols == 0 || usablePrimary <= 0.0)
        return;

    if (e.timeMs > 0)
        g_state.tracker.push(0.0, eventTimeSec(e.timeMs));

    const double normFactor     = usablePrimary / VIEW_GESTURE_WORKING_AREA_MOVEMENT;
    const double velocityPx     = g_state.tracker.velocity() * normFactor;
    const double currentViewPos = g_state.startOffsetPx + g_state.tracker.pos * normFactor;
    const double targetViewPos  = g_state.startOffsetPx + g_state.tracker.projectedEndPos() * normFactor;

    static auto PFSONONE   = CConfigValue<Config::BOOL>("scrolling:fullscreen_on_one_column");
    static auto PFITMETHOD = CConfigValue<Config::INTEGER>("scrolling:focus_fit_method");
    const bool  fsOnOne    = *PFSONONE;
    const bool  alwaysCtr  = (*PFITMETHOD == 0);

    struct Snap {
        double viewPos;
        size_t colIdx;
    };

    std::vector<Snap>     snaps;
    std::optional<double> leftmostSnap;
    std::optional<double> rightmostSnap;
    snaps.reserve(nCols * 3);

    if (alwaysCtr) {
        for (size_t i = 0; i < nCols; ++i) {
            const double colX   = controller.calculateStripStart(i, usable, fsOnOne);
            const double colW   = controller.calculateStripSize(i, usable, fsOnOne);
            const double center = (usablePrimary <= colW) ? colX : (colX - (usablePrimary - colW) / 2.0);
            snaps.push_back({center, i});
        }
    } else {
        for (size_t i = 0; i < nCols; ++i) {
            const double colX   = controller.calculateStripStart(i, usable, fsOnOne);
            const double colW   = controller.calculateStripSize(i, usable, fsOnOne);
            const double center = (usablePrimary <= colW) ? colX : (colX - (usablePrimary - colW) / 2.0);
            const double leftP  = colX;
            const double rightP = colX + colW - usablePrimary;

            snaps.push_back({center, i});
            snaps.push_back({leftP, i});
            snaps.push_back({rightP, i});

            if (i == 0)
                leftmostSnap = leftP;
            if (i == nCols - 1)
                rightmostSnap = rightP;
        }

        if (leftmostSnap.has_value() && rightmostSnap.has_value()) {
            double left  = *leftmostSnap;
            double right = *rightmostSnap;
            if (left > right)
                std::swap(left, right);

            std::vector<Snap> filtered;
            filtered.reserve(snaps.size());
            for (const auto& s : snaps) {
                if ((currentViewPos < left || left <= s.viewPos) && (right < currentViewPos || s.viewPos <= right))
                    filtered.push_back(s);
            }
            if (!filtered.empty())
                snaps = std::move(filtered);
        }
    }

    if (snaps.empty())
        return;

    std::sort(snaps.begin(), snaps.end(), [](const Snap& a, const Snap& b) {
        return a.viewPos < b.viewPos;
    });

    const auto bestIt = std::min_element(snaps.begin(), snaps.end(), [&](const Snap& a, const Snap& b) {
        return std::abs(a.viewPos - targetViewPos) < std::abs(b.viewPos - targetViewPos);
    });

    const Snap targetSnap = *bestIt;
    size_t     newColIdx  = targetSnap.colIdx;

    if (!alwaysCtr) {
        if (targetViewPos >= currentViewPos) {
            for (size_t i = newColIdx + 1; i < nCols; ++i) {
                const double colX = controller.calculateStripStart(i, usable, fsOnOne);
                const double colW = controller.calculateStripSize(i, usable, fsOnOne);
                if (targetSnap.viewPos + usablePrimary < colX + colW - 1.0)
                    break;
                newColIdx = i;
            }
        } else {
            for (size_t i = newColIdx; i-- > 0;) {
                const double colX = controller.calculateStripStart(i, usable, fsOnOne);
                if (colX < targetSnap.viewPos - 1.0)
                    break;
                newColIdx = i;
            }
        }
    }

    g_state.horizSpring.start(currentViewPos, targetSnap.viewPos, velocityPx, HORIZ_SPRING_STIFFNESS, 100.0);
    g_state.horizSpringData     = sdata;
    g_state.horizSpringFocusCol = sdata->columns[newColIdx];
    g_state.horizSpringMonitor  = g_state.activeMonitor;

    if (!g_state.horizSpring.active) {
        applyOffsetImmediate(ALGO, targetSnap.viewPos, true);
        focusColumnSilently(ALGO, sdata->columns[newColIdx]);
    } else if (auto mon = g_state.horizSpringMonitor.lock()) {
        g_pHyprRenderer->damageMonitor(mon);
        mon->scheduleFrame();
    }
}

static void finishVerticalSwipe(const IPointer::SSwipeEndEvent& e) {
    auto mon = g_state.activeMonitor.lock();
    if (!mon || g_state.wsSlots.empty()) {
        cleanupWorkspaceRenderState();
        return;
    }

    if (e.timeMs > 0)
        g_state.tracker.push(0.0, eventTimeSec(e.timeMs));

    const RubberBand rb{};
    const double     lo         = static_cast<double>(g_state.wsCenterIdx > 0 ? g_state.wsCenterIdx - 1 : 0);
    const double     hi         = static_cast<double>(std::min(g_state.wsCenterIdx + 1, g_state.wsSlots.size() - 1));
    const double     currentPos = g_state.tracker.pos / WORKSPACE_GESTURE_MOVEMENT;
    const double     projPos    = g_state.tracker.projectedEndPos() / WORKSPACE_GESTURE_MOVEMENT;
    double           velocity   = g_state.tracker.velocity() / WORKSPACE_GESTURE_MOVEMENT;

    velocity *= rb.clampDerivative(lo, hi, g_state.wsStartIdx + currentPos);

    const double clampedTarget = std::clamp(g_state.wsStartIdx + projPos, lo, hi);
    const size_t newIdx        = static_cast<size_t>(std::llround(clampedTarget));

    g_state.wsTargetIdx     = newIdx;
    g_state.wsSpringMonitor = mon;
    g_state.wsSpring.start(g_state.wsCurrentIdx, static_cast<double>(newIdx), velocity, VERT_SPRING_STIFFNESS, 1.0);

    if (!g_state.wsSpring.active) {
        commitWorkspaceSwitch(mon, newIdx);
    } else {
        g_pHyprRenderer->damageMonitor(mon);
        mon->scheduleFrame();
    }
}

static void onSwipeEnd(IPointer::SSwipeEndEvent e, Event::SCallbackInfo& info) {
    if (!g_state.activeSwipe)
        return;

    info.cancelled         = true;
    g_state.activeSwipe    = false;
    g_state.horizDragDirty = false;
    g_state.wsDragDirty    = false;

    const auto axis = g_state.axis;
    g_state.axis    = SwipeAxis::NONE;

    if (axis == SwipeAxis::HORIZONTAL) {
        finishHorizontalSwipe(e);
    } else if (axis == SwipeAxis::VERTICAL) {
        finishVerticalSwipe(e);
    } else {
        cleanupWorkspaceRenderState();
    }

    g_state.activeMonitor.reset();
}

static void onPreChecks(PHLMONITOR mon) {
    if (g_state.activeSwipe && g_state.horizDragDirty) {
        auto targetMon = g_state.activeMonitor.lock();
        if (!targetMon || targetMon == mon) {
            g_state.horizDragDirty = false;
            if (auto sdata = g_state.horizActiveData.lock(); sdata && sdata->algorithm)
                applyOffsetImmediate(sdata->algorithm, g_state.pendingDragOffset);
        }
    }

    if (g_state.activeSwipe && g_state.wsDragDirty) {
        auto targetMon = g_state.activeMonitor.lock();
        if (!targetMon || targetMon == mon) {
            g_state.wsDragDirty = false;
            applyWorkspaceRenderIdx(mon, g_state.wsPendingIdx);
        }
    }

    if (g_state.horizSpring.active) {
        auto targetMon = g_state.horizSpringMonitor.lock();
        if (!targetMon || targetMon == mon) {
            auto sdata = g_state.horizSpringData.lock();
            if (!sdata || !sdata->algorithm || !sdata->controller) {
                g_state.horizSpring.active = false;
            } else {
                const double t = nowSeconds() - g_state.horizSpring.startTimeSec;
                if (t >= g_state.horizSpring.durationSec) {
                    g_state.horizSpring.active = false;
                    applyOffsetImmediate(sdata->algorithm, g_state.horizSpring.to, true);
                    if (auto col = g_state.horizSpringFocusCol.lock())
                        focusColumnSilently(sdata->algorithm, col);
                    g_state.horizSpringData.reset();
                    g_state.horizSpringFocusCol.reset();
                    g_state.horizSpringMonitor.reset();
                } else {
                    applyOffsetImmediate(sdata->algorithm, g_state.horizSpring.valueAt(t));
                }
            }
        }
    }

    if (g_state.wsSpring.active) {
        auto targetMon = g_state.wsSpringMonitor.lock();
        if (!targetMon || targetMon == mon) {
            const double t = nowSeconds() - g_state.wsSpring.startTimeSec;
            if (t >= g_state.wsSpring.durationSec) {
                g_state.wsSpring.active = false;
                g_state.wsCurrentIdx    = static_cast<double>(g_state.wsTargetIdx);
                commitWorkspaceSwitch(mon, g_state.wsTargetIdx);
                g_state.wsSpringMonitor.reset();
            } else {
                g_state.wsCurrentIdx = g_state.wsSpring.valueAt(t);
                applyWorkspaceRenderIdx(mon, g_state.wsCurrentIdx);
            }
        }
    }
}

static void onRenderStage(Event::SRenderStageEvent e) {
    if (e.stage != RENDER_POST || !e.monitor)
        return;

    bool needNextFrame = false;

    if (g_state.horizSpring.active) {
        auto targetMon = g_state.horizSpringMonitor.lock();
        if (!targetMon || targetMon == e.monitor)
            needNextFrame = true;
    }
    if (g_state.wsSpring.active) {
        auto targetMon = g_state.wsSpringMonitor.lock();
        if (!targetMon || targetMon == e.monitor)
            needNextFrame = true;
    }
    if (g_state.activeSwipe && (g_state.horizDragDirty || g_state.wsDragDirty)) {
        auto targetMon = g_state.activeMonitor.lock();
        if (!targetMon || targetMon == e.monitor)
            needNextFrame = true;
    }

    if (needNextFrame) {
        g_pHyprRenderer->damageMonitor(e.monitor);
        e.monitor->scheduleFrame();
    }
}

} // namespace

APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    PHANDLE = handle;

    const std::string HASH        = __hyprland_api_get_hash();
    const std::string CLIENT_HASH = __hyprland_api_get_client_hash();
    if (HASH != CLIENT_HASH) {
        HyprlandAPI::addNotification(PHANDLE, "[hypr-niri-scroll] Hyprland ABI version mismatch; rebuild plugin.", CHyprColor{1.0, 0.2, 0.2, 1.0}, 5000);
        throw std::runtime_error("[hypr-niri-scroll] Version mismatch");
    }

    g_swipeBeginHook  = Event::bus()->m_events.gesture.swipe.begin.listen([](IPointer::SSwipeBeginEvent e, Event::SCallbackInfo& info) { onSwipeBegin(e, info); });
    g_swipeUpdateHook = Event::bus()->m_events.gesture.swipe.update.listen([](IPointer::SSwipeUpdateEvent e, Event::SCallbackInfo& info) { onSwipeUpdate(e, info); });
    g_swipeEndHook    = Event::bus()->m_events.gesture.swipe.end.listen([](IPointer::SSwipeEndEvent e, Event::SCallbackInfo& info) { onSwipeEnd(e, info); });
    g_preChecksHook   = Event::bus()->m_events.render.preChecks.listen([](PHLMONITOR mon) { onPreChecks(mon); });
    g_renderStageHook = Event::bus()->m_events.render.stage.listen([](Event::SRenderStageEvent e) { onRenderStage(e); });

    return {"hypr-niri-scroll", "Exact Niri 2D touchpad scroll + vertical workspace physics for Hyprland", "alex", "2.0.1"};
}

APICALL EXPORT void PLUGIN_EXIT() {
    g_state.activeSwipe        = false;
    g_state.horizDragDirty     = false;
    g_state.wsDragDirty        = false;
    g_state.horizSpring.active = false;
    g_state.wsSpring.active    = false;
    cleanupWorkspaceRenderState();
    g_state.horizActiveData.reset();
    g_state.activeMonitor.reset();
    g_state.horizSpringData.reset();
    g_state.horizSpringFocusCol.reset();
    g_state.horizSpringMonitor.reset();
    g_state.wsSpringMonitor.reset();
    g_swipeBeginHook.reset();
    g_swipeUpdateHook.reset();
    g_swipeEndHook.reset();
    g_preChecksHook.reset();
    g_renderStageHook.reset();
}
