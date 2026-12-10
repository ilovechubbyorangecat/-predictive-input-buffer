// Autoplay, by Indonesiangamer777.
//
// Autoplay plays a level for showcases (test mode: nothing is saved as progress, and AUTOPLAY
// stays on screen). A hidden "ghost" player is simulated ahead of you: the route planner and
// the wave / ship pathfinder test button changes on it and keep a route that survives, and
// autoplay presses along that route. It also plays GDR / xdBot macros (your own, or one it
// downloads) and runs other games finished (the global brain), and learns from its deaths.
//
// The ghost runs the real player's code: it uses orbs, pads and portals, follows move / rotate /
// toggle / spawn triggers ahead of it, and nothing it touches changes the real level.

#include <set>
#include <Geode/Geode.hpp>
#include <Geode/utils/web.hpp>
#include <Geode/modify/EffectGameObject.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/GameObject.hpp>
#include <Geode/modify/HardStreak.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include <Geode/modify/LevelInfoLayer.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <Geode/ui/Popup.hpp>
#include <map>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/modify/RingObject.hpp>
#ifdef GEODE_IS_WINDOWS
#include <Windows.h>
#endif
#include <ctime>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cctype>
#include <climits>
#include <cmath>
#include <complex>
#include <deque>
#include <asp/fs/fs.hpp>
#include <asp/time/Duration.hpp>
#include <cstring>
#include <optional>
#include <functional>
#include <fstream>
#include <sstream>
#include <thread>
#include <atomic>
#include <random>
#include <unordered_map>
#include <unordered_set>
#include "forecast.hpp"
#include <vector>

using namespace geode::prelude;

namespace {
    constexpr int HOOK_PRIORITY = -1000000;
    constexpr float TICK = 0.25f;
    constexpr size_t PANEL_LINES = 8;
    constexpr int SPIDER_LAND = 12;  // v2.15: ticks on a surface after a spider input = safe

    constexpr uint64_t typeBit(GameObjectType type) {
        return 1ull << static_cast<int>(type);
    }

    // Objects the ghost always collides with.
    // v2.61: back to the v2.48 set (v2.49 left CollisionObject out; cube and wave got less consistent)
    constexpr uint64_t COLLIDING_TYPES = typeBit(GameObjectType::Solid) | typeBit(GameObjectType::Hazard) | typeBit(GameObjectType::Slope) |
                                         typeBit(GameObjectType::CollisionObject) | typeBit(GameObjectType::AnimatedHazard);

    constexpr uint64_t HAZARD_TYPES = typeBit(GameObjectType::Hazard) | typeBit(GameObjectType::AnimatedHazard);

    // Objects the ghost may also interact with when smart prediction is on.
    constexpr uint64_t INTERACT_TYPES =
        typeBit(GameObjectType::YellowJumpPad) | typeBit(GameObjectType::PinkJumpPad) | typeBit(GameObjectType::RedJumpPad) |
        typeBit(GameObjectType::GravityPad) | typeBit(GameObjectType::SpiderPad) | typeBit(GameObjectType::YellowJumpRing) |
        typeBit(GameObjectType::PinkJumpRing) | typeBit(GameObjectType::RedJumpRing) | typeBit(GameObjectType::GravityRing) |
        typeBit(GameObjectType::GreenRing) | typeBit(GameObjectType::DropRing) | typeBit(GameObjectType::CustomRing) |
        typeBit(GameObjectType::DashRing) | typeBit(GameObjectType::GravityDashRing) | typeBit(GameObjectType::SpiderOrb) |
        typeBit(GameObjectType::InverseGravityPortal) | typeBit(GameObjectType::NormalGravityPortal) |
        typeBit(GameObjectType::GravityTogglePortal);

    // Portals that change too much state to simulate: reaching one ends prediction as "safe".
    constexpr uint64_t STOP_TYPES =
        typeBit(GameObjectType::ShipPortal) | typeBit(GameObjectType::CubePortal) | typeBit(GameObjectType::BallPortal) |
        typeBit(GameObjectType::UfoPortal) | typeBit(GameObjectType::WavePortal) | typeBit(GameObjectType::RobotPortal) |
        typeBit(GameObjectType::SpiderPortal) | typeBit(GameObjectType::SwingPortal) | typeBit(GameObjectType::DualPortal) |
        typeBit(GameObjectType::SoloPortal) | typeBit(GameObjectType::TeleportPortal) | typeBit(GameObjectType::TeleportOrb);

    // v2.8: size portals are applied to the ghost instead of ending the prediction.
    // (Mirror portals only flip the screen, so the ghost simply ignores them.)
    constexpr uint64_t SIZE_TYPES = typeBit(GameObjectType::RegularSizePortal) | typeBit(GameObjectType::MiniSizePortal);

    float speedPortalValue(int id) {
        switch (id) {
            case 200: return 0.7f;   // slow
            case 201: return 0.9f;   // normal
            case 202: return 1.1f;   // fast
            case 203: return 1.3f;   // faster
            case 1334: return 1.6f;  // fastest
            default: return 0.f;
        }
    }

    struct ObjSnapshot {
        GameObject* object;
        bool isActivated;
        EffectGameObject* effect;
        bool activated;
        bool byP1;
        bool byP2;
        bool animated = false;  // v2.84.6: m_animationTriggered (a pad's animation played)
    };

    struct Buffer {
        PlayerObject* ghost1 = nullptr;
        PlayerObject* ghost2 = nullptr;
        CCLayer* ghostLayer = nullptr;
        unsigned ghostLayerBase = 0;  // v2.24: children the ghost layer has right after the ghosts are made

        CCNode* panel = nullptr;
        CCLabelBMFont* panelTitle = nullptr;               // autoplay on / off
        std::vector<CCLabelBMFont*> panelLines;            // one label per log line (colored)
        bool panelOpen = false;  // closed by default, remembered for the session
        bool panelDirty = false; // v2.71: new log lines, the panel is redrawn once on the next step
        double userBudget = 6.0; // the planning time budget from the settings (ms)
        std::unordered_set<GameObject*> simDisabled;  // v2.75: objects a toggle orb switched off in this prediction
        std::deque<std::string> logLines;

        bool simulating = false;
        bool injecting = false;
        bool ghostDied = false;
        bool ghostHitPortal = false;
        bool portalPredict = true;    // v2.79: the ghost takes mode portals instead of stopping there
        bool ghostSwitched = false;   // v2.79: the ghost changed mode through a portal in this run
        bool lastRunSwitched = false; // v2.83: the last finished run went through a mode portal
        bool ghostSolo = false;       // v2.84: a dual ghost went through a solo portal (only P1 goes on)
        bool simSecond = false;       // v2.85: ghost 2 is being simulated (dual from the start, or after a dual portal)
        std::vector<GameObject*> simEnabled;  // v2.85: switched-off objects a toggle switched on in this prediction
        bool appliedInput = false;
        bool isPlayer1 = true;

        float tickLength = TICK;

        bool smart = true;
        bool console = false;
        bool held1 = false, held2 = false;   // button state the ghosts are meant to be in
        bool auto1 = false, auto2 = false;   // an orb auto-click is currently held on this ghost
        int orbClickDelay = 0;       // v2.26: ghost orb auto-clicks wait this many ticks into the orb
        int autoAt1 = -1, autoAt2 = -1;      // v2.26: tick a delayed orb auto-click fires (-1 none, -2 done)

        bool orbClick = true;        // v2.4: orb choice of the current run
        bool touchedOrb = false;     // v2.4: the current run touched an orb
        bool fullHorizon = false;
        std::vector<int> const* plan = nullptr;  // v3.0 autoplay: ticks (from now) at which the ghost flips its button
        std::vector<std::pair<void*, int>> orbTouches;
        std::vector<int> orbTouchLast;  // v3.0 test 35: the last tick each of those orbs was still touched  // v3.0 test 8: orbs the planning ghost touched, and when    // v3.0 autoplay: only surviving the whole look-ahead counts (no "landed = safe")
        bool skipPress = false;      // run without pressing anything
        bool sawMover = false;       // v2.4: a run this decision touched a moving object
        bool trackMovers = false;    // v2.5.1: watch objects only in this run (not in every search run)
        PlayLayer* owner = nullptr;  // v2.86: the level the mod has set up (null while one loads)
        bool ignoreTouching = true;  // v2.31: hazards you touch right now without dying can't kill the ghost
        bool haveRealRect = false;
        bool haveStartRects = false;  // v2.78.1: realRect1/2 hold where you are as this prediction starts (portal check)
        CCRect realRect1, realRect2;  // your hitboxes when the prediction starts
        std::unordered_set<GameObject*> harmless;  // hazards on you at the start of this prediction
        int baseEscape = -1;         // v2.36: press-now run only survives if you react by this tick
        bool explain = false;        // log every trigger self-check (debug)
        bool captureKiller = false;  // v2.30: record what kills the ghost in the press-now run
        bool baseTouchedDown = false;  // v2.63: the press-now ghost was back on the ground at some point
        bool killerSeen = false;
        int killerTick = -1;
        int killerId = 0, killerType = -1;
        bool killerNoTouch = false, killerDisabled = false;
        CCRect killerRect, ghostDeathRect;
        float ghostShiftX = 0.f;     // v2.28: horizontal offset applied to the ghost's start
        bool predictMovers = false;  // v2.27: move objects along their current motion during predictions
        bool predictTriggers = true; // v2.81: objects that a move trigger ahead will start moving
        int triggersAhead = 0;       // v2.81: move triggers the last prediction looked at (explain log)
        int simRuns = 0;             // v2.21: predictions run for the current click
        long simTicks = 0;           // v2.21: ghost ticks stepped for the current click
        float firstStep = 1.f;       // v2.18: fraction of a tick the ghost's first step lasts
        float tickDx = 0.f;          // v2.18: how far P1 moved in the last full tick
        std::unordered_set<GameObject*> orbsUsed;  // v2.16: orbs the ghost actually used this run
        bool ballSmart = true;       // v2.45: ball landing rules + spam guard
        bool ufoSmart = true;        // v2.40: UFO landing + "could you have flapped again" scoring
        bool spiderSmart = true;     // v2.15: spider-aware landing + "could you have flipped back" scoring
        int retapAt = -1;            // v2.15: ticks after the input at which the ghost taps again (-1 = never)
        bool fullState = true;       // v2.11.1: copy the full v2.8 player state into the ghost
        int simTick = 0;             // v2.6: tick of the current run
        int firstOrbTick = -1;       // v2.6: first tick the current run touched an orb
        int lastOrbTick = -1;        // v2.78: last tick the current run was inside an orb
        bool orbAfterFirst = false;  // v2.78: orb alignment: once your click used an orb, click the later ones too
        bool laterOrbTouched = false;  // v2.78: the run reached another orb after the one your click used
        int orbUsedTick = -1;        // v2.6: first tick the current run actually used an orb
        bool driftCheck = false;     // the route's step check (debug): the ghost's step next to yours
        int shipCps = 10;            // the most clicks a second autoplay plans in ship
        std::vector<CCPoint>* recordPath = nullptr;  // v2.4: ghost1 positions of the current run
        // v3.0 test 26: spots where autoplay really died although the ghost thought it was safe
        // (something the ghost can't see). Its ghost counts touching them as a death.
        std::vector<CCRect> autoDangers;
        // v3.0 test 27, the route: a prediction can start from a saved hidden-player state further
        // along (simFrom, simOffset ticks from now) instead of from you, and save states on the way
        PlayerObject* simFrom = nullptr;
        bool simFromHeld = false;
        int simOffset = 0;
        int cpEvery = 0;
        void (*cpSink)(int, PlayerObject*, bool) = nullptr;
        std::vector<CCPoint> const* crossPos = nullptr;  // the route's positions (for triggers it already passed)
        int crossBase = 0;                               // crossPos[k] is after tick crossBase + k (from now)
        // v3.0 test 27: GD only gives a player the objects near the camera; a hidden player past the
        // screen gets the rest from this index of the level (built when autoplay starts)
        bool offscreenFill = false;
        std::unordered_map<int, std::vector<GameObject*>> objIndex;
        std::unordered_set<GameObject*> seenThisCheck;
        bool inCheck = false;
        // v3.0 test 45: wave / ship routes stay in a band around where the stretch starts (leaving it
        // counts as a death in the route's tests), so the route flies steadily instead of to the
        // top and bottom of every corridor
        // v3.0 test 50: the floor / ceiling a mode portal puts around you (ship, UFO, wave, swing,
        // ball, spider), for the route's ghost: two invisible solid slabs it collides with
        bool gBounds = false;
        float gBoundLo = 0.f, gBoundHi = 0.f;
        bool simFromBounds = false;
        float simFromLo = 0.f, simFromHi = 0.f;
        GameObject* boundSlabs[2] = { nullptr, nullptr };
        int portalLogs = 0;
        bool yBand = false;
        float yBandCenter = 0.f;
        float yBandHalf = 0.f;
        bool postCollisionSeen = false;  // test 33: GD called postCollision inside this collision check
        long long offscreenAdded = 0;    // objects the index added (shown at a death)
        long long offscreenFallback = 0; // ...of those, added after the check (postCollision never came)

        std::unordered_set<GameObject*> simUsed;
        std::vector<ObjSnapshot> snapshots;
    } buf;

    std::string statusText();
    void forgetMoveTriggers();

    // v2.23 unlocked FPS: GD runs round(max(1, frameTime * 240)) physics steps per frame,
    // so only 60 / 120 / 240 FPS give 240 steps a second (144 FPS -> 288, 360 FPS -> 360).
    // Every window in this mod was written in 240-per-second ticks, so at other frame rates
    // it covered the wrong amount of time (at 360 FPS the cube's look-ahead ended before a
    // jump could land, so every click looked like a death). `st()` converts a 240-tick
    // amount into physics steps at the current rate. At 60 / 120 / 240 FPS it changes nothing.
    float stepScale() {
        float dt = buf.tickLength;
        if (!(dt > 0.001f && dt < 2.f)) {
            return 1.f;
        }
        return std::clamp(TICK / dt, 0.25f, 8.f);
    }

    // alpha.18: the TPS a macro was made at, used while autoplay plays it (0: the setting). A macro
    // played at its own TPS is played by time like on the bot that made it (Grief at 360: past 36%,
    // where played by position at 240 it died)
    int tpsOverride = 0;

    int st(int ticks240) {
        if (ticks240 <= 0) {
            return ticks240;
        }
        return std::max(1, static_cast<int>(std::lround(ticks240 * stepScale())));
    }

    // v2.4 moving-object guard: last known position of each object the ghost collided with.
    struct Watched {
        double x;
        double y;
        int movedTick;
        double vx = 0.0;  // v2.27: movement per physics step while it's moving
        double vy = 0.0;
        double pvx = 0.0;  // v2.68: the step before (curved paths: how the direction turns)
        double pvy = 0.0;
        double rot = 0.0;  // v2.68: rotation, and how much it turns per step
        double vrot = 0.0;
    };
    constexpr int MOVER_TICKS = 120;
    std::unordered_map<GameObject*, Watched> watched;

    constexpr float PANEL_W = 320.f;
    constexpr float PANEL_H = 178.f;

    // Log line colors: deaths red, the route orange, macros cyan, the global brain pink,
    // trigger / step checks yellow, the mod's own messages gold.
    ccColor3B lineColor(std::string const& line) {
        auto starts = [&](char const* prefix) { return line.rfind(prefix, 0) == 0; };
        if (starts("autoplay died") || starts("  you hit") || starts("  the object")) return { 255, 120, 120 };
        if (starts("route") || starts("  route")) return { 255, 180, 80 };
        if (starts("macro") || starts("autoplay: macro")) return { 90, 220, 255 };
        if (starts("brain") || starts("autoplay: brain")) return { 255, 150, 220 };
        if (starts("trigger") || starts("step check") || starts("portal check")) return { 255, 240, 150 };
        if (starts("Autoplay v") || starts("update")) return { 255, 215, 90 };
        if (starts("console")) return { 150, 255, 200 };
        return { 255, 255, 255 };
    }

    // In-game console: autoplay on / off + the same live log the Windows console shows.
    // Hidden by default; only touched when open, so it costs nothing while closed.
    void refreshPanel() {
        if (!buf.panel) {
            return;
        }
        buf.panel->setVisible(buf.panelOpen);
        if (!buf.panelOpen) {
            return;
        }
        buf.panelTitle->setString(statusText().c_str());
        buf.panelTitle->limitLabelWidth(PANEL_W - 20.f, 0.4f, 0.2f);
        size_t first = buf.logLines.size() > buf.panelLines.size() ? buf.logLines.size() - buf.panelLines.size() : 0;
        for (size_t i = 0; i < buf.panelLines.size(); ++i) {
            auto* label = buf.panelLines[i];
            size_t at = first + i;
            if (at < buf.logLines.size()) {
                auto const& line = buf.logLines[at];
                label->setString(line.c_str());
                label->setColor(lineColor(line));
                label->limitLabelWidth(PANEL_W - 20.f, 0.55f, 0.3f);
            }
            else {
                label->setString("");
            }
        }
    }

    // Log line -> in-game panel history, plus the Windows console if enabled.
    // (Formatting a short string is cheap; it was the synchronous console writes
    //  that hitched, and those still only happen with the console setting on.)
    // v2.29: the full log (not just the 8 lines on screen) for the F8 export, with the
    // physics step each line happened on.
    constexpr size_t EXPORT_LINES = 400;
    std::deque<std::string> exportLines;
    int logClock = 0;  // physics steps since the level started, kept by the update hook

    template <class... Args>
    void say(fmt::format_string<Args...> f, Args&&... args) {
        auto msg = fmt::format(f, std::forward<Args>(args)...);
        exportLines.push_back(fmt::format("[{:>6}] {}", logClock, msg));
        while (exportLines.size() > EXPORT_LINES) {
            exportLines.pop_front();
        }
        buf.logLines.push_back(msg);
        while (buf.logLines.size() > PANEL_LINES) {
            buf.logLines.pop_front();
        }
        if (buf.console) {
            std::printf("[Autoplay] %s\n", msg.c_str());
        }
        // v2.71: redrawn once per physics step instead of on every line (a click that logs
        // 4 lines rebuilt all 8 labels 4 times)
        buf.panelDirty = buf.panelOpen;
    }

    bool isGhost(PlayerObject* p) {
        return p && (p == buf.ghost1 || p == buf.ghost2);
    }

    // v2.79 predict through portals: a mode portal the ghost reaches switches the ghost's own
    // mode (the player's toggles, no effects), and the prediction keeps going instead of
    // stopping there. Only the ghost changes; the level's floor / ceiling for the new mode
    // isn't set, so a ship or wave right after a portal is predicted without those bounds.
    // Dual portals still stop the prediction (v2.84: teleport and solo portals are taken, see
    // ghostTeleport). Returns false for those.
    bool boundedMode(GameObjectType t) {
        return t == GameObjectType::ShipPortal || t == GameObjectType::UfoPortal || t == GameObjectType::WavePortal ||
            t == GameObjectType::SwingPortal || t == GameObjectType::BallPortal || t == GameObjectType::SpiderPortal;
    }

    GameObjectType portalTypeOf(PlayerObject* p) {
        if (p->m_isShip) return GameObjectType::ShipPortal;
        if (p->m_isBird) return GameObjectType::UfoPortal;
        if (p->m_isDart) return GameObjectType::WavePortal;
        if (p->m_isSwing) return GameObjectType::SwingPortal;
        if (p->m_isBall) return GameObjectType::BallPortal;
        if (p->m_isSpider) return GameObjectType::SpiderPortal;
        if (p->m_isRobot) return GameObjectType::RobotPortal;
        return GameObjectType::CubePortal;
    }

    // the corridor's height: the game's own number when it gives a sensible one, else 10 blocks
    // (8 for ball and spider)
    float corridorHeight(GJBaseGameLayer* layer, GameObjectType t) {
        float h = layer ? layer->getGroundHeightForMode(static_cast<int>(t)) : 0.f;
        if (h > 120.f && h < 600.f) {
            return h;
        }
        return (t == GameObjectType::BallPortal || t == GameObjectType::SpiderPortal) ? 240.f : 300.f;
    }

    bool portalIsFree(GJBaseGameLayer* layer, GameObject* portal) {
        bool freeMode = layer && layer->m_gameState.m_isFreeMode;
        if (auto* e = typeinfo_cast<EffectGameObject*>(portal)) {
            freeMode = freeMode || e->m_cameraIsFreeMode;
        }
        return freeMode;
    }

    // v3.0 test 53: the game snaps the corridor to the block grid (a wave portal at y 268 made the
    // corridor 90-390: centre 240), and its floor is never below the ground (90). Test 50 centred it
    // on the portal itself, 28 units too high.
    void corridorFor(float portalY, float h, float& lo, float& hi) {
        float c = std::floor(portalY / 30.f) * 30.f;
        lo = std::max(90.f, c - h * 0.5f);
        hi = lo + h;
    }

    void ghostBoundsFromPortal(GameObject* portal, GameObjectType t) {
        auto* layer = GameManager::get()->m_playLayer;
        if (!boundedMode(t) || portalIsFree(layer, portal)) {
            buf.gBounds = false;
            return;
        }
        corridorFor(portal->getPositionY(), corridorHeight(layer, t), buf.gBoundLo, buf.gBoundHi);
        buf.gBounds = true;
    }

    // the corridor you're in for real right now
    void realBounds(PlayLayer* layer, PlayerObject* p, bool& has, float& lo, float& hi) {
        has = false;
        if (!layer || !p) {
            return;
        }
        auto t = portalTypeOf(p);
        auto* portal = layer->m_gameState.m_lastActivatedPortal1;
        if (!boundedMode(t) || !portal || portalIsFree(layer, portal)) {
            return;
        }
        // test 53: from the last portal you took (m_portalY read 0 in the game's own state)
        corridorFor(portal->getPositionY(), corridorHeight(layer, t), lo, hi);
        has = true;
    }

    bool ghostTakePortal(PlayerObject* g, GameObject* portal) {
        GameObjectType type = portal->m_objectType;
        switch (type) {
            case GameObjectType::CubePortal:
            case GameObjectType::ShipPortal:
            case GameObjectType::UfoPortal:
            case GameObjectType::BallPortal:
            case GameObjectType::WavePortal:
            case GameObjectType::RobotPortal:
            case GameObjectType::SpiderPortal:
            case GameObjectType::SwingPortal:
                break;
            default:
                return false;
        }
        bool already = (type == GameObjectType::ShipPortal && g->m_isShip) || (type == GameObjectType::UfoPortal && g->m_isBird) ||
            (type == GameObjectType::BallPortal && g->m_isBall) || (type == GameObjectType::WavePortal && g->m_isDart) ||
            (type == GameObjectType::RobotPortal && g->m_isRobot) || (type == GameObjectType::SpiderPortal && g->m_isSpider) ||
            (type == GameObjectType::SwingPortal && g->m_isSwing) ||
            (type == GameObjectType::CubePortal && !g->m_isShip && !g->m_isBird && !g->m_isBall && !g->m_isDart && !g->m_isRobot &&
                !g->m_isSpider && !g->m_isSwing);
        ghostBoundsFromPortal(portal, type);  // test 50 (a portal of the mode you're in sets it again)
        if (already) {
            return true;
        }
        if (g->m_isShip) g->toggleFlyMode(false, true);
        if (g->m_isBird) g->toggleBirdMode(false, true);
        if (g->m_isBall) g->toggleRollMode(false, true);
        if (g->m_isDart) g->toggleDartMode(false, true);
        if (g->m_isRobot) g->toggleRobotMode(false, true);
        if (g->m_isSpider) g->toggleSpiderMode(false, true);
        if (g->m_isSwing) g->toggleSwingMode(false, true);
        switch (type) {
            case GameObjectType::ShipPortal: g->toggleFlyMode(true, true); break;
            case GameObjectType::UfoPortal: g->toggleBirdMode(true, true); break;
            case GameObjectType::BallPortal: g->toggleRollMode(true, true); break;
            case GameObjectType::WavePortal: g->toggleDartMode(true, true); break;
            case GameObjectType::RobotPortal: g->toggleRobotMode(true, true); break;
            case GameObjectType::SpiderPortal: g->toggleSpiderMode(true, true); break;
            case GameObjectType::SwingPortal: g->toggleSwingMode(true, true); break;
            default: break;  // cube: every mode off
        }
        buf.ghostSwitched = true;
        return true;
    }

    // v2.84 teleport portals: the ghost jumps by the blue -> orange offset (how plain teleport
    // pairs move you) and keeps going instead of the prediction stopping there. Portals with
    // forces, redirects or gravity changes still stop it. Returns false for those.
    bool ghostTeleport(PlayerObject* g, GameObject* object) {
        if (object->m_objectType != GameObjectType::TeleportPortal) {
            return false;
        }
        if (object->m_objectID != 747) {
            return object->m_objectID == 749;  // touching the orange end does nothing
        }
        auto* t = static_cast<TeleportPortalObject*>(object);
        if (t->m_staticForceEnabled || t->m_redirectForceEnabled || t->m_redirectDash || t->m_gravityMode < 0 || t->m_gravityMode > 3) {
            return false;
        }
        // v3.0 test 46: a teleport that also sets gravity (1 normal, 2 flipped, 3 toggle); the route
        // stopped at those as "a portal it can't take" (Tidal Wave 14%)
        if (t->m_gravityMode != 0) {
            bool want = t->m_gravityMode == 2 ? true : t->m_gravityMode == 1 ? false : !g->m_isUpsideDown;
            if (want != g->m_isUpsideDown) {
                g->flipGravity(want, true);
            }
        }
        double dx = 0.0, dy = t->m_teleportYOffset;
        if (t->m_orangePortal && t->m_orangePortal != t) {
            dx = t->m_orangePortal->m_positionX - t->m_positionX;
            dy = t->m_orangePortal->m_positionY - t->m_positionY;
        }
        if (t->m_ignoreX) {
            dx = 0.0;
        }
        if (t->m_ignoreY) {
            dy = 0.0;
        }
        if (dx == 0.0 && dy == 0.0) {
            return true;
        }
        CCPoint shift { static_cast<float>(dx), static_cast<float>(dy) };
        CCPoint pos = g->getPosition() + shift;
        g->setPosition(pos);
        g->m_position = pos;
        g->m_lastPosition = g->m_lastPosition + shift;
        g->m_isOnGround = false;
        return true;
    }

    // v2.84 solo portals: with two players, only P1 goes on after it (the prediction used to
    // stop there); already solo, it changes nothing.
    bool ghostSoloPortal(GameObject* object) {
        if (object->m_objectType != GameObjectType::SoloPortal) {
            return false;
        }
        buf.ghostSolo = true;
        buf.simSecond = false;
        return true;
    }

    void copyState(PlayerObject* ghost, PlayerObject* real);
    void pressGhost(PlayerObject* ghost, bool down);

    // v2.85 dual portals: P2 appears where P1 is, same mode and size, upside down compared to
    // P1, holding what P1 holds, and both go on (the prediction used to stop there). Already
    // dual, it changes nothing.
    bool ghostDualPortal(PlayerObject* g, GameObject* object) {
        if (object->m_objectType != GameObjectType::DualPortal) {
            return false;
        }
        if (buf.simSecond) {
            return true;
        }
        if (g != buf.ghost1 || !buf.ghost2) {
            return false;
        }
        auto* g2 = buf.ghost2;
        float shift = buf.ghostShiftX;
        buf.ghostShiftX = 0.f;
        copyState(g2, g);
        buf.ghostShiftX = shift;
        g2->setPosition(g->getPosition());
        g2->m_position = g->m_position;
        g2->m_lastPosition = g->m_lastPosition;
        g2->flipGravity(!g->m_isUpsideDown, true);
        pressGhost(g2, buf.held1);
        buf.simSecond = true;
        buf.ghostSolo = false;
        return true;
    }

    // the prediction settings autoplay's hidden player uses
    void readSettings() {
        auto* mod = Mod::get();
        buf.portalPredict = mod->getSettingValue<bool>("predict-through-portals");
        buf.predictMovers = mod->getSettingValue<bool>("predict-moving-objects");
        buf.predictTriggers = mod->getSettingValue<bool>("predict-move-triggers");
        buf.userBudget = mod->getSettingValue<double>("sim-budget-ms");
        buf.driftCheck = mod->getSettingValue<bool>("drift-check");
        buf.shipCps = static_cast<int>(std::clamp<int64_t>(mod->getSettingValue<int64_t>("ship-max-cps"), 3, 60));
        buf.explain = mod->getSettingValue<bool>("explain-inputs");
    }

    // the game modes, for the log
    constexpr char const* MODE_NAMES[] = { "Cube", "Ship", "Ball", "UFO", "Wave", "Robot", "Spider", "Swing" };

    // which MODE_NAMES entry you are (a wave in dual counts first)
    int modeIndex(PlayerObject* p1, PlayerObject* p2) {
        auto of = [](PlayerObject* p) {
            return p->m_isDart ? 4 : p->m_isShip ? 1 : p->m_isBall ? 2 : p->m_isBird ? 3 : p->m_isRobot ? 5 : p->m_isSpider ? 6
                : p->m_isSwing ? 7 : 0;
        };
        int m = of(p1);
        if (p2 && of(p2) == 4) {
            m = 4;
        }
        return m;
    }

    // copy the console to the clipboard (and save it to console-export.txt in the mod's save
    // folder), with the version, level, physics rate and settings on top, so it can be pasted
    // somewhere in one go.
    void exportConsole() {
        auto* mod = Mod::get();
        auto* layer = GameManager::get()->m_playLayer;
        std::string text;
        text += fmt::format("Autoplay {} console export\n", mod->getVersion().toVString());
        if (layer && layer->m_level) {
            text += fmt::format("Level: {} (id {}){}\n", std::string(layer->m_level->m_levelName), layer->m_level->m_levelID.value(),
                layer->m_isPracticeMode ? ", practice" : "");
        }
        float dt = buf.tickLength > 0.001f ? buf.tickLength : TICK;
        text += fmt::format("{} | physics ~{:.0f} steps/s\n", statusText(), 60.f / dt);
        text += fmt::format("planning budget {:g} ms | predict: move triggers {} moving objects {} through portals {}\n", buf.userBudget,
            buf.predictTriggers, buf.predictMovers, buf.portalPredict);
        text += fmt::format("macros: online {} position fixes {} own TPS {} xdBot mode {} offset {} | global brain {}\n",
            mod->getSettingValue<bool>("online-macros"), mod->getSettingValue<bool>("macro-fixes"), mod->getSettingValue<bool>("macro-auto-tps"),
            mod->getSettingValue<bool>("macro-xdbot-mode"), mod->getSettingValue<int64_t>("macro-offset"), mod->getSettingValue<bool>("global-brain"));
        text += fmt::format("debug: route step check {} | trigger checks {}{}\n", buf.driftCheck, buf.explain,
            Loader::get()->isModLoaded("syzzi.click_between_frames") ? " | Click Between Frames loaded" : "");
        // test 78: CBF's own settings (Physics Bypass changes physics even with CBF disabled)
        if (auto* cbf = Loader::get()->getLoadedMod("syzzi.click_between_frames")) {
            auto b = [&](char const* k) -> std::string {
                return cbf->hasSetting(k) ? (cbf->getSettingValue<bool>(k) ? "on" : "off") : "?";
            };
            text += fmt::format("CBF: disabled {} | click on steps {} | physics bypass {} | precision fix {}\n", b("soft-toggle"),
                b("click-on-steps"), b("physics-bypass"), b("precision-fix"));
        }
        // v2.39: CBF Extrapolate only changes what's drawn (a hidden player run ahead to "now"),
        // never the real player's physics, so predictions aren't affected by it.
        if (Loader::get()->isModLoaded("square3ang.cbfextrapolate")) {
            text += "CBF Extrapolate loaded (visual only)\n";
        }
        text += "----\n";
        for (auto const& line : exportLines) {
            text += line;
            text += '\n';
        }

        bool copied = geode::utils::clipboard::write(text);
        (void)asp::fs::createDirAll(mod->getSaveDir());
        (void)file::writeStringSafe(mod->getSaveDir() / "console-export.txt", text);
        say("console {} ({} lines) + saved to console-export.txt", copied ? "copied to clipboard" : "NOT copied", exportLines.size());
    }

    void dropGhosts() {
#ifdef GEODE_IS_ANDROID
        // v2.87 Android: the ghosts are linked to the level that is closing, and deleting them
        // while it was being torn down crashed on Android (the freed memory is reused at once,
        // so the crash showed up in random other mods: music, labels, the scheduler). They're
        // only let go of here; a hidden player per level is a small cost.
        buf.ghost1 = nullptr;
        buf.ghost2 = nullptr;
        buf.ghostLayer = nullptr;
#else
        for (auto** g : { &buf.ghost1, &buf.ghost2 }) {
            if (*g) {
                (*g)->removeFromParentAndCleanup(true);
                (*g)->release();
                *g = nullptr;
            }
        }
        if (buf.ghostLayer) {
            buf.ghostLayer->removeAllChildrenWithCleanup(true);
            buf.ghostLayer->release();
            buf.ghostLayer = nullptr;
        }
#endif
        // panel nodes are owned by the PlayLayer
        buf.panel = nullptr;
        buf.panelTitle = nullptr;
        buf.panelLines.clear();
        buf.simulating = false;
        buf.injecting = false;
        buf.recordPath = nullptr;
        watched.clear();
        forgetMoveTriggers();
        // a level you left can't leave a "button down" behind for the next one
        buf.appliedInput = false;
        buf.owner = nullptr;
    }

    // PERF: v1 created ghosts with the PlayLayer as their parent layer and put them in
    // the object layer. PlayerObject::init adds ~13 particle systems, 2 motion streaks,
    // a wave trail and a ghost trail to that parent layer, so every frame the game was
    // updating and drawing two invisible players' worth of effects (which also kept
    // emitting wherever the ghost was last simulated). Ghosts now live in a detached
    // layer that is never added to the scene: cocos never visits/draws it and its
    // nodes' scheduled updates stay paused, so the ghosts cost nothing between clicks.
    PlayerObject* makeGhost(PlayLayer* layer) {
        if (!buf.ghostLayer) {
            buf.ghostLayer = CCLayer::create();
            buf.ghostLayer->retain();
        }
        auto* ghost = PlayerObject::create(1, 1, layer, buf.ghostLayer, true);
        ghost->retain();
        ghost->setPosition(CCPoint(0.f, 105.f));
        ghost->setVisible(false);
        buf.ghostLayer->addChild(ghost);
        return ghost;
    }

    // v2.24: anything the ghosts left in their layer since they were made (trail fade-outs,
    // effect nodes...) is removed with cleanup, which also takes it off the scheduler and
    // the action manager. Without this every prediction left a few paused nodes behind,
    // and the game iterates all of them every frame: the FPS sank a little with each save.
    void sweepGhostLayer() {
        if (!buf.ghostLayer) {
            return;
        }
        auto* children = buf.ghostLayer->getChildren();
        while (children && children->count() > buf.ghostLayerBase) {
            auto* node = static_cast<CCNode*>(children->lastObject());
            buf.ghostLayer->removeChild(node, true);
        }
    }

    // v2.85: what the game itself thinks: is the jump button down for this player?
    bool gameHolds(PlayerObject* player) {
        if (!player) {
            return false;
        }
        auto it = player->m_holdingButtons.find(static_cast<int>(PlayerButton::Jump));
        return it != player->m_holdingButtons.end() && it->second;
    }

    void sendButton(PlayLayer* layer, bool down) {
        buf.injecting = true;
        buf.appliedInput = down;
        layer->handleButton(down, 1, buf.isPlayer1);
        buf.injecting = false;
    }

    void pressGhost(PlayerObject* ghost, bool down) {
        (ghost == buf.ghost1 ? buf.held1 : buf.held2) = down;
        if (down) {
            ghost->pushButton(PlayerButton::Jump);
        }
        else {
            ghost->releaseButton(PlayerButton::Jump);
        }
    }

    void copyState(PlayerObject* ghost, PlayerObject* real) {
        ghost->setVisible(false);
        ghost->resetTouchedRings(true);
        ghost->copyAttributes(real);
        ghost->setScale(real->getScale());
        ghost->setContentSize(real->getContentSize());
        ghost->m_width = real->m_width;
        ghost->m_height = real->m_height;
        ghost->m_gravityMod = real->m_gravityMod;
        ghost->m_isOnGround = real->m_isOnGround;
        ghost->m_isUpsideDown = real->m_isUpsideDown;
        ghost->m_vehicleSize = real->m_vehicleSize;
        ghost->m_playerSpeed = real->m_playerSpeed;
        ghost->m_isDashing = real->m_isDashing;
        ghost->m_lastActivatedPortal = real->m_lastActivatedPortal;
        if (buf.ghostShiftX != 0.f) {
            // v2.28 robustness check: start the ghost a little ahead of / behind you, the way a
            // real run is a fraction of a tick off from the prediction.
            CCPoint pos = real->getPosition();
            pos.x += buf.ghostShiftX;
            ghost->setPosition(pos);
            ghost->m_position = pos;
        }

        // Button / jump-buffer state. Without this the ghost keeps whatever button
        // state the PREVIOUS simulation left it in (usually "held"), so on some clicks
        // its pushButton() is a no-op or it auto-jumps from hold, and the prediction
        // flips between right and wrong from click to click.
        ghost->m_holdingButtons = real->m_holdingButtons;
        ghost->m_jumpBuffered = real->m_jumpBuffered;
        ghost->m_wasJumpBuffered = real->m_wasJumpBuffered;
        ghost->m_stateJumpBuffered = real->m_stateJumpBuffered;
        ghost->m_stateRingJump = real->m_stateRingJump;
        ghost->m_statePreJump = real->m_statePreJump;
        ghost->m_wasRobotJump = real->m_wasRobotJump;
        ghost->m_touchedRing = real->m_touchedRing;
        ghost->m_touchedPad = real->m_touchedPad;
        ghost->m_touchedGravityPortal = real->m_touchedGravityPortal;
        if (!buf.fullState) {
            return;
        }

        // v2.8: everything else the physics step reads, so every mode matches the real
        // player: cube / ball / ufo / wave / robot / spider / swing, mini, upside down,
        // reverse (going left), sideways, dual. copyAttributes() doesn't carry most of
        // it, the slope state above all (wave and cube riding slopes drifted without it).
        ghost->m_isShip = real->m_isShip;
        ghost->m_isBird = real->m_isBird;
        ghost->m_isBall = real->m_isBall;
        ghost->m_isDart = real->m_isDart;
        ghost->m_isRobot = real->m_isRobot;
        ghost->m_isSpider = real->m_isSpider;
        ghost->m_isSwing = real->m_isSwing;
        ghost->m_isGoingLeft = real->m_isGoingLeft;
        ghost->m_isSideways = real->m_isSideways;
        ghost->m_reverseSync = real->m_reverseSync;
        ghost->m_reverseCooldown = real->m_reverseCooldown;
        ghost->m_maybeReverseSpeed = real->m_maybeReverseSpeed;
        ghost->m_reverseSyncStep = real->m_reverseSyncStep;
        ghost->m_speedMultiplier = real->m_speedMultiplier;
        ghost->m_gravity = real->m_gravity;
        ghost->m_yStart = real->m_yStart;
        ghost->m_fixGravityBug = real->m_fixGravityBug;
        ghost->m_fixRobotJump = real->m_fixRobotJump;
        ghost->m_enable22Changes = real->m_enable22Changes;
        ghost->m_enableImpulseFix = real->m_enableImpulseFix;
        ghost->m_totalTime = real->m_totalTime;

        ghost->m_lastPosition = real->m_lastPosition;  // v2.18: spider / move triggers read it (CBF sets it per tick)

        // vertical motion
        ghost->m_yVelocity = real->m_yVelocity;
        ghost->m_fallSpeed = real->m_fallSpeed;
        ghost->m_yVelocityBeforeSlope = real->m_yVelocityBeforeSlope;
        ghost->m_yVelocityRelated = real->m_yVelocityRelated;
        ghost->m_diagonalYStep = real->m_diagonalYStep;
        ghost->m_groundYVelocity = real->m_groundYVelocity;
        ghost->m_accelerationOrSpeed = real->m_accelerationOrSpeed;
        ghost->m_isAccelerating = real->m_isAccelerating;
        ghost->m_hasStartedFalling = real->m_hasStartedFalling;
        ghost->m_touchingGround = real->m_touchingGround;
        ghost->m_landedSinceFlip = real->m_landedSinceFlip;
        ghost->m_wasTouchingGround = real->m_wasTouchingGround;
        ghost->m_stateOnGround = real->m_stateOnGround;
        ghost->m_lastLandTime = real->m_lastLandTime;
        ghost->m_lastJumpTime = real->m_lastJumpTime;
        ghost->m_lastFlipTime = real->m_lastFlipTime;
        ghost->m_lastSpiderFlipTime = real->m_lastSpiderFlipTime;
        ghost->m_lastGroundedPos = real->m_lastGroundedPos;
        ghost->m_lastSlopeSnapOffset = real->m_lastSlopeSnapOffset;
        ghost->m_ringJumpedSincePress = real->m_ringJumpedSincePress;
        ghost->m_usedRingThisStep = real->m_usedRingThisStep;

        // slopes
        ghost->m_isOnSlope = real->m_isOnSlope;
        ghost->m_wasOnSlope = real->m_wasOnSlope;
        ghost->m_slopeVelocity = real->m_slopeVelocity;
        ghost->m_slopeResnapped = real->m_slopeResnapped;
        ghost->m_currentSlope = real->m_currentSlope;
        ghost->m_currentSlope2 = real->m_currentSlope2;
        ghost->m_currentPotentialSlope = real->m_currentPotentialSlope;
        ghost->m_isCollidingWithSlope = real->m_isCollidingWithSlope;
        ghost->m_collidingWithSlopeId = real->m_collidingWithSlopeId;
        ghost->m_slopeIsDownhill = real->m_slopeIsDownhill;
        ghost->m_slopeAngle = real->m_slopeAngle;
        ghost->m_slopeAngleRadians = real->m_slopeAngleRadians;
        ghost->m_slopeRotation = real->m_slopeRotation;
        ghost->m_currentSlopeYVelocity = real->m_currentSlopeYVelocity;
        ghost->m_isCurrentSlopeTop = real->m_isCurrentSlopeTop;
        ghost->m_slopeStartTime = real->m_slopeStartTime;
        ghost->m_slopeEndTime = real->m_slopeEndTime;
        ghost->m_slopeSlidingMaybeRotated = real->m_slopeSlidingMaybeRotated;
        ghost->m_stateDartSlide = real->m_stateDartSlide;

        // what it's standing on / touching
        ghost->m_lastGroundObject = real->m_lastGroundObject;
        ghost->m_preLastGroundObject = real->m_preLastGroundObject;
        ghost->m_maybeLastGroundObject = real->m_maybeLastGroundObject;
        ghost->m_collidedObject = real->m_collidedObject;
        ghost->m_objectSnappedTo = real->m_objectSnappedTo;
        ghost->m_snapDistance = real->m_snapDistance;
        ghost->m_lastCollisionBottom = real->m_lastCollisionBottom;
        ghost->m_lastCollisionTop = real->m_lastCollisionTop;
        ghost->m_lastCollisionLeft = real->m_lastCollisionLeft;
        ghost->m_lastCollisionRight = real->m_lastCollisionRight;
        ghost->m_collidedTopMinY = real->m_collidedTopMinY;
        ghost->m_collidedBottomMaxY = real->m_collidedBottomMaxY;
        ghost->m_collidedLeftMaxX = real->m_collidedLeftMaxX;
        ghost->m_collidedRightMinX = real->m_collidedRightMinX;

        // dash orbs
        ghost->m_dashX = real->m_dashX;
        ghost->m_dashY = real->m_dashY;
        ghost->m_dashAngle = real->m_dashAngle;
        ghost->m_dashStartTime = real->m_dashStartTime;
        ghost->m_dashRing = real->m_dashRing;
        ghost->m_dashFireFrame = real->m_dashFireFrame;

        // force / boost / state triggers already acting on the player
        ghost->m_stateForce = real->m_stateForce;
        ghost->m_stateForceVector = real->m_stateForceVector;
        ghost->m_affectedByForces = real->m_affectedByForces;
        ghost->m_stateBoostX = real->m_stateBoostX;
        ghost->m_stateBoostY = real->m_stateBoostY;
        ghost->m_stateHitHead = real->m_stateHitHead;
        ghost->m_stateFlipGravity = real->m_stateFlipGravity;
        ghost->m_stateNoAutoJump = real->m_stateNoAutoJump;
        ghost->m_stateScale = real->m_stateScale;
        ghost->m_stateNoWallPush = real->m_stateNoWallPush;
    }

    int tickCount = 0;

    // v2.4 moving-object guard: objects the ghost collided with are watched every tick,
    // and any that moved recently make the decision "don't buffer" (the ghost sees the
    // level frozen at the click, so it tests them in the wrong place).
    void watchObject(GameObject* object) {
        auto [it, added] = watched.try_emplace(object, Watched { object->m_positionX, object->m_positionY, -MOVER_TICKS });
        if (added) {
            it->second.rot = object->getRotation();
        }
        if (!added && tickCount - it->second.movedTick < st(MOVER_TICKS)) {
            buf.sawMover = true;
        }
    }

    // v2.41: objects that moved on the last step, so predictions don't have to search the
    // whole watch list for them.
    std::vector<GameObject*> movingNow;

    // v2.27 moving-object prediction. Objects near your path that are moving right now are
    // moved along their current motion during a prediction (where they'll be k steps
    // later), and put back exactly afterwards. Straight-line movement only: easing,
    // rotation and toggles still aren't predicted.
    // v2.68: also curved paths (rotate triggers move objects around a center, Orbit's saws):
    // when the direction of motion turned between the last two steps, it keeps turning by the
    // same angle each step, and objects that spin keep spinning. Still put back exactly after.
    struct Mover {
        GameObject* object;
        double x, y, vx, vy;
        double turn = 0.0;  // radians the motion direction turns per step (0 = straight)
        double rotX = 0.0, rotY = 0.0, vrot = 0.0;  // both axes kept as they were (skewed objects)
        double ax = 0.0, ay = 0.0;  // v2.75: speeding up / slowing down (easing), per step
        int accelSteps = 0;         // v2.75: how long the easing is followed (until it would stop / over 3x speed)
    };
    std::vector<Mover> movers;

    void collectMovers() {
        movers.clear();
        if (!buf.predictMovers) {
            return;
        }
        for (auto* object : movingNow) {
            auto it = watched.find(object);
            if (it == watched.end()) {
                continue;
            }
            auto const& w = it->second;
            if ((w.vx != 0.0 || w.vy != 0.0 || w.vrot != 0.0) && tickCount - w.movedTick <= 1) {
                Mover m { object, object->m_positionX, object->m_positionY, w.vx, w.vy };
                double speed = std::hypot(w.vx, w.vy);
                double prev = std::hypot(w.pvx, w.pvy);
                if (speed > 1e-6 && prev > 1e-6) {
                    double turn = std::remainder(std::atan2(w.vy, w.vx) - std::atan2(w.pvy, w.pvx), 6.283185307179586);
                    double ratio = speed / prev;
                    // a steady turn at a steady speed; anything wilder stays a straight line
                    if (std::abs(turn) > 1e-4 && std::abs(turn) < 0.5 && ratio > 0.8 && ratio < 1.25) {
                        m.turn = turn;
                    }
                    // v2.75: straight, but faster or slower than the step before: eased movement
                    else if (std::abs(turn) <= 1e-4 && std::abs(ratio - 1.0) > 1e-3 && ratio > 0.5 && ratio < 2.0) {
                        m.ax = w.vx - w.pvx;
                        m.ay = w.vy - w.pvy;
                        double along = (m.ax * w.vx + m.ay * w.vy) / speed;  // + speeding up, - slowing down
                        double steps = along < 0.0 ? speed / -along : 2.0 * speed / along;
                        m.accelSteps = static_cast<int>(std::min(steps, 1000.0));
                    }
                }
                m.rotX = object->getRotationX();
                m.rotY = object->getRotationY();
                m.vrot = w.vrot;
                movers.push_back(m);
            }
        }
    }

    void placeMovers(int steps) {
        for (auto const& m : movers) {
            double x = m.x + m.vx * steps;
            double y = m.y + m.vy * steps;
            if (m.accelSteps > 0 && steps > 0) {
                // eased: the speed keeps changing the same way, then stays (stopped or at 3x)
                int n = std::min(steps, m.accelSteps);
                double grow = 0.5 * n * (n + 1);
                x = m.x + m.vx * steps + m.ax * (grow + static_cast<double>(n) * (steps - n));
                y = m.y + m.vy * steps + m.ay * (grow + static_cast<double>(n) * (steps - n));
            }
            if (m.turn != 0.0 && steps > 0) {
                // sum of the step vector turned by `turn` once more every step
                std::complex<double> v { m.vx, m.vy };
                auto rho = std::polar(1.0, m.turn);
                auto moved = v * rho * (1.0 - std::pow(rho, steps)) / (1.0 - rho);
                x = m.x + moved.real();
                y = m.y + moved.imag();
            }
            if (m.vrot != 0.0) {
                double spun = steps == 0 ? 0.0 : m.vrot * steps;
                m.object->setRotationX(static_cast<float>(m.rotX + spun));
                m.object->setRotationY(static_cast<float>(m.rotY + spun));
            }
            m.object->setPosition({ static_cast<float>(x), static_cast<float>(y) });
            m.object->m_positionX = x;
            m.object->m_positionY = y;
            m.object->setObjectRectDirty(true);
            m.object->m_isOrientedBoxDirty = true;
        }
    }

    // v2.81 move triggers ahead: spikes, blocks and orbs that are still right now but that a
    // move trigger further along will start moving (the ORBIT case: the prediction saw them
    // frozen where they were). When the ghost passes such a trigger during a prediction, its
    // group starts moving the way the game moves it (offset, duration, easing), on top of
    // any motion it already has; everything is put back exactly afterwards. Only plain moves:
    // target mode, lock to player / camera and spawn / touch triggered moves are skipped.
    // v2.83: rotate triggers too (saws and arms that start spinning, around their center
    // group or each in place), and toggle triggers that switch a group off (the ghost stops
    // colliding with it, like a toggle orb since v2.75).
    // v2.85: spawn triggers too, followed through their delays to the move / rotate / toggle
    // triggers they set off (and spawn triggers they set off, 4 deep), and toggles that switch
    // a group on (the ghost starts colliding with it).
    enum class TriggerKind { Move, Rotate, Toggle, Spawn };
    struct LevelTrigger {
        EffectGameObject* trigger;
        double x;
        TriggerKind kind;
        bool touch = false;  // v3.0 test 31: a touch trigger (goes off when the player touches it)
        CCRect rect {};
    };
    std::vector<LevelTrigger> levelTriggers;  // the level's position-activated triggers we predict, by x
    GJBaseGameLayer* levelTriggersLayer = nullptr;
    unsigned levelTriggersCount = 0;
    // move / rotate triggers the real game fired (any kind, spawn / touch too) and the step
    // they fired, so ones still in progress at your click follow their real eased path
    std::unordered_map<EffectGameObject*, int> firedMoves;

    struct ScriptedMove {
        TriggerKind kind = TriggerKind::Move;
        double x = 0.0;
        int fireStep = -1;  // prediction step the ghost reached the trigger (-1 = not yet)
        double dx = 0.0, dy = 0.0;  // move
        double angle = 0.0;         // rotate: degrees, clockwise
        bool hasCenter = false;
        double cx = 0.0, cy = 0.0;
        bool lockRot = false;
        double steps = 0.0;  // how many physics steps it lasts
        int easing = 0;
        double rate = 0.0;
        double from = 0.0;  // how far along it already was when the prediction started
        CCArray* group = nullptr;  // toggle: the group it switches off (or on)
        bool on = false;           // toggle: switches it on
        bool armed = false;        // v2.85: fired (fireStep is when it acts, maybe after a spawn delay)
        bool touch = false;        // v3.0 test 31: goes off when the ghost touches `rect`, not at x
        CCRect rect {};
        int delay = 0;             // v2.85: steps from the ghost reaching x to it acting (spawn delays)
        bool toggled = false;
    };
    struct ScriptedObject {
        GameObject* object;
        double x, y;     // m_positionX / Y before the prediction
        CCPoint node;    // and the node position, put back as it was
        float rotX, rotY;
        bool mover;      // also moved by placeMovers, which sets its base position every step
        bool placed = false;
        bool rotated = false;
        std::vector<int> moves;
        double lastX = 0.0, lastY = 0.0, lastSpin = 0.0;  // v2.84.5: where it was put last step
    };
    std::vector<ScriptedMove> scriptedMoves;
    std::vector<ScriptedObject> scriptedObjects;
    void forgetTriggerChecks();
    constexpr int SCRIPTED_TRIGGER_LIMIT = 48;
    // v3.0 test 31: autoplay's route looks up to 10 s ahead: room for many more
    int scriptedTriggerLimit() {
        return buf.offscreenFill ? 400 : SCRIPTED_TRIGGER_LIMIT;
    }
    // v2.85: groups the real game spawns after a delay, and the tick that happens
    struct PendingSpawn {
        int group;
        int at;
    };
    std::vector<PendingSpawn> pendingSpawns;
    constexpr int SCRIPTED_OBJECT_LIMIT = 160;
    size_t scriptedObjectLimit() {
        return buf.offscreenFill ? 1500 : SCRIPTED_OBJECT_LIMIT;
    }
    // v2.84.4: what collectScripted found, reused by every run of the same click (it used to
    // scan the trigger groups again for every run: on ORBIT that slowed each run so much that
    // orb searches stopped after 0-2 timings)
    struct ScriptedCache {
        GJBaseGameLayer* layer = nullptr;
        int tick = -1;
        double px = 0.0, reach = 0.0;
        std::vector<ScriptedMove> moves;
        std::vector<ScriptedObject> objects;
    } scriptedCache;

    void forgetMoveTriggers() {
        scriptedCache = {};
        pendingSpawns.clear();
        forgetTriggerChecks();  // v2.84: a new level starts the self-check over
        firedMoves.clear();
        levelTriggers.clear();
        levelTriggersLayer = nullptr;
        levelTriggersCount = 0;
    }

    // the game's easing curves (cocos2d's), by GD's easing number
    double easeMove(int type, double rate, double t) {
        constexpr double PI = 3.141592653589793;
        t = std::clamp(t, 0.0, 1.0);
        if (t <= 0.0 || t >= 1.0) {
            return t;
        }
        rate = rate > 0.0 ? rate : 2.0;
        auto bounce = [](double u) {
            if (u < 1.0 / 2.75) {
                return 7.5625 * u * u;
            }
            if (u < 2.0 / 2.75) {
                u -= 1.5 / 2.75;
                return 7.5625 * u * u + 0.75;
            }
            if (u < 2.5 / 2.75) {
                u -= 2.25 / 2.75;
                return 7.5625 * u * u + 0.9375;
            }
            u -= 2.625 / 2.75;
            return 7.5625 * u * u + 0.984375;
        };
        double period = rate > 0.0 && rate < 2.0 ? rate : 0.3;
        double s = period / 4.0;
        constexpr double BACK = 1.70158;
        switch (type) {
            case 1: {  // ease in out
                double u = t * 2.0;
                return u < 1.0 ? 0.5 * std::pow(u, rate) : 1.0 - 0.5 * std::pow(2.0 - u, rate);
            }
            case 2: return std::pow(t, rate);
            case 3: return std::pow(t, 1.0 / rate);
            case 4: {  // elastic in out
                double u = t * 2.0 - 1.0;
                return u < 0.0 ? -0.5 * std::pow(2.0, 10.0 * u) * std::sin((u - s) * 2.0 * PI / period)
                               : std::pow(2.0, -10.0 * u) * std::sin((u - s) * 2.0 * PI / period) * 0.5 + 1.0;
            }
            case 5: {
                double u = t - 1.0;
                return -std::pow(2.0, 10.0 * u) * std::sin((u - s) * 2.0 * PI / period);
            }
            case 6: return std::pow(2.0, -10.0 * t) * std::sin((t - s) * 2.0 * PI / period) + 1.0;
            case 7: return t < 0.5 ? (1.0 - bounce(1.0 - t * 2.0)) * 0.5 : bounce(t * 2.0 - 1.0) * 0.5 + 0.5;
            case 8: return 1.0 - bounce(1.0 - t);
            case 9: return bounce(t);
            case 10: {
                double u = t * 2.0;
                return u < 1.0 ? 0.5 * std::pow(2.0, 10.0 * (u - 1.0)) : 0.5 * (2.0 - std::pow(2.0, -10.0 * (u - 1.0)));
            }
            case 11: return std::pow(2.0, 10.0 * (t - 1.0));
            case 12: return 1.0 - std::pow(2.0, -10.0 * t);
            case 13: return -0.5 * (std::cos(PI * t) - 1.0);
            case 14: return 1.0 - std::cos(t * PI / 2.0);
            case 15: return std::sin(t * PI / 2.0);
            case 16: {
                double o = BACK * 1.525;
                double u = t * 2.0;
                if (u < 1.0) {
                    return u * u * ((o + 1.0) * u - o) / 2.0;
                }
                u -= 2.0;
                return u * u * ((o + 1.0) * u + o) / 2.0 + 1.0;
            }
            case 17: return t * t * ((BACK + 1.0) * t - BACK);
            case 18: {
                double u = t - 1.0;
                return u * u * ((BACK + 1.0) * u + BACK) + 1.0;
            }
            default: return t;
        }
    }

    bool plainTrigger(EffectGameObject* t, bool rotate) {
        if (t->m_targetGroupID <= 0 || t->m_isDynamicMode) {
            return false;
        }
        if (rotate) {
            return t->m_rotationTargetID <= 0 && (t->m_rotationDegrees != 0.f || t->m_times360 != 0);
        }
        if (t->m_lockToPlayerX || t->m_lockToPlayerY || t->m_lockToCameraX || t->m_lockToCameraY) {
            return false;
        }
        if (t->m_useMoveTarget) {
            return t->m_targetModCenterID > 0;  // v3.0 test 31: target mode (to another group's spot)
        }
        return t->m_moveOffset.x != 0.f || t->m_moveOffset.y != 0.f;
    }

    // v2.85: a spawn trigger the prediction can follow: no random delay, no remapped groups, not ordered
    bool plainSpawn(EffectGameObject* t) {
        auto* s = static_cast<SpawnTriggerGameObject*>(t);
        return t->m_targetGroupID > 0 && s->m_delayRange <= 0.f && s->m_remapObjects.empty() && !t->m_spawnOrdered;
    }

    int spawnSteps(EffectGameObject* t, float tickLength) {
        return static_cast<int>(std::lround(std::max(0.f, static_cast<SpawnTriggerGameObject*>(t)->m_spawnDelay) * 60.0 / tickLength));
    }

    // the level's move / rotate / toggle / spawn triggers, found once per level (and again if
    // objects were added)
    void scanMoveTriggers(GJBaseGameLayer* layer) {
        unsigned count = layer->m_objects ? layer->m_objects->count() : 0;
        if (layer == levelTriggersLayer && count == levelTriggersCount) {
            return;
        }
        levelTriggersLayer = layer;
        levelTriggersCount = count;
        levelTriggers.clear();
        if (!layer->m_objects) {
            return;
        }
        for (auto* object : CCArrayExt<GameObject*>(layer->m_objects)) {
            if (!object) {
                continue;
            }
            int id = object->m_objectID;
            if (id != 901 && id != 1346 && id != 1049 && id != 1268) {
                continue;
            }
            auto* t = static_cast<EffectGameObject*>(object);
            if (t->m_isSpawnTriggered) {
                continue;
            }
            bool touch = t->m_isTouchTriggered;
            CCRect rect = touch ? t->getObjectRect() : CCRect {};
            if (id == 1049) {
                if (t->m_targetGroupID > 0) {
                    levelTriggers.push_back({ t, t->m_positionX, TriggerKind::Toggle, touch, rect });  // v2.85: on too
                }
                continue;
            }
            if (id == 1268) {
                if (plainSpawn(t)) {
                    levelTriggers.push_back({ t, t->m_positionX, TriggerKind::Spawn, touch, rect });
                }
                continue;
            }
            bool rotate = id == 1346;
            if (plainTrigger(t, rotate)) {
                levelTriggers.push_back({ t, t->m_positionX, rotate ? TriggerKind::Rotate : TriggerKind::Move, touch, rect });
            }
        }
        std::sort(levelTriggers.begin(), levelTriggers.end(), [](auto const& a, auto const& b) { return a.x < b.x; });
    }

    // a move / rotate trigger's motion: offset or angle (and center), duration, easing
    // a group's group parent (set in the editor), or nullptr
    GameObject* groupParentOf(GJBaseGameLayer* layer, int group) {
        if (group <= 0 || !layer->m_parentGroupsDict) {
            return nullptr;
        }
        return typeinfo_cast<GameObject*>(layer->m_parentGroupsDict->objectForKey(group));
    }

    void fillMove(GJBaseGameLayer* layer, EffectGameObject* t, TriggerKind kind, float tickLength, ScriptedMove& m) {
        m.kind = kind;
        m.steps = t->m_duration * 60.0 / tickLength;
        m.easing = static_cast<int>(t->m_easingType);
        m.rate = t->m_easingRate;
        if (kind == TriggerKind::Move) {
            m.dx = t->m_moveOffset.x;
            m.dy = t->m_moveOffset.y;
            if (t->m_useMoveTarget) {
                // v3.0 test 31: target mode: the group goes to where the target group is (its group
                // parent, or its first object), measured from the center group (or the group itself)
                auto spot = [&](int group) -> GameObject* {
                    if (group <= 0) {
                        return nullptr;
                    }
                    if (auto* parent = groupParentOf(layer, group)) {
                        return parent;
                    }
                    auto* objects = layer->getGroup(group);
                    return objects && objects->count() > 0 ? static_cast<GameObject*>(objects->objectAtIndex(0)) : nullptr;
                };
                auto* target = spot(t->m_targetModCenterID);
                auto* from = spot(t->m_centerGroupID > 0 ? t->m_centerGroupID : t->m_targetGroupID);
                m.dx = m.dy = 0.0;
                if (target && from) {
                    if (t->m_moveTargetMode != MoveTargetType::YOnly) {
                        m.dx = target->m_positionX - from->m_positionX;
                    }
                    if (t->m_moveTargetMode != MoveTargetType::XOnly) {
                        m.dy = target->m_positionY - from->m_positionY;
                    }
                }
            }
            return;
        }
        m.angle = t->m_rotationDegrees + 360.0 * t->m_times360;
        m.lockRot = t->m_lockObjectRotation;
        // v2.84.5: the pivot is the center group's group parent (or its first object); with no
        // center group, the target group's group parent, and only without one does each object
        // turn in place (ORBIT's saws orbit their group parent: they were predicted spinning in place)
        GameObject* pivot = nullptr;
        if (t->m_centerGroupID > 0) {
            pivot = groupParentOf(layer, t->m_centerGroupID);
            if (!pivot) {
                auto* center = layer->getGroup(t->m_centerGroupID);
                if (center && center->count() > 0) {
                    pivot = static_cast<GameObject*>(center->objectAtIndex(0));
                }
            }
        }
        else {
            pivot = groupParentOf(layer, t->m_targetGroupID);
        }
        if (pivot) {
            m.hasCenter = true;
            m.cx = pivot->m_positionX;
            m.cy = pivot->m_positionY;
        }
    }

    // fraction f of move m applied to a position (and an object's own turn)
    void applyMove(ScriptedMove const& m, double f, double& x, double& y, double& spin) {
        if (m.kind == TriggerKind::Move) {
            x += m.dx * f;
            y += m.dy * f;
            return;
        }
        if (m.kind != TriggerKind::Rotate) {
            return;
        }
        double a = m.angle * f;
        if (m.hasCenter) {
            // clockwise around the center (y up)
            double th = -a * 3.141592653589793 / 180.0;
            double rx = x - m.cx, ry = y - m.cy;
            x = m.cx + rx * std::cos(th) - ry * std::sin(th);
            y = m.cy + rx * std::sin(th) + ry * std::cos(th);
        }
        if (!m.lockRot) {
            spin += a;
        }
    }

    // v2.84 trigger self-check: when a real move / rotate trigger fires, one of its objects
    // near you is watched for up to half a second, and where it really ends up is compared with
    // where the prediction would have put it. If this level's triggers keep coming out wrong,
    // trigger prediction turns itself off for the level.
    // v2.84.2: the prediction for the watched object is the combined motion of EVERY move /
    // rotate trigger that acted on any of its groups in that time (ORBIT moves almost every
    // block with several triggers at once, so v2.84.1 skipped every check). Only when a trigger
    // the prediction can't model acted on it (follow, keyframes, target / lock moves...) is
    // the check left out.
    struct TriggerCheck {
        GameObject* object;
        int fired;
        int at;
        double x, y, rot;
    };
    std::vector<TriggerCheck> triggerChecks;
    int checksGood = 0, checksBad = 0, checksUnclear = 0;
    bool triggersDistrusted = false;
    int attemptStartTick = 0;  // v2.84.3
    // every trigger with a target group the real game fired lately, and when
    struct TriggerFire {
        EffectGameObject* trigger;
        int tick;
        ScriptedMove move;  // v2.84.5: filled when it fired (the pivot where it was then)
    };
    std::vector<TriggerFire> triggerFires;

    void noteTriggerFire(GJBaseGameLayer* layer, EffectGameObject* t) {
        if (t->m_targetGroupID <= 0) {
            return;
        }
        if (triggerFires.size() > 1024) {
            triggerFires.erase(triggerFires.begin(), triggerFires.begin() + 512);
        }
        ScriptedMove m;
        int id = t->m_objectID;
        if (layer && (id == 901 || id == 1346)) {
            float tickLength = buf.tickLength > 0.001f && buf.tickLength < 2.f ? buf.tickLength : TICK;
            fillMove(layer, t, id == 1346 ? TriggerKind::Rotate : TriggerKind::Move, tickLength, m);
        }
        triggerFires.push_back({ t, tickCount, m });
    }

    // triggers that move objects in ways the prediction doesn't model
    bool unmodeledMover(int id) {
        switch (id) {
            case 1347:  // follow
            case 1814:  // follow player Y
            case 2067:  // scale
            case 3016:  // advanced follow
            case 3033:  // keyframe animation
            case 3006: case 3007: case 3008: case 3009: case 3010:  // area move / rotate / scale / fade / tint
                return true;
            default:
                return false;
        }
    }

    bool inGroups(GameObject* object, int group) {
        auto* groups = object->m_groups;
        int count = std::clamp<int>(object->m_groupCount, 0, 10);
        if (!groups || group <= 0) {
            return false;
        }
        for (int i = 0; i < count; ++i) {
            if ((*groups)[i] == group) {
                return true;
            }
        }
        return false;
    }

    void startTriggerCheck(GJBaseGameLayer* layer, EffectGameObject* t) {
        // v2.84.3: checks keep running while trigger prediction is off, so it can come back on;
        // triggers in the first quarter second of an attempt (level setup) aren't checked
        if (!buf.predictTriggers || triggerChecks.size() >= 16 || !layer || !layer->m_player1 || tickCount - attemptStartTick < st(60)) {
            return;
        }
        bool rotate = t->m_objectID == 1346;
        if (!plainTrigger(t, rotate) || t->m_duration * 60.f < TICK) {
            return;
        }
        auto* group = layer->getGroup(t->m_targetGroupID);
        if (!group) {
            return;
        }
        float tickLength = buf.tickLength > 0.001f && buf.tickLength < 2.f ? buf.tickLength : TICK;
        double px = layer->m_player1->getPositionX();
        for (auto* object : CCArrayExt<GameObject*>(group)) {
            if (!object || object == t || object->m_isDecoration || object->m_objectType == GameObjectType::Decoration ||
                object->m_positionX < px - 150.0 || object->m_positionX > px + 700.0) {
                continue;
            }
            for (auto const& c : triggerChecks) {
                if (c.object == object) {
                    return;  // already watched
                }
            }
            int span = std::min(static_cast<int>(std::lround(t->m_duration * 60.0 / tickLength)), st(120));
            triggerChecks.push_back({ object, tickCount, tickCount + std::max(span, 1), object->m_positionX, object->m_positionY,
                static_cast<double>(object->getRotationX()) });
            return;
        }
    }

    void forgetTriggerChecks() {
        triggerChecks.clear();
        triggerFires.clear();
        checksGood = checksBad = checksUnclear = 0;
        triggersDistrusted = false;
    }

    // where the prediction says the object is now: every modeled trigger on its groups, each
    // from when the check started (or it fired) to now. nullptr = predicted, else why not.
    char const* predictCheck(GJBaseGameLayer* layer, TriggerCheck const& c, double& x, double& y, double& spin, int& used,
        std::string* detail = nullptr) {
        float tickLength = buf.tickLength > 0.001f && buf.tickLength < 2.f ? buf.tickLength : TICK;
        x = c.x;
        y = c.y;
        spin = 0.0;
        used = 0;
        for (auto const& f : triggerFires) {
            if (f.tick > c.at || !inGroups(c.object, f.trigger->m_targetGroupID)) {
                continue;
            }
            int id = f.trigger->m_objectID;
            if (unmodeledMover(id)) {
                if (f.tick >= c.fired - st(240)) {
                    return "a follow / keyframe / area trigger moves it";
                }
                continue;
            }
            if (id != 901 && id != 1346) {
                continue;
            }
            ScriptedMove m = f.move;
            bool rotate = id == 1346;
            int start = std::max(c.fired, f.tick);
            if (m.steps >= 0.5 && f.tick + m.steps <= c.fired) {
                continue;  // finished before the check started
            }
            if (!plainTrigger(f.trigger, rotate)) {
                return "a target / lock-to-player move moves it";
            }
            double done = m.steps < 0.5 ? 1.0 : easeMove(m.easing, m.rate, (c.at - f.tick) / m.steps);
            double before = m.steps < 0.5 ? (f.tick < c.fired ? 1.0 : 0.0) : easeMove(m.easing, m.rate, (start - f.tick) / m.steps);
            applyMove(m, done - before, x, y, spin);
            ++used;
            if (detail) {
                // v2.84.4: what each trigger was, for misses: id, offset or angle, duration, easing
                auto* t = f.trigger;
                *detail += rotate ? fmt::format(" | rotate {:g}deg{}{} {:.2f}s e{}/{:g}", m.angle, m.hasCenter ? " around center" : " in place",
                                        m.lockRot ? " locked" : "", t->m_duration, m.easing, m.rate)
                                  : fmt::format(" | move {:g},{:g}{}{} {:.2f}s e{}/{:g}", m.dx, m.dy, t->m_smallStep ? " smallstep" : "",
                                        t->m_isSilent ? " silent" : "", t->m_duration, m.easing, m.rate);
                *detail += fmt::format(" from t{}", f.tick - c.fired);
            }
        }
        return nullptr;
    }

    void runTriggerChecks(GJBaseGameLayer* layer) {
        for (auto it = triggerChecks.begin(); it != triggerChecks.end();) {
            auto const& c = *it;
            if (tickCount < c.fired) {
                it = triggerChecks.erase(it);
                continue;
            }
            if (tickCount < c.at) {
                ++it;
                continue;
            }
            double x, y, spin;
            int used;
            std::string detail;
            char const* unclear = predictCheck(layer, c, x, y, spin, used, buf.explain ? &detail : nullptr);
            double moved = std::hypot(c.object->m_positionX - c.x, c.object->m_positionY - c.y);
            double turned = std::abs(std::remainder(c.object->getRotationX() - c.rot, 360.0));
            if (!unclear && moved < 0.5 && turned < 0.5) {
                unclear = "it didn't move";  // not updated yet, or a stop trigger
            }
            if (unclear) {
                ++checksUnclear;
                if (buf.explain && checksUnclear % 10 == 1) {
                    say("trigger check: unclear ({}), {} unclear so far", unclear, checksUnclear);
                }
                it = triggerChecks.erase(it);
                continue;
            }
            double err = std::hypot(c.object->m_positionX - x, c.object->m_positionY - y);
            double tol = std::max(3.0, std::hypot(x - c.x, y - c.y) * 0.1);
            double turnErr = std::abs(std::remainder(c.object->getRotationX() - (c.rot + spin), 360.0));
            bool ok = err <= tol && turnErr <= std::max(5.0, std::abs(spin) * 0.1);
            ok ? ++checksGood : ++checksBad;
            if (buf.explain) {
                say("trigger check: {} the prediction ({} trigger{}, off by {:.1f}u {:.0f} deg | {} hit / {} missed / {} unclear)",
                    ok ? "matches" : "DOESN'T match", used, used == 1 ? "" : "s", err, turnErr, checksGood, checksBad, checksUnclear);
                if (!ok) {
                    // v2.84.4: expected vs real movement and the triggers involved
                    say("  obj {} expected moved {:.1f},{:.1f} turned {:.0f} | really moved {:.1f},{:.1f} turned {:.0f} over {}t{}",
                        c.object->m_objectID, x - c.x, y - c.y, spin, c.object->m_positionX - c.x, c.object->m_positionY - c.y,
                        std::remainder(c.object->getRotationX() - c.rot, 360.0), c.at - c.fired, detail);
                }
            }
            // v2.84.3: decided on 10+ checks, and it comes back on if hits catch up (ORBIT went
            // off at 1 hit / 5 missed from level-start triggers, then ended at 9 hit / 8 missed)
            bool wrong = checksGood + checksBad >= 10 && checksBad > 2 * checksGood;
            if (wrong != triggersDistrusted) {
                triggersDistrusted = wrong;
                if (wrong) {
                    say("trigger check: {} of {} trigger predictions were wrong on this level, trigger prediction is off here", checksBad,
                        checksBad + checksGood);
                }
                else {
                    say("trigger check: {} of {} wrong now, trigger prediction is back on", checksBad, checksBad + checksGood);
                }
            }
            it = triggerChecks.erase(it);
        }
    }

    // the triggers this prediction can reach, and the objects they move
    void collectScripted(GJBaseGameLayer* layer, int total) {
        scriptedMoves.clear();
        scriptedObjects.clear();
        buf.triggersAhead = 0;
        if (!buf.predictTriggers || triggersDistrusted || !buf.ghost1 || !layer->m_player1 || layer->m_player1->m_isGoingLeft) {
            return;
        }
        double px = buf.ghost1->getPositionX();
        double py = buf.ghost1->getPositionY();
        double pyLo = py, pyHi = py;
        if (buf.simFrom && layer->m_player1) {
            // v3.0 test 31: a route test from further along: the triggers from YOU on (test 27-30
            // only took them from the test's start, so ones between you and it never moved anything)
            double rx = layer->m_player1->getPositionX();
            double ry = layer->m_player1->getPositionY();
            px = std::min(px, rx);
            pyLo = std::min(py, ry);
            pyHi = std::max(py, ry);
        }
        double reach = (total + 2) * std::max(static_cast<double>(std::abs(buf.tickDx)), 2.0) + 30.0;
        auto& cache = scriptedCache;
        if (cache.layer == layer && cache.tick == tickCount && reach <= cache.reach && std::abs(px - cache.px) < 3.0) {
            scriptedMoves = cache.moves;
            scriptedObjects = cache.objects;
            buf.triggersAhead = static_cast<int>(scriptedMoves.size());
            return;
        }
        scanMoveTriggers(layer);
        float tickLength = buf.tickLength > 0.001f && buf.tickLength < 2.f ? buf.tickLength : TICK;
        std::unordered_map<GameObject*, size_t> index;
        // v2.84.4: only objects whose motion can come near the ghost's path (it was every object
        // within ~800 units either side, at any height)
        double pathMinX = px - 90.0, pathMaxX = px + reach + 90.0;
        double pathMinY = pyLo - 450.0, pathMaxY = pyHi + 450.0;
        auto nearPath = [&](GameObject* object, ScriptedMove const& m) {
            double x = object->m_positionX, y = object->m_positionY;
            double x0 = x, x1 = x, y0 = y, y1 = y;
            if (m.kind == TriggerKind::Move) {
                x0 = std::min(x, x + m.dx);
                x1 = std::max(x, x + m.dx);
                y0 = std::min(y, y + m.dy);
                y1 = std::max(y, y + m.dy);
            }
            else if (m.hasCenter) {
                double r = std::hypot(x - m.cx, y - m.cy);
                x0 = m.cx - r;
                x1 = m.cx + r;
                y0 = m.cy - r;
                y1 = m.cy + r;
            }
            constexpr double SIZE = 60.0;  // the object's own size
            return x1 + SIZE >= pathMinX && x0 - SIZE <= pathMaxX && y1 + SIZE >= pathMinY && y0 - SIZE <= pathMaxY;
        };
        // adds trigger t: armed = it fires at step `when` (negative: it fired that long ago),
        // else when the ghost gets to x, `when` steps later (a spawn delay)
        auto addMove = [&](EffectGameObject* t, double x, TriggerKind kind, bool armed, int when, bool touch = false,
                           CCRect touchRect = CCRect {}) {
            int elapsed = armed && when < 0 ? -when : -1;
            if (static_cast<int>(scriptedMoves.size()) >= scriptedTriggerLimit()) {
                return;
            }
            auto* group = layer->getGroup(t->m_targetGroupID);
            if (!group || group->count() == 0) {
                return;
            }
            ScriptedMove m;
            m.kind = kind;
            m.x = x;
            m.touch = touch && !armed;
            m.rect = touchRect;
            m.armed = armed;
            m.fireStep = armed ? when : -1;
            m.delay = armed ? 0 : when;
            if (kind == TriggerKind::Toggle) {
                m.group = group;
                m.on = t->m_activateGroup;
                scriptedMoves.push_back(m);
                return;
            }
            fillMove(layer, t, kind, tickLength, m);
            if (elapsed >= 0) {
                if (m.steps < 0.5 || elapsed >= m.steps) {
                    return;  // already finished
                }
                m.from = easeMove(m.easing, m.rate, elapsed / m.steps);
            }
            int move = static_cast<int>(scriptedMoves.size());
            bool any = false;
            for (auto* object : CCArrayExt<GameObject*>(group)) {
                if (!object || object == t || object->m_isDecoration || object->m_objectType == GameObjectType::Decoration ||
                    !nearPath(object, m)) {
                    continue;
                }
                auto [found, added] = index.try_emplace(object, scriptedObjects.size());
                if (added) {
                    if (scriptedObjects.size() >= scriptedObjectLimit()) {
                        index.erase(found);
                        continue;
                    }
                    bool mover = std::any_of(movers.begin(), movers.end(), [&](Mover const& mv) { return mv.object == object; });
                    scriptedObjects.push_back({ object, object->m_positionX, object->m_positionY, object->getPosition(),
                        object->getRotationX(), object->getRotationY(), mover });
                }
                scriptedObjects[found->second].moves.push_back(move);
                any = true;
            }
            if (any) {
                scriptedMoves.push_back(m);
            }
        };
        // moves / rotations already running (with "predict moving objects" on, those are
        // extrapolated instead)
        if (!buf.predictMovers) {
            for (auto fired = firedMoves.begin(); fired != firedMoves.end();) {
                auto* t = fired->first;
                int elapsed = tickCount - fired->second;
                if (elapsed < 0 || elapsed * tickLength > t->m_duration * 60.f + 1.f) {
                    fired = firedMoves.erase(fired);
                    continue;
                }
                bool rotate = t->m_objectID == 1346;
                if (plainTrigger(t, rotate)) {
                    addMove(t, 0.0, rotate ? TriggerKind::Rotate : TriggerKind::Move, true, -elapsed);
                }
                ++fired;
            }
        }
        // v2.85: what spawning a group sets off: its spawn-triggered move / rotate / toggle
        // triggers, and its spawn triggers in turn (with their delays, 4 deep)
        std::function<void(int, double, bool, int, int)> spawnChain = [&](int groupID, double x, bool armed, int when, int depth) {
            auto* group = layer->getGroup(groupID);
            if (!group || depth > 4) {
                return;
            }
            int seen = 0;
            for (auto* object : CCArrayExt<GameObject*>(group)) {
                if (!object || ++seen > 600) {
                    break;
                }
                int id = object->m_objectID;
                if (id != 901 && id != 1346 && id != 1049 && id != 1268) {
                    continue;
                }
                auto* c = static_cast<EffectGameObject*>(object);
                if (!c->m_isSpawnTriggered) {
                    continue;
                }
                if (id == 1268) {
                    if (plainSpawn(c)) {
                        spawnChain(c->m_targetGroupID, x, armed, when + spawnSteps(c, tickLength), depth + 1);
                    }
                }
                else if (id == 1049) {
                    if (c->m_targetGroupID > 0) {
                        addMove(c, x, TriggerKind::Toggle, armed, when);
                    }
                }
                else if (plainTrigger(c, id == 1346)) {
                    addMove(c, x, id == 1346 ? TriggerKind::Rotate : TriggerKind::Move, armed, when);
                }
            }
        };
        // groups the real game will spawn shortly (a spawn trigger with a delay already fired)
        if (!pendingSpawns.empty()) {
            std::erase_if(pendingSpawns, [](PendingSpawn const& p) { return p.at < tickCount; });
            for (auto const& p : pendingSpawns) {
                spawnChain(p.group, 0.0, true, p.at - tickCount, 0);
            }
        }
        // the ones the ghost will set off
        auto it = std::lower_bound(levelTriggers.begin(), levelTriggers.end(), px - 2.0, [](auto const& m, double x) { return m.x < x; });
        for (; it != levelTriggers.end() && it->x <= px + reach; ++it) {
            if (it->trigger->m_activated) {
                continue;
            }
            if (it->kind == TriggerKind::Spawn) {
                if (!it->touch) {
                    spawnChain(it->trigger->m_targetGroupID, it->x, false, spawnSteps(it->trigger, tickLength), 0);
                }
            }
            else {
                addMove(it->trigger, it->x, it->kind, false, 0, it->touch, it->rect);
            }
        }
        buf.triggersAhead = static_cast<int>(scriptedMoves.size());
        if (scriptedMoves.empty()) {
            scriptedObjects.clear();
        }
        cache.layer = layer;
        cache.tick = tickCount;
        cache.px = px;
        cache.reach = reach;
        cache.moves = scriptedMoves;
        cache.objects = scriptedObjects;
    }

    // v2.85: a toggle in this prediction: off = the ghost stops colliding with the group, on =
    // switched-off objects in it collide again (see collisionCheckObjects)
    void simToggle(CCArray* group, bool on) {
        int seen = 0;
        for (auto* object : CCArrayExt<GameObject*>(group)) {
            if (!object || ++seen > 2000) {
                break;
            }
            if (!on) {
                buf.simDisabled.insert(object);
                continue;
            }
            buf.simDisabled.erase(object);
            if (object->m_isGroupDisabled && buf.simEnabled.size() < 256 &&
                std::find(buf.simEnabled.begin(), buf.simEnabled.end(), object) == buf.simEnabled.end()) {
                buf.simEnabled.push_back(object);
            }
        }
    }

    // the ghost reached x: triggers there go off (v2.85: after their spawn delay); a toggle
    // switches its group off (or on) for the rest of this prediction
    void fireScripted(double gx, CCRect const& ghostRect, int tick) {
        for (auto& m : scriptedMoves) {
            if (!m.armed && (m.touch ? ghostRect.intersectsRect(m.rect) : gx >= m.x)) {
                m.armed = true;
                m.fireStep = tick + m.delay;
            }
            if (m.kind == TriggerKind::Toggle && m.armed && !m.toggled && tick >= m.fireStep && m.group) {
                m.toggled = true;
                simToggle(m.group, m.on);
            }
        }
    }

    // where the triggered objects are `step` steps into the prediction
    void placeScripted(int step) {
        for (auto& o : scriptedObjects) {
            double x = o.mover ? o.object->m_positionX : o.x;
            double y = o.mover ? o.object->m_positionY : o.y;
            double spin = 0.0;
            bool any = false;
            for (int i : o.moves) {
                auto const& m = scriptedMoves[i];
                if (!m.armed || step <= m.fireStep) {
                    continue;
                }
                double f = (m.steps < 0.5 ? 1.0 : easeMove(m.easing, m.rate, (step - m.fireStep) / m.steps)) - m.from;
                if (f == 0.0) {
                    continue;
                }
                any = true;
                applyMove(m, f, x, y, spin);
            }
            if (!any && !o.placed) {
                continue;
            }
            // v2.84.5: a finished (or instant) move leaves it where it was last step: nothing to do
            if (o.placed && !o.mover && x == o.lastX && y == o.lastY && spin == o.lastSpin) {
                continue;
            }
            o.lastX = x;
            o.lastY = y;
            o.lastSpin = spin;
            o.object->setPosition({ static_cast<float>(x), static_cast<float>(y) });
            o.object->m_positionX = x;
            o.object->m_positionY = y;
            if (!o.mover && (spin != 0.0 || o.rotated)) {
                o.object->setRotationX(static_cast<float>(o.rotX + spin));
                o.object->setRotationY(static_cast<float>(o.rotY + spin));
                o.rotated = true;
            }
            o.object->setObjectRectDirty(true);
            o.object->m_isOrientedBoxDirty = true;
            o.placed = true;
        }
    }

    void restoreScripted() {
        for (auto& o : scriptedObjects) {
            if (o.placed && !o.mover) {
                o.object->setPosition(o.node);
                o.object->m_positionX = o.x;
                o.object->m_positionY = o.y;
                if (o.rotated) {
                    o.object->setRotationX(o.rotX);
                    o.object->setRotationY(o.rotY);
                }
                o.object->setObjectRectDirty(true);
                o.object->m_isOrientedBoxDirty = true;
            }
        }
        scriptedObjects.clear();
        scriptedMoves.clear();
    }

    void snapshotObject(GameObject* object) {
        if (!object || buf.simUsed.contains(object)) {
            return;
        }
        buf.simUsed.insert(object);
        ObjSnapshot s { object, object->m_isActivated, nullptr, false, false, false };
        if (auto* effect = typeinfo_cast<EffectGameObject*>(object)) {
            s.effect = effect;
            s.activated = effect->m_activated;
            s.byP1 = effect->m_activatedByPlayer1;
            s.byP2 = effect->m_activatedByPlayer2;
            s.animated = effect->m_animationTriggered;
        }
        buf.snapshots.push_back(s);
    }

    // v2.88: anything a ghost added to the real level during a prediction (the dash start
    // effect of dash orbs, bursts...) is removed afterwards. Dash orbs still flashed before
    // you reached them: those effects go onto the level's layers, not the ghost's own.
    struct NodeMark {
        CCNode* node;
        unsigned count;
    };
    std::vector<NodeMark> levelMarks;

    void markLevelNodes(PlayLayer* layer) {
        levelMarks.clear();
        auto add = [](CCNode* n) {
            if (n) {
                levelMarks.push_back({ n, n->getChildrenCount() });
            }
        };
        add(layer);
        add(layer->m_objectLayer);
        if (layer->m_aboveShaderObjectLayer != layer->m_objectLayer) {
            add(layer->m_aboveShaderObjectLayer);
        }
        if (layer->m_objectLayer && layer->m_objectLayer->getChildren()) {
            for (auto* child : CCArrayExt<CCNode*>(layer->m_objectLayer->getChildren())) {
                add(child);
            }
        }
    }

    void sweepLevelNodes() {
        for (auto const& m : levelMarks) {
            auto* kids = m.node->getChildren();
            while (kids && kids->count() > m.count) {
                m.node->removeChild(static_cast<CCNode*>(kids->lastObject()), true);
            }
        }
        levelMarks.clear();
    }

    void restoreObjects() {
        sweepLevelNodes();
        for (auto const& s : buf.snapshots) {
            s.object->m_isActivated = s.isActivated;
            if (s.effect) {
                s.effect->m_activated = s.activated;
                s.effect->m_activatedByPlayer1 = s.byP1;
                s.effect->m_activatedByPlayer2 = s.byP2;
                s.effect->m_animationTriggered = s.animated;
            }
        }
        buf.snapshots.clear();
        buf.simUsed.clear();
        buf.orbsUsed.clear();
        buf.simDisabled.clear();
        buf.simEnabled.clear();
    }

    void advanceGhost(PlayerObject* ghost, float dt) {
        ghost->update(dt);
        ghost->updateRotation(dt);
    }

    // v3.0 test 27: the level index's objects near a hidden player that GD didn't give it this step
    void injectOffscreen(PlayLayer* layer, PlayerObject* ghost, float dt) {
        static std::vector<GameObject*> extra;
        extra.clear();
        auto pos = ghost->getPosition();
        int b = static_cast<int>(std::floor(pos.x / 64.f));
        for (int k = b - 3; k <= b + 3; ++k) {
            auto it = buf.objIndex.find(k);
            if (it == buf.objIndex.end()) {
                continue;
            }
            for (auto* o : it->second) {
                if (std::abs(o->m_positionX - pos.x) < 200.f && std::abs(o->m_positionY - pos.y) < 200.f && !buf.seenThisCheck.contains(o)) {
                    extra.push_back(o);
                }
            }
        }
        if (buf.gBounds) {
            // test 50: the corridor's floor and ceiling, under / over the ghost
            for (int i = 0; i < 2; ++i) {
                auto*& slab = buf.boundSlabs[i];
                if (!slab) {
                    slab = GameObject::createWithKey(1);
                    if (!slab) {
                        continue;
                    }
                    slab->retain();
                    slab->setScaleX(40.f);
                }
                float y = i == 0 ? buf.gBoundLo - 15.f : buf.gBoundHi + 15.f;
                slab->setPosition({ pos.x, y });
                slab->m_positionX = pos.x;
                slab->m_positionY = y;
                slab->setObjectRectDirty(true);
                slab->m_isOrientedBoxDirty = true;
                extra.push_back(slab);
            }
        }
        if (!extra.empty()) {
            buf.offscreenAdded += static_cast<long long>(extra.size());
            layer->collisionCheckObjects(ghost, &extra, static_cast<int>(extra.size()), dt);
        }
    }

    void checkGhost(PlayLayer* layer, PlayerObject* ghost, float dt) {
        ghost->m_collisionLogTop->removeAllObjects();
        ghost->m_collisionLogBottom->removeAllObjects();
        ghost->m_collisionLogLeft->removeAllObjects();
        ghost->m_collisionLogRight->removeAllObjects();
        buf.seenThisCheck.clear();
        buf.inCheck = true;
        buf.postCollisionSeen = false;
        layer->checkCollisions(ghost, dt, false);
        buf.inCheck = false;
        if (buf.simulating && buf.gBounds && !buf.ghostDied && ghost->m_isDart) {
            // test 53: the wave dies on the corridor's floor / ceiling (your "object 0" deaths)
            auto r = ghost->getObjectRect();
            if (r.getMaxY() >= buf.gBoundHi || r.getMinY() <= buf.gBoundLo) {
                buf.ghostDied = true;
            }
        }
        if (buf.offscreenFill && !buf.postCollisionSeen && !buf.objIndex.empty() && !buf.ghostDied) {
            // test 33: GD didn't call postCollision in this check: the far objects go in after it
            auto before = buf.offscreenAdded;
            injectOffscreen(layer, ghost, dt);
            buf.offscreenFallback += buf.offscreenAdded - before;
        }
        if (buf.simulating && !buf.ghostDied && !buf.autoDangers.empty()) {
            auto r = ghost->getObjectRect();
            for (auto const& d : buf.autoDangers) {
                if (r.intersectsRect(d)) {
                    buf.ghostDied = true;
                    break;
                }
            }
        }
    }

    bool isFlying(PlayerObject* player) {
        return player->m_isDart || player->m_isBird || player->m_isSwing || player->m_isShip;
    }

    // Orb auto-clicks last one ghost update, then let go (unless the test itself is holding).
    void releaseAutoClicks() {
        if (buf.auto1) {
            if (!buf.held1 && buf.ghost1) {
                buf.ghost1->releaseButton(PlayerButton::Jump);
            }
            buf.auto1 = false;
        }
        if (buf.auto2) {
            if (!buf.held2 && buf.ghost2) {
                buf.ghost2->releaseButton(PlayerButton::Jump);
            }
            buf.auto2 = false;
        }
    }

    enum class SimEnd { Ok, StopSearch };

    // Returns ticks survived after the input (horizon = fully safe).
    // releaseAfter: ticks after the input at which the ghost does the opposite (-1 = never).
    // stopAt: stop as soon as this many ticks were survived (the caller already knows
    // that's good enough), instead of always running the full horizon.
    int simulate(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual, int delay, bool down, int horizon, int releaseAfter,
        int stopAt, SimEnd* end) {
        *end = SimEnd::Ok;
        if (!buf.ghost1) {
            return horizon;
        }
        buf.simulating = true;
        markLevelNodes(layer);
        buf.ghostDied = false;
        buf.ghostHitPortal = false;
        buf.ghostSwitched = false;
        buf.ghostSolo = false;
        buf.firstOrbTick = -1;
        buf.lastOrbTick = -1;
        buf.laterOrbTouched = false;
        buf.orbUsedTick = -1;

        bool second = dual && buf.ghost2 && p2;
        buf.simSecond = second;
        buf.haveRealRect = buf.ignoreTouching;
        buf.harmless.clear();
        // v2.78.1: always known, so mode portals you're still inside are skipped (see
        // collisionCheckObjects)
        buf.haveStartRects = true;
        PlayerObject* from1 = buf.simFrom ? buf.simFrom : p1;
        buf.realRect1 = from1->getObjectRect();
        buf.realRect2 = second ? p2->getObjectRect() : buf.realRect1;
        copyState(buf.ghost1, from1);
        if (second) {
            copyState(buf.ghost2, p2);
        }
        buf.held1 = buf.held2 = buf.simFrom ? buf.simFromHeld : buf.appliedInput;
        int off = buf.simFrom ? buf.simOffset : 0;
        buf.gBounds = false;
        if (buf.offscreenFill) {
            if (buf.simFrom) {
                buf.gBounds = buf.simFromBounds;
                buf.gBoundLo = buf.simFromLo;
                buf.gBoundHi = buf.simFromHi;
            }
            else {
                realBounds(layer, p1, buf.gBounds, buf.gBoundLo, buf.gBoundHi);
            }
        }
        buf.auto1 = buf.auto2 = false;
        buf.autoAt1 = buf.autoAt2 = -1;

        float dt = buf.tickLength;
        if (!(dt > 0.001f && dt < 2.0f)) {
            dt = TICK;
        }

        // (v1 forced a fake !down button event here for delay > 0, which made delayed
        //  runs start from a different jump-buffer state than the "press now" run.
        //  The ghost now simply mirrors the real player's button state, except in wave,
        //  which keeps the v4.6 behaviour above.)

        bool flying = isFlying(p1) || (dual && p2 && isFlying(p2));
        bool spiderRun = buf.spiderSmart && (p1->m_isSpider || (second && p2->m_isSpider));
        // v2.40: a UFO that lands on something has finished its flap, like a cube jump
        bool ufoRun = buf.ufoSmart && (p1->m_isBird || (second && p2->m_isBird));
        // v2.45 ball: a flip in a tight corridor can land after only a few ticks, and a ball
        // often lands right next to a spike on the new surface, so short flips count as
        // landings and the landing has to last longer before the flip is called safe.
        bool ballRun = buf.ballSmart && (p1->m_isBall || (second && p2->m_isBall));
        int total = delay + horizon;
        int survived = 0;
        int airTicks = 0;
        int groundTicks = 0;
        int tick = 0;
        bool died = false;
        bool safe = false;

        collectMovers();
        collectScripted(layer, off + total);
        if (off > 0 && buf.crossPos) {
            // test 27: starting further along the route: triggers between you and the start went
            // off when the route passed them
            double startX = buf.ghost1->getPositionX();
            auto const& rp = *buf.crossPos;
            for (auto& m : scriptedMoves) {
                if (m.armed || m.x > startX + 60.0) {
                    continue;
                }
                int at = -1;
                for (size_t k = 0; k < rp.size() && static_cast<int>(k) + buf.crossBase < off; ++k) {
                    bool reached = m.touch ? CCRect(m.rect.origin.x - 15.f, m.rect.origin.y - 15.f, m.rect.size.width + 30.f,
                                                 m.rect.size.height + 30.f)
                                                 .containsPoint(rp[k])
                                           : rp[k].x >= m.x;
                    if (reached) {
                        at = buf.crossBase + static_cast<int>(k);
                        break;
                    }
                }
                if (at < 0) {
                    continue;  // the route didn't get to it before this test starts: the test sets it off itself
                }
                m.armed = true;
                m.fireStep = std::max(0, at) + m.delay;
            }
        }
        for (; tick < total; ++tick) {
            second = buf.simSecond;  // v2.84: after a solo portal only P1 goes on (v2.85: after a dual portal both)
            if (!movers.empty()) {
                placeMovers(off + tick + 1);  // where they'll be after this step
            }
            if (!scriptedMoves.empty()) {
                // v2.81: a move / rotate / toggle trigger the ghost has reached goes off
                fireScripted(buf.ghost1->getPositionX(), buf.ghost1->getObjectRect(), off + tick);
                placeScripted(off + tick + 1);
            }
            buf.simTick = tick;
            // v2.26: orb auto-clicks that wait a few ticks into the orb fire here, if the
            // ghost is still inside an orb by then.
            if (buf.autoAt1 >= 0 && tick >= buf.autoAt1) {
                if (!buf.held1 && buf.ghost1->m_touchingRings->count() > 0) {
                    buf.ghost1->pushButton(PlayerButton::Jump);
                    buf.auto1 = true;
                }
                buf.autoAt1 = -2;
            }
            if (second && buf.autoAt2 >= 0 && tick >= buf.autoAt2) {
                if (!buf.held2 && buf.ghost2->m_touchingRings->count() > 0) {
                    buf.ghost2->pushButton(PlayerButton::Jump);
                    buf.auto2 = true;
                }
                buf.autoAt2 = -2;
            }
            if (tick == delay && !buf.skipPress) {
                pressGhost(buf.ghost1, down);
                if (second) {
                    pressGhost(buf.ghost2, down);
                }
            }
            if (buf.retapAt >= 0) {
                // v2.15: a second tap (let go, press, let go): "flip back" for the spider
                int t = tick - delay - buf.retapAt;
                if (t == 0 || t == 1 || t == 5) {
                    pressGhost(buf.ghost1, t == 1);
                    if (second) {
                        pressGhost(buf.ghost2, t == 1);
                    }
                }
            }
            // v2.16: a dash lasts as long as you hold, so the ghost doesn't let go mid-dash.
            if (down && releaseAfter >= 0 && tick == delay + releaseAfter && buf.ghost1->m_isDashing) {
                ++releaseAfter;
            }
            if (releaseAfter >= 0 && tick == delay + releaseAfter) {
                // let go of a press (or, for a wave release, press again: the turn back)
                pressGhost(buf.ghost1, !down);
                if (second) {
                    pressGhost(buf.ghost2, !down);
                }
            }
            if (buf.plan) {
                for (int t : *buf.plan) {
                    if (t == tick) {
                        bool now = !buf.held1;
                        pressGhost(buf.ghost1, now);
                        if (second) {
                            pressGhost(buf.ghost2, now);
                        }
                    }
                }
            }

            // v2.18: with CBF the click lands partway through a tick, so the ghost's first
            // step is only the rest of that tick; after it, ghost and game are on the same
            // tick boundaries again.
            float stepDt = tick == 0 ? dt * buf.firstStep : dt;
            advanceGhost(buf.ghost1, stepDt);
            if (second) {
                advanceGhost(buf.ghost2, stepDt);
            }
            releaseAutoClicks();
            if (buf.ghostDied) {
                died = true;
                break;
            }

            // v2.36: after a mid-tick (CBF) click the game finishes the tick and then runs its
            // normal collision check with the full step, so the ghost does the same.
            checkGhost(layer, buf.ghost1, dt);
            if (!buf.ghostDied && second) {
                checkGhost(layer, buf.ghost2, dt);
            }
            if (buf.ghostDied) {
                died = true;
                break;
            }
            if (buf.yBand && std::abs(buf.ghost1->getPositionY() - buf.yBandCenter) > buf.yBandHalf) {
                died = true;  // test 45: out of the route's band (not a real death)
                break;
            }
            if (buf.recordPath) {
                buf.recordPath->push_back(buf.ghost1->getPosition());
            }
            if (buf.cpSink && buf.cpEvery > 0 && (tick + 1) % buf.cpEvery == 0) {
                buf.cpSink(tick + 1, buf.ghost1, buf.held1);  // test 27: a route state to go on from
            }
            if (buf.ghostHitPortal) {
                safe = tick >= delay;
                break;
            }

            if (tick < delay) {
                continue;
            }
            ++survived;
            if (survived >= stopAt) {
                break;
            }
            // v2.79: after a portal changed the ghost's mode, only surviving the look-ahead counts
            // (the cube's "landed = safe" rule doesn't fit the new mode)
            if ((flying && !ufoRun) || buf.ghostSwitched || buf.fullHorizon) {
                continue;
            }

            bool grounded = buf.ghost1->m_isOnGround && (!second || buf.ghost2->m_isOnGround);
            if (grounded && airTicks > 0 && buf.captureKiller) {
                buf.baseTouchedDown = true;
            }
            if (!grounded) {
                ++airTicks;
                groundTicks = 0;
                continue;
            }
            // v2.15 spider: a flip is a teleport with no air time, so the cube's "was in the
            // air, then landed" never happened and every spider run went the full 130 ticks
            // into obstacles that need your next click. Now: standing on a surface for
            // SPIDER_LAND ticks after the input = the flip is done and safe.
            if (spiderRun) {
                if (++groundTicks >= st(SPIDER_LAND)) {
                    safe = true;
                    break;
                }
                continue;
            }
            // v2.61: v2.48 landing rule (the v2.51 ceiling-bump shortcut is gone)
            if (airTicks < st(ballRun ? 2 : 6)) {
                continue;
            }
            if (groundTicks > st(ballRun ? 8 : 2)) {
                safe = true;
                break;
            }
            ++groundTicks;
        }

        restoreScripted();
        if (!movers.empty()) {
            placeMovers(0);  // back exactly where they were
            movers.clear();
        }
        ++buf.simRuns;
        buf.simTicks += tick + 1;

        // Died or hit an unsimulated portal before the delayed input even fired:
        // longer delays can't do better, stop searching.
        if ((died || buf.ghostHitPortal) && tick < delay) {
            *end = SimEnd::StopSearch;
        }
        restoreObjects();
        buf.ghost1->stopAllActions();
        if (buf.ghost2) {
            buf.ghost2->stopAllActions();
        }
        // v2.78.3: a ghost that used an orb or dashed started its particles (orb burst, dash
        // fire) right where the orb is, before you got there
        if (buf.firstOrbTick >= 0) {
            buf.ghost1->stopParticles();
            if (buf.ghost2) {
                buf.ghost2->stopParticles();
            }
        }
        buf.lastRunSwitched = buf.ghostSwitched;
        buf.simulating = false;
        return safe ? horizon : survived;
    }

    // v3.0 autoplay, for level showcases: the hidden ghost looks ahead every physics tick and
    // the mod presses / lets go only when keeping the button as it is would crash sooner than
    // switching. The level is put in test mode, so the game saves nothing it plays; your own
    // clicks are ignored while it runs, and AUTOPLAY stays on screen.
// test 66: online players. Every 90 s (setting "Show Online Players") the game sends the CBF server
// an anonymous random id, its platform and the mod's version, nothing else; the server answers with
// how many are online and offline, shown in the window's footer. The server's code is in web/.
namespace online {
    // the worker's address once it's deployed (web/README.md); empty = nothing is sent
    constexpr char const* URL = "https://clickbeforeframes.j6m7hh99sg.workers.dev";
    std::atomic<int> nowOnline { -1 };
    std::atomic<int> nowOffline { -1 };
    bool started = false;

    std::string id() {
        auto saved = Mod::get()->getSavedValue<std::string>("online-id", "");
        if (saved.size() == 32) {
            return saved;
        }
        std::random_device rd;
        std::string made;
        for (int i = 0; i < 32; ++i) {
            made += "0123456789abcdef"[rd() % 16];
        }
        Mod::get()->setSavedValue("online-id", made);
        return made;
    }

    char const* platform() {
#if defined(GEODE_IS_WINDOWS)
        return "Windows";
#elif defined(GEODE_IS_ANDROID)
        return "Android";
#elif defined(GEODE_IS_IOS)
        return "iOS";
#elif defined(GEODE_IS_MACOS)
        return "macOS";
#else
        return "Other";
#endif
    }

    void start() {
        if (started || std::string_view(URL).empty()) {
            return;
        }
        // v3.0.2: test builds (a version like v3.0.2-alpha.1) aren't counted on the site
        if (Mod::get()->getVersion().toVString().find('-') != std::string::npos) {
            return;
        }
        started = true;
        std::string body = fmt::format(R"({{"id":"{}","platform":"{}","version":"{}"}})", id(), platform(),
            Mod::get()->getVersion().toVString());
        std::thread([body] {
            while (true) {
                if (Mod::get()->getSettingValue<bool>("online-players")) {
                    auto res = web::WebRequest()
                        .timeout(asp::Duration::fromSecs(10))
                        .userAgent("ClickBeforeFrames")
                        .header("Content-Type", "application/json")
                        .bodyString(body)
                        .postSync(std::string(URL) + "/api/ping");
                    if (res.ok()) {
                        if (auto json = res.json(); json.isOk()) {
                            nowOnline = static_cast<int>(json.unwrap()["online"].asInt().unwrapOr(-1));
                            nowOffline = static_cast<int>(json.unwrap()["offline"].asInt().unwrapOr(-1));
                        }
                    }
                }
                else {
                    nowOnline = nowOffline = -1;
                }
                std::this_thread::sleep_for(std::chrono::seconds(90));
            }
        }).detach();
    }

}

    bool updateAvailable();
    std::string levelFingerprint(GJGameLevel* level);
    void brainFetch(int levelId, std::string print, int forceTps = 0);

    int macroOffsetSetting = 0;  // test 93: read once an attempt
    bool macroFixesSetting = true;

    // test 89: a bot's position record for one frame (player 1, and player 2 if it has one)
    struct MacroFix {
        int frame = 0;
        float x = 0.f, y = 0.f, r = 0.f;
        bool p2 = false;
        float x2 = 0.f, y2 = 0.f, r2 = 0.f;
    };

    struct Autoplay {
        bool active = false;
        PlayLayer* layer = nullptr;
        int inputs = 0;
        int userUntil = -1;   // Take Over: your last click; the bot waits until this tick
        bool takeOver = false;
        std::vector<int> plan;  // absolute ticks at which to flip the button
        int verifyAt = -1;      // next tick to check the plan still works
        int sims = 0;           // planner budget used for one search
        // v3.0 test 7: a time budget per frame (the "budget" setting), so planning never drops
        // the frame rate; what doesn't fit goes on next frame while the current plan is followed
        unsigned frame = 0;
        double frameMs = 0.0;
        std::chrono::steady_clock::time_point searchStart {};
        double searchCap = 0.0;
        // v3.0 test 8: it learns the level (normal mode). Each attempt's inputs are kept; after a
        // death the ones up to a bit before it are replayed exactly next attempt, and the search
        // only runs past them. Dying at the same spot again and again forgets further back.
        int attemptTick = 0;
        // v3.0 test 10: inputs are kept as states (tick, pressed) and every attempt starts let go,
        // so a replay is the same each time (flips replayed from a held start came out inverted)
        std::vector<std::pair<int, bool>> attemptFlips;
        std::vector<std::pair<int, bool>> known;
        int planSafeUntil = -1;  // attempt tick until which the current plan was expected to survive
        int knownUntil = 0;
        size_t replayIdx = 0;
        bool userTouched = false;
        int lastDeath = -1;
        int sameDeaths = 0;
        bool diedThisAttempt = false;  // noclip (Mega Hack) calls "death" every tick: count one
        int reports = 0;               // v3.0 test 15: search reports logged this attempt
        // v3.0 test 17: flips (attempt ticks) that led to a crash, never tried there again (kept
        // across attempts), and searches in a row that couldn't make the plan last longer
        std::set<int> banned;
        int stuck = 0;
        std::string killer;  // v3.0 test 18: what kills the ghost in the current plan
        // v3.0 test 20: plans still to try (absolute flip ticks, longest-lasting parent first),
        // kept from frame to frame so the search goes on where it stopped instead of trying the
        // same first few plans every frame
        struct QItem {
            int score;
            std::vector<int> plan;
            bool operator<(QItem const& o) const {
                return score != o.score ? score < o.score : plan.size() > o.plan.size();
            }
        };
        std::vector<QItem> queue;
        std::set<std::vector<int>> seen;
        int queueBase = -1;  // tick the queue was built at (cleared when a flip happens)
        // v3.0 test 24: the trail. Where you were every 4 ticks of this attempt, and of the part
        // it knows; drawn in the level, saved with the inputs so it's known from the first attempt
        std::vector<CCPoint> attemptTrail;
        std::vector<CCPoint> knownTrail;
        bool knowsWholeLevel = false;
        std::string fromMacro;  // test 67: the macro file autoplay replays (empty = its own memory)
        std::vector<std::pair<int, bool>> macro;  // test 70: its inputs, by step
        int macroUntil = 0;  // played up to here (less after it keeps dying at one spot)
        int macroEnd = 0;
        size_t macroIdx = 0;
        bool macroArmed = false;  // (test 70; test 71: not used)
        std::vector<float> macroX;  // test 71: where each input is (from the macro's position records), for start positions
        int attemptNo = 0;
        int macroSyncedFor = -1;
        bool macroMidStart = false;  // alpha.9: this attempt's macro began partway in (it was downloaded mid-attempt)
        float macroLastPx = -1.f;  // alpha.10: x a step ago (how far a step goes)
        int macroAheadTry = 0;  // alpha.11 (unused since alpha.13)
        std::vector<int> macroAheadReach;
        // alpha.13: spots a position-played macro keeps dying at (x) -> which nudge it's on there, and
        // the nudges done this attempt
        std::map<int, int> macroNudges;
        std::set<int> macroNudged;
        bool macroByX = false;
        bool macroForceX = false;
        // alpha.26: an xdBot macro is played exactly as xdBot plays it: its frame is the level time x TPS
        // + 1, its inputs and position records go in after the game's commands, once a frame
        bool macroXd = false;
        // alpha.27: physics steps per game frame while an xdBot macro plays (1: 240 FPS; 4: 60 FPS).
        // Some things (moving objects) only update on a frame's last step, so a macro made at 60 FPS
        // only lines up when the game runs at 60 FPS too (Green Bullet "60fps": a moving spike was
        // 36 units off with you exactly on the bot's path)
        int xdFrameSteps = 1;
        int xdFrameTry = 0;
        std::vector<int> xdFrameReach;
        size_t xdFixIdx = 0;
        int xdLastFrame = -1;  // v3.1.1: made at another TPS: played by x from its position records
        std::vector<float> macroXA, macroXB, macroX2;  // each list's x (A/B as in the file; X2: player 2's)
        size_t fixPtr = 0;
        bool macroLogged = false;
        std::vector<int> macroDeaths;
        std::vector<std::pair<int, int>> macroGaps;  // test 75: stretches autoplay plays itself, the macro the rest
        bool macroInGap = false;
        // test 90: the global brain: this attempt's button changes by the game's step (to share a finished
        // run), the level's fingerprint, and whether the macro is a shared run
        std::vector<std::pair<int, bool>> runFlips;
        std::vector<MacroFix> runFixes;  // v3.1.1: where the player was (every 3 steps and at each click), shared with the run
        std::string levelPrint;
        bool macroIsBrain = false;
        bool macroLdmMismatch = false;  // alpha.23: the macro's LDM isn't yours
        // v3.1.1: the brain run being played (its key on the site), and the ones that failed here
        std::string brainKey;
        std::vector<std::string> brainSkip;
        int brainSkipLevel = 0;
        bool brainReported = false;
        std::string macroUrl;  // v3.1.1: the Hyperbolus download the macro came from (empty: yours / the brain)
        std::vector<MacroFix> macroFixes;  // test 89: frames converted to steps
        int macroFixCount = 0;
        int macroFixSkipped = 0;  // v3.1.1: fixes left out (they'd have put you inside something)
        float macroFixMax = 0.f;
        int macroStepNow = 0;  // test 82: the macro's step as the game's step started (processCommands)
        // test 79: which step the macro's frame 0 is (bots differ by a step): tried in turn, the best kept
        int macroTry = 0;       // index into MACRO_OFFSETS while trying
        bool macroTuned = false;
        int macroAutoOffset = 0;
        std::array<int, 5> macroReach { -1, -1, -1, -1, -1 };  // (test 79; test 84: macroTrialReach)
        // test 84: 2-player levels: each player's clicks on their own (macro = player 1's, macroP2 = player 2's)
        bool macroTwoPlayer = false;
        bool macroSwap = false;  // the file's "player 1" / "player 2" the other way round (iCreate)
        std::vector<std::pair<int, bool>> macroA, macroB, macroP2;
        size_t macroIdx2 = 0;
        bool held2 = false;
        std::vector<std::pair<int, bool>> macroTrials;  // (shift, swapped) tried in turn
        std::vector<int> macroTrialReach;
        std::vector<int> deathTicks;  // where this session's attempts ended (learning backs off at repeats)
        // v3.0 test 51: the attempt that got furthest; the next one replays it to just before its end
        int bestReached = -1;
        std::vector<std::pair<int, bool>> bestFlips;
        std::vector<CCPoint> bestTrail;
        float startX = -2.f;  // the start position the learning is for
        std::string saveKey;
        size_t levelHash = 0;
        CCDrawNode* trailNode = nullptr;
        // v3.0 test 25: making the path. On start the level is played hidden, many times faster
        // than normal and with time to think at every jump, until it reaches the end; then the
        // whole trail is known and the run you see follows it from the start.
        bool generating = false;
        bool needRestart = false;
        int genAttempts = 0;
        float genBest = 0.f;
        std::chrono::steady_clock::time_point genStart {};
        std::chrono::steady_clock::time_point genEnded {};
        CCLayerColor* genCover = nullptr;
        CCLabelBMFont* genText = nullptr;
        CCLabelBMFont* tag = nullptr;
    };
    Autoplay autoplay;

    // the on-screen console's title
    std::string statusText() {
        return autoplay.active ? fmt::format("Autoplay: playing ({} inputs)", autoplay.inputs) : std::string("Autoplay: off");
    }

    // v3.0 test 24: what autoplay learned on a level is saved, so it plays the known part right
    // from the first attempt next time. A level that changed (new version) starts fresh.
    int trailEvery() {
        return st(4);
    }

    asp::fs::Path autoplayFile() {
        return Mod::get()->getSaveDir() / "autoplay" / (autoplay.saveKey + ".txt");
    }

    void autoplayKey(PlayLayer* layer) {
        auto* level = layer->m_level;
        autoplay.saveKey.clear();
        autoplay.levelHash = 0;
        if (!level) {
            return;
        }
        int id = level->m_levelID.value();
        if (id > 0) {
            autoplay.saveKey = fmt::format("level_{}", id);
        }
        else {
            std::string name = level->m_levelName;
            for (auto& ch : name) {
                if (!std::isalnum(static_cast<unsigned char>(ch))) {
                    ch = '_';
                }
            }
            autoplay.saveKey = "local_" + name;
        }
        // v3.0 test 26: a start position is a different run: its own save
        if (layer->m_startPosObject) {
            autoplay.saveKey += fmt::format("_start{}", static_cast<int>(layer->m_startPosObject->getPositionX()));
        }
        autoplay.levelHash = std::hash<std::string> {}(std::string(level->m_levelString)) ^ static_cast<size_t>(level->m_levelVersion);
    }

    void saveAutoplay() {
        if (autoplay.saveKey.empty() || (autoplay.knownUntil <= 0 && buf.autoDangers.empty())) {
            return;
        }
        (void)asp::fs::createDirAll(Mod::get()->getSaveDir() / "autoplay");
        std::string out;
        out += fmt::format("cbf-autoplay 1 {} {}\n", autoplay.levelHash, st(240));
        out += fmt::format("{} {}\n", autoplay.knownUntil, autoplay.knowsWholeLevel ? 1 : 0);
        for (auto const& [t, down] : autoplay.known) {
            out += fmt::format("f {} {}\n", t, down ? 1 : 0);
        }
        for (auto const& pt : autoplay.knownTrail) {
            out += fmt::format("p {} {}\n", pt.x, pt.y);
        }
        for (auto const& d : buf.autoDangers) {
            out += fmt::format("d {} {} {} {}\n", d.origin.x, d.origin.y, d.size.width, d.size.height);
        }
        (void)file::writeStringSafe(autoplayFile(), out);
    }

    void drawTrail() {
        auto* d = autoplay.trailNode;
        if (!d) {
            return;
        }
        d->clear();
        auto const& pts = autoplay.knownTrail;
        ccColor4F line { 0.35f, 1.f, 0.65f, 1.f };
        for (size_t i = 1; i < pts.size(); ++i) {
            // a teleport portal jumps far in one step: no line across it
            if (std::abs(pts[i].x - pts[i - 1].x) < 150.f && std::abs(pts[i].y - pts[i - 1].y) < 150.f) {
                d->drawSegment(pts[i - 1], pts[i], 1.2f, line);
            }
        }
        // the presses on the trail, as dots
        int every = std::max(1, trailEvery());
        for (auto const& [t, down] : autoplay.known) {
            size_t i = static_cast<size_t>(t / every);
            if (down && i < pts.size()) {
                d->drawDot(pts[i], 3.f, { 1.f, 0.85f, 0.3f, 1.f });
            }
        }
    }

    // ===== test 67: macros =====
    // A GD bot macro (GDR, the format most 2.2 bots save: .gdr is MessagePack, .gdr.json / .json is
    // JSON) in the mod's "macros" folder, made for this level, becomes what autoplay replays: it plays
    // it input by input from the start, and where it dies it learns from there like after any death
    // (the replay is kept up to just before, the route plans the rest). Player 1's jump only; not from
    // a start position (the macro's ticks count from the level's start).

    // a small MessagePack reader (only what GDR files use) into matjson
    struct MsgPack {
        std::vector<uint8_t> const& d;
        size_t p = 0;
        bool bad = false;

        uint64_t be(int n) {
            if (p + n > d.size()) {
                bad = true;
                return 0;
            }
            uint64_t v = 0;
            for (int i = 0; i < n; ++i) {
                v = (v << 8) | d[p++];
            }
            return v;
        }

        std::string str(size_t n) {
            if (p + n > d.size()) {
                bad = true;
                return "";
            }
            std::string s(reinterpret_cast<char const*>(d.data() + p), n);
            p += n;
            return s;
        }

        matjson::Value arr(size_t n, int depth) {
            auto a = matjson::Value::array();
            for (size_t i = 0; i < n && !bad; ++i) {
                a.push(read(depth + 1));
            }
            return a;
        }

        matjson::Value map(size_t n, int depth) {
            auto o = matjson::Value::object();
            for (size_t i = 0; i < n && !bad; ++i) {
                auto k = read(depth + 1);
                auto v = read(depth + 1);
                o[k.isString() ? k.asString().unwrapOr("") : k.dump()] = v;
            }
            return o;
        }

        matjson::Value read(int depth = 0) {
            if (bad || depth > 64 || p >= d.size()) {
                bad = true;
                return nullptr;
            }
            uint8_t t = d[p++];
            if (t <= 0x7f) return static_cast<int64_t>(t);
            if (t >= 0xe0) return static_cast<int64_t>(static_cast<int8_t>(t));
            if ((t & 0xf0) == 0x80) return map(t & 0x0f, depth);
            if ((t & 0xf0) == 0x90) return arr(t & 0x0f, depth);
            if ((t & 0xe0) == 0xa0) return str(t & 0x1f);
            switch (t) {
                case 0xc0: return nullptr;
                case 0xc2: return false;
                case 0xc3: return true;
                case 0xc4: p += be(1); return nullptr;
                case 0xc5: p += be(2); return nullptr;
                case 0xc6: p += be(4); return nullptr;
                case 0xca: { uint32_t u = static_cast<uint32_t>(be(4)); float f; std::memcpy(&f, &u, 4); return static_cast<double>(f); }
                case 0xcb: { uint64_t u = be(8); double f; std::memcpy(&f, &u, 8); return f; }
                case 0xcc: return static_cast<int64_t>(be(1));
                case 0xcd: return static_cast<int64_t>(be(2));
                case 0xce: return static_cast<int64_t>(be(4));
                case 0xcf: return static_cast<int64_t>(be(8));
                case 0xd0: return static_cast<int64_t>(static_cast<int8_t>(be(1)));
                case 0xd1: return static_cast<int64_t>(static_cast<int16_t>(be(2)));
                case 0xd2: return static_cast<int64_t>(static_cast<int32_t>(be(4)));
                case 0xd3: return static_cast<int64_t>(be(8));
                case 0xd9: return str(be(1));
                case 0xda: return str(be(2));
                case 0xdb: return str(be(4));
                case 0xdc: return arr(be(2), depth);
                case 0xdd: return arr(be(4), depth);
                case 0xde: return map(be(2), depth);
                case 0xdf: return map(be(4), depth);
                case 0xd4: p += 2; return nullptr;
                case 0xd5: p += 3; return nullptr;
                case 0xd6: p += 5; return nullptr;
                case 0xd7: p += 9; return nullptr;
                case 0xd8: p += 17; return nullptr;
                case 0xc7: { auto n = be(1); p += 1 + n; return nullptr; }
                case 0xc8: { auto n = be(2); p += 1 + n; return nullptr; }
                case 0xc9: { auto n = be(4); p += 1 + n; return nullptr; }
                default: bad = true; return nullptr;
            }
        }
    };

    asp::fs::Path macroDir() {
        return Mod::get()->getConfigDir() / "macros";
    }

    struct Macro {
        std::string file, author, bot;
        std::vector<MacroFix> fixFull;  // test 89
        double fps = 240.0;
        int levelId = 0;
        std::vector<std::pair<int, bool>> inputs;  // (macro frame, down) for player 1's jump
        std::vector<std::pair<int, bool>> inputs2;  // test 70: the same, marked as player 2's
        std::vector<std::pair<int, float>> fixes;  // test 71: (frame, player 1's x) where the bot recorded it
        int lastFrame = 0;
        double gameVersion = 0.0;  // test 77
        bool ldm = false;  // test 86
    };

    std::optional<Macro> parseMacro(std::vector<uint8_t> const& data, std::string const& fileName, std::string& why);
    std::optional<Macro> readMacro(asp::fs::PathView path, std::string& why) {
        auto res = asp::fs::read(path);
        if (res.isErr()) {
            why = "couldn't read the file";
            return std::nullopt;
        }
        std::string fileName;
        if (auto name = path.filename()) {
            fileName = name->string();
        }
        auto data = std::move(res).unwrap();
        return parseMacro(data, fileName, why);
    }

    std::optional<Macro> parseMacro(std::vector<uint8_t> const& data, std::string const& fileName, std::string& why) {
        if (data.empty()) {
            why = "empty file";
            return std::nullopt;
        }
        matjson::Value j;
        if (data[0] == '{') {
            auto parsed = matjson::parse(std::string_view(reinterpret_cast<char const*>(data.data()), data.size()));
            if (parsed.isErr()) {
                why = "not valid JSON";
                return std::nullopt;
            }
            j = parsed.unwrap();
        }
        else if (data.size() > 3 && data[0] == 'G' && data[1] == 'D' && data[2] == 'R') {
            why = "a GDR2 file (not supported yet: save it as GDR / .gdr.json)";
            return std::nullopt;
        }
        else {
            MsgPack mp { data };
            j = mp.read();
            if (mp.bad || !j.isObject()) {
                why = "not a GDR macro";
                return std::nullopt;
            }
        }
        Macro m;
        m.file = fileName;
        m.author = j["author"].asString().unwrapOr("");
        // test 69: the GDR files people upload say "bot" / "level" (older writers: "botInfo" / "levelInfo")
        auto sub = [&](char const* a, char const* b) -> matjson::Value {
            if (j.contains(a) && j[a].isObject()) {
                return j[a];
            }
            if (j.contains(b) && j[b].isObject()) {
                return j[b];
            }
            return matjson::Value::object();
        };
        auto botInfo = sub("bot", "botInfo");
        auto levelInfo = sub("level", "levelInfo");
        m.bot = botInfo.contains("name") ? botInfo["name"].asString().unwrapOr("") : "";
        m.fps = j["framerate"].asDouble().unwrapOr(240.0);
        m.gameVersion = j.contains("gameVersion") ? j["gameVersion"].asDouble().unwrapOr(0.0) : 0.0;
        m.ldm = j.contains("ldm") && j["ldm"].asBool().unwrapOr(false);
        if (!(m.fps >= 30.0 && m.fps <= 100000.0)) {
            m.fps = 240.0;
        }
        m.levelId = levelInfo.contains("id") ? static_cast<int>(levelInfo["id"].asInt().unwrapOr(0)) : 0;
        if (j["platformer"].asBool().unwrapOr(false)) {
            why = "a platformer macro";
            return std::nullopt;
        }
        if (!j["inputs"].isArray()) {
            why = "no inputs in it";
            return std::nullopt;
        }
        for (auto const& in : j["inputs"]) {
            int btn = static_cast<int>(in["btn"].asInt().unwrapOr(1));
            bool p2 = in["2p"].asBool().unwrapOr(false);
            if (btn != 1) {
                continue;  // left / right (platformer)
            }
            int frame = static_cast<int>(in["frame"].asInt().unwrapOr(-1));
            if (frame < 0) {
                continue;
            }
            // test 70: iCreate saves most of player 1's clicks as player 2's (Zodiac: 1078 of 1209), and
            // outside 2-player levels both are your clicks: both are kept, joined when it's played
            (p2 ? m.inputs2 : m.inputs).push_back({ frame, in["down"].asBool().unwrapOr(false) });
            m.lastFrame = std::max(m.lastFrame, frame);
        }
        std::stable_sort(m.inputs2.begin(), m.inputs2.end(), [](auto const& a, auto const& b) { return a.first < b.first; });
        if (j.contains("frameFixes") && j["frameFixes"].isArray()) {
            for (auto const& f : j["frameFixes"]) {
                if (f.contains("p1") && f["p1"].isObject() && f["p1"].contains("x")) {
                    m.fixes.push_back({ static_cast<int>(f["frame"].asInt().unwrapOr(-1)), static_cast<float>(f["p1"]["x"].asDouble().unwrapOr(0.0)) });
                    MacroFix fx;
                    fx.frame = static_cast<int>(f["frame"].asInt().unwrapOr(-1));
                    auto const& a = f["p1"];
                    fx.x = static_cast<float>(a["x"].asDouble().unwrapOr(0.0));
                    fx.y = a.contains("y") ? static_cast<float>(a["y"].asDouble().unwrapOr(0.0)) : 0.f;
                    fx.r = a.contains("r") ? static_cast<float>(a["r"].asDouble().unwrapOr(0.0)) : 0.f;
                    if (f.contains("p2") && f["p2"].isObject() && f["p2"].contains("y")) {
                        auto const& b = f["p2"];
                        fx.p2 = true;
                        fx.x2 = b.contains("x") ? static_cast<float>(b["x"].asDouble().unwrapOr(0.0)) : fx.x;
                        fx.y2 = static_cast<float>(b["y"].asDouble().unwrapOr(0.0));
                        fx.r2 = b.contains("r") ? static_cast<float>(b["r"].asDouble().unwrapOr(0.0)) : 0.f;
                    }
                    m.fixFull.push_back(fx);
                }
            }
            std::sort(m.fixes.begin(), m.fixes.end());
            std::sort(m.fixFull.begin(), m.fixFull.end(), [](MacroFix const& a, MacroFix const& b) { return a.frame < b.frame; });
        }
        if (m.inputs.empty() && !m.inputs2.empty()) {
            // nothing for player 1 at all: player 2's are the clicks
            m.inputs.swap(m.inputs2);
        }
        if (m.inputs.empty()) {
            why = "no player 1 jump inputs in it";
            return std::nullopt;
        }
        // test 69: inputs aren't always in order in the file (a release listed before the one before it)
        std::stable_sort(m.inputs.begin(), m.inputs.end(), [](auto const& a, auto const& b) { return a.first < b.first; });
        return m;
    }

    void fetchOnlineMacro(int levelId);
    bool applyMacro(Macro const& m, std::string const& credit);

    // the macro for this level: a file named after the level id (76962930.gdr), or any file whose
    // level id inside matches
    void loadLocalMacro(PlayLayer* layer);
    void macroRestoreBest(int lid);
    // v3.0.2: a run in the global brain comes first, over a macro you have (yours or a downloaded one):
    // the brain is asked, and only without a run there does autoplay look in your Macros Folder, then
    // on Hyperbolus
    void loadMacro(PlayLayer* layer) {
        tpsOverride = 0;
        autoplay.fromMacro.clear();
        autoplay.macroIsBrain = false;
        autoplay.macroUrl.clear();
        autoplay.macro.clear();
        autoplay.macroUntil = autoplay.macroEnd = 0;
        autoplay.macroLogged = false;
        if (!layer->m_level) {
            return;
        }
        int id = layer->m_level->m_levelID.value();
        if (autoplay.brainSkipLevel != id) {
            // alpha.20: the brain runs that failed in this game before, kept between sessions
            autoplay.brainSkip.clear();
            autoplay.brainSkipLevel = id;
            auto saved = Mod::get()->getSavedValue<std::string>(fmt::format("brain-skip-{}", id), "");
            for (size_t a = 0; a < saved.size();) {
                size_t b = saved.find(',', a);
                if (b == std::string::npos) {
                    b = saved.size();
                }
                if (b - a == 64) {
                    autoplay.brainSkip.push_back(saved.substr(a, 64));
                }
                a = b + 1;
            }
            if (autoplay.brainSkip.size() > 20) {
                autoplay.brainSkip.erase(autoplay.brainSkip.begin(), autoplay.brainSkip.end() - 20);
            }
        }
        autoplay.brainKey.clear();
        autoplay.brainReported = false;
        // alpha.31: a macro the player picked (not the brain's run): straight to it
        // v3.2: a level the global brain has a run of always plays that run, even over a macro you
        // picked (Choose Macro); your pick is played when the brain has none, or its run fails here
        auto pick = Mod::get()->getSavedValue<std::string>(fmt::format("macro-pick-{}", id), "");
        if (!pick.empty() && pick != "brain" && (std::string_view(online::URL).empty() || !Mod::get()->getSettingValue<bool>("global-brain"))) {
            loadLocalMacro(layer);
            return;
        }
        if (id > 0 && !layer->m_level->m_twoPlayerMode && !std::string_view(online::URL).empty() &&
            Mod::get()->getSettingValue<bool>("global-brain")) {
            brainFetch(id, levelFingerprint(layer->m_level));  // without a run there: loadLocalMacro
            return;
        }
        loadLocalMacro(layer);
    }

    void loadLocalMacro(PlayLayer* layer) {
        if (!layer->m_level) {
            return;
        }
        int id = layer->m_level->m_levelID.value();
        (void)asp::fs::createDirAll(macroDir());
        std::optional<Macro> found;
        std::string why;
        if (auto dir = asp::fs::iterDir(macroDir()); dir.isOk()) {
            auto iter = std::move(dir).unwrap();
            for (auto entry : iter) {
            if (entry.isErr()) {
                continue;
            }
            auto e = std::move(entry).unwrap();
            std::string name;
            if (auto n = e.path.filename()) {
                name = n->string();
            }
            if (name.find(".best.") != std::string::npos) {
                continue;  // v3.1.1: the best one kept aside while others are tried
            }
            bool named = id > 0 && name.rfind(std::to_string(id) + ".", 0) == 0;
            std::string ext;
            if (auto x = e.path.extension()) {  // extension() returns the part after the dot, without it
                ext = std::string(*x);
            }
            if (!e.isFile() || (ext != "gdr" && ext != "json")) {
                continue;
            }
            std::string err;
            auto m = readMacro(e.path.view(), err);
            if (!m) {
                if (named) {
                    why = fmt::format("{}: {}", name, err);
                }
                continue;
            }
            if (named || (id > 0 && m->levelId == id)) {
                found = std::move(m);
                break;
            }
            }
        }
        if (!found) {
            if (!why.empty()) {
                say("autoplay: couldn't use the macro {}", why);
            }
            fetchOnlineMacro(id);  // (the brain was asked first)
            return;
        }
        // test 77: one downloaded from Hyperbolus keeps its credit
        std::string credit;
        auto src = Mod::get()->getSavedValue<std::string>(fmt::format("macro-src-{}", id), "");
        std::string url;
        if (auto nl = src.find('\n'); nl != std::string::npos && found->file.rfind(std::to_string(id) + ".", 0) == 0) {
            credit = src.substr(nl + 1);
            url = src.substr(0, nl);
        }
        if (applyMacro(*found, credit)) {
            autoplay.macroUrl = url;
        }
    }

    void cbfOffForMacro();
    // test 87: your Physics TPS setting (240 = the normal game)
    double settingTps() {
        if (tpsOverride > 0) {
            return tpsOverride;
        }
        return static_cast<double>(std::max<int64_t>(240, Mod::get()->getSettingValue<int64_t>("tps")));
    }

    // v3.1.1: the steps a second the game really runs (the TPS setting doesn't change it on 2.2091:
    // Grief's 360 TPS macro was played at 240 by time and died at once)
    double physicsTps() {
        if (tpsOverride > 0) {
            return tpsOverride;
        }
        return std::round(st(240) / 10.0) * 10.0;
    }

    // test 84: which of the file's two click lists goes to player 1 in a 2-player level
    void macroSetSwap(bool swap) {
        autoplay.macroSwap = swap;
        if (!autoplay.macroTwoPlayer) {
            return;
        }
        autoplay.macro = swap ? autoplay.macroB : autoplay.macroA;
        autoplay.macroP2 = swap ? autoplay.macroA : autoplay.macroB;
        autoplay.macroX = swap ? autoplay.macroXB : autoplay.macroXA;
        autoplay.macroX2 = swap ? autoplay.macroXA : autoplay.macroXB;
        autoplay.macroSyncedFor = -1;
    }

    bool applyMacro(Macro const& m, std::string const& credit) {
        // test 71: like Nova, only a macro made at your TPS by time; v3.1.1: one made at another TPS with
        // the bot's position records is played by x instead (each input where the bot pressed it)
        // alpha.18: made at another TPS (240 to 1000): autoplay plays at that TPS while it plays the macro
        tpsOverride = 0;
        bool autoTps = Mod::get()->getSettingValue<bool>("macro-auto-tps") && m.fps >= 239.5 && m.fps <= 1000.5;
        double baseTps = static_cast<double>(std::max<int64_t>(240, Mod::get()->getSettingValue<int64_t>("tps")));
        if (autoTps && std::abs(m.fps - baseTps) > 0.5) {
            tpsOverride = static_cast<int>(std::lround(m.fps));
            autoplay.needRestart = true;  // the attempt starts again at that TPS
            say("autoplay: the macro was made at {} TPS: autoplay plays at {} TPS while it plays it (setting: Macro Plays At Its TPS)", tpsOverride, tpsOverride);
        }
        bool otherTps = std::abs(m.fps - physicsTps()) > 0.5;
        if (otherTps && m.fixes.size() < 100) {
            say("autoplay: the macro {} was made at {:.0f} TPS, the game runs {:.0f}, and it has no position records to play it by: it can't be used",
                m.file, m.fps, physicsTps());
            return false;
        }
        auto* plNow = GameManager::get()->m_playLayer;
        double k = otherTps ? 1.0 : physicsTps() / m.fps;
        autoplay.macroForceX = otherTps;
        {
            std::string b = m.bot;
            std::transform(b.begin(), b.end(), b.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            autoplay.macroXd = !otherTps && b.find("xdbot") != std::string::npos && Mod::get()->getSettingValue<bool>("macro-xdbot-mode");
        }
        autoplay.xdFixIdx = 0;
        autoplay.xdLastFrame = -1;
        autoplay.xdFrameSteps = 1;
        autoplay.xdFrameTry = 0;
        autoplay.xdFrameReach.assign(3, -1);
        if (autoplay.macroXd) {
            // the FPS it was made at, from the file name ("60fps", "60 fps")
            std::string n = m.file + " " + credit;
            std::transform(n.begin(), n.end(), n.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            for (size_t at = n.find("fps"); at != std::string::npos; at = n.find("fps", at + 3)) {
                size_t e = at;
                while (e > 0 && n[e - 1] == ' ') {
                    --e;
                }
                size_t b = e;
                while (b > 0 && std::isdigit(static_cast<unsigned char>(n[b - 1]))) {
                    --b;
                }
                if (b < e) {
                    int fps = std::atoi(n.substr(b, e - b).c_str());
                    if (fps >= 30 && fps < 240) {
                        autoplay.xdFrameSteps = std::max(1, static_cast<int>(std::lround(240.0 / fps)));
                        autoplay.xdFrameSteps = 1;  // alpha.28: only noted
                        say("autoplay: the macro says it was made at {} FPS", fps);
                    }
                    break;
                }
            }
        }
        autoplay.macroAheadTry = 0;
        autoplay.macroAheadReach.assign(5, -1);
        autoplay.macroNudges.clear();
        if (otherTps) {
            say("autoplay: the macro was made at {:.0f} TPS and the game runs {:.0f}: it's played by position (where the bot pressed), not by time",
                m.fps, physicsTps());
        }
        // test 70: outside 2-player levels the "player 2" clicks are yours too: the button is down
        // while either is
        auto* pl = GameManager::get()->m_playLayer;
        bool twoPlayer = pl && pl->m_level && pl->m_level->m_twoPlayerMode;
        std::vector<std::tuple<int, bool, bool>> all;  // frame, down, which
        for (auto const& [f, d] : m.inputs) {
            all.push_back({ f, d, false });
        }
        if (!twoPlayer) {
            for (auto const& [f, d] : m.inputs2) {
                all.push_back({ f, d, true });
            }
        }
        std::stable_sort(all.begin(), all.end(), [](auto const& a, auto const& b) { return std::get<0>(a) < std::get<0>(b); });
        // test 80: each press or release counts as it comes, from either side (test 70 held while
        // either side held: a "player 1" release inside a "player 2" hold, which the game lets go on,
        // was skipped: Zodiac's robot at 9.6% held from step 5984 to 6039 instead of 5984-6011, 6031-6039)
        std::vector<std::pair<int, bool>> merged;
        for (auto const& [f, d, which] : all) {
            (void)which;
            merged.push_back({ f, d });
        }
        auto toTicks = [k](std::vector<std::pair<int, bool>> const& in) {
            std::vector<std::pair<int, bool>> out;
            int lastTick = -1;
            bool held = false;
            for (auto const& [frame, down] : in) {
                if (down == held) {
                    continue;  // a repeat of the same state changes nothing
                }
                int t = static_cast<int>(std::llround(frame * k));
                // two changes on one tick (a 1-tick tap): the second goes on the next tick
                t = std::max(t, lastTick + 1);
                out.push_back({ t, down });
                lastTick = t;
                held = down;
            }
            return out;
        };
        std::vector<std::pair<int, bool>> ticks = toTicks(merged);
        autoplay.macroTwoPlayer = twoPlayer;
        autoplay.macroA.clear();
        autoplay.macroB.clear();
        autoplay.macroP2.clear();
        autoplay.macroSwap = false;
        if (twoPlayer) {
            // test 84: player 1's and player 2's clicks each to their own player
            autoplay.macroA = toTicks(m.inputs);
            autoplay.macroB = toTicks(m.inputs2);
            ticks = autoplay.macroA;
            autoplay.macroP2 = autoplay.macroB;
        }
        int until = static_cast<int>(std::llround(m.lastFrame * k)) + st(60);
        if (until <= autoplay.knownUntil) {
            say("autoplay: the macro {} is shorter than what it already learned here, it keeps its own", m.file);
            return false;
        }
        // test 70: the macro is kept apart from what autoplay learns (test 69 put it in its memory,
        // and the first death replaced it with autoplay's own attempt). It's played by the game's step
        // counter, the way bots play it, from the start of an attempt
        autoplay.macro = ticks;
        // test 71: each input's x, from the bot's position records (for playing from a start position)
        auto xsOf = [&](std::vector<std::pair<int, bool>> const& list) {
            std::vector<float> xs;
            if (m.fixes.size() >= 2) {
                for (auto const& [t, d] : list) {
                    double f = t / k;
                    auto it = std::lower_bound(m.fixes.begin(), m.fixes.end(), std::pair<int, float> { static_cast<int>(f), -1e9f });
                    if (it == m.fixes.end()) {
                        it = std::prev(m.fixes.end());
                    }
                    xs.push_back(it->second);
                }
            }
            return xs;
        };
        autoplay.macroX = xsOf(ticks);
        autoplay.macroXA = twoPlayer ? xsOf(autoplay.macroA) : autoplay.macroX;
        autoplay.macroXB = twoPlayer ? xsOf(autoplay.macroB) : std::vector<float> {};
        autoplay.macroX2 = autoplay.macroXB;
        autoplay.fixPtr = 0;
        autoplay.macroByX = autoplay.macroForceX || (plNow && plNow->m_startPosObject && !autoplay.macroX.empty());
        autoplay.macroFixes.clear();
        for (auto f : m.fixFull) {
            f.frame = static_cast<int>(std::llround(f.frame * k));
            autoplay.macroFixes.push_back(f);
        }
        if (!autoplay.macroFixes.empty()) {
            say("autoplay: the macro has {} position records: you're kept on its path (setting: Macro Position Fixes)", autoplay.macroFixes.size());
        }
        autoplay.macroSyncedFor = -1;
        autoplay.macroUntil = until;
        autoplay.macroEnd = until;
        autoplay.macroIdx = 0;
        autoplay.macroArmed = autoplay.attemptTick <= 1;
        // alpha.20: a macro that arrives during an attempt starts it again from the beginning (it ran
        // from partway before: an attempt that didn't count, and a death you watched for nothing)
        if (plNow && autoplay.active && !plNow->m_startPosObject && autoplay.attemptTick > st(60)) {
            autoplay.needRestart = true;
        }
        autoplay.macroDeaths.clear();
        autoplay.macroGaps.clear();
        autoplay.macroInGap = false;
        autoplay.macroTry = 0;
        autoplay.macroTuned = false;
        // test 83: +1 first; test 84: in 2-player levels each shift also with the players swapped
        autoplay.macroTrials.clear();
        for (int sh : { 1, 0, -1, 2, -2 }) {
            autoplay.macroTrials.push_back({ sh, false });
            if (twoPlayer) {
                autoplay.macroTrials.push_back({ sh, true });
            }
        }
        if (twoPlayer) {
            autoplay.macroTrials.resize(6);  // +1, +1 swapped, 0, 0 swapped, -1, -1 swapped
        }
        if (autoplay.macroXd) {
            // alpha.26: xdBot's own frame count: no shift to find
            autoplay.macroTuned = true;
            autoplay.macroTrials = { { 0, false } };
            say("autoplay: an xdBot macro: it's played exactly the way xdBot plays it (setting: Play xdBot Macros Like xdBot)");
        }
        if (autoplay.macroForceX) {
            // alpha.7: played by position no shift matters, only which player is which. The player
            // with the most clicks goes first (Grief: the file's "player 2" has 1359, "player 1" 18,
            // the wave at the start is the visible player's)
            bool guess = twoPlayer && m.inputs.size() * 4 < m.inputs2.size();
            autoplay.macroTrials.clear();
            if (twoPlayer) {
                autoplay.macroTrials = { { 0, guess }, { 0, !guess } };
            }
            else {
                autoplay.macroTuned = true;
                autoplay.macroTrials = { { 0, false } };
            }
        }
        autoplay.macroTrialReach.assign(autoplay.macroTrials.size(), -1);
        autoplay.macroAutoOffset = autoplay.macroTrials[0].first;
        if (autoplay.macroTrials[0].second) {
            macroSetSwap(true);
            say("autoplay: the file's player 2 has most of the clicks ({} to {}): it's played as player 1 first", m.inputs2.size(), m.inputs.size());
        }
        autoplay.macroIdx2 = 0;
        autoplay.held2 = false;
        autoplay.known.clear();
        autoplay.knownUntil = 0;
        autoplay.knownTrail.clear();
        autoplay.knowsWholeLevel = false;
        autoplay.fromMacro = credit.empty() ? m.file : credit;
        cbfOffForMacro();
        // test 81: the shift found for this macro before
        if (plNow && plNow->m_level) {
            auto saved = Mod::get()->getSavedValue<std::string>(fmt::format("macro-shift-{}", plNow->m_level->m_levelID.value()), "");
            auto bar = saved.find('|');
            // alpha.18: found for the same way of playing it ('t': by time; none: by position)
            bool sameMode = bar != std::string::npos && (saved.substr(0, bar).find('t') != std::string::npos) == !autoplay.macroForceX;
            if (bar != std::string::npos && sameMode && saved.substr(bar + 1) == autoplay.fromMacro) {
                auto head = saved.substr(0, bar);
                autoplay.macroAutoOffset = std::atoi(head.c_str());
                autoplay.macroTuned = true;
                // alpha.12: either way (alpha.11 left the first guess's swap on when the saved one had none:
                // Grief's best, unswapped to 36%, came back swapped)
                macroSetSwap(head.find('s') != std::string::npos);
                say("autoplay: plays it shifted {:+d} step(s){}, as found before", autoplay.macroAutoOffset, autoplay.macroSwap ? ", players swapped" : "");
            }
        }
        // alpha.23: Low Detail Mode changes some levels' gameplay (a high-detail trigger that hides a
        // spike is gone in LDM): a macro only works with it set the way the macro was made (Heliopolis:
        // made with it off, played with it on, dead at 7.1% every time, on the bot's exact path)
        autoplay.macroLdmMismatch = false;
        if (plNow && plNow->m_level) {
            say("autoplay: Low Detail Mode: the level {} it, yours is {}, the macro's {}", plNow->m_level->m_lowDetailMode ? "has" : "doesn't have",
                plNow->m_level->m_lowDetailModeToggled ? "on" : "off", m.ldm ? "on" : "off");
        }
        if (plNow && plNow->m_level && plNow->m_level->m_lowDetailMode) {
            bool mine = plNow->m_level->m_lowDetailModeToggled;
            if (mine != m.ldm) {
                autoplay.macroLdmMismatch = true;
                say("autoplay: WARNING: this macro was made with Low Detail Mode {} and you have it {}: it dies where the two differ. Turn LDM {} for this level (the level's page, before you play) and enter it again",
                    m.ldm ? "ON" : "OFF", mine ? "ON" : "OFF", m.ldm ? "on" : "off");
            }
        }
        else if (m.ldm) {
            say("autoplay: this macro was made with Low Detail Mode on: turn it on for this level if it dies where the two differ");
        }
        say("autoplay: plays the macro {}{}{} ({} inputs, {:.1f} s{})", m.file, m.author.empty() ? "" : " by " + m.author,
            m.bot.empty() ? "" : " (" + m.bot + ")", ticks.size(), until / static_cast<double>(st(240)),
            std::abs(m.fps - st(240)) > 0.5 ? fmt::format(", made at {:.0f} TPS, you're at {}", m.fps, st(240)) : "");
        return true;
    }

    // ===== test 69: online macros from Hyperbolus (hyperbolus.net, used with its owner's OK) =====
    // With no macro of your own for the level, the level's page on Hyperbolus is read once: its GDR
    // macros (the archive lists 12 a page), approved ones first, then the most downloaded, skipping
    // ones whose notes say they need noclip. The first that reads as a GDR macro for this level is
    // saved in the macros folder (so it's there next time, and you can delete it) and replayed from
    // the next attempt. Off with the "Online Macros" setting.
    std::set<int> onlineMacroTried;

    // alpha.30: Click Before Frames' Astral converter (web/astral-converter)
    constexpr char const* ASTRAL_CONVERTER = "https://cbf-astral.j6m7hh99sg.workers.dev";

    struct OnlineMacro {
        std::string file, url, author, notes;
        std::string source = "Hyperbolus";  // alpha.29: or MacroDash; alpha.30: or Astral
        double gameVersion = 0.0;  // alpha.30: as the site says (Astral's converted files don't carry it)
        bool approved = false;
        int downloads = 0;
    };

    std::string lower(std::string s) {
        for (auto& c : s) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return s;
    }

    // the page's data: <script data-page="app" type="application/json">{...}</script>
    std::optional<matjson::Value> hyperbolusPage(std::string const& url) {
        auto res = web::WebRequest().timeout(asp::Duration::fromSecs(20)).userAgent("ClickBeforeFrames").getSync(url);
        if (!res.ok()) {
            return std::nullopt;
        }
        auto html = res.string().unwrapOr("");
        std::string_view open = R"(<script data-page="app" type="application/json">)";
        auto a = html.find(open);
        if (a == std::string::npos) {
            return std::nullopt;
        }
        a += open.size();
        auto b = html.find("</script>", a);
        if (b == std::string::npos) {
            return std::nullopt;
        }
        auto parsed = matjson::parse(std::string_view(html).substr(a, b - a));
        if (parsed.isErr()) {
            return std::nullopt;
        }
        return parsed.unwrap();
    }

    void fetchOnlineMacro(int levelId) {
        if (levelId <= 0 || !Mod::get()->getSettingValue<bool>("online-macros") || onlineMacroTried.contains(levelId)) {
            return;
        }
        onlineMacroTried.insert(levelId);
        say("autoplay: looking for a macro of this level on Hyperbolus, MacroDash and Astral...");
        asp::fs::Path dir = macroDir();
        std::string levelName;
        if (auto* pl = GameManager::get()->m_playLayer; pl && pl->m_level && pl->m_level->m_levelID.value() == levelId) {
            levelName = pl->m_level->m_levelName;
        }
        // alpha.18: your TPS (the setting); a macro at another one is played at its own (Macro Plays At Its TPS)
        double tps = static_cast<double>(std::max<int64_t>(240, Mod::get()->getSettingValue<int64_t>("tps")));
        bool autoTps = Mod::get()->getSettingValue<bool>("macro-auto-tps");
        std::string bad = "|" + Mod::get()->getSavedValue<std::string>(fmt::format("macro-bad2-{}", levelId), "") + "|";  // alpha.6: a new list (macros dropped before for another TPS are tried again)
        std::thread([levelId, dir, tps, bad, autoTps, levelName] {
            auto tell = [](std::string msg) { queueInMainThread([msg] { say("{}", msg); }); };
            std::vector<OnlineMacro> list;
            int last = 1;
            for (int page = 1; page <= std::min(last, 8); ++page) {
                // test 71: Hyperbolus's own API (the level page's data before)
                std::optional<matjson::Value> data;
                auto api = web::WebRequest().timeout(asp::Duration::fromSecs(20)).userAgent("ClickBeforeFrames")
                    .getSync(fmt::format("https://hyperbolus.net/api/macros?level_id={}&format=gdr&page={}", levelId, page));
                if (api.ok()) {
                    if (auto j = api.json(); j.isOk()) {
                        auto wrapped = matjson::Value::object();
                        wrapped["props"] = matjson::Value::object();
                        wrapped["props"]["replays"] = j.unwrap();
                        data = wrapped;
                    }
                }
                if (!data) {
                    data = hyperbolusPage(fmt::format("https://hyperbolus.net/level/{}/replays?page={}", levelId, page));
                }
                if (!data) {
                    if (page == 1) {
                        tell("autoplay: Hyperbolus has no macros of this level (or couldn't be reached)");
                    }
                    break;
                }
                auto& replays = (*data)["props"]["replays"];
                last = static_cast<int>(replays["last_page"].asInt().unwrapOr(1));
                if (!replays["data"].isArray()) {
                    break;
                }
                for (auto const& r : replays["data"]) {
                    if (r["format"].asString().unwrapOr("") != "gdr" || !r["files"].isArray() || r["files"].size() == 0) {
                        continue;
                    }
                    auto const& f = r["files"][0];
                    OnlineMacro o;
                    o.file = f["filename"].asString().unwrapOr("");
                    o.url = f["url"].asString().unwrapOr("");
                    o.downloads = static_cast<int>(f["downloads"].asInt().unwrapOr(0));
                    o.author = r["author"].isObject() ? r["author"]["name"].asString().unwrapOr("") : "";
                    o.notes = r["notes"].isString() ? r["notes"].asString().unwrapOr("") : "";
                    o.approved = !r["approved_at"].isNull();
                    auto name = lower(o.file);
                    bool gdrFile = name.ends_with(".gdr") || name.ends_with(".gdr.json") || name.ends_with(".json");
                    auto notes = lower(o.notes);
                    bool noclip = notes.find("noclip") != std::string::npos && notes.find("no noclip") == std::string::npos &&
                        notes.find("no need noclip") == std::string::npos && notes.find("without noclip") == std::string::npos &&
                        notes.find("no need for noclip") == std::string::npos;
                    if (gdrFile && !noclip && o.url.rfind("https://hyperbolus.net/", 0) == 0) {
                        list.push_back(std::move(o));
                    }
                }
            }
            // alpha.29: MacroDash (a collection of hard demons' macros on GitHub), by the level's name; the
            // file's own level id is checked when it's read
            if (!levelName.empty()) {
                auto norm = [](std::string const& v) {
                    std::string out;
                    for (unsigned char c : v) {
                        if (std::isalnum(c)) {
                            out += static_cast<char>(std::tolower(c));
                        }
                    }
                    return out;
                };
                std::string want = norm(levelName);
                std::string base = "https://raw.githubusercontent.com/downupstudio/macrodash/main/";
                auto idx = web::WebRequest().timeout(asp::Duration::fromSecs(15)).userAgent("ClickBeforeFrames").getSync(base + "macros-data.js");
                if (idx.ok() && !want.empty()) {
                    std::string js = idx.string().unwrapOr("");
                    auto field = [](std::string const& chunk, std::string const& key) -> std::string {
                        auto k = chunk.find(key + ":");
                        if (k == std::string::npos) {
                            return "";
                        }
                        auto q1 = chunk.find('"', k);
                        auto q2 = q1 == std::string::npos ? q1 : chunk.find('"', q1 + 1);
                        return q2 == std::string::npos ? "" : chunk.substr(q1 + 1, q2 - q1 - 1);
                    };
                    for (size_t at = js.find("title:"); at != std::string::npos;) {
                        size_t next = js.find("title:", at + 6);
                        std::string chunk = js.substr(at, next == std::string::npos ? std::string::npos : next - at);
                        std::string title = field(chunk, "title"), path = field(chunk, "gdr");
                        if (norm(title) == want && path.rfind("macros/", 0) == 0 && path.find("..") == std::string::npos) {
                            OnlineMacro o;
                            o.source = "MacroDash";
                            o.file = path.substr(7);
                            o.url = base + path;
                            list.push_back(std::move(o));
                        }
                        at = next;
                    }
                }
            }
            // alpha.30: Astral's macro database (its own .ast format: converted to GDR by Click Before
            // Frames' converter, with Astral's own converter, used with the Astral developer's permission)
            if (!levelName.empty()) {
                std::string q;
                for (unsigned char c : levelName) {
                    if (std::isalnum(c) || c == '-' || c == '_' || c == '.') {
                        q += static_cast<char>(c);
                    }
                    else {
                        q += fmt::format("%{:02X}", c);
                    }
                }
                auto res = web::WebRequest().timeout(asp::Duration::fromSecs(15)).userAgent("ClickBeforeFrames")
                    .getSync(fmt::format("https://astral-api.gwddos.workers.dev/api/macros?page=1&limit=50&search={}", q));
                if (res.ok()) {
                    if (auto j = res.json(); j.isOk() && j.unwrap()["macros"].isArray()) {
                        for (auto const& it : j.unwrap()["macros"]) {
                            std::string id = it["level_id"].isString() ? it["level_id"].asString().unwrapOr("") : std::to_string(it["level_id"].asInt().unwrapOr(0));
                            std::string fileName = it["file_name"].asString().unwrapOr("");
                            if (id != std::to_string(levelId) || fileName.empty() || !fileName.ends_with(".ast")) {
                                continue;
                            }
                            bool okName = fileName.size() < 120 && fileName.find("..") == std::string::npos &&
                                std::all_of(fileName.begin(), fileName.end(), [](unsigned char c) { return std::isalnum(c) || c == '_' || c == '.' || c == '-'; });
                            if (!okName) {
                                continue;
                            }
                            OnlineMacro o;
                            o.source = "Astral";
                            o.file = fileName;
                            o.url = std::string(ASTRAL_CONVERTER) + "/convert?file=" + fileName;
                            o.author = it["macro_author"].isString() ? it["macro_author"].asString().unwrapOr("") : "";
                            o.notes = it["description"].isString() ? it["description"].asString().unwrapOr("") : "";
                            o.downloads = it["downloads"].isNumber() ? static_cast<int>(it["downloads"].asInt().unwrapOr(0)) : 0;
                            o.gameVersion = std::atof(it["game_version"].asString().unwrapOr("0").c_str());
                            list.push_back(std::move(o));
                        }
                    }
                }
            }
            if (list.empty()) {
                return tell("autoplay: Hyperbolus, MacroDash and Astral have no macro of this level it can use");
            }
            std::stable_sort(list.begin(), list.end(), [](OnlineMacro const& a, OnlineMacro const& b) {
                if (a.approved != b.approved) {
                    return a.approved;
                }
                return a.downloads > b.downloads;
            });
            // test 77: up to 8 are downloaded and read; the one made at your TPS on the newest GD
            // (2.207+ first: macros from older 2.2 versions can go wrong in 2.2091), then approved, then
            // the most downloaded. Ones that failed you before are skipped.
            struct Pick {
                OnlineMacro o;
                Macro m;
                std::vector<uint8_t> data;
            };
            std::vector<Pick> picks;
            int skippedBad = 0;
            std::map<int, int> otherTps;  // test 86: macros made at another TPS (which, how many)
            bool anyLdm = false;
            for (size_t i = 0; i < list.size() && i < 8; ++i) {
                auto const& o = list[i];
                if (bad.find("|" + o.url + "|") != std::string::npos) {
                    ++skippedBad;
                    continue;
                }
                auto file = web::WebRequest().timeout(asp::Duration::fromSecs(60)).userAgent("ClickBeforeFrames").followRedirects(true).getSync(o.url);
                if (!file.ok()) {
                    continue;
                }
                auto bytes = std::move(file).data();
                std::vector<uint8_t> data(bytes.begin(), bytes.end());
                std::string why;
                auto m = parseMacro(data, o.file, why);
                if (m && o.source == "Astral") {
                    // its converted file has a placeholder level id and GD version: the site's are used
                    m->levelId = levelId;
                    if (o.gameVersion > 0.0) {
                        m->gameVersion = o.gameVersion;
                    }
                    m->author = o.author;
                    m->bot = "Astral";
                }
                if (m && (m->levelId == 0 || m->levelId == levelId) && std::abs(m->fps - tps) > 0.5 && m->fixes.size() < 100 &&
                    !(autoTps && m->fps >= 239.5 && m->fps <= 1000.5)) {
                    ++otherTps[static_cast<int>(std::lround(m->fps))];
                    continue;
                }
                if (!m || (m->levelId != 0 && m->levelId != levelId)) {
                    continue;
                }
                picks.push_back({ o, std::move(*m), std::move(data) });
            }
            if (!picks.empty()) {
                // test 88: 2.206+ first (2.2069 left out 2.206 macros, which work: Thinking Space II;
                // Silent Acropolis's only working one), then ones with the bot's position records
                std::stable_sort(picks.begin(), picks.end(), [tps](Pick const& a, Pick const& b) {
                    // v3.1.1: one made at your TPS first (another TPS plays by position: less exact)
                    bool ta = std::abs(a.m.fps - tps) <= 0.5, tb = std::abs(b.m.fps - tps) <= 0.5;
                    if (ta != tb) {
                        return ta;
                    }
                    bool na = a.m.gameVersion >= 2.2055, nb = b.m.gameVersion >= 2.2055;
                    if (na != nb) {
                        return na;
                    }
                    bool fa = a.m.fixes.size() > 100, fb = b.m.fixes.size() > 100;
                    if (fa != fb) {
                        return fa;
                    }
                    if (a.o.approved != b.o.approved) {
                        return a.o.approved;
                    }
                    return a.o.downloads > b.o.downloads;
                });
                auto& best = picks.front();
                bool json = !best.data.empty() && best.data[0] == '{';
                auto path = dir / fmt::format("{}{}", levelId, json ? ".gdr.json" : ".gdr");
                        (void)asp::fs::createDirAll(dir);
                (void)asp::fs::remove(dir / fmt::format("{}.gdr", levelId));
                (void)asp::fs::remove(dir / fmt::format("{}.gdr.json", levelId));
                (void)file::writeBinarySafe(path, ByteSpan(best.data));
                if (best.m.author.empty()) {
                    best.m.author = best.o.author;
                }
                std::string credit = fmt::format("{} by {} ({}, GD {:.4f})", best.o.file, best.o.author.empty() ? best.m.author : best.o.author,
                    best.o.source, best.m.gameVersion);
                std::string source = best.o.source;
                std::string url = best.o.url;
                size_t usable = picks.size();
                Macro got = std::move(best.m);
                queueInMainThread([got, credit, levelId, url, usable, source] {
                    Mod::get()->setSavedValue(fmt::format("macro-src-{}", levelId), url + "\n" + credit);
                    auto* layer = GameManager::get()->m_playLayer;
                    say("autoplay: downloaded {} from {} ({} macro{} found fit your TPS)", credit, source, usable, usable == 1 ? "" : "s");
                    if (!autoplay.active || !layer || !layer->m_level || layer->m_level->m_levelID.value() != levelId) {
                        return;
                    }
                    if (applyMacro(got, credit)) {
                        autoplay.macroUrl = url;
                    }
                });
                return;
            }
            if (!otherTps.empty()) {
                // test 86: say which TPS to set (Grief's only macro is made at 360)
                std::string which;
                for (auto const& [t, n] : otherTps) {
                    which += fmt::format("{}{} at {} TPS", which.empty() ? "" : ", ", n, t);
                }
                return tell(fmt::format("autoplay: Hyperbolus has macros of this level made at another TPS ({}); you play at {:.0f}. "
                    "Set the mod's TPS setting to {} and start autoplay again to use one", which, tps, otherTps.rbegin()->first));
            }
            if (skippedBad > 0) {
                queueInMainThread([levelId] { macroRestoreBest(levelId); });  // v3.1.1
                return tell(fmt::format("autoplay: no other Hyperbolus macro of this level to try ({} failed here before)", skippedBad));
            }
            tell("autoplay: none of the Hyperbolus macros of this level could be used (made at another TPS, or GDR2, which isn't supported yet)");
        }).detach();
    }

    // alpha.31: every macro of a level the sites have, for the player to pick one (Choose Macro). Only
    // what the lists say is fetched here; the file itself is downloaded when one is picked
    struct MacroChoice {
        OnlineMacro o;
        int tps = 0;          // as the site says (0: not known before it's downloaded)
        bool brain = false;   // the global brain's best run
        int replays = 0, fails = 0, inputs = 0;
    };

    std::vector<MacroChoice> listMacroChoices(int levelId, std::string const& levelName, std::string const& print, int myTps) {
        std::vector<MacroChoice> out;
        auto get = [](std::string const& url) {
            return web::WebRequest().timeout(asp::Duration::fromSecs(15)).userAgent("ClickBeforeFrames").followRedirects(true).getSync(url);
        };
        // the global brain
        if (!std::string_view(online::URL).empty() && !print.empty()) {
            auto r = get(fmt::format("{}/api/runs?level={}&hash={}&tps={}", online::URL, levelId, print, myTps));
            if (r.ok()) {
                if (auto j = r.json(); j.isOk() && j.unwrap()["found"].asBool().unwrapOr(false)) {
                    auto v = j.unwrap();
                    MacroChoice c;
                    c.brain = true;
                    c.o.source = "Global brain";
                    c.o.file = "best shared run";
                    c.tps = myTps;
                    c.replays = static_cast<int>(v["replays"].asInt().unwrapOr(0));
                    c.fails = static_cast<int>(v["fails"].asInt().unwrapOr(0));
                    c.inputs = v["inputs"].isArray() ? static_cast<int>(v["inputs"].size()) : 0;
                    out.push_back(std::move(c));
                }
            }
        }
        // Hyperbolus
        for (int page = 1; page <= 3; ++page) {
            auto r = get(fmt::format("https://hyperbolus.net/api/macros?level_id={}&format=gdr&page={}", levelId, page));
            if (!r.ok()) {
                break;
            }
            auto j = r.json();
            if (!j.isOk() || !j.unwrap()["data"].isArray()) {
                break;
            }
            auto v = j.unwrap();
            for (auto const& it : v["data"]) {
                if (!it["files"].isArray() || it["files"].size() == 0) {
                    continue;
                }
                auto const& f = it["files"][0];
                MacroChoice c;
                c.o.file = f["filename"].asString().unwrapOr("");
                c.o.url = f["url"].asString().unwrapOr("");
                c.o.downloads = static_cast<int>(f["downloads"].asInt().unwrapOr(0));
                c.o.author = it["author"].isObject() ? it["author"]["name"].asString().unwrapOr("") : "";
                c.o.notes = it["notes"].isString() ? it["notes"].asString().unwrapOr("") : "";
                c.o.approved = !it["approved_at"].isNull();
                auto name = lower(c.o.file);
                if ((name.ends_with(".gdr") || name.ends_with(".json")) && c.o.url.rfind("https://hyperbolus.net/", 0) == 0) {
                    out.push_back(std::move(c));
                }
            }
            if (page >= static_cast<int>(v["last_page"].asInt().unwrapOr(1))) {
                break;
            }
        }
        auto norm = [](std::string const& v) {
            std::string r;
            for (unsigned char ch : v) {
                if (std::isalnum(ch)) {
                    r += static_cast<char>(std::tolower(ch));
                }
            }
            return r;
        };
        // MacroDash
        if (!levelName.empty()) {
            std::string base = "https://raw.githubusercontent.com/downupstudio/macrodash/main/";
            auto r = get(base + "macros-data.js");
            if (r.ok()) {
                std::string js = r.string().unwrapOr("");
                auto field = [](std::string const& chunk, std::string const& key) -> std::string {
                    auto k = chunk.find(key + ":");
                    if (k == std::string::npos) {
                        return "";
                    }
                    auto q1 = chunk.find('"', k);
                    auto q2 = q1 == std::string::npos ? q1 : chunk.find('"', q1 + 1);
                    return q2 == std::string::npos ? "" : chunk.substr(q1 + 1, q2 - q1 - 1);
                };
                for (size_t at = js.find("title:"); at != std::string::npos;) {
                    size_t next = js.find("title:", at + 6);
                    std::string chunk = js.substr(at, next == std::string::npos ? std::string::npos : next - at);
                    std::string path = field(chunk, "gdr");
                    if (norm(field(chunk, "title")) == norm(levelName) && path.rfind("macros/", 0) == 0 && path.find("..") == std::string::npos) {
                        MacroChoice c;
                        c.o.source = "MacroDash";
                        c.o.file = path.substr(7);
                        c.o.url = base + path;
                        out.push_back(std::move(c));
                    }
                    at = next;
                }
            }
        }
        // Astral
        if (!levelName.empty()) {
            std::string q;
            for (unsigned char ch : levelName) {
                q += (std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.') ? std::string(1, static_cast<char>(ch)) : fmt::format("%{:02X}", ch);
            }
            auto r = get(fmt::format("https://astral-api.gwddos.workers.dev/api/macros?page=1&limit=50&search={}", q));
            if (r.ok()) {
                if (auto j = r.json(); j.isOk() && j.unwrap()["macros"].isArray()) {
                    for (auto const& it : j.unwrap()["macros"]) {
                        std::string id = it["level_id"].isString() ? it["level_id"].asString().unwrapOr("") : std::to_string(it["level_id"].asInt().unwrapOr(0));
                        std::string fileName = it["file_name"].asString().unwrapOr("");
                        bool okName = !fileName.empty() && fileName.ends_with(".ast") && fileName.size() < 120 && fileName.find("..") == std::string::npos &&
                            std::all_of(fileName.begin(), fileName.end(), [](unsigned char ch) { return std::isalnum(ch) || ch == '_' || ch == '.' || ch == '-'; });
                        if (id != std::to_string(levelId) || !okName) {
                            continue;
                        }
                        MacroChoice c;
                        c.o.source = "Astral";
                        c.o.file = it["macro_name"].isString() ? it["macro_name"].asString().unwrapOr(fileName) : fileName;
                        c.o.url = std::string(ASTRAL_CONVERTER) + "/convert?file=" + fileName;
                        c.o.author = it["macro_author"].isString() ? it["macro_author"].asString().unwrapOr("") : "";
                        c.o.notes = it["description"].isString() ? it["description"].asString().unwrapOr("") : "";
                        c.o.gameVersion = std::atof(it["game_version"].isString() ? it["game_version"].asString().unwrapOr("0").c_str() : "0");
                        c.tps = it["tps"].isNumber() ? static_cast<int>(it["tps"].asInt().unwrapOr(0)) : 0;
                        out.push_back(std::move(c));
                    }
                }
            }
        }
        return out;
    }

    // alpha.31: the player picked one: it's downloaded, kept as this level's macro (autoplay doesn't
    // swap it for another or for the brain's run), and played from the next attempt
    void useMacroChoice(int levelId, MacroChoice const& c) {
        if (c.brain) {
            Mod::get()->setSavedValue(fmt::format("macro-pick-{}", levelId), std::string("brain"));
            say("autoplay: you picked the global brain's run for this level");
            auto* layer = GameManager::get()->m_playLayer;
            if (autoplay.active && layer && layer->m_level && layer->m_level->m_levelID.value() == levelId) {
                autoplay.brainSkip.clear();
                Mod::get()->setSavedValue(fmt::format("brain-skip-{}", levelId), std::string());
                brainFetch(levelId, levelFingerprint(layer->m_level));
            }
            return;
        }
        say("autoplay: downloading {} from {}...", c.o.file, c.o.source);
        asp::fs::Path dir = macroDir();
        OnlineMacro o = c.o;
        std::thread([levelId, o, dir] {
            auto file = web::WebRequest().timeout(asp::Duration::fromSecs(60)).userAgent("ClickBeforeFrames").followRedirects(true).getSync(o.url);
            if (!file.ok()) {
                queueInMainThread([o] { say("autoplay: couldn't download {} from {}", o.file, o.source); });
                return;
            }
            auto bytes = std::move(file).data();
            std::vector<uint8_t> data(bytes.begin(), bytes.end());
            std::string why;
            auto m = parseMacro(data, o.file, why);
            if (m && o.source == "Astral") {
                m->levelId = levelId;
                if (o.gameVersion > 0.0) {
                    m->gameVersion = o.gameVersion;
                }
                m->author = o.author;
                m->bot = "Astral";
            }
            if (!m || (m->levelId != 0 && m->levelId != levelId)) {
                queueInMainThread([o, why] { say("autoplay: {} couldn't be read{}", o.file, why.empty() ? "" : ": " + why); });
                return;
            }
            bool json = !data.empty() && data[0] == '{';
                (void)asp::fs::createDirAll(dir);
            (void)asp::fs::remove(dir / fmt::format("{}.gdr", levelId));
            (void)asp::fs::remove(dir / fmt::format("{}.gdr.json", levelId));
            (void)file::writeBinarySafe(dir / fmt::format("{}{}", levelId, json ? ".gdr.json" : ".gdr"), ByteSpan(data));
            std::string credit = fmt::format("{} by {} ({}, GD {:.4f})", o.file, o.author.empty() ? m->author : o.author, o.source, m->gameVersion);
            Macro got = std::move(*m);
            queueInMainThread([got, credit, levelId, o] {
                Mod::get()->setSavedValue(fmt::format("macro-src-{}", levelId), o.url + "\n" + credit);
                Mod::get()->setSavedValue(fmt::format("macro-pick-{}", levelId), o.source);
                Mod::get()->setSavedValue(fmt::format("macro-final-{}", levelId), true);
                Mod::get()->setSavedValue(fmt::format("macro-shift-{}", levelId), std::string());
                say("autoplay: you picked {}: it's this level's macro from now on (Forget Macro goes back to automatic)", credit);
                auto* layer = GameManager::get()->m_playLayer;
                if (!autoplay.active || !layer || !layer->m_level || layer->m_level->m_levelID.value() != levelId) {
                    return;
                }
                autoplay.macroIsBrain = false;
                if (applyMacro(got, credit)) {
                    autoplay.macroUrl = o.url;
                    autoplay.needRestart = true;
                }
            });
        }).detach();
    }

    // test 90: the run of this level finished the most times by other games' autoplay
    // v3.2: forceTps: the brain's run at another TPS (it's played at that TPS, Macro Plays At Its TPS)
    void brainFetch(int levelId, std::string print, int forceTps) {
        int tps = forceTps > 0 ? forceTps : static_cast<int>(settingTps());
        say("autoplay: asking the global brain for a run of this level...");
        std::string skip;
        for (auto const& k : autoplay.brainSkip) {
            skip += (skip.empty() ? "" : ",") + k;
        }
        bool autoTps = Mod::get()->getSettingValue<bool>("macro-auto-tps");
        std::thread([levelId, print, tps, skip, forceTps, autoTps] {
            auto res = web::WebRequest().timeout(asp::Duration::fromSecs(15)).userAgent("ClickBeforeFrames")
                .getSync(fmt::format("{}/api/runs?level={}&hash={}&tps={}{}", online::URL, levelId, print, tps, skip.empty() ? "" : "&skip=" + skip));
            std::optional<Macro> got;
            int confirms = 0, replays = 0, fails = 0;
            std::string key;
            int tried = 0;
            int otherTps = 0;
            std::string why;
            if (res.ok()) {
                if (auto j = res.json(); j.isOk()) {
                    auto v = j.unwrap();
                    // v3.0.2: why there's no run for you (another TPS, another version of the level)
                    if (v.contains("others") && v["others"].isObject()) {
                        auto o = v["others"];
                        std::string tpsList;
                        if (o.contains("tps") && o["tps"].isArray()) {
                            for (auto const& t : o["tps"]) {
                                int tt = static_cast<int>(t.asInt().unwrapOr(0));
                                if (tt > 0 && tt != tps) {
                                    tpsList += fmt::format("{}{}", tpsList.empty() ? "" : ", ", tt);
                                    if (!otherTps && tt >= 240 && tt <= 1000) {
                                        otherTps = tt;
                                    }
                                }
                            }
                        }
                        int otherVersions = o.contains("versions") ? static_cast<int>(o["versions"].asInt().unwrapOr(0)) : 0;
                        tried = o.contains("tried") ? static_cast<int>(o["tried"].asInt().unwrapOr(0)) : 0;
                        if (!tpsList.empty()) {
                            why = fmt::format(" (it has runs of this level at {} TPS; you play at {})", tpsList, tps);
                        }
                        else if (otherVersions > 0) {
                            why = " (it has runs only for another version of this level: it was updated, or your copy is older)";
                        }
                    }
                    if (v["found"].asBool().unwrapOr(false) && v["inputs"].isArray()) {
                        Macro m;
                        m.file = "global brain run";
                        m.bot = "Autoplay";
                        m.fps = tps;
                        m.levelId = levelId;
                        confirms = static_cast<int>(v["confirms"].asInt().unwrapOr(1));
                        replays = static_cast<int>(v["replays"].asInt().unwrapOr(0));
                        fails = static_cast<int>(v["fails"].asInt().unwrapOr(0));
                        key = v["key"].asString().unwrapOr("");
                        for (auto const& in : v["inputs"]) {
                            if (in.isArray() && in.size() == 2) {
                                int f = static_cast<int>(in[0].asInt().unwrapOr(0));
                                m.inputs.push_back({ f, in[1].asInt().unwrapOr(0) != 0 });
                                m.lastFrame = std::max(m.lastFrame, f);
                            }
                        }
                        // v3.1.1: its position records (runs shared from alpha.17 on)
                        if (v.contains("fixes") && v["fixes"].isArray()) {
                            for (auto const& a : v["fixes"]) {
                                if (!a.isArray() || (a.size() != 4 && a.size() != 6)) {
                                    continue;
                                }
                                MacroFix fx;
                                fx.frame = static_cast<int>(a[0].asInt().unwrapOr(-1));
                                fx.x = static_cast<float>(a[1].asDouble().unwrapOr(0.0));
                                fx.y = static_cast<float>(a[2].asDouble().unwrapOr(0.0));
                                fx.r = static_cast<float>(a[3].asDouble().unwrapOr(0.0));
                                if (a.size() == 6) {
                                    fx.p2 = true;
                                    fx.x2 = fx.x;
                                    fx.y2 = static_cast<float>(a[4].asDouble().unwrapOr(0.0));
                                    fx.r2 = static_cast<float>(a[5].asDouble().unwrapOr(0.0));
                                }
                                m.fixes.push_back({ fx.frame, fx.x });
                                m.fixFull.push_back(fx);
                            }
                            std::sort(m.fixes.begin(), m.fixes.end());
                            std::stable_sort(m.fixFull.begin(), m.fixFull.end(), [](MacroFix const& a, MacroFix const& b) { return a.frame < b.frame; });
                        }
                        if (!m.inputs.empty()) {
                            got = std::move(m);
                        }
                    }
                }
            }
            queueInMainThread([got, confirms, replays, fails, key, tried, levelId, why, otherTps, forceTps, autoTps, print] {
                auto* layer = GameManager::get()->m_playLayer;
                bool here = autoplay.active && layer && layer->m_level && layer->m_level->m_levelID.value() == levelId;
                // v3.2: the brain has this level only at another TPS: that run, played at its TPS
                if (!got && tried == 0 && otherTps > 0 && forceTps == 0 && autoTps && here) {
                    say("autoplay: the global brain has this level at {} TPS: autoplay plays it at {} TPS", otherTps, otherTps);
                    brainFetch(levelId, print, otherTps);
                    return;
                }
                if (!got) {
                    if (tried > 0) {
                        say("autoplay: the global brain has no other run of this level ({} failed here)", tried);
                    }
                    else {
                        say("autoplay: the global brain has no run of this level for you yet{}", why);
                    }
                    if (here) {
                        loadLocalMacro(layer);  // v3.0.2: then your macros, then Hyperbolus
                    }
                    return;
                }
                if (here && !autoplay.fromMacro.empty() && !autoplay.macroIsBrain) {
                    say("autoplay: the global brain's run comes first: {} isn't used", autoplay.fromMacro);
                }
                if (!here) {
                    return;
                }
                // v3.1.1: the run others replayed to the end most comes first
                auto credit = replays > 0 ? fmt::format("global brain run (replayed to the end {} time{}{})", replays, replays == 1 ? "" : "s",
                                                        fails ? fmt::format(", failed {}", fails) : "")
                                          : fmt::format("global brain run (not replayed by anyone yet{})", fails ? fmt::format(", failed {}", fails) : "");
                if (applyMacro(*got, credit)) {
                    // recorded by the same counter it's played by: no shift first
                    autoplay.macroIsBrain = true;
                    autoplay.brainKey = key;
                    autoplay.brainReported = false;
                    if (!autoplay.macroTuned) {
                        autoplay.macroTrials = { { 0, false }, { 1, false }, { -1, false } };
                        autoplay.macroTrialReach.assign(3, -1);
                        autoplay.macroAutoOffset = 0;
                    }
                }
            });
        }).detach();
    }

    void loadAutoplaySaved(PlayLayer* layer);
    void loadAutoplay(PlayLayer* layer) {
        loadAutoplaySaved(layer);
        loadMacro(layer);
    }

    void loadAutoplaySaved(PlayLayer* layer) {
        autoplayKey(layer);
        if (autoplay.saveKey.empty()) {
            return;
        }
        std::string savedText;
        if (auto res = file::readString(autoplayFile()); res.isOk()) {
            savedText = std::move(res).unwrap();
        }
        std::istringstream in(savedText);
        std::string magic;
        int version = 0, rate = 0;
        size_t hash = 0;
        if (!(in >> magic >> version >> hash >> rate) || magic != "cbf-autoplay" || version != 1) {
            return;
        }
        if (hash != autoplay.levelHash || rate != st(240)) {
            say("autoplay: the level (or the TPS) changed since it was learned, it learns it again");
            return;
        }
        int until = 0, whole = 0;
        if (!(in >> until >> whole)) {
            return;
        }
        std::string kind;
        while (in >> kind) {
            if (kind == "f") {
                int t = 0, down = 0;
                if (in >> t >> down) {
                    autoplay.known.push_back({ t, down != 0 });
                }
            }
            else if (kind == "d") {
                float x = 0.f, y = 0.f, w = 0.f, h = 0.f;
                // test 60: test 59's big marks (what killed you, grown) are left out when loaded
                if ((in >> x >> y >> w >> h) && w <= 30.f && h <= 30.f) {
                    buf.autoDangers.push_back(CCRect(x, y, w, h));
                }
            }
            else if (kind == "p") {
                float x = 0.f, y = 0.f;
                if (in >> x >> y) {
                    autoplay.knownTrail.push_back({ x, y });
                }
            }
        }
        autoplay.knownUntil = until;
        autoplay.knowsWholeLevel = whole != 0;
        say("autoplay: loaded what it learned here ({} inputs, {}){}", autoplay.known.size(),
            autoplay.knowsWholeLevel ? "the whole level" : fmt::format("{:.1f} s of the level", until / static_cast<double>(st(240))),
            ", it follows the trail from the next attempt");
    }

    void routeReset();
    void makeSnaps(PlayLayer* layer);
    void dropSnaps(bool release);
    void buildObjIndex(PlayLayer* layer);
    void routeCountersReset();

    void endGenerating(char const* result) {
        if (!autoplay.generating) {
            return;
        }
        autoplay.generating = false;
        autoplay.genEnded = std::chrono::steady_clock::now();
        if (autoplay.genCover) {
            autoplay.genCover->removeFromParent();
            autoplay.genCover = nullptr;
            autoplay.genText = nullptr;
        }
        FMODAudioEngine::sharedEngine()->resumeAllAudio();
        double secs = std::chrono::duration<double>(autoplay.genEnded - autoplay.genStart).count();
        say("autoplay path: {} ({} attempts, {:.0f} s, best {:.1f}%)", result, autoplay.genAttempts, secs, autoplay.genBest);
    }

    void updateGenText(PlayLayer* layer) {
        autoplay.genBest = std::max(autoplay.genBest, layer->getCurrentPercent());
        if (autoplay.genText) {
            double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - autoplay.genStart).count();
            autoplay.genText->setString(fmt::format("{:.0f}%  -  {} attempts  -  {:.0f}s", autoplay.genBest, autoplay.genAttempts, secs).c_str());
        }
    }

    // test 78: while a macro plays, Click Between Frames is switched off (its "Disable CBF") and so is
    // its Physics Bypass, which changes physics even with CBF disabled: macros are made without them,
    // and a different press or step drifts the macro off. Your settings come back when autoplay stops
    // (or at the next start if the game closed first).
    bool cbfOverridden = false;

    void cbfRestore() {
        auto saved = Mod::get()->getSavedValue<std::string>("cbf-restore", "");
        if (saved.size() != 2) {
            cbfOverridden = false;
            return;
        }
        if (auto* cbf = Loader::get()->getLoadedMod("syzzi.click_between_frames")) {
            if (cbf->hasSetting("soft-toggle")) {
                cbf->setSettingValue<bool>("soft-toggle", saved[0] == '1');
            }
            if (cbf->hasSetting("physics-bypass")) {
                cbf->setSettingValue<bool>("physics-bypass", saved[1] == '1');
            }
            say("Click Between Frames: your settings are back (disabled {}, physics bypass {})", saved[0] == '1' ? "on" : "off",
                saved[1] == '1' ? "on" : "off");
        }
        Mod::get()->setSavedValue("cbf-restore", std::string());
        cbfOverridden = false;
    }

    void cbfOffForMacro() {
        auto* cbf = Loader::get()->getLoadedMod("syzzi.click_between_frames");
        if (!cbf || cbfOverridden || !cbf->hasSetting("soft-toggle")) {
            return;
        }
        bool soft = cbf->getSettingValue<bool>("soft-toggle");
        bool bypass = cbf->hasSetting("physics-bypass") && cbf->getSettingValue<bool>("physics-bypass");
        if (soft && !bypass) {
            return;  // already off
        }
        Mod::get()->setSavedValue("cbf-restore", std::string(soft ? "1" : "0") + (bypass ? "1" : "0"));
        cbfOverridden = true;
        cbf->setSettingValue<bool>("soft-toggle", true);
        if (bypass) {
            cbf->setSettingValue<bool>("physics-bypass", false);
        }
        say("Click Between Frames: switched off while the macro plays{} (back when autoplay stops)", bypass ? ", and its Physics Bypass" : "");
    }

    // ===== Attempt Progression & Forecasting (the model is in forecast.hpp) =====
    // You set at which attempt the level is beaten. Every attempt before it has a percentage it
    // ends at (worked out from its number, see forecast.hpp); autoplay plays normally up to there
    // and then dies: by a mistake (a missed click or a misclick, "Natural") or right at the
    // percentage ("Exact"). The HUD shows this attempt's percentage and the next one's.
    // One memory per level: the target, the attempts done, the locked checkpoints, and the runs
    // from start positions. Autoplay's own learning never sees a death made on purpose.
    void autoplayButton(PlayLayer* layer, bool down);
    void hudRefresh(PlayLayer* layer);

    struct ProgState {
        bool enabled = false;
        bool hud = true;
        bool exact = false;
        forecast::Memory memory;
        std::string key;          // the level the memory is of ("" = none loaded)
        // this attempt
        bool running = false;     // the attempt is followed (and counts when it ends)
        bool needStart = false;   // its first step hasn't been seen yet
        float start = 0.f;        // where it started (%)
        float percent = 0.f;      // where it is now (%)
        float perTick = 0.f;      // how fast the percentage goes up (% a physics step)
        float deathAt = 1000.f;   // where it ends (%), 100+ = it beats the level
        int64_t number = 0;       // this attempt's number
        float nextPreview = -1.f; // the next attempt's percentage (-1: unknown)
        bool failing = false;     // the mistake is being made: the bot's inputs are off
        bool killDue = false;     // Exact: the player dies at the start of the next step
        bool misclick = false;
        int failTick = 0;
        int nextPress = 0;
        CCLabelBMFont* label = nullptr;
    };
    ProgState prog;
    Ref<GJGameLevel> lastViewedLevel;  // the level whose page was opened last (for the window, outside a level)

    asp::fs::Path progDir() {
        return Mod::get()->getSaveDir() / "progression";
    }

    // one memory per level, whatever start position is played
    std::string progLevelKey(GJGameLevel* level) {
        if (!level) {
            return "";
        }
        int id = level->m_levelID.value();
        if (id > 0) {
            return fmt::format("level_{}", id);
        }
        std::string name = level->m_levelName;
        for (auto& ch : name) {
            if (!std::isalnum(static_cast<unsigned char>(ch))) {
                ch = '_';
            }
        }
        return "local_" + name;
    }

    void progReadSettings() {
        auto* mod = Mod::get();
        prog.enabled = mod->getSettingValue<bool>("progression-enabled");
        prog.hud = mod->getSettingValue<bool>("progression-hud");
        prog.exact = mod->getSettingValue<std::string>("progression-death") == "Exact";
    }

    // a level seen for the first time: the default target, and the attempts the game has saved for it
    forecast::Memory progFresh(GJGameLevel* level) {
        forecast::Memory m;
        m.target = Mod::get()->getSettingValue<int64_t>("progression-default-target");
        m.attempts = level ? std::max(0, level->m_attempts.value()) : 0;
        m.seed = (static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) << 1) | 1ull;
        forecast::normalize(m);
        return m;
    }

    void progLoad(GJGameLevel* level) {
        auto key = progLevelKey(level);
        if (key == prog.key) {
            return;
        }
        prog.key = key;
        prog.memory = progFresh(level);
        if (key.empty()) {
            return;
        }
        std::string savedProgress;
        if (auto res = file::readString(progDir() / (key + ".txt")); res.isOk()) {
            savedProgress = std::move(res).unwrap();
        }
        std::istringstream in(savedProgress);
        if (in) {
            std::stringstream text;
            text << savedProgress;
            forecast::Memory saved;
            if (forecast::deserialize(text.str(), saved)) {
                prog.memory = saved;
            }
            else {
                say("progression: this level's saved data couldn't be read, it starts again");
            }
        }
    }

    void progSave() {
        if (prog.key.empty()) {
            return;
        }
        (void)asp::fs::createDirAll(progDir());
        (void)file::writeStringSafe(progDir() / (prog.key + ".txt"), forecast::serialize(prog.memory));
    }

    std::string progPercent(float p) {
        return p >= 100.f ? std::string("100%") : forecast::percentText(p) + "%";
    }

    // "Attempt 34 / 500 (466 left)" for runs from `start`
    std::string progCountText(float start) {
        auto const& m = prog.memory;
        int64_t next = forecast::nextAttempt(m, start);
        int64_t target = forecast::targetFor(m, start);
        std::string where = forecast::fromStart(start) ? "" : fmt::format(" from {:.0f}%", start);
        if (forecast::beatenFrom(m, start)) {
            return fmt::format("Attempt {}{} (beaten at {})", next, where, target);
        }
        return fmt::format("Attempt {} / {}{} ({} left)", next, target, where, std::max<int64_t>(0, target - next));
    }

    // the HUD in the level
    std::string progHudText() {
        if (prog.running && !prog.needStart) {
            auto text = fmt::format("{}\nThis attempt: {}", progCountText(prog.start), progPercent(prog.deathAt));
            if (prog.nextPreview >= 0.f) {
                text += fmt::format("\nNext Attempt Preview: {}", progPercent(prog.nextPreview));
            }
            return text;
        }
        float start = prog.start;
        return fmt::format("{}\nNext Attempt Preview: {}", progCountText(start),
            progPercent(forecast::outcome(prog.memory, start, forecast::nextAttempt(prog.memory, start))));
    }

    // "#34 12%  #35 17%  ..." the next `count` attempts from `start`, as things are now
    std::string progUpcoming(float start, int count) {
        std::string out;
        int64_t next = forecast::nextAttempt(prog.memory, start);
        for (int i = 0; i < count; ++i) {
            out += fmt::format("{}#{} {}", i ? "   " : "", next + i, progPercent(forecast::outcome(prog.memory, start, next + i)));
        }
        return out;
    }

    // the level went away with its label: only forgotten
    void progForgetLayer() {
        prog.label = nullptr;
        prog.running = false;
        prog.failing = false;
        prog.killDue = false;
    }

    void progRemoveLabel() {
        if (prog.label) {
            prog.label->removeFromParent();
            prog.label = nullptr;
        }
    }

    void progStopAttempt() {
        prog.running = false;
        prog.failing = false;
        prog.killDue = false;
    }

    // a new attempt (or autoplay was switched on: `midAttempt`, which isn't a whole attempt)
    void progAttemptStart(PlayLayer* layer, bool midAttempt) {
        progReadSettings();
        progStopAttempt();
        prog.needStart = false;
        prog.deathAt = 1000.f;
        prog.nextPreview = -1.f;
        prog.perTick = 0.f;
        if (prog.enabled) {
            progLoad(layer->m_level);
            prog.running = !midAttempt && !layer->m_isPracticeMode && !prog.key.empty();
            prog.needStart = prog.running;
        }
        hudRefresh(layer);
    }

    // once a physics step while autoplay plays; true: the mistake is being made, autoplay's own
    // inputs stay off
    bool progTick(PlayLayer* layer) {
        if (!prog.running) {
            return false;
        }
        float now = std::clamp(layer->getCurrentPercent(), 0.f, 100.f);
        if (prog.needStart) {
            prog.needStart = false;
            prog.percent = now;
            prog.start = now < 0.5f ? 0.f : now;
            prog.number = forecast::nextAttempt(prog.memory, prog.start);
            prog.deathAt = forecast::outcome(prog.memory, prog.start, prog.number);
            // the next attempt's, as it will be once this one has ended where it is meant to
            auto after = prog.memory;
            forecast::record(after, prog.start, prog.deathAt, prog.deathAt >= 100.f);
            prog.nextPreview = forecast::outcome(after, prog.start, forecast::nextAttempt(after, prog.start));
            hudRefresh(layer);
            say("progression: attempt {} of {} from {:.0f}%: {} (next attempt preview: {})", prog.number,
                forecast::targetFor(prog.memory, prog.start), prog.start,
                prog.deathAt >= 100.f ? std::string("it beats the level") : "it ends at " + progPercent(prog.deathAt), progPercent(prog.nextPreview));
        }
        if (now > prog.percent) {
            float step = now - prog.percent;
            prog.perTick = prog.perTick > 0.f ? prog.perTick * 0.9f + step * 0.1f : step;
        }
        prog.percent = now;
        if (prog.deathAt >= 100.f) {
            return false;
        }
        if (prog.exact) {
            // Exact: no mistake, the player dies right at the percentage (at the start of the next step)
            if (now >= prog.deathAt && !prog.killDue) {
                prog.killDue = true;
                prog.failing = true;  // from here nothing of the attempt is autoplay's
                autoplay.userTouched = true;
            }
            return prog.failing;
        }
        if (!prog.failing) {
            // Natural: the mistake starts a quarter of a second before, so the crash lands about there
            if (now + prog.perTick * static_cast<float>(st(60)) < prog.deathAt) {
                return false;
            }
            // from here autoplay's inputs are off, and nothing of this attempt is learned by the
            // route or sent to the global brain
            prog.failing = true;
            prog.failTick = tickCount;
            prog.misclick = (forecast::unit(prog.memory.seed, prog.start, prog.number, 7) < 0.4f);
            prog.nextPress = tickCount + (prog.misclick ? 0 : st(170));
            autoplay.userTouched = true;
            autoplay.plan.clear();
        }
        // a missed click: the button stays as it was for 0.7 s. A misclick: it changes at once. If
        // that didn't crash it, it keeps pressing at random (a player who lost the rhythm).
        if (tickCount >= prog.nextPress) {
            autoplayButton(layer, !buf.appliedInput);
            bool first = prog.misclick && tickCount == prog.failTick;
            float u = forecast::unit(prog.memory.seed, prog.start, prog.number, 100 + tickCount - prog.failTick);
            prog.nextPress = tickCount + (first ? st(170) : st(30) + static_cast<int>(u * static_cast<float>(st(90))));
        }
        return true;
    }

    // Exact: at the start of a game step, outside the players' own update
    void progKillIfDue(PlayLayer* layer) {
        if (!prog.killDue || !prog.running) {
            return;
        }
        prog.killDue = false;
        if (layer->m_player1 && !layer->m_player1->m_isDead) {
            layer->destroyPlayer(layer->m_player1, nullptr);
        }
    }

    // the attempt ended: a death (`finished` false) or the end of the level
    void progAttemptEnd(PlayLayer* layer, bool finished) {
        if (!prog.running) {
            return;
        }
        bool onPurpose = prog.failing;
        progStopAttempt();
        if (prog.needStart) {
            return;  // it ended before its first step: nothing to count
        }
        float end = finished ? 100.f : prog.percent;
        forecast::record(prog.memory, prog.start, end, finished);
        progSave();
        say("progression: attempt {} from {:.0f}% ended at {} ({}; forecast {}) - {}", prog.number, prog.start, progPercent(end),
            finished ? "beat the level" : onPurpose ? "as forecast" : "autoplay's own death", progPercent(prog.deathAt), progCountText(prog.start));
        hudRefresh(layer);
    }

    // ----- edits (the Progression window) -----

    void progSetTarget(int64_t target) {
        prog.memory.target = target;
        forecast::normalize(prog.memory);
        progSave();
    }

    // the next attempt from 0% gets this number
    void progJumpTo(int64_t number) {
        prog.memory.attempts = std::max<int64_t>(0, number - 1);
        progSave();
    }

    void progSetCheckpoints(std::string const& text) {
        prog.memory.checkpoints = forecast::parseCheckpoints(text);
        forecast::normalize(prog.memory);
        progSave();
    }

    // Level data: the total attempts the game has saved for the level. The progression counts on
    // from the same number.
    void setLevelAttempts(GJGameLevel* level, int attempts) {
        if (!level) {
            return;
        }
        attempts = std::max(0, attempts);
        int before = level->m_attempts.value();
        level->m_attempts = attempts;
        progLoad(level);
        prog.memory.attempts = attempts;
        progSave();
        say("level data: {} total attempts {} -> {} ({} left to the target of {})", std::string(level->m_levelName), before, attempts,
            forecast::remaining(prog.memory, 0.f), prog.memory.target);
    }

    // forget this level's progression: the target, the checkpoints, the attempts and the practiced runs
    void progReset(GJGameLevel* level) {
        progLoad(level);
        if (!prog.key.empty()) {
            (void)asp::fs::remove(progDir() / (prog.key + ".txt"));
        }
        prog.memory = progFresh(level);
        progStopAttempt();  // the attempt in progress doesn't count either
        say("progression: this level starts again (target {}, attempt {})", prog.memory.target, prog.memory.attempts + 1);
    }

    // ===== Safe Mode, the AUTOPLAY text and Hide Capture (work with or without the progression) =====
    // Safe Mode on: the level is in the game's test mode while autoplay is on, so the game saves no
    // completion, progress or stats. Off: the level keeps the mode it was opened in.
    PlayLayer* safeLayer = nullptr;   // the level whose own test mode flag is remembered
    bool safeOriginal = false;

    void applySafeMode(PlayLayer* layer) {
        if (!layer) {
            return;
        }
        if (safeLayer != layer) {
            safeLayer = layer;
            safeOriginal = layer->m_isTestMode;
        }
        layer->m_isTestMode = Mod::get()->getSettingValue<bool>("safe-mode") ? true : safeOriginal;
    }

    // Hide Capture: the mod's texts in the level (AUTOPLAY, the forecast) are taken out of the game's
    // picture, so no recording of the game has them. On Windows they are drawn instead in a small
    // see-through window on top of the game that screen capture leaves out (Windows 10 2004 or
    // newer), so you still see them. Elsewhere they are only hidden.
#ifdef GEODE_IS_WINDOWS
    namespace capture {
        HWND overlay = nullptr;
        HWND game = nullptr;
        HFONT font = nullptr;
        std::wstring text;
        bool wanted = false;

        // over the game's picture while the game is the window in front; hidden otherwise
        void place() {
            if (!overlay) {
                return;
            }
            if (!game || !IsWindow(game)) {
                HWND active = GetActiveWindow();
                game = active != overlay ? active : nullptr;
            }
            bool show = wanted && !text.empty() && game && !IsIconic(game) && GetForegroundWindow() == game;
            if (!show) {
                ShowWindow(overlay, SW_HIDE);
                return;
            }
            RECT client {};
            GetClientRect(game, &client);
            POINT corner { 0, 0 };
            ClientToScreen(game, &corner);
            SetWindowPos(overlay, HWND_TOPMOST, corner.x, corner.y, client.right, client.bottom, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }

        LRESULT CALLBACK proc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
            switch (message) {
                case WM_PAINT: {
                    PAINTSTRUCT ps;
                    HDC dc = BeginPaint(window, &ps);
                    RECT area {};
                    GetClientRect(window, &area);
                    // black is the see-through colour of the window
                    FillRect(dc, &area, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
                    SetBkMode(dc, TRANSPARENT);
                    HGDIOBJ old = font ? SelectObject(dc, font) : nullptr;
                    RECT shadow { area.left + 13, area.top + 11, area.right, area.bottom };
                    SetTextColor(dc, RGB(8, 8, 8));
                    DrawTextW(dc, text.c_str(), -1, &shadow, DT_LEFT | DT_TOP | DT_NOPREFIX);
                    RECT front { area.left + 12, area.top + 10, area.right, area.bottom };
                    SetTextColor(dc, RGB(255, 220, 110));
                    DrawTextW(dc, text.c_str(), -1, &front, DT_LEFT | DT_TOP | DT_NOPREFIX);
                    if (old) {
                        SelectObject(dc, old);
                    }
                    EndPaint(window, &ps);
                    return 0;
                }
                case WM_TIMER:
                    place();
                    return 0;
                case WM_NCHITTEST:
                    return HTTRANSPARENT;  // clicks go to the game
                default:
                    return DefWindowProcW(window, message, wParam, lParam);
            }
        }

        void ensure() {
            if (overlay) {
                return;
            }
            HINSTANCE instance = GetModuleHandleW(nullptr);
            WNDCLASSW cls {};
            cls.lpfnWndProc = proc;
            cls.hInstance = instance;
            cls.lpszClassName = L"CatAutoplayCaptureOverlay";
            RegisterClassW(&cls);
            game = GetActiveWindow();
            overlay = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, cls.lpszClassName, L"",
                WS_POPUP, 0, 0, 16, 16, nullptr, nullptr, instance, nullptr);
            if (!overlay) {
                return;
            }
            SetLayeredWindowAttributes(overlay, RGB(0, 0, 0), 0, LWA_COLORKEY);
            // 0x11 = WDA_EXCLUDEFROMCAPTURE: screen and window capture leave this window out
            if (!SetWindowDisplayAffinity(overlay, 0x11)) {
                geode::log::warn("Hide Capture: this Windows can't leave a window out of capture (needs Windows 10 2004 or newer)");
            }
            font = CreateFontW(22, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                NONANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
            SetTimer(overlay, 1, 200, nullptr);
        }

        void set(bool on, std::string const& utf8) {
            if (!on && !overlay) {
                return;
            }
            ensure();
            if (!overlay) {
                return;
            }
            std::wstring wide;
            if (on && !utf8.empty()) {
                int n = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), nullptr, 0);
                wide.resize(static_cast<size_t>(std::max(0, n)));
                if (n > 0) {
                    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), wide.data(), n);
                }
            }
            bool changed = wide != text || on != wanted;
            text = wide;
            wanted = on;
            place();
            if (changed) {
                InvalidateRect(overlay, nullptr, TRUE);
            }
        }
    }
#endif

    // every text the mod shows in the level, put where the settings say: in the game's picture,
    // in the capture-free window (Hide Capture), or nowhere
    void hudRefresh(PlayLayer* layer) {
        auto* mod = Mod::get();
        bool hideCapture = mod->getSettingValue<bool>("hide-capture");
        bool playing = autoplay.active && layer && autoplay.layer == layer;
        bool showTag = playing && autoplay.tag && !mod->getSettingValue<bool>("hide-autoplay-text");
        bool showProg = playing && prog.enabled && prog.hud && !layer->m_isPracticeMode && !prog.key.empty();
        if (playing && autoplay.tag) {
            autoplay.tag->setVisible(showTag && !hideCapture);
        }
        std::string progText = showProg ? progHudText() : std::string();
        if (showProg && !hideCapture) {
            if (!prog.label) {
                prog.label = CCLabelBMFont::create("", "chatFont.fnt");
                prog.label->setScale(0.5f);
                prog.label->setOpacity(190);
                prog.label->setAnchorPoint({ 0.f, 1.f });
                prog.label->setAlignment(kCCTextAlignmentLeft);
                prog.label->setPosition({ 6.f, CCDirector::get()->getWinSize().height - 6.f });
                prog.label->setID("progression-label"_spr);
                layer->addChild(prog.label, 1000);
            }
            prog.label->setVisible(true);
            prog.label->setString(progText.c_str());
        }
        else if (prog.label) {
            prog.label->setVisible(false);
        }
#ifdef GEODE_IS_WINDOWS
        std::string outside;
        if (hideCapture) {
            if (showTag) {
                outside = autoplay.takeOver ? "AUTOPLAY - TAKE OVER" : "AUTOPLAY";
            }
            if (showProg) {
                outside += (outside.empty() ? "" : "\n") + progText;
            }
        }
        capture::set(hideCapture && !outside.empty(), outside);
#endif
    }

    void stopAutoplay(char const* why) {
        tpsOverride = 0;
        if (cbfOverridden) {
            cbfRestore();
        }
        if (!autoplay.active) {
            return;
        }
        auto* layer = GameManager::get()->m_playLayer;
        if (layer && layer == autoplay.layer) {
            endGenerating("stopped");
            if (autoplay.tag) {
                autoplay.tag->removeFromParent();
            }
            progRemoveLabel();
            if (autoplay.trailNode) {
                autoplay.trailNode->removeFromParent();
            }
            if (buf.appliedInput) {
                // autoplay pressed on the players directly, so it lets go the same way
                buf.appliedInput = false;
                layer->m_player1->releaseButton(PlayerButton::Jump);
                if (layer->m_player2) {
                    layer->m_player2->releaseButton(PlayerButton::Jump);
                }
            }
        }
        say("autoplay off{} ({} inputs)", why, autoplay.inputs);
        progForgetLayer();
        routeReset();
        buf.objIndex.clear();
        autoplay = {};
        hudRefresh(nullptr);  // nothing of the mod's is on screen any more
        buf.autoDangers.clear();
        onlineMacroTried.clear();  // test 86: looked up again next start (after changing TPS, say)
    }

    // a level that was left without quitting: its label went with it, so it's only forgotten
    void forgetAutoplay() {
        progForgetLayer();
        safeLayer = nullptr;
        routeReset();
        dropSnaps(false);  // the level they belonged to is gone
        buf.objIndex.clear();
        autoplay = {};
        hudRefresh(nullptr);
        buf.autoDangers.clear();
    }

    bool startAutoplay(std::string* why) {
        auto* layer = GameManager::get()->m_playLayer;
        if (!layer) {
            *why = "Open a level first.";
            return false;
        }
        if (layer->m_isPlatformer) {
            *why = "Autoplay doesn't do platformer levels.";
            return false;
        }
        // test 85: 2-player levels are allowed: a macro plays both players (test 84); without one,
        // autoplay plays player 1 only
        if (layer->m_level && layer->m_level->m_twoPlayerMode) {
            say("autoplay: a 2-player level: a macro plays both players; without one, autoplay plays player 1 only");
        }
        if (!buf.ghost1 || buf.owner != layer) {
            *why = "The level isn't ready yet, try again in a moment.";
            return false;
        }
        // Safe Mode: the game itself saves nothing (progress, completion, stars) in test mode
        applySafeMode(layer);
        autoplay = {};
        buf.autoDangers.clear();
        autoplay.active = true;
        autoplay.layer = layer;
        // started mid-run: this attempt's ticks don't count from the level start, so it isn't learned
        autoplay.userTouched = true;
        auto win = CCDirector::get()->getWinSize();
        autoplay.takeOver = Mod::get()->getSavedValue<bool>("autoplay-takeover", false);
        // the label stays the whole time autoplay is on (also while you play with Take Over),
        // unless Hide Autoplay Text is on
        autoplay.tag = CCLabelBMFont::create(autoplay.takeOver ? "AUTOPLAY - TAKE OVER" : "AUTOPLAY", "bigFont.fnt");
        // v3.0.1: it can be small, in the bottom corner, for showcases
        if (Mod::get()->getSettingValue<std::string>("autoplay-label") == "Small") {
            autoplay.tag->setScale(0.32f);
            autoplay.tag->setColor({ 255, 255, 255 });
            autoplay.tag->setOpacity(150);
            autoplay.tag->setAnchorPoint({ 1.f, 0.f });
            autoplay.tag->setPosition({ win.width - 6.f, 4.f });
        }
        else {
            autoplay.tag->setScale(0.45f);
            autoplay.tag->setColor({ 255, 215, 90 });
            autoplay.tag->setOpacity(220);
            autoplay.tag->setPosition({ win.width / 2.f, win.height - 26.f });
        }
        autoplay.tag->setID("autoplay-label"_spr);
        layer->addChild(autoplay.tag, 1000);
        say("autoplay on: {}", Mod::get()->getSettingValue<bool>("safe-mode")
            ? "Safe Mode, the level is in test mode and nothing is saved as progress"
            : "Safe Mode is OFF, the game saves this level's progress and completions as if you played");
        progAttemptStart(layer, true);
        autoplay.trailNode = CCDrawNode::create();
        autoplay.trailNode->setID("autoplay-trail"_spr);
        autoplay.trailNode->setVisible(Mod::get()->getSettingValue<bool>("autoplay-trail"));  // v3.0.1: hidden for showcases
        (layer->m_aboveShaderObjectLayer ? layer->m_aboveShaderObjectLayer : layer->m_objectLayer)->addChild(autoplay.trailNode, 9998);
        loadAutoplay(layer);
        drawTrail();
        // v3.0 test 27: no "making the path" screen any more: the route is planned while it plays
        makeSnaps(layer);
        buildObjIndex(layer);
        routeReset();
        routeCountersReset();
        say("autoplay: the route is planned up to 10 s ahead while it plays ({} level objects indexed)", [] {
            size_t n = 0;
            for (auto const& [k, v] : buf.objIndex) {
                n += v.size();
            }
            return n;
        }());
        return true;
    }

    // v3.0 test 5: autoplay plans a whole route (every press and release for the next half second)
    // instead of deciding one click at a time, and sticks to it. One-click-at-a-time chose any
    // corridor that survived a moment, so in levels with several paths it went into dead ends
    // and flipped the button almost every tick.
    struct PlanCtx {
        PlayLayer* layer;
        PlayerObject* p1;
        PlayerObject* p2;
        bool dual;
        int horizon;
        bool held0;     // the button now
        bool holdMode;  // wave / ship: holding is a real choice; other modes default to let go
        int at = 0;     // attempt tick now
        std::set<int> const* banned = nullptr;  // attempt ticks where a flip already led to a crash
    };

    // the ghost runs the plan; orbs are only clicked by the plan itself (v3.0 test 8: "assume
    // orbs" made the ghost click every orb on its own, so plans counted on orb clicks the real
    // autoplay never made)
    int simulatePlan(PlanCtx const& c, std::vector<int> const& rel) {
        SimEnd end;
        bool orbClick = buf.orbClick, orbAfter = buf.orbAfterFirst, portals = buf.portalPredict;
        buf.orbClick = false;
        buf.orbAfterFirst = false;
        buf.portalPredict = true;  // v3.0 test 14: stopping at a portal looked "safe" to the planner
        buf.orbTouches.clear();
        buf.plan = &rel;
        buf.skipPress = true;
        int survived = simulate(c.layer, c.p1, c.p2, c.dual, 0, true, c.horizon, -1, c.horizon, &end);
        buf.skipPress = false;
        buf.plan = nullptr;
        buf.orbClick = orbClick;
        buf.orbAfterFirst = orbAfter;
        buf.portalPredict = portals;
        ++autoplay.sims;
        return survived;
    }

    // The ship click limit: the fewest ticks between two button changes autoplay plans in ship
    // (a click is a press and a release, so N clicks a second is 2N changes). Without it the
    // planner kept a ship level with a change every few ticks (30+ clicks a second), which no
    // showcase should look like. `relax`: how many times the route was stuck at this spot before;
    // each time halves the gap, so a part that really needs faster clicks still gets through.
    int shipFlipGap(int relax) {
        int gap = st(240) / (2 * std::max(1, buf.shipCps));
        return std::max(1, gap >> std::clamp(relax, 0, 5));
    }

    // depth-limited search: flips go in right before the ghost would die, latest first (late and
    // few flips is how a player plays); returns ticks survived, `best` gets the longest plan seen
    bool planOutOfTime() {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - autoplay.searchStart).count() > autoplay.searchCap;
    }

    // v3.0 test 20: the plans one step on from `plan` (absolute flip ticks), which lasted `survived`
    // ticks from now and touched `orbs`: a tap on an orb it touched, then a press or release near
    // the crash and further and further back (a short tap, a long tap or a hold outside wave / ship)
    void enqueueChildren(PlanCtx const& c, std::vector<int> const& plan, int survived, std::vector<std::pair<void*, int>> const& orbs) {
        int lastRel = plan.empty() ? -1 : plan.back() - tickCount;
        auto push = [&](std::vector<int> child) {
            if (autoplay.seen.insert(child).second) {
                autoplay.queue.push_back({ survived, std::move(child) });
                std::push_heap(autoplay.queue.begin(), autoplay.queue.end());
            }
        };
        auto banned = [&](int rel) {
            return c.banned && c.banned->count(c.at + rel);
        };
        bool heldAt = c.held0 != (plan.size() % 2 == 1);
        for (auto const& [r, t] : orbs) {
            if (t > lastRel && t <= survived && !banned(t)) {
                std::vector<int> child = plan;
                if (heldAt) {
                    child.push_back(tickCount + t);
                    child.push_back(tickCount + t + 1);
                }
                else {
                    child.push_back(tickCount + t);
                }
                if (!c.holdMode) {
                    child.push_back(child.back() + st(4));
                }
                push(std::move(child));
            }
        }
        // v3.0 test 21: every 3 ticks (2 in wave / ship) from the crash all the way back. Test 20 had
        // gaps of 10-15 ticks, so a jump that only works in a window of a few ticks was stepped over
        std::vector<int> backs;
        int stepBack = c.holdMode ? 2 : 3;
        for (int b = 1; st(b) <= survived - lastRel; b += stepBack) {
            backs.push_back(b);
        }
        // in ship a new change keeps its distance from the last one (the click limit)
        bool ship = c.p1->m_isShip || (c.p2 && c.p2->m_isShip);
        int minT = lastRel + ((ship && !plan.empty()) ? shipFlipGap(0) : 1);
        for (int back : backs) {
            int t = std::max(survived - st(back), minT);
            if (t < 0 || t > survived || banned(t)) {
                continue;
            }
            if (!c.holdMode && !heldAt) {
                for (int len : { st(3), st(10), -1 }) {
                    std::vector<int> child = plan;
                    child.push_back(tickCount + t);
                    if (len > 0) {
                        child.push_back(tickCount + t + len);
                    }
                    push(std::move(child));
                }
            }
            else {
                std::vector<int> child = plan;
                child.push_back(tickCount + t);
                push(std::move(child));
            }
            if (t == minT) {
                break;
            }
        }
        if (autoplay.queue.size() > 20000) {
            std::sort_heap(autoplay.queue.begin(), autoplay.queue.end());
            autoplay.queue.erase(autoplay.queue.begin(), autoplay.queue.end() - 10000);
            std::make_heap(autoplay.queue.begin(), autoplay.queue.end());
        }
    }

    // v3.0 test 21: a plan got further than the one it came from: try its last press a tick or two
    // earlier and later too (exact timings), ahead of everything else in the queue
    void enqueueNeighbours(PlanCtx const& c, std::vector<int> const& plan, int score, int pressIndex) {
        for (int d : { -2, -1, 1, 2 }) {
            std::vector<int> child = plan;
            for (size_t i = pressIndex; i < child.size(); ++i) {
                child[i] += st(d);
            }
            int prev = pressIndex > 0 ? child[pressIndex - 1] : tickCount - 1;
            if (child[pressIndex] <= prev || child[pressIndex] < tickCount) {
                continue;
            }
            if (c.banned && c.banned->count(c.at + child[pressIndex] - tickCount)) {
                continue;  // test 26: a press that already failed there
            }
            if (autoplay.seen.insert(child).second) {
                autoplay.queue.push_back({ score, std::move(child) });
                std::push_heap(autoplay.queue.begin(), autoplay.queue.end());
            }
        }
    }

    void clearQueue() {
        autoplay.queue.clear();
        autoplay.seen.clear();
        autoplay.queueBase = -1;
    }

    // v3.0 test 12: autoplay presses on the player itself, like the ghost does, instead of through
    // the game's button handling. Click Between Frames moves clicks that go through there to a
    // sub-frame moment taken from the real clock, so the same plan landed a little differently
    // every attempt: replays drifted and the ghost's predictions missed.
    void autoplayButton(PlayLayer* layer, bool down) {
        buf.appliedInput = down;
        bool dual = layer->m_gameState.m_isDualMode && layer->m_player2;
        for (auto* p : { layer->m_player1, dual ? layer->m_player2 : nullptr }) {
            if (!p) {
                continue;
            }
            if (down) {
                p->pushButton(PlayerButton::Jump);
            }
            else {
                p->releaseButton(PlayerButton::Jump);
            }
        }
    }

    // ===== test 90: the global brain =====
    // A run autoplay finishes from the level's start (normal mode, nothing pressed by you) is sent to
    // the CBF server: the level id, a fingerprint of the level's exact contents, the TPS, the mod
    // version, the level name and its button changes by the game's step. Nothing about you. Another
    // game starting autoplay there gets the run finished the most times and plays it like a macro.
    // The same run finished again counts as a confirmation. Setting: Global Brain.
    int progressPerStepNow();
    void brainRecordPos(PlayLayer* layer, int step);
    void brainRecord(PlayLayer* layer, bool down) {
        int per = progressPerStepNow();
        int step = static_cast<int>(layer->m_gameState.m_currentProgress) / std::max(1, per);
        if (!autoplay.runFlips.empty() && autoplay.runFlips.back().second == down) {
            return;
        }
        autoplay.runFlips.push_back({ step, down });
        brainRecordPos(layer, step);
    }

    // v3.1.1: where you are at this step, for the run's position records (bots keep these so a run
    // stays on its path in another game; brain runs had only clicks and drifted off: Thinking Space 12%)
    void brainRecordPos(PlayLayer* layer, int step) {
        auto* p1 = layer->m_player1;
        if (!p1 || autoplay.runFixes.size() >= 40000) {
            return;
        }
        if (!autoplay.runFixes.empty() && autoplay.runFixes.back().frame == step) {
            return;
        }
        MacroFix f;
        f.frame = step;
        f.x = p1->getPositionX();
        f.y = p1->getPositionY();
        f.r = p1->getRotation();
        auto* p2 = layer->m_player2;
        if (layer->m_gameState.m_isDualMode && p2 && !p2->m_isDead) {
            f.p2 = true;
            f.x2 = p2->getPositionX();
            f.y2 = p2->getPositionY();
            f.r2 = p2->getRotation();
        }
        autoplay.runFixes.push_back(f);
    }

    std::string levelFingerprint(GJGameLevel* level) {
        // FNV-1a 64 of the level's contents and version (the same on every platform)
        uint64_t h = 1469598103934665603ull;
        auto mix = [&](std::string const& t) {
            for (unsigned char c : t) {
                h ^= c;
                h *= 1099511628211ull;
            }
        };
        mix(std::string(level->m_levelString));
        mix(fmt::format("|{}", static_cast<int>(level->m_levelVersion)));
        return fmt::format("{:016x}", h);
    }

    // v3.1.1: tells the brain how its run went here: to the end, or it kept dying (it ranks runs by it)
    void brainResult(bool ok) {
        if (autoplay.brainKey.empty() || autoplay.brainReported || std::string_view(online::URL).empty()) {
            return;
        }
        autoplay.brainReported = true;
        std::string body = fmt::format(R"({{"id":"{}","key":"{}","ok":{}}})", online::id(), autoplay.brainKey, ok ? "true" : "false");
        std::thread([body] {
            (void)web::WebRequest().timeout(asp::Duration::fromSecs(15)).userAgent("ClickBeforeFrames").header("Content-Type", "application/json")
                .bodyString(body).postSync(std::string(online::URL) + "/api/runs/result");
        }).detach();
    }

    void brainUpload(PlayLayer* layer) {
        if (std::string_view(online::URL).empty() || !Mod::get()->getSettingValue<bool>("global-brain") || !layer->m_level ||
            layer->m_level->m_levelID.value() <= 0 || layer->m_level->m_twoPlayerMode || autoplay.runFlips.size() < 1 ||
            autoplay.macroIsBrain) {
            return;
        }
        // v3.1.1: a run is shared with where you were along it (every 3 steps and at each click), so a
        // run a macro's position records carried is shared too: the brain keeps the next game on the
        // same path. Without them (shouldn't happen) clicks alone don't finish, so it isn't shared
        if (autoplay.runFixes.size() < 10) {
            say("autoplay: the run isn't shared with the global brain: no positions were recorded along it");
            return;
        }
        std::string inputs;
        for (auto const& [t, d] : autoplay.runFlips) {
            inputs += fmt::format("{}[{},{}]", inputs.empty() ? "" : ",", t, d ? 1 : 0);
        }
        auto name = matjson::Value(std::string(layer->m_level->m_levelName)).dump();
        std::string fixes;
        fixes.reserve(autoplay.runFixes.size() * 32);
        for (auto const& f : autoplay.runFixes) {
            fixes += fixes.empty() ? "" : ",";
            fixes += f.p2 ? fmt::format("[{},{:.2f},{:.2f},{:.1f},{:.2f},{:.1f}]", f.frame, f.x, f.y, f.r, f.y2, f.r2)
                          : fmt::format("[{},{:.2f},{:.2f},{:.1f}]", f.frame, f.x, f.y, f.r);
        }
        std::string body = fmt::format(R"({{"id":"{}","level":{},"hash":"{}","tps":{},"name":{},"version":"{}","inputs":[{}],"fixes":[{}]}})", online::id(), layer->m_level->m_levelID.value(),
            levelFingerprint(layer->m_level), static_cast<int>(settingTps()), name, Mod::get()->getVersion().toVString(), inputs, fixes);
        size_t n = autoplay.runFlips.size();
        size_t pos = autoplay.runFixes.size();
        std::thread([body, n, pos] {
            auto res = web::WebRequest().timeout(asp::Duration::fromSecs(20)).userAgent("ClickBeforeFrames").header("Content-Type", "application/json")
                .bodyString(body).postSync(std::string(online::URL) + "/api/runs");
            bool confirmed = res.ok() && res.string().unwrapOr("").find("\"confirmed\":true") != std::string::npos;
            queueInMainThread([ok = res.ok(), confirmed, n, pos] {
                say("autoplay: {}", !ok ? std::string("couldn't share the run with the global brain") :
                    confirmed ? fmt::format("the run ({} inputs) was already in the global brain: it counts as one more finish", n)
                              : fmt::format("the run ({} inputs, {} positions) is shared with the global brain: every game's autoplay can play it now", n, pos));
            });
        }).detach();
    }

    void fetchOnlineMacro(int levelId);
    bool applyMacro(struct Macro const& m, std::string const& credit);
    void brainFetch(int levelId, std::string print, int forceTps);

    void autoplaySet(PlayLayer* layer, bool down) {
        if (buf.appliedInput == down) {
            return;
        }
        autoplayButton(layer, down);
        ++autoplay.inputs;
        autoplay.attemptFlips.push_back({ autoplay.attemptTick - 1, down });
        brainRecord(layer, down);
    }

    void autoplayFlip(PlayLayer* layer) {
        autoplaySet(layer, !buf.appliedInput);
    }

    // a new attempt: the learned inputs are replayed from the start again
    void autoplayAttemptStart(PlayLayer* layer) {
        // v3.0 test 51: another start position: what was learned counts ticks from the old one
        float sx = layer->m_startPosObject ? layer->m_startPosObject->getPositionX() : -1.f;
        if (autoplay.startX > -1.5f && std::abs(sx - autoplay.startX) > 1.f) {
            autoplay.known.clear();
            autoplay.knownTrail.clear();
            autoplay.knownUntil = 0;
            autoplay.knowsWholeLevel = false;
            autoplay.bestReached = -1;
            autoplay.bestFlips.clear();
            autoplay.bestTrail.clear();
            autoplay.deathTicks.clear();
            autoplay.banned.clear();
            say("autoplay: another start position, it learns from here");
        }
        autoplay.startX = sx;
        // normal mode: always start let go, so the learned inputs replay the same. Practice: a
        // checkpoint can put you mid-flight (ship), where letting go means crashing at once, so
        // autoplay plans from however you respawn (v3.0 test 13)
        if (buf.appliedInput && !layer->m_isPracticeMode) {
            autoplayButton(layer, false);
        }
        autoplay.planSafeUntil = -1;
        autoplay.attemptTick = 0;
        autoplay.attemptFlips.clear();
        autoplay.attemptTrail.clear();
        autoplay.plan.clear();
        routeReset();
        autoplay.verifyAt = -1;
        autoplay.replayIdx = 0;
        autoplay.macroIdx = 0;
        autoplay.macroArmed = !autoplay.macro.empty();
        ++autoplay.attemptNo;
        autoplay.runFlips.clear();  // test 90
        autoplay.runFixes.clear();
        macroOffsetSetting = static_cast<int>(Mod::get()->getSettingValue<int64_t>("macro-offset"));  // test 93
        macroFixesSetting = Mod::get()->getSettingValue<bool>("macro-fixes");
        autoplay.userTouched = false;
        autoplay.diedThisAttempt = false;
        autoplay.reports = 0;
        clearQueue();
        progAttemptStart(layer, false);
    }

    // a death: keep this attempt's inputs up to a bit before it (normal mode, bot-only attempts)
    // v3.1.1: the macro that got furthest on a level, kept aside as <id>.best.gdr while others are tried
    void macroKeepBest(int lid, int reached, std::string const& src) {
        auto key = fmt::format("macro-best-{}", lid);
        auto saved = Mod::get()->getSavedValue<std::string>(key, "");
        int bestReach = saved.empty() ? -1 : std::atoi(saved.c_str());
        if (reached <= bestReach) {
            return;
        }
        for (auto ext : { ".gdr", ".gdr.json" }) {
            auto from = macroDir() / fmt::format("{}{}", lid, ext);
            if (asp::fs::exists(from)) {
                (void)asp::fs::remove(macroDir() / fmt::format("{}.best.gdr", lid));
                (void)asp::fs::remove(macroDir() / fmt::format("{}.best.gdr.json", lid));
                (void)asp::fs::copy(from, macroDir() / fmt::format("{}.best{}", lid, ext));
            }
        }
        Mod::get()->setSavedValue(key, fmt::format("{}\n{}", reached, src));
    }

    // no other macro to try: the best one comes back and stays
    void macroRestoreBest(int lid) {
        auto saved = Mod::get()->getSavedValue<std::string>(fmt::format("macro-best-{}", lid), "");
        auto nl = saved.find('\n');
        if (nl == std::string::npos) {
            return;
        }
        bool back = false;
        for (auto ext : { ".gdr", ".gdr.json" }) {
            auto from = macroDir() / fmt::format("{}.best{}", lid, ext);
            if (asp::fs::exists(from)) {
                back = asp::fs::rename(from, macroDir() / fmt::format("{}{}", lid, ext)).isOk();
            }
        }
        if (!back) {
            return;
        }
        Mod::get()->setSavedValue(fmt::format("macro-src-{}", lid), saved.substr(nl + 1));
        Mod::get()->setSavedValue(fmt::format("macro-final-{}", lid), true);
        say("autoplay: no other macro gets further: back to the best one (to step {}), and it's kept from now on", std::atoi(saved.c_str()));
        auto* layer = GameManager::get()->m_playLayer;
        if (autoplay.active && layer && layer->m_level && layer->m_level->m_levelID.value() == lid) {
            loadLocalMacro(layer);
        }
    }

    // alpha.11: where in a step an input of a position-played macro goes in: the step whose x is
    // nearest the bot's (0.5 of a step ahead), then slightly later / earlier ones
    constexpr float MACRO_AHEAD[5] = { 0.5f, 0.25f, 0.75f, 0.f, 1.f };
    constexpr float MACRO_NUDGE[4] = { 0.f, 0.5f, 0.25f, 0.75f };

    int macroNow(PlayLayer* layer);
    void autoplayDied(PlayLayer* layer) {
        if (layer->m_isPracticeMode || (autoplay.userTouched && autoplay.macro.empty())) {
            return;
        }
        // test 70: with a macro, the macro stays. Dying twice at the same spot in it: it's played up
        // to 0.5 s before there, and the route plans the rest
        if (!autoplay.macro.empty()) {
            int reached = macroNow(layer);
            if (autoplay.macroFixCount > 0) {
                if (autoplay.macroLdmMismatch) {
                    say("autoplay: (the macro's Low Detail Mode isn't yours: set LDM the way the macro was made, it's likely why it died)");
                }
                say("autoplay: position records used {} times this attempt (most {:.2f} units){}", autoplay.macroFixCount, autoplay.macroFixMax,
                    autoplay.macroFixSkipped ? fmt::format(", {} left out (they'd have put you inside a block or spike)", autoplay.macroFixSkipped) : "");
                autoplay.macroFixCount = 0;
                autoplay.macroFixMax = 0.f;
                autoplay.macroFixSkipped = 0;
            }
            // alpha.9: an attempt the macro joined partway (it finished downloading mid-attempt) says
            // nothing about it (Grief: the swapped try started at x 149, died at once, and lost to the other)
            if (autoplay.macroMidStart) {
                autoplay.macroMidStart = false;
                say("autoplay: the macro started partway into that attempt: it doesn't count, it plays from the start now");
                return;
            }
            // test 79: first find the step the macro lines up on: each shift gets an attempt
            if (!autoplay.macroTuned && (!autoplay.macroByX || autoplay.macroForceX) && reached < autoplay.macroEnd && !autoplay.macroTrials.empty()) {
                int raw = reached - autoplay.macroAutoOffset;
                int n = static_cast<int>(autoplay.macroTrials.size());
                autoplay.macroTrialReach[autoplay.macroTry] = raw;
                say("autoplay: the macro shifted {:+d} step(s){} got to step {}", autoplay.macroAutoOffset, autoplay.macroSwap ? ", players swapped," : "", raw);
                if (autoplay.macroTry + 1 < n) {
                    ++autoplay.macroTry;
                    autoplay.macroAutoOffset = autoplay.macroTrials[autoplay.macroTry].first;
                    macroSetSwap(autoplay.macroTrials[autoplay.macroTry].second);
                    say("autoplay: trying the macro shifted {:+d} step(s){}", autoplay.macroAutoOffset, autoplay.macroSwap ? ", players swapped" : "");
                    return;
                }
                int best = 0;
                for (int i = 1; i < n; ++i) {
                    if (autoplay.macroTrialReach[i] > autoplay.macroTrialReach[best]) {
                        best = i;
                    }
                }
                autoplay.macroTuned = true;
                autoplay.macroAutoOffset = autoplay.macroTrials[best].first;
                macroSetSwap(autoplay.macroTrials[best].second);
                say("autoplay: the macro goes furthest shifted {:+d} step(s){} (to step {}): it's played that way", autoplay.macroAutoOffset,
                    autoplay.macroSwap ? ", players swapped" : "", autoplay.macroTrialReach[best]);
                // test 81: remembered for this macro, so the next session doesn't try them all again
                if (layer->m_level) {
                    Mod::get()->setSavedValue(fmt::format("macro-shift-{}", layer->m_level->m_levelID.value()),
                        fmt::format("{}{}{}|{}", autoplay.macroAutoOffset, autoplay.macroSwap ? "s" : "", autoplay.macroForceX ? "" : "t", autoplay.fromMacro));
                }
                autoplay.macroDeaths.clear();
                autoplay.macroDeaths.push_back(autoplay.macroTrialReach[best] + autoplay.macroAutoOffset);
                return;
            }
            if (reached < autoplay.macroUntil + st(60)) {
                autoplay.macroDeaths.push_back(reached);
                int here = 0;
                for (int d : autoplay.macroDeaths) {
                    if (std::abs(d - reached) < st(30)) {
                        ++here;
                    }
                }
                // v3.1.1: the brain's run dying twice at one spot here: it's reported (runs that fail go
                // last) and the brain's next best run is played
                if (autoplay.macroIsBrain && here >= 2 && !autoplay.brainKey.empty() && layer->m_level) {
                    say("autoplay: the global brain's run died twice at step {} here: it's reported, asking the brain for its next best run", reached);
                    brainResult(false);
                    autoplay.brainSkip.push_back(autoplay.brainKey);
                    {
                        std::string list;
                        for (auto const& k : autoplay.brainSkip) {
                            list += (list.empty() ? "" : ",") + k;
                        }
                        Mod::get()->setSavedValue(fmt::format("brain-skip-{}", layer->m_level->m_levelID.value()), list);
                    }
                    autoplay.brainKey.clear();
                    autoplay.macro.clear();
                    autoplay.fromMacro.clear();
                    autoplay.macroIsBrain = false;
                    autoplay.macroDeaths.clear();
                    brainFetch(layer->m_level->m_levelID.value(), levelFingerprint(layer->m_level));
                    return;
                }
                // test 77: a downloaded macro dying twice in its first 5%: it doesn't work here (an
                // older GD, or a broken one): the next best one is downloaded
                auto* lvl = layer->m_level;
                int lid = lvl ? lvl->m_levelID.value() : 0;
                auto src = lid > 0 ? Mod::get()->getSavedValue<std::string>(fmt::format("macro-src-{}", lid), "") : std::string();
                auto nl = src.find('\n');
                bool fromSite = !autoplay.macroUrl.empty() || (nl != std::string::npos && autoplay.fromMacro == src.substr(nl + 1));
                if (!autoplay.macroUrl.empty()) {
                    src = autoplay.macroUrl + "\n" + autoplay.fromMacro;  // v3.1.1: known even after its file is gone
                    nl = src.find('\n');
                }
                // (one downloaded by tests 69-76 has no record of where it's from: it's downloaded again)
                bool oldDownload = src.empty() && lid > 0 && autoplay.fromMacro.rfind(std::to_string(lid) + ".", 0) == 0;
                if (here >= 2 && reached < autoplay.macroEnd / 20 && (fromSite || oldDownload) && !autoplay.macroForceX) {
                    if (fromSite) {
                        auto key = fmt::format("macro-bad2-{}", lid);
                        auto badList = Mod::get()->getSavedValue<std::string>(key, "");
                        Mod::get()->setSavedValue(key, badList.empty() ? src.substr(0, nl) : badList + "|" + src.substr(0, nl));
                    }
                    Mod::get()->setSavedValue(fmt::format("macro-src-{}", lid), std::string());
                                (void)asp::fs::remove(macroDir() / fmt::format("{}.gdr", lid));
                    (void)asp::fs::remove(macroDir() / fmt::format("{}.gdr.json", lid));
                    say("autoplay: the macro {} died twice at step {} ({:.0f}% into it): it's dropped, looking for another one", autoplay.fromMacro, reached,
                        100.0 * reached / std::max(1, autoplay.macroEnd));
                    autoplay.macro.clear();
                    autoplay.fromMacro.clear();
                    onlineMacroTried.erase(lid);
                    fetchOnlineMacro(lid);
                    return;
                }
                // v3.1.1: a downloaded macro still dying at one spot after the guard and autoplay's own planning
                // there (4 deaths): the next Hyperbolus macro is tried; the best one so far is kept aside
                // and comes back if no other gets further
                // alpha.11: a position-played macro dying at one spot again: each press timing gets a try
                // first (Grief: 4 deaths at 36.1%, 0.3 units off the bot's path), then the best is kept
                // alpha.13: no: a timing for the whole level broke the start (0.25: dead at 0.6%). At the spot
                // only, you're moved along the bot's own path by part of a step, so the game checks hits at
                // other points of it (Grief 36.1%: you were on the bot's path, 0.3 units off, and still hit
                // the spike between the points it was checked at)
                if (autoplay.macroForceX && here >= 2 && layer->m_player1) {
                    int dxAt = static_cast<int>(layer->m_player1->getPositionX());
                    int key = dxAt;
                    for (auto const& [k, v] : autoplay.macroNudges) {
                        if (std::abs(k - dxAt) <= 12) {
                            key = k;
                        }
                    }
                    int& n = autoplay.macroNudges[key];
                    if (n < 3) {
                        ++n;
                        autoplay.macroDeaths.pop_back();
                        say("autoplay: the macro died at x {} again: just before it you're moved {:.2f} of a step along the bot's path (try {} of 3)",
                            key, MACRO_NUDGE[n], n);
                        return;
                    }
                }
                if (false) {
                    auto& rs = autoplay.macroAheadReach;
                    rs[autoplay.macroAheadTry] = std::max(rs[autoplay.macroAheadTry], reached);
                    if (autoplay.macroAheadTry < 4) {
                        ++autoplay.macroAheadTry;
                        autoplay.macroDeaths.pop_back();
                        say("autoplay: the macro died at step {} again: its inputs go in {:.2f} of a step ahead now (was {:.2f})", reached,
                            MACRO_AHEAD[autoplay.macroAheadTry], MACRO_AHEAD[autoplay.macroAheadTry - 1]);
                        return;
                    }
                    int best = 0;
                    for (int i = 1; i < 5; ++i) {
                        if (rs[i] > rs[best]) {
                            best = i;
                        }
                    }
                    autoplay.macroAheadTry = 5 + best;  // done: played with the best from now on
                    say("autoplay: every press timing tried: {:.2f} of a step ahead went furthest (to step {})", MACRO_AHEAD[best], rs[best]);
                }
                bool finalPick = lid > 0 && Mod::get()->getSavedValue<bool>(fmt::format("macro-final-{}", lid), false);
                // alpha.28: an xdBot macro played like xdBot plays the same every time: dying twice at one
                // spot, it won't get past it: the next one is tried
                if ((here >= 4 || (autoplay.macroXd && here >= 2)) && fromSite && !finalPick) {
                    macroKeepBest(lid, reached, src);
                    auto key = fmt::format("macro-bad2-{}", lid);
                    auto badList = Mod::get()->getSavedValue<std::string>(key, "");
                    Mod::get()->setSavedValue(key, badList.empty() ? src.substr(0, nl) : badList + "|" + src.substr(0, nl));
                    Mod::get()->setSavedValue(fmt::format("macro-src-{}", lid), std::string());
                                (void)asp::fs::remove(macroDir() / fmt::format("{}.gdr", lid));
                    (void)asp::fs::remove(macroDir() / fmt::format("{}.gdr.json", lid));
                    say("autoplay: the macro keeps dying at step {} ({:.0f}% into it): trying another Hyperbolus macro (this one is kept in case it's the best)",
                        reached, 100.0 * reached / std::max(1, autoplay.macroEnd));
                    autoplay.macro.clear();
                    autoplay.fromMacro.clear();
                    onlineMacroTried.erase(lid);
                    fetchOnlineMacro(lid);
                    return;
                }
                if (here >= 2 && autoplay.macroTwoPlayer) {
                    say("autoplay: the macro died at step {} again (2-player level: autoplay can't plan player 2, it plays the macro again)", reached);
                }
                else if (false && here >= 2 && autoplay.macroXd && autoplay.xdFrameTry < 3) {
                    // alpha.27: the game's FPS while it plays: the one found first, then 60 and 240 FPS
                    static constexpr int ORDER[3] = { 0, 4, 1 };
                    auto& rs = autoplay.xdFrameReach;
                    rs[autoplay.xdFrameTry] = std::max(rs[autoplay.xdFrameTry], reached);
                    int first = autoplay.xdFrameTry == 0 ? autoplay.xdFrameSteps : -1;
                    (void)first;
                    while (++autoplay.xdFrameTry < 3) {
                        int c = ORDER[autoplay.xdFrameTry];
                        if (c != autoplay.xdFrameSteps) {
                            autoplay.xdFrameSteps = c;
                            autoplay.macroDeaths.pop_back();
                            say("autoplay: the xdBot macro died at step {} again: trying it with the game at {} FPS (moving objects follow the game's frames)", reached,
                                240 / c);
                            return;
                        }
                    }
                    say("autoplay: the xdBot macro died at step {} with every FPS tried: it's played as it is, the next macro is tried after 4 deaths here", reached);
                }
                else if (here >= 2 && (autoplay.macroXd || (autoplay.macroIsBrain && !autoplay.macroFixes.empty()))) {
                    say("autoplay: the xdBot macro died at step {} again: it's played as it is (no planning mixed in), the next macro is tried after 4 deaths here", reached);
                }
                else if (here >= 2) {
                    // test 75 (like Nova): autoplay plans a stretch around it, the macro plays on after it
                    bool grown = false;
                    for (auto& g : autoplay.macroGaps) {
                        if (reached >= g.first - st(60) && reached < g.second + st(60)) {
                            g.first = std::max(0, std::min(g.first, reached - st(180)));
                            g.second = std::max(g.second + st(120), reached + st(240));
                            grown = true;
                            say("autoplay: died in the stretch it plans itself (step {}): it's now steps {}-{}", reached, g.first, g.second);
                        }
                    }
                    if (!grown) {
                        // test 82: from 1.5 s before (0.5 s was too little time to see the death coming)
                        autoplay.macroGaps.push_back({ std::max(0, reached - st(360)), reached + st(240) });
                        say("autoplay: the macro died at step {} again: autoplay plans steps {}-{}, the macro plays the rest", reached,
                            std::max(0, reached - st(360)), reached + st(240));
                    }
                }
                else {
                    say("autoplay: the macro died at step {} ({:.0f}% of it), it plays it again", reached,
                        100.0 * reached / std::max(1, autoplay.macroEnd));
                }
            }
            return;
        }
        int reached = autoplay.attemptTick;
        if (autoplay.knowsWholeLevel && reached < autoplay.knownUntil) {
            // the saved run didn't play the same this time: learn from here like any other death
            autoplay.knowsWholeLevel = false;
        }
        // v3.0 test 24: deaths near this one in this session (test 23 counted only deaths in a row
        // at the same spot, so dying somewhere else once reset it and it went back and forth)
        autoplay.deathTicks.push_back(reached);
        int here = 0;
        for (int d : autoplay.deathTicks) {
            if (std::abs(d - reached) < st(30)) {
                ++here;
            }
        }
        autoplay.sameDeaths = here - 1;
        autoplay.lastDeath = reached;
        // v3.0 test 17: the last flip before the crash isn't made there again, so the next attempt
        // takes a different route instead of repeating the same one
        for (auto it = autoplay.attemptFlips.rbegin(); it != autoplay.attemptFlips.rend(); ++it) {
            if (it->first >= autoplay.knownUntil) {
                autoplay.banned.insert(it->first);
                break;
            }
        }
        // v3.0 test 51: the best attempt so far is what gets replayed (an attempt that dies sooner
        // doesn't replace it), up to 0.5 s before where it ended; each death there frees 1 s more
        // (at most 6). Test 43 kept 3 s for the search, and the search came out differently every
        // time: a route that had worked wasn't followed again and it died sooner.
        if (reached > autoplay.bestReached) {
            autoplay.bestReached = reached;
            autoplay.bestFlips = autoplay.attemptFlips;
            autoplay.bestTrail = autoplay.attemptTrail;
        }
        int atBest = 0;
        for (int d : autoplay.deathTicks) {
            if (std::abs(d - autoplay.bestReached) < st(45)) {
                ++atBest;
            }
        }
        // v3.0 test 59: a second death there doesn't throw 1 s of the best run away any more (it went
        // from replaying up to tick 322 to only up to 82, and died sooner): the first 3 deaths keep
        // it up to 0.5 s before; after that, 0.25 s more each time
        int keepUntil = std::max(0, autoplay.bestReached - st(120) - std::min(std::max(atBest - 3, 0), 16) * st(60));
        autoplay.knownUntil = keepUntil;
        autoplay.known.clear();
        for (auto const& f : autoplay.bestFlips) {
            if (f.first < keepUntil) {
                autoplay.known.push_back(f);
            }
        }
        autoplay.knownTrail.clear();
        for (size_t i = 0; i < autoplay.bestTrail.size() && static_cast<int>(i) * trailEvery() < keepUntil; ++i) {
            autoplay.knownTrail.push_back(autoplay.bestTrail[i]);
        }
        say("autoplay replays its best attempt ({} ticks) up to tick {} ({} inputs)", autoplay.bestReached, keepUntil, autoplay.known.size());
        drawTrail();
        saveAutoplay();
    }

    // v3.0 test 24: a run to the end: the whole level is known and saved
    void autoplayFinished(PlayLayer* layer) {
        if (!autoplay.active || autoplay.layer != layer || layer->m_isPracticeMode || autoplay.userTouched) {
            return;
        }
        autoplay.known = autoplay.attemptFlips;
        autoplay.knownTrail = autoplay.attemptTrail;
        autoplay.knownUntil = autoplay.attemptTick + st(240);
        autoplay.knowsWholeLevel = true;
        saveAutoplay();
        drawTrail();
        say("autoplay finished the level: the whole run is saved, it plays it the same from the first attempt next time");
        if (!layer->m_startPosObject) {
            if (autoplay.macroIsBrain) {
                brainResult(true);  // v3.1.1: the brain's run finished here: it ranks higher
            }
            brainUpload(layer);  // test 90
        }
        if (autoplay.generating) {
            endGenerating("reached the end");
            autoplay.needRestart = true;  // now the run you see, along the trail
        }
    }

    // ===== v3.0 test 27: the route =====
    // A route is planned from where you are toward the end of the level (up to 10 s ahead), a bit
    // more every tick. Hidden-player states are saved along it every 0.2 s, so it grows from its
    // end (not from you every time). Where it dies, an input is tried one tick earlier at a time
    // (latest first), and the middle of the window that works is kept. Nothing works: the last
    // input is taken back and it looks before it (up to 8 times). You're checked against the
    // route every tick; off it, it plans again from where you are.
    struct RoutePoint {
        int tick;  // the state at the start of this tick (before its inputs)
        PlayerObject* snap;
        bool held;
        bool hasBounds = false;  // test 50: the corridor the ghost was in there
        float lo = 0.f, hi = 0.f;
    };
    struct RouteGroup {
        int first;
        int last;
    };
    struct Route {
        bool active = false;
        int origin = 0;
        bool originHeld = false;
        std::vector<int> flips;  // absolute ticks the button flips at, ascending
        std::vector<RouteGroup> groups;
        std::vector<RoutePoint> cps;
        std::vector<CCPoint> pos;  // pos[k]: where the route is after tick posBase + k
        int posBase = 0;
        int end = 0;  // the route is planned up to the start of this tick
        bool sprinting = false;
        int death = 0;
        int cand = 0;
        int lower = 0;
        int variant = 0;
        int windowHi = -1;
        int windowVariant = 0;
        int bestT = -1;  // test 29: the input that got furthest so far in this search
        int bestV = 0;
        int bestEnd = 0;
        int sprintTests = 0;  // test 41: what the search did, for the "stuck" report
        int orbTries = 0;
        int orbBest = 0;
        int lowest = INT_MAX;
        int orbT = -1;  // test 38: an input whose path reaches an orb the route hadn't touched
        int orbV = 0;
        int orbEnd = 0;
        int takebacks = 0;
        int frontier = 0;
        std::set<int> bannedFirst;
        bool stuck = false;
        int stuckAt = 0;
        int drawnAt = -1000;
        bool changed = false;
        bool fine = false;  // test 28: the search goes a few ticks at a time first, then tick by tick
        int candStart = 0;
        int lastRecheck = -1000;
        int lastAnchor = -100000;  // test 56
        int recheckFails = 0;  // test 33: re-checks in a row that died sooner than the route
        int beforeLimit = INT_MAX;  // test 32: after a take-back, the next search looks before it
        int bandOffUntil = INT_MIN;  // test 45: the band is off for tests starting before this tick
        bool afterTakeback = false;  // test 37: the next working timing is taken as it is (latest first)
        std::vector<int> orbFirst;  // test 35: clicks in the middle of the orbs passed before the death, tried first
        std::vector<std::pair<int, int>> orbRanges;  // test 39: when the route touches orbs (first, last tick)
        std::string why;
    };
    Route route;
    double routeSimMs = 0.0;  // test 28: what the route's tests cost (shown at a death)
    int routeSimCount = 0;
    int routeReports = 0;
    int routeDrifts = 0;
    int routeRechecks = 0;
    std::map<int, int> routeStuckSpots;
    void routeCountersReset() {
        routeStuckSpots.clear();
        buf.portalLogs = 0;
        routeReports = 0;
        routeDrifts = 0;
        routeRechecks = 0;
        routeSimMs = 0.0;
        routeSimCount = 0;
        buf.offscreenAdded = 0;
        buf.offscreenFallback = 0;
    }
    constexpr int SNAP_MAX = 48;
    std::vector<PlayerObject*> snapFree;
    std::vector<PlayerObject*> snapAll;
    CCLayer* snapLayer = nullptr;
    PlayLayer* snapOwner = nullptr;

    // the saved states are hidden players of their own, made once per level when autoplay starts
    // test 57: the pathfinder's own pool of saved states
    constexpr int PF_SNAPS = 64;
    std::vector<PlayerObject*> pfFree;
    // test 64: the step check (your state at the start of a tick, played one tick by the ghost)
    struct StepCheck {
        PlayerObject* snap = nullptr;
        int tick = -1;
        bool held = false;
        bool want = false;
        bool hasB = false;
        float lo = 0.f, hi = 0.f;
        int steps = 0;
        int off = 0;
        int logged = 0;
        float maxD = 0.f;
        CCPoint maxAt {};
        int lastSummary = 0;
    };
    StepCheck stepChk;
    void makeSnaps(PlayLayer* layer) {
        if (snapOwner != layer) {
            stepChk = {};
            pfFree.clear();
            snapFree.clear();  // another level's: let go of in onQuit (or left, see dropSnaps)
            snapAll.clear();
            snapLayer = nullptr;
            snapOwner = layer;
        }
        if (!snapLayer) {
            snapLayer = CCLayer::create();
            snapLayer->retain();
        }
        while (snapAll.size() < static_cast<size_t>(SNAP_MAX + PF_SNAPS)) {
            auto* s = PlayerObject::create(1, 1, layer, snapLayer, true);
            s->retain();
            s->setVisible(false);
            snapLayer->addChild(s);
            snapAll.push_back(s);
            if (snapFree.size() < static_cast<size_t>(SNAP_MAX)) {
                snapFree.push_back(s);
            }
            else {
                pfFree.push_back(s);
            }
        }
        if (!stepChk.snap && !pfFree.empty()) {
            stepChk.snap = pfFree.back();
            pfFree.pop_back();
        }
    }

    void dropSnaps(bool release) {
#ifdef GEODE_IS_ANDROID
        release = false;  // like the ghosts (v2.87): never deleted while a level closes on Android
#endif
        if (release) {
            for (auto* s : snapAll) {
                s->removeFromParentAndCleanup(true);
                s->release();
            }
            if (snapLayer) {
                snapLayer->removeAllChildrenWithCleanup(true);
                snapLayer->release();
            }
        }
        snapAll.clear();
        snapFree.clear();
        pfFree.clear();
        stepChk = {};
        snapLayer = nullptr;
        snapOwner = nullptr;
    }

    // test 57: the pathfinder's own saved states (kept apart from the route's)
    bool pfActive = false;
    int pfStepLen = 0;
    PlayerObject* pfOut = nullptr;
    bool pfOutHeld = false;
    bool pfOutB = false;
    float pfOutLo = 0.f, pfOutHi = 0.f;

    void pfSink(int rel, PlayerObject* ghost, bool held) {
        if (rel != pfStepLen || pfOut || pfFree.empty()) {
            return;
        }
        pfOut = pfFree.back();
        pfFree.pop_back();
        copyState(pfOut, ghost);
        pfOutHeld = held;
        pfOutB = buf.gBounds;
        pfOutLo = buf.gBoundLo;
        pfOutHi = buf.gBoundHi;
    }

    PlayerObject* takeSnap() {
        if (snapFree.empty()) {
            return nullptr;
        }
        auto* s = snapFree.back();
        snapFree.pop_back();
        return s;
    }

    void beamReset();
    void pfReset();
    void routeReset() {
        for (auto& c : route.cps) {
            snapFree.push_back(c.snap);
        }
        route = {};
        beamReset();
        pfReset();
    }

    void routeKeepCps(int upTo) {
        // the saved states after `upTo` belong to a route that changed there
        while (route.cps.size() > 1 && route.cps.back().tick > upTo) {
            snapFree.push_back(route.cps.back().snap);
            route.cps.pop_back();
        }
        int keep = std::max(0, route.cps.back().tick - route.posBase);
        if (static_cast<int>(route.pos.size()) > keep) {
            route.pos.resize(keep);
        }
        route.end = route.cps.back().tick;
        route.changed = true;
    }

    std::vector<CCPoint> routeRec;
    std::vector<RoutePoint> routeNewCps;
    int routeSimStart = 0;

    void routeCpSink(int rel, PlayerObject* ghost, bool held) {
        if (route.cps.size() + routeNewCps.size() >= static_cast<size_t>(SNAP_MAX) - 2) {
            return;
        }
        auto* s = takeSnap();
        if (!s) {
            return;
        }
        copyState(s, ghost);
        routeNewCps.push_back({ routeSimStart + rel, s, held, buf.gBounds, buf.gBoundLo, buf.gBoundHi });
    }

    int routeCpEvery() {
        return st(48);
    }

    // the route's hidden player from saved state `from`, with `flips`, for `length` ticks: how many it lives
    int routeSim(PlayLayer* layer, PlayerObject* p1, RoutePoint const& from, std::vector<int> const& flips, int length, bool record) {
        std::vector<int> rel;
        for (int t : flips) {
            if (t >= from.tick) {
                rel.push_back(t - from.tick);
            }
        }
        float savedStep = buf.firstStep;
        bool orbClick = buf.orbClick, orbAfter = buf.orbAfterFirst, portals = buf.portalPredict;
        buf.firstStep = 1.f;
        buf.fullHorizon = true;
        buf.simFrom = from.snap;
        buf.simFromHeld = from.held;
        buf.simFromBounds = from.hasBounds;
        buf.simFromLo = from.lo;
        buf.simFromHi = from.hi;
        buf.simOffset = from.tick - tickCount;
        buf.crossPos = &route.pos;
        buf.crossBase = route.posBase - tickCount;
        buf.offscreenFill = true;
        buf.orbClick = false;
        buf.orbAfterFirst = false;
        buf.portalPredict = true;
        buf.orbTouches.clear();
        buf.orbTouchLast.clear();
        buf.plan = &rel;
        buf.skipPress = true;
        routeRec.clear();
        routeNewCps.clear();
        routeSimStart = from.tick;
        if (record) {
            buf.recordPath = &routeRec;
            if (from.snap) {
                buf.cpEvery = pfActive ? pfStepLen : routeCpEvery();
                buf.cpSink = pfActive ? &pfSink : &routeCpSink;
            }
        }
        buf.yBand = from.snap && (from.snap->m_isDart || from.snap->m_isShip) && from.tick > route.bandOffUntil;
        if (buf.yBand) {
            buf.yBandCenter = from.snap->getPositionY();
            buf.yBandHalf = 75.f;
        }
        SimEnd end;
        auto simStart = std::chrono::steady_clock::now();
        int lived = simulate(layer, p1, nullptr, false, 0, true, length, -1, length, &end);
        routeSimMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - simStart).count();
        buf.yBand = false;
        ++routeSimCount;
        buf.recordPath = nullptr;
        buf.cpEvery = 0;
        buf.cpSink = nullptr;
        buf.skipPress = false;
        buf.plan = nullptr;
        buf.simFrom = nullptr;
        buf.crossPos = nullptr;
        buf.offscreenFill = false;
        buf.orbClick = orbClick;
        buf.orbAfterFirst = orbAfter;
        buf.portalPredict = portals;
        buf.fullHorizon = false;
        buf.firstStep = savedStep;
        ++autoplay.sims;
        return lived;
    }

    bool routeHeldAt(int t) {
        // the button just before tick t's own flips
        bool held = route.originHeld;
        for (int f : route.flips) {
            if (f >= t) {
                break;
            }
            held = !held;
        }
        return held;
    }

    RoutePoint const& routeCpAtOrBefore(int t) {
        size_t i = route.cps.size();
        while (i > 1 && route.cps[i - 1].tick > t) {
            --i;
        }
        return route.cps[i - 1];
    }

    void routeStart(PlayLayer* layer, PlayerObject* p1) {
        routeReset();
        auto* s = takeSnap();
        if (!s) {
            return;
        }
        copyState(s, p1);
        route.active = true;
        route.origin = tickCount;
        route.originHeld = buf.appliedInput;
        RoutePoint cp0 { tickCount, s, buf.appliedInput };
        realBounds(layer, p1, cp0.hasBounds, cp0.lo, cp0.hi);
        route.cps.push_back(cp0);
        route.posBase = tickCount;
        route.end = tickCount;
        route.frontier = tickCount;
        route.changed = true;
    }

    // v3.0 test 34: where the route got stuck (by level x, 60 units a slot) and how often. Kept for
    // the level while autoplay is on: each time it's stuck at the same spot again, the next search
    // there goes deeper (more take-backs, further back), so attempts make progress instead of
    // getting stuck the same way every time

    float routeXAt(int tick) {
        int k = tick - route.posBase - 1;
        if (k >= 0 && k < static_cast<int>(route.pos.size())) {
            return route.pos[k].x;
        }
        return route.pos.empty() ? 0.f : route.pos.back().x;
    }

    int routeStuckHere(int tick) {
        int slot = static_cast<int>(routeXAt(tick) / 60.f);
        int n = 0;
        for (int d = -1; d <= 1; ++d) {
            auto it = routeStuckSpots.find(slot + d);
            if (it != routeStuckSpots.end()) {
                n = std::max(n, it->second);
            }
        }
        return std::min(n, 6);
    }

    void routeStuck(PlayLayer* layer, std::string why) {
        ++routeStuckSpots[static_cast<int>(routeXAt(route.death) / 60.f)];
        route.sprinting = false;
        route.stuck = true;
        route.stuckAt = route.death;
        route.why = why;
        autoplay.killer = "route: " + why;
        if (routeReports < 16) {
            ++routeReports;
            say("route stuck {:.1f} s ahead: {}", (route.death - tickCount) / static_cast<double>(st(240)), why);
            // v3.0 test 41: what it was doing there, to see which move it never tries
            int k = route.death - route.posBase - 1;
            CCPoint at = k >= 0 && k < static_cast<int>(route.pos.size()) ? route.pos[k] : CCPoint {};
            auto const& cp = routeCpAtOrBefore(route.death);
            char const* mode = cp.snap->m_isShip ? "ship" : cp.snap->m_isDart ? "wave" : cp.snap->m_isBall ? "ball" : cp.snap->m_isBird ? "UFO"
                : cp.snap->m_isRobot ? "robot" : cp.snap->m_isSpider ? "spider" : cp.snap->m_isSwing ? "swing" : "cube";
            int orbsNear = 0;
            std::string orbList;
            int b = static_cast<int>(std::floor(at.x / 64.f));
            for (int kk = b - 8; kk <= b + 2; ++kk) {
                auto it = buf.objIndex.find(kk);
                if (it == buf.objIndex.end()) {
                    continue;
                }
                for (auto* o : it->second) {
                    if (typeinfo_cast<RingObject*>(o) && o->m_positionX > at.x - 500.f && o->m_positionX < at.x + 120.f) {
                        ++orbsNear;
                        if (orbsNear <= 6) {
                            orbList += fmt::format(" {}@{:.0f},{:.0f}", o->m_objectID, o->m_positionX, o->m_positionY);
                        }
                    }
                }
            }
            say("  stuck detail: dies at x {:.0f} y {:.0f} as {} (button {} before it); searched back to {:.2f} s before, {} tests; "
                "furthest any input got: {} ticks past it; orbs near (id@x,y): {}{}; touched on the way: {}; orb clicks tried {}, best {} ticks past",
                at.x, at.y, mode, routeHeldAt(route.death) ? "held" : "let go",
                route.lowest == INT_MAX ? 0.0 : (route.death - route.lowest) / static_cast<double>(st(240)), route.sprintTests,
                route.bestEnd - route.death, orbsNear, orbList, route.orbRanges.size(), route.orbTries, route.orbBest);
        }
    }

    void routeBeginSprint(int death) {
        route.sprinting = true;
        route.death = death;
        int lastFlip = route.flips.empty() ? -1000000 : route.flips.back();
        // in ship the new input keeps its distance from the last one (the click limit)
        int gap = routeCpAtOrBefore(death).snap->m_isShip ? shipFlipGap(routeStuckHere(death)) : 1;
        route.lower = std::max({ death - st(240 + 60 * routeStuckHere(death)), lastFlip + gap, tickCount + 1, route.cps.front().tick });
        // v3.0 test 32: right after a take-back, only inputs BEFORE the one taken back: test 31 put
        // nearly the same input back a tick or two off (a wave turn at the same peak, 8 times over)
        route.cand = std::min(death - 1, route.beforeLimit - st(2));
        route.beforeLimit = INT_MAX;
        route.candStart = route.cand;
        route.variant = 0;
        route.windowHi = -1;
        route.fine = false;
        route.bestT = -1;
        route.bestEnd = death;
        route.orbT = -1;
        route.orbEnd = 0;
        route.sprintTests = 0;
        route.orbTries = 0;
        route.orbBest = 0;
        route.lowest = INT_MAX;
        route.orbFirst.clear();
        route.orbRanges.clear();
    }

    // v3.0 test 39: a click while touching an orb only has to get a little past the death: in an
    // orb chain each click only lives until the next orb (which gets its own search), so the 0.5 s
    // rule never let one through (60% of Stereo Madness)
    int routeNeeded(int t) {
        for (auto const& [a, b] : route.orbRanges) {
            if (t >= a - st(2) && t <= b) {
                return st(30);
            }
        }
        return st(120);
    }

    int routeCoarseStep(int t) {
        auto const& cp = routeCpAtOrBefore(t);
        return (cp.snap->m_isDart || cp.snap->m_isShip) ? st(2) : st(3);
    }

    // a flip group at t: variant 0 outside wave / ship while let go is a tap, otherwise a flip
    std::vector<int> routeWith(int t, bool tap) {
        std::vector<int> f = route.flips;
        f.push_back(t);
        if (tap) {
            f.push_back(t + st(3));
        }
        return f;
    }

    // v3.0 test 55: still holding outside wave / ship: an orb or a jump needs a new click (let go,
    // press again a tick later, let go after 4). The route only ever let go there, so an orb reached
    // while holding was never clicked (Aquamarine 33.5%: "orb clicks tried 0", button held).
    bool routeReclickMode(int t) {
        auto const& cp = routeCpAtOrBefore(t);
        bool holdMode = cp.snap->m_isDart || cp.snap->m_isShip;
        return !holdMode && routeHeldAt(t);
    }

    std::vector<int> routeReclick(int t) {
        std::vector<int> f = route.flips;
        f.push_back(t);
        f.push_back(t + 1);
        f.push_back(t + 1 + st(3));
        return f;
    }

    bool routeTapMode(int t) {
        auto const& cp = routeCpAtOrBefore(t);
        bool holdMode = cp.snap->m_isDart || cp.snap->m_isShip;
        return !holdMode && !routeHeldAt(t);
    }

    void routeAccept(PlayLayer* layer, PlayerObject* p1, int hi, int lo, int variant) {
        int t = (hi + lo) / 2;  // the middle of the timings that work: room on both sides
        bool tapMode = routeTapMode(t);
        bool tap = variant == 0 && tapMode;
        if (variant == 1 && routeReclickMode(t)) {
            route.flips.push_back(t);
            route.flips.push_back(t + 1);
            route.flips.push_back(t + 1 + st(3));
            route.groups.push_back({ t, t + 1 + st(3) });
            route.sprinting = false;
            route.afterTakeback = false;
            routeKeepCps(t);
            return;
        }
        route.flips.push_back(t);
        int last = t;
        if (tap) {
            last = t + st(3);
            route.flips.push_back(last);
        }
        else if (tapMode) {
            // v3.0 test 37: a held press outside wave / ship (it jumps again on every landing while
            // held, and nothing ever let go: the cube hopped along flat ground for no reason). Let go
            // at the first of these that still gets as far as holding does.
            auto const& cp = routeCpAtOrBefore(t);
            int length = route.death - cp.tick + st(120);
            int held = routeSim(layer, p1, cp, route.flips, length, false);
            for (int r : { st(10), st(20), st(35), st(60) }) {
                auto f = route.flips;
                f.push_back(t + r);
                if (routeSim(layer, p1, cp, f, length, false) >= std::min(held, length)) {
                    last = t + r;
                    route.flips.push_back(last);
                    break;
                }
            }
        }
        route.groups.push_back({ t, last });
        route.sprinting = false;
        route.afterTakeback = false;
        routeKeepCps(t);
    }

    // ===== v3.0 test 42: the beam search for spots the route is stuck at =====
    // Taking inputs back one at a time can't find a way that needs a different COMBINATION of
    // inputs a few seconds earlier (Stereo Madness 60%: 20 take-backs, same spike every time). From
    // the saved state ~3 s before the death, many input lists are tried side by side: each round
    // every list gets one more input (every 4 ticks after its last one), and the 12 that get
    // furthest (kept varied) go on. A list that gets well past the death becomes the route.
    struct BeamItem {
        std::vector<int> flips;  // absolute ticks (the route's earlier flips included)
        int last;                // the last input's tick (new inputs go after it)
        int end;                 // how far it gets (absolute tick)
    };
    struct Beam {
        bool active = false;
        RoutePoint start {};
        int death = 0;
        int target = 0;
        int depth = 0;
        std::vector<BeamItem> items;
        std::vector<BeamItem> next;
        size_t item = 0;
        int cand = 0;
        int variant = 0;
        int tests = 0;
        int triedFor = INT_MIN;  // the death it last ran for (one run per stuck spot per route)
    };
    Beam beam;
    void beamReset() {
        beam = {};
    }

    bool beamHeldAt(std::vector<int> const& flips, int t) {
        bool held = route.originHeld;
        for (int f : flips) {
            if (f >= t) {
                break;
            }
            held = !held;
        }
        return held;
    }

    // returns true if it started
    bool beamStart(PlayLayer* layer, PlayerObject* p1) {
        if (route.cps.empty() || std::abs(beam.triedFor - route.death) < st(30)) {
            return false;
        }
        beam = {};
        beam.triedFor = route.death;
        beam.death = route.death;
        beam.target = route.death + st(150);  // test 44: shorter tests (was 1 s past the death)
        beam.start = routeCpAtOrBefore(std::max(route.death - st(720), tickCount + 1));
        std::vector<int> base;
        for (int f : route.flips) {
            if (f < beam.start.tick) {
                base.push_back(f);
            }
        }
        int lived = routeSim(layer, p1, beam.start, base, beam.target - beam.start.tick, false);
        int last = std::max(beam.start.tick, tickCount + 1) - st(3);
        beam.items.push_back({ base, last, beam.start.tick + lived });
        beam.cand = last + st(3);
        beam.active = true;
        say("route: stuck {:.1f} s ahead, trying combinations of inputs from {:.1f} s before it", (route.death - tickCount) / static_cast<double>(st(240)),
            (route.death - beam.start.tick) / static_cast<double>(st(240)));
        return true;
    }

    void beamFinish(PlayLayer* layer, BeamItem const& win) {
        // the winning list becomes the route from the beam's start on
        route.flips = win.flips;
        route.groups.erase(std::remove_if(route.groups.begin(), route.groups.end(), [&](RouteGroup const& g) { return g.first >= beam.start.tick; }),
            route.groups.end());
        for (size_t i = 0; i < win.flips.size(); ++i) {
            int f = win.flips[i];
            if (f < beam.start.tick) {
                continue;
            }
            // a tap (press then let go 3 ticks later) is one input
            if (i + 1 < win.flips.size() && win.flips[i + 1] - f <= st(3) && !beamHeldAt(win.flips, f)) {
                route.groups.push_back({ f, win.flips[i + 1] });
                ++i;
            }
            else {
                route.groups.push_back({ f, f });
            }
        }
        route.stuck = false;
        route.sprinting = false;
        route.takebacks = 0;
        route.bannedFirst.clear();
        routeKeepCps(beam.start.tick);
        beam.active = false;
        if (routeReports < 16) {
            ++routeReports;
            say("route: found a way past the stuck spot ({} tests, {} inputs deep)", beam.tests, beam.depth + 1);
        }
    }

    void beamFail(PlayLayer* layer, char const* why) {
        beam.active = false;
        routeStuck(layer, fmt::format("no combination of inputs found either ({}, {} tests)", why, beam.tests));
    }

    // one test
    void beamStep(PlayLayer* layer, PlayerObject* p1) {
        if (beam.item >= beam.items.size()) {
            // the round is over: the furthest 12 go on, at most 2 that end at nearly the same spot
            std::sort(beam.next.begin(), beam.next.end(), [](BeamItem const& a, BeamItem const& b) { return a.end > b.end; });
            std::vector<BeamItem> keep;
            for (auto& it : beam.next) {
                int same = 0;
                for (auto const& k : keep) {
                    same += std::abs(k.end - it.end) <= st(4) ? 1 : 0;
                }
                if (same < 2) {
                    keep.push_back(std::move(it));
                }
                if (keep.size() >= 12) {
                    break;
                }
            }
            beam.next.clear();
            ++beam.depth;
            if (keep.empty()) {
                beamFail(layer, "nothing got further");
                return;
            }
            if (beam.depth >= 10) {
                beamFail(layer, "10 inputs deep");
                return;
            }
            beam.items = std::move(keep);
            beam.item = 0;
            beam.cand = beam.items[0].last + st(3);
            beam.variant = 0;
            return;
        }
        auto const& base = beam.items[beam.item];
        int hi = std::min(base.end - 1, base.last + st(200));
        if (beam.cand > hi) {
            ++beam.item;
            if (beam.item < beam.items.size()) {
                beam.cand = beam.items[beam.item].last + st(3);
                beam.variant = 0;
            }
            return;
        }
        if (beam.cand < tickCount + 2) {
            beam.cand = tickCount + 2;  // time went on while it searched: nothing before now
            return;
        }
        int t = beam.cand;
        auto const& cp = routeCpAtOrBefore(t);
        bool holdMode = cp.snap->m_isDart || cp.snap->m_isShip;
        bool held = beamHeldAt(base.flips, t);
        bool tapMode = !holdMode && !held;
        std::vector<int> f = base.flips;
        f.push_back(t);
        if (tapMode && beam.variant == 0) {
            f.push_back(t + st(3));
        }
        else if (tapMode && beam.variant == 1) {
            f.push_back(t + st(20));  // a longer press (a held jump, let go a little later)
        }
        int lived = routeSim(layer, p1, beam.start, f, beam.target - beam.start.tick, false);
        ++beam.tests;
        int end = beam.start.tick + lived;
        int last = f.back();
        if (end >= beam.target) {
            beamFinish(layer, { f, last, end });
            return;
        }
        if (end > base.end) {
            beam.next.push_back({ f, last, end });
        }
        int variants = tapMode ? 2 : 1;
        if (beam.variant + 1 < variants) {
            ++beam.variant;
        }
        else {
            beam.variant = 0;
            beam.cand += holdMode ? st(3) : st(5);
        }
    }

    // ===== v3.0 test 57/58: the pathfinder (wave / ship) =====
    // When the route is stuck in wave or ship, many paths are followed side by side: every step
    // (6 ticks) each path either keeps the button or flips it (at the start of the step or halfway;
    // if all of those die, at every other tick of the step too), and its hidden player's state is
    // saved at the end of the step. Up to 8 living paths at different heights go on (the route's
    // own path is always one of them). Test 58: it runs while you play. As you come close, the
    // inputs of the path in the middle of the others are given to you, step by step, and only the
    // paths that agree with them go on. The first path that gets well past the death finishes it.
    struct PfNode {
        PlayerObject* snap = nullptr;
        bool held = false;
        bool onRoute = false;
        int tick = 0;
        std::vector<int> flips;  // from pf.start on
        bool hasB = false;
        float lo = 0.f, hi = 0.f;
        float y = 0.f;
    };
    struct Pathfinder {
        bool active = false;
        int origStart = 0;
        int start = 0;
        int death = 0;
        int target = 0;
        std::vector<int> base;  // inputs before start (given to you)
        std::vector<int> orig;  // the old route's inputs from origStart on
        std::vector<PfNode> frontier;
        std::vector<PfNode> next;
        size_t idx = 0;
        int variant = 0;
        int childrenOfNode = 0;
        int tests = 0;
        int steps = 0;
        int commits = 0;
        double ms = 0.0;
        int triedFor = INT_MIN;
    };
    Pathfinder pf;
    constexpr int PF_WIDTH = 8;

    void pfGive(PfNode& n) {
        if (n.snap) {
            pfFree.push_back(n.snap);
            n.snap = nullptr;
        }
    }

    void pfReset() {
        for (auto& n : pf.frontier) {
            pfGive(n);
        }
        for (auto& n : pf.next) {
            pfGive(n);
        }
        int tried = pf.triedFor;
        pf = {};
        pf.triedFor = tried;
    }

    bool pfStart(PlayLayer* layer, PlayerObject* p1) {
        if (route.cps.empty() || std::abs(pf.triedFor - route.death) < st(30) || pfFree.size() < 8) {
            return false;
        }
        auto const& dcp = routeCpAtOrBefore(route.death);
        if (!(dcp.snap->m_isDart || dcp.snap->m_isShip)) {
            return false;  // cube-like parts keep the jump search
        }
        pfReset();
        pf.triedFor = route.death;
        auto const& cp = routeCpAtOrBefore(std::max(route.death - st(720), tickCount + 2));
        if (cp.tick < tickCount + st(12)) {
            return false;  // test 59: its start would be behind you already (it "fell behind" at once)
        }
        auto* s = pfFree.back();
        pfFree.pop_back();
        copyState(s, cp.snap);
        PfNode root;
        root.snap = s;
        root.held = cp.held;
        root.onRoute = true;
        root.tick = cp.tick;
        root.hasB = cp.hasBounds;
        root.lo = cp.lo;
        root.hi = cp.hi;
        root.y = s->getPositionY();
        pf.origStart = pf.start = cp.tick;
        pf.death = route.death;
        pf.target = route.death + st(150);
        for (int f : route.flips) {
            (f < cp.tick ? pf.base : pf.orig).push_back(f);
        }
        pf.frontier.push_back(std::move(root));
        pf.active = true;
        if (routeReports < 16) {
            ++routeReports;
            say("route: stuck {:.1f} s ahead in {}, pathfinder from {:.1f} s before it", (route.death - tickCount) / static_cast<double>(st(240)),
                dcp.snap->m_isDart ? "wave" : "ship", (route.death - cp.tick) / static_cast<double>(st(240)));
        }
        return true;
    }

    void pfFinish(PlayLayer* layer, PfNode const& win) {
        route.flips = pf.base;
        route.flips.insert(route.flips.end(), win.flips.begin(), win.flips.end());
        int from = pf.origStart;
        route.groups.erase(std::remove_if(route.groups.begin(), route.groups.end(), [&](RouteGroup const& g) { return g.first >= from; }),
            route.groups.end());
        for (int f : route.flips) {
            if (f >= from) {
                route.groups.push_back({ f, f });
            }
        }
        route.stuck = false;
        route.sprinting = false;
        route.takebacks = 0;
        route.bannedFirst.clear();
        if (routeReports < 16) {
            ++routeReports;
            say("route: pathfinder found a way ({} steps, {} tests, {:.2f} ms each, {} given to you on the way)", pf.steps, pf.tests,
                pf.ms / std::max(1, pf.tests), pf.commits);
        }
        pfReset();
        routeKeepCps(from);
    }

    void pfFail(PlayLayer* layer, char const* why) {
        auto msg = fmt::format("the pathfinder {} ({} steps, {} tests, {:.2f} ms each)", why, pf.steps, pf.tests, pf.ms / std::max(1, pf.tests));
        // what was given to you stays (nothing given: the old route stays)
        if (pf.commits > 0) {
            route.flips = pf.base;
        }
        pfReset();
        routeStuck(layer, msg);
    }

    // the path in the middle of the others (the most room on both sides)
    size_t pfMiddle(std::vector<PfNode> const& v) {
        float lo = v.front().y, hi = v.front().y;
        for (auto const& n : v) {
            lo = std::min(lo, n.y);
            hi = std::max(hi, n.y);
        }
        float mid = (lo + hi) * 0.5f;
        size_t best = 0;
        for (size_t i = 1; i < v.size(); ++i) {
            if (std::abs(v[i].y - mid) < std::abs(v[best].y - mid)) {
                best = i;
            }
        }
        return best;
    }

    // the flips a variant puts in a step starting at t (-1 = no such variant)
    bool pfVariant(PfNode const& node, int v, int step, std::vector<int>& out) {
        out.clear();
        int t = node.tick;
        static int const offs[] = { 0, 3, 1, 2, 4, 5 };
        if (v == 0) {
            return true;  // keep the button
        }
        if (v >= 1 && v <= 6) {
            int o = st(offs[v - 1]);
            if (v >= 3 && (o == st(offs[0]) || o == st(offs[1]))) {
                return false;  // same tick as a coarse one (low tick rates)
            }
            if (o >= step) {
                return false;
            }
            out.push_back(t + o);
            return true;
        }
        if (v == 7) {
            // the old route's own inputs in this step, if none of the others is the same
            if (!node.onRoute) {
                return false;
            }
            for (int f : pf.orig) {
                if (f >= t && f < t + step) {
                    out.push_back(f);
                }
            }
            if (out.empty()) {
                return false;
            }
            if (out.size() == 1 && (out[0] == t || out[0] == t + st(3))) {
                return false;
            }
            return true;
        }
        return false;
    }

    bool pfMatchesOrig(PfNode const& node, std::vector<int> const& flips, int step) {
        std::vector<int> want;
        for (int f : pf.orig) {
            if (f >= node.tick && f < node.tick + step) {
                want.push_back(f);
            }
        }
        return want == flips;
    }

    void pfStep(PlayLayer* layer, PlayerObject* p1) {
        int step = st(6);
        if (pf.idx < pf.frontier.size()) {
            auto& node = pf.frontier[pf.idx];
            int v = pf.variant;
            std::vector<int> flips;
            bool have = v <= 7 && pfVariant(node, v, step, flips);
            if (have && v >= 1 && v <= 6 && node.snap->m_isShip) {
                // the click limit: a path in ship doesn't change the button again right after its
                // last change (wave is left alone: it needs quick turns)
                int last = !node.flips.empty() ? node.flips.back() : !pf.base.empty() ? pf.base.back() : INT_MIN / 2;
                if (flips.front() - last < shipFlipGap(routeStuckHere(pf.death))) {
                    have = false;
                }
            }
            if (have) {
                RoutePoint from { node.tick, node.snap, node.held, node.hasB, node.lo, node.hi };
                pfOut = nullptr;
                pfStepLen = step;
                pfActive = true;
                auto t0 = std::chrono::steady_clock::now();
                int lived = routeSim(layer, p1, from, flips, step, true);
                pf.ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                pfActive = false;
                ++pf.tests;
                if (pfOut && lived >= step) {
                    PfNode child;
                    child.snap = pfOut;
                    child.held = pfOutHeld;
                    child.onRoute = node.onRoute && pfMatchesOrig(node, flips, step);
                    child.tick = node.tick + step;
                    child.flips = node.flips;
                    child.flips.insert(child.flips.end(), flips.begin(), flips.end());
                    child.hasB = pfOutB;
                    child.lo = pfOutLo;
                    child.hi = pfOutHi;
                    child.y = pfOut->getPositionY();
                    pf.next.push_back(std::move(child));
                    ++pf.childrenOfNode;
                }
                else if (pfOut) {
                    pfFree.push_back(pfOut);
                }
                pfOut = nullptr;
            }
            // next variant: 0, 1, 2, then 3..6 only if nothing lived, then 7 (the old route's)
            if (v == 2 && pf.childrenOfNode > 0) {
                pf.variant = 7;
            }
            else if (v < 7) {
                pf.variant = v + 1;
            }
            else {
                pf.variant = 8;
            }
            if (pf.variant > 7) {
                pf.variant = 0;
                pf.childrenOfNode = 0;
                ++pf.idx;
            }
            return;
        }
        // the round is over: the old paths go, the new ones are thinned out (one per 6 units of
        // height and button state, the route's own path first, at most 8 spread over the heights)
        for (auto& n : pf.frontier) {
            pfGive(n);
        }
        pf.frontier.clear();
        ++pf.steps;
        std::sort(pf.next.begin(), pf.next.end(), [](PfNode const& a, PfNode const& b) { return a.y < b.y; });
        std::vector<PfNode> kept;
        std::set<int> seenKeys;
        auto key = [](PfNode const& n) { return static_cast<int>(std::floor(n.y / 6.f)) * 2 + (n.held ? 1 : 0); };
        for (int pass = 0; pass < 2; ++pass) {
            for (auto& n : pf.next) {
                if (!n.snap || n.onRoute != (pass == 0)) {
                    continue;
                }
                if (seenKeys.insert(key(n)).second) {
                    kept.push_back(std::move(n));
                    n.snap = nullptr;
                }
                else {
                    pfGive(n);
                }
            }
        }
        pf.next.clear();
        std::sort(kept.begin(), kept.end(), [](PfNode const& a, PfNode const& b) { return a.y < b.y; });
        if (kept.size() > static_cast<size_t>(PF_WIDTH)) {
            std::vector<PfNode> spread;
            for (size_t i = 0; i < static_cast<size_t>(PF_WIDTH); ++i) {
                size_t j = i * (kept.size() - 1) / (PF_WIDTH - 1);
                if (kept[j].snap) {
                    spread.push_back(std::move(kept[j]));
                    kept[j].snap = nullptr;
                }
            }
            for (auto& n : kept) {
                if (n.onRoute && n.snap) {
                    spread.push_back(std::move(n));
                    n.snap = nullptr;
                }
                pfGive(n);
            }
            kept = std::move(spread);
        }
        if (kept.empty()) {
            pfFail(layer, "found no way either");
            return;
        }
        int at = kept.front().tick;
        if (at >= pf.target) {
            PfNode win = std::move(kept[pfMiddle(kept)]);
            for (auto& n : kept) {
                if (n.snap != win.snap) {
                    pfGive(n);
                }
                n.snap = nullptr;
            }
            pfFinish(layer, win);
            pfGive(win);
            return;
        }
        // test 58: you're coming close: the next step of the middle path is given to you
        while (tickCount + st(48) >= pf.start && pf.start + step <= at) {
            auto const& pick = kept[pfMiddle(kept)];
            std::vector<int> part;
            for (int f : pick.flips) {
                if (f < pf.start + step) {
                    part.push_back(f);
                }
            }
            std::vector<PfNode> agree;
            for (auto& n : kept) {
                std::vector<int> mine;
                for (int f : n.flips) {
                    if (f < pf.start + step) {
                        mine.push_back(f);
                    }
                }
                if (mine == part) {
                    n.flips.erase(n.flips.begin(), n.flips.begin() + static_cast<long>(part.size()));
                    agree.push_back(std::move(n));
                    n.snap = nullptr;
                }
                else {
                    pfGive(n);
                }
            }
            kept = std::move(agree);
            pf.base.insert(pf.base.end(), part.begin(), part.end());
            pf.start += step;
            ++pf.commits;
            route.flips = pf.base;
        }
        if (tickCount + st(2) >= at) {
            pf.frontier = std::move(kept);
            pfFail(layer, "fell behind you");
            return;
        }
        pf.frontier = std::move(kept);
        pf.idx = 0;
        pf.variant = 0;
        pf.childrenOfNode = 0;
    }

    void routeTakeBack(PlayLayer* layer, PlayerObject* p1) {
        int deeper = routeStuckHere(route.death);
        if (route.groups.empty() || route.takebacks >= 8 + 6 * deeper || route.groups.back().first <= tickCount + 1) {
            if (pfStart(layer, p1) || beamStart(layer, p1)) {  // test 57: the pathfinder in wave / ship
                route.sprinting = false;
                return;
            }
            routeStuck(layer, fmt::format("no input in the second before it gets through ({} taken back, {} times stuck here before)",
                                  route.takebacks, deeper));
            return;
        }
        auto g = route.groups.back();
        route.groups.pop_back();
        // v3.0 test 37: timings within 3 ticks of the one that failed aren't tried again; earlier
        // AND later ones are (test 32-36 only looked earlier, and a jump that had to be a bit later
        // was never found: Stereo Madness 20%)
        for (int d = -st(10); d <= st(10); ++d) {  // test 40: was 3 (it walked one jump down 7 ticks at a time)
            route.bannedFirst.insert(g.first + d);
        }
        route.afterTakeback = true;
        while (!route.flips.empty() && route.flips.back() >= g.first) {
            route.flips.pop_back();
        }
        ++route.takebacks;
        route.sprinting = false;
        routeKeepCps(g.first);
    }

    // one test of the search. Latest first: an input that gets well past the death is taken (the
    // middle of the timings that do). v3.0 test 29: none does -> the one that got furthest is
    // taken anyway, and the next death gets its own search (test 28 wanted one input to clear
    // everything up to 0.2 s past the death, so a part that needs two quick inputs was "stuck")
    void routeSprintStep(PlayLayer* layer, PlayerObject* p1) {
        if (!route.orbFirst.empty() && route.windowHi < 0) {
            int t = route.orbFirst.front();
            route.orbFirst.erase(route.orbFirst.begin());
            if (t >= route.lower && t < route.death && !route.bannedFirst.count(t)) {
                bool tapMode = routeTapMode(t);
                bool reclick = routeReclickMode(t);
                auto const& cp = routeCpAtOrBefore(t);
                int cpTick = cp.tick;
                int length = route.death - cpTick + routeNeeded(t);
                int lived = routeSim(layer, p1, cp, reclick ? routeReclick(t) : routeWith(t, tapMode), length, false);
                ++route.orbTries;
                route.orbBest = std::max(route.orbBest, cpTick + lived - route.death);
                if (lived >= length) {
                    routeAccept(layer, p1, t, t, reclick ? 1 : 0);  // the orb's middle gets through: taken as it is
                    return;
                }
                if (cpTick + lived > route.bestEnd) {
                    route.bestEnd = cpTick + lived;
                    route.bestT = t;
                    route.bestV = 0;
                }
            }
            return;
        }
        if (route.cand < route.lower) {
            if (route.windowHi >= 0) {
                routeAccept(layer, p1, route.windowHi, route.lower, route.windowVariant);
            }
            else if (route.orbT >= 0) {
                routeAccept(layer, p1, route.orbT, route.orbT, route.orbV);  // test 38: toward the orb
            }
            else if (route.bestT >= 0 && route.bestEnd >= route.death + st(6)) {
                routeAccept(layer, p1, route.bestT, route.bestT, route.bestV);
            }
            else if (!route.fine) {
                route.fine = true;  // the quick pass (every 2-3 ticks) found nothing: now every tick
                route.cand = route.candStart;
                route.variant = 0;
            }
            else if (route.bandOffUntil < route.death) {
                // test 45: nothing works inside the band here: this stretch may go anywhere
                auto const& cp = routeCpAtOrBefore(route.death);
                if (cp.snap->m_isDart || cp.snap->m_isShip || route.death - route.cps.front().tick < st(720)) {
                    route.bandOffUntil = route.death + st(240);
                    route.sprinting = false;
                    routeKeepCps(routeCpAtOrBefore(std::max(route.death - st(480), route.cps.front().tick)).tick);
                }
                else {
                    routeTakeBack(layer, p1);
                }
            }
            else {
                routeTakeBack(layer, p1);
            }
            return;
        }
        int t = route.cand;
        int step = route.fine ? 1 : routeCoarseStep(t);
        if (route.bannedFirst.count(t)) {
            route.cand -= step;
            route.variant = 0;
            return;
        }
        bool tapMode = routeTapMode(t);
        bool reclickMode = routeReclickMode(t);
        int variants = (tapMode || reclickMode) ? 2 : 1;
        int v = route.windowHi >= 0 ? route.windowVariant : route.variant;
        auto flips = (reclickMode && v == 1) ? routeReclick(t) : routeWith(t, tapMode && v == 0);
        auto const& cp = routeCpAtOrBefore(t);
        int cpTick = cp.tick;
        int length = route.death - cpTick + routeNeeded(t);
        int lived = routeSim(layer, p1, cp, flips, length, false);
        bool ok = lived >= length;
        ++route.sprintTests;
        route.lowest = std::min(route.lowest, t);
        if (!ok) {
            // v3.0 test 38: does this input's path reach an orb (touched after the input)? Then the
            // next search can click that orb (51% of Stereo Madness: a jump, then the orb above the
            // pillar; the jump alone dies, so it never looked like the way)
            for (auto const& [ring, touched] : buf.orbTouches) {
                if (cpTick + touched > t && cpTick + lived >= route.death && cpTick + lived > route.orbEnd) {
                    route.orbT = t;
                    route.orbV = v;
                    route.orbEnd = cpTick + lived;
                    break;
                }
            }
        }
        if (cpTick + lived > route.bestEnd) {
            route.bestEnd = cpTick + lived;
            route.bestT = t;
            route.bestV = v;
        }
        if (route.windowHi >= 0) {
            // measuring the window of timings that work. v3.0 test 36: the WHOLE window (up to
            // 0.25 s, 2 ticks a step): test 35 stopped after 8 ticks, so "the middle" was still
            // the last moment possible and every easy jump came out late and frame perfect
            int wstep = st(2);
            if (!ok) {
                routeAccept(layer, p1, route.windowHi, std::min(route.windowHi, t + wstep), route.windowVariant);
            }
            else if (route.windowHi - t >= st(60) || t - wstep < route.lower) {
                routeAccept(layer, p1, route.windowHi, t, route.windowVariant);
            }
            else {
                route.cand -= wstep;
            }
            return;
        }
        if (ok && route.afterTakeback) {
            routeAccept(layer, p1, t, t, v);  // test 37: right after a take-back: this timing itself
            return;
        }
        if (ok && !route.fine) {
            // the quick pass found one: tick by tick from just above it, for the latest
            route.fine = true;
            route.variant = v;
            route.cand = std::min(t + step - 1, route.candStart);
            if (route.cand == t) {
                route.windowHi = t;
                route.windowVariant = v;
                --route.cand;
            }
            return;
        }
        if (ok) {
            route.windowHi = t;
            route.windowVariant = v;
            --route.cand;
            return;
        }
        if (v + 1 < variants) {
            route.variant = v + 1;
        }
        else {
            route.variant = 0;
            route.cand -= step;
        }
    }

    // grow the route at its end; false when there's nothing to do
    bool routeExtend(PlayLayer* layer, PlayerObject* p1) {
        if (route.stuck || route.cps.size() >= static_cast<size_t>(SNAP_MAX) - 4) {
            return false;
        }
        auto from = route.cps.back();
        int length = std::min(st(240), tickCount + st(2400) - from.tick);
        if (length < st(12)) {
            return false;
        }
        // v3.0 test 38: still holding in a mode where holding means jumping again on every landing
        // (a hold from the ship carried through a cube portal: it hopped along for no reason). Let
        // go here if that does no worse.
        if (from.held && !(from.snap->m_isDart || from.snap->m_isShip) && routeHeldAt(from.tick + 1) == from.held) {
            int r = std::max(from.tick, tickCount + 1);
            bool flipAtR = std::find(route.flips.begin(), route.flips.end(), r) != route.flips.end();
            if (!flipAtR && (route.flips.empty() || route.flips.back() < r)) {
                int keep = routeSim(layer, p1, from, route.flips, length, false);
                auto f = route.flips;
                f.push_back(r);
                if (routeSim(layer, p1, from, f, length, false) >= keep) {
                    route.flips.push_back(r);
                    route.groups.push_back({ r, r });
                }
            }
        }
        int lived = routeSim(layer, p1, from, route.flips, length, true);
        for (auto const& c : routeNewCps) {
            route.cps.push_back(c);
        }
        route.pos.resize(std::max(0, from.tick - route.posBase));
        route.pos.insert(route.pos.end(), routeRec.begin(), routeRec.end());
        int got = static_cast<int>(routeRec.size());
        route.changed = true;
        if (lived >= length && got >= length) {
            route.end = from.tick + length;
            if (route.end > route.frontier + st(120)) {
                route.takebacks = 0;  // well past the last hard spot: a new one gets its own 8
            }
            route.frontier = std::max(route.frontier, route.end);
            return true;
        }
        if (lived >= length) {
            // it stopped at something it can't go through (a portal it doesn't simulate)
            route.end = from.tick + got;
            route.death = route.end;
            routeStuck(layer, "a portal the hidden player can't take");
            return false;
        }
        route.end = from.tick + lived;
        route.frontier = std::max(route.frontier, route.end);
        std::vector<std::pair<int, int>> orbs;  // (first, last) touch ticks, absolute
        for (size_t i = 0; i < buf.orbTouches.size() && i < buf.orbTouchLast.size(); ++i) {
            orbs.push_back({ from.tick + buf.orbTouches[i].second, from.tick + buf.orbTouchLast[i] });
        }
        routeBeginSprint(from.tick + lived);
        route.orbRanges = orbs;
        // v3.0 test 35: orbs it went through on the way: a click in the middle of each is tried
        // first, the nearest to the death first (orb clicks came out too early / late / missing)
        for (auto it = orbs.rbegin(); it != orbs.rend(); ++it) {
            int mid = (it->first + it->second) / 2;
            if (mid >= route.lower && mid < route.death) {
                route.orbFirst.push_back(mid);
            }
        }
        return true;
    }

    void routeDraw(PlayerObject* p1) {
        auto* d = autoplay.trailNode;
        if (!d || (!route.changed && tickCount - route.drawnAt < st(6))) {  // test 49: redrawn ~40x a second
            return;
        }
        route.changed = false;
        route.drawnAt = tickCount;
        d->clear();
        int from = std::max(0, tickCount - route.posBase);
        CCPoint prev = p1->getPosition();
        int step = std::max(1, st(4));
        for (int k = from; k < static_cast<int>(route.pos.size()); k += step) {
            auto const& pt = route.pos[k];
            if (std::abs(pt.x - prev.x) < 150.f && std::abs(pt.y - prev.y) < 150.f) {
                d->drawSegment(prev, pt, 1.2f, { 0.35f, 1.f, 0.65f, 1.f });
            }
            prev = pt;
        }
        bool held = route.originHeld;
        for (int f : route.flips) {
            held = !held;
            int k = f - route.posBase - 1;
            if (f >= tickCount && k >= 0 && k < static_cast<int>(route.pos.size())) {
                d->drawDot(route.pos[k], held ? 3.f : 2.f, held ? ccColor4F { 0.3f, 0.95f, 1.f, 1.f } : ccColor4F { 1.f, 0.45f, 0.75f, 1.f });
            }
        }
        if (route.stuck) {
            int k = route.stuckAt - route.posBase - 1;
            if (k >= 0 && k < static_cast<int>(route.pos.size())) {
                d->drawDot(route.pos[k], 5.f, { 1.f, 0.2f, 0.2f, 1.f });
            }
        }
    }

    // v3.0 test 46: the route starts again from where you are, keeping its inputs still to come
    // (they're checked again from here). Used by the re-check and, since test 46, by a drift (test
    // 45 threw the whole route away on a 5-unit drift, right before a spike, with no time to plan)
    bool routeRebase(PlayLayer* layer, PlayerObject* p1) {
            std::vector<int> future;
            std::vector<RouteGroup> futureGroups;
            for (int f : route.flips) {
                if (f >= tickCount) {
                    future.push_back(f);
                }
            }
            for (auto const& g : route.groups) {
                if (g.first >= tickCount) {
                    futureGroups.push_back(g);
                }
            }
            // the button just before this tick's own inputs, as the old route had it
            bool heldNow = routeHeldAt(tickCount);
            routeStart(layer, p1);
            if (!route.active) {
                return false;
            }
            route.originHeld = heldNow;
            route.cps.front().held = heldNow;
            route.flips = future;
            route.groups = futureGroups;
        return true;
    }

    // a tick of autoplay with the route; false = the route has nothing here (the short planner goes on)
    // test 64: what you and the ghost touch, for the step check
    std::string stepWhat(PlayerObject* p) {
        auto obj = [](GameObject* o) {
            return o ? fmt::format("{}@{:.0f},{:.0f}", o->m_objectID, o->getPositionX(), o->getPositionY()) : std::string("-");
        };
        return fmt::format("y {:.2f} vy {:.3f} ground {} slope {} upside {} hit {} on {} slopeObj {}", p->getPositionY(), p->m_yVelocity,
            p->m_isOnGround ? 1 : 0, p->m_isOnSlope ? 1 : 0, p->m_isUpsideDown ? 1 : 0, obj(p->m_collidedObject), obj(p->m_lastGroundObject),
            obj(p->m_currentSlope));
    }

    void stepCheck(PlayLayer* layer, PlayerObject* p1) {
        auto& c = stepChk;
        if (!c.snap || c.tick != tickCount - 1 || p1->m_isDead) {
            return;
        }
        std::vector<int> flips;
        if (c.want != c.held) {
            flips.push_back(c.tick);
        }
        RoutePoint from { c.tick, c.snap, c.held, c.hasB, c.lo, c.hi };
        routeSim(layer, p1, from, flips, 1, false);
        auto* g = buf.ghost1;
        if (!g) {
            return;
        }
        ++c.steps;
        float d = std::max(std::abs(g->getPositionX() - p1->getPositionX()), std::abs(g->getPositionY() - p1->getPositionY()));
        if (d > 0.1f) {
            ++c.off;
        }
        if (d > c.maxD) {
            c.maxD = d;
            c.maxAt = p1->getPosition();
        }
        if (d > 0.5f && c.logged < 24) {
            ++c.logged;
            say("step check tick {} ({}{}): ghost {:.2f} units off after one tick at x {:.0f}", c.tick, MODE_NAMES[modeIndex(p1, nullptr)],
                c.want != c.held ? ", button changed" : "", d, p1->getPositionX());
            say("   you:   {}", stepWhat(p1));
            say("   ghost: {}", stepWhat(g));
            say("   before: {}", stepWhat(c.snap));
        }
        if (tickCount - c.lastSummary >= st(2400)) {
            c.lastSummary = tickCount;
            say("step check: {} ticks, {} off by more than 0.1, most {:.2f} at x {:.0f} y {:.0f}", c.steps, c.off, c.maxD, c.maxAt.x, c.maxAt.y);
            c.maxD = 0.f;
        }
    }

    // test 92: the FPS guard. Your usual frame time is learned (the fastest frames of the last few
    // seconds); while frames take over 15% longer than that, autoplay plans with less time a frame
    // and checks less often, and goes back up slowly once they're quick again
    double fpsScale = 1.0;
    double frameBest = 0.0;
    int frameBestAge = 0;
    double frameAvg = 0.0;
    int fpsLogged = 0;

    void frameGuard(double frameMs) {
        if (frameMs > 200.0) {
            return;  // a hitch (loading, pausing), not the normal speed
        }
        if (frameBest <= 0.0 || frameMs < frameBest || ++frameBestAge > 600) {
            frameBest = frameMs;
            frameBestAge = 0;
        }
        frameAvg = frameAvg <= 0.0 ? frameMs : frameAvg * 0.9 + frameMs * 0.1;
        double before = fpsScale;
        if (frameAvg > frameBest * 1.15) {
            fpsScale = std::max(0.25, fpsScale * 0.92);
        }
        else {
            fpsScale = std::min(1.0, fpsScale * 1.01);
        }
        if (before >= 0.5 && fpsScale < 0.5 && fpsLogged < 5) {
            ++fpsLogged;
            say("autoplay: frames are slow ({:.1f} ms, usually {:.1f}): it plans with less time a frame for now", frameAvg, frameBest);
        }
    }

    bool routeTick(PlayLayer* layer, PlayerObject* p1, int at) {
        if (snapAll.empty() || snapOwner != layer) {
            return false;
        }
        // test 92: a debug tool: only with Drift Check on, and every 8th tick (it ran every tick)
        bool sampleStep = buf.driftCheck && tickCount % 8 == 0;
        if (sampleStep) {
            stepCheck(layer, p1);
        }
        stepChk.tick = -1;
        // are you where the route said you'd be?
        if (route.active && tickCount - 1 >= route.origin) {
            int k = tickCount - 1 - route.posBase;
            if (k >= 0 && k < static_cast<int>(route.pos.size())) {
                auto want = route.pos[k];
                auto now = p1->getPosition();
                // v3.0 test 54: only a big difference (10 units) replans at once; a small one is left to
                // the re-check from you, which replans only if it finds a death (a 5-unit ship
                // difference replanned 0.3 s before a wave portal: Aquamarine 69%)
                if (!pf.active && (std::abs(want.x - now.x) > 10.f || std::abs(want.y - now.y) > 10.f)) {  // test 58: not while the pathfinder gives you its inputs
                    if (routeDrifts < 12) {
                        ++routeDrifts;
                        say("route drift at tick {} ({}): you're at {:.0f},{:.0f}, the route said {:.0f},{:.0f}, planning again from you", at,
                            MODE_NAMES[modeIndex(p1, nullptr)], now.x, now.y, want.x, want.y);
                    }
                    if (!routeRebase(layer, p1)) {
                        return false;
                    }
                }
            }
        }
        // a stuck route you got well past (the short planner found a way): a new one from you
        if (route.active && route.stuck && tickCount > route.stuckAt + st(60)) {
            routeReset();
        }
        if (!route.active) {
            routeStart(layer, p1);
            if (!route.active) {
                return false;
            }
        }
        // v3.0 test 30: what moves is only known well once you're close (the objects have been seen
        // moving). Every 0.05 s the next 1.25 s of the route are played again from you, with the
        // objects as they are now; if that dies sooner than the route said, the route is planned
        // again from you, keeping its inputs still to come (they're checked again from there)
        // v3.0 test 49: every 6 ticks (was 12), from where you really are, with the path compared too
        // v3.0 test 61: also while it looks for a way past a stuck spot further on, or the pathfinder
        // runs (tests 27-60 stopped checking then, so an object that moved into the path you were
        // following wasn't seen and you flew into it). Then only a death sooner than the one it
        // already knows about counts, and the path isn't re-anchored.
        bool busy = route.sprinting || pf.active;
        int checkEnd = route.end;
        if (pf.active) {
            checkEnd = pf.commits > 0 ? pf.start : std::min(route.end, pf.death);
        }
        // test 92: 20 times a second (was 40), 10 when frames are slow
        int recheckEvery = fpsScale < 0.6 ? st(24) : st(12);
        if (route.active && tickCount - route.lastRecheck >= recheckEvery && checkEnd - tickCount > st(6)) {
            route.lastRecheck = tickCount;
            RoutePoint here { tickCount, nullptr, buf.appliedInput };
            int length = std::min(checkEnd, tickCount + (fpsScale < 0.6 ? st(480) : st(720))) - tickCount;  // test 63: 3 s ahead (test 92: 2 s while frames are slow)
            int lived = routeSim(layer, p1, here, route.flips, length, true);
            // the route's path off from where you'll really go (more than 3 units, while both live):
            // the route is put back onto you, keeping its inputs
            // v3.0 test 56: the route was planned far ahead, where the ghost sees some parts slightly
            // differently (Aquamarine's ship parts: 10 units off at the same spots every time, also
            // without Click Between Frames). Seen from near you it's right, so when the next second
            // seen from you leaves the route by more than 4 units, the route is put back onto you
            // now (~1 s before the spot), keeping its inputs; at most every 0.25 s
            bool off = false;
            CCPoint offAt {};
            float offBy = 0.f;
            for (int k = 0; k < static_cast<int>(routeRec.size()) && k < lived; k += 2) {
                int i = tickCount + k - route.posBase;
                if (i < 0 || i >= static_cast<int>(route.pos.size())) {
                    break;
                }
                float d = std::max(std::abs(routeRec[k].x - route.pos[i].x), std::abs(routeRec[k].y - route.pos[i].y));
                if (d > 4.f) {
                    off = true;
                    offAt = route.pos[i];
                    offBy = d;
                    break;
                }
            }
            if (off && !busy && lived >= length && tickCount - route.lastAnchor >= st(60)) {
                route.lastAnchor = tickCount;
                if (routeRechecks < 16) {
                    ++routeRechecks;
                    int slopes = 0;
                    int b = static_cast<int>(std::floor(offAt.x / 64.f));
                    for (int kk = b - 2; kk <= b + 2; ++kk) {
                        auto it = buf.objIndex.find(kk);
                        if (it == buf.objIndex.end()) {
                            continue;
                        }
                        for (auto* o : it->second) {
                            if (o->m_objectType == GameObjectType::Slope && std::abs(o->m_positionX - offAt.x) < 90.f &&
                                std::abs(o->m_positionY - offAt.y) < 90.f) {
                                ++slopes;
                            }
                        }
                    }
                    say("route re-anchored on you at tick {}: {:.0f} units off ahead at x {:.0f} y {:.0f} ({} slopes near it), inputs kept", at,
                        offBy, offAt.x, offAt.y, slopes);
                }
                if (!routeRebase(layer, p1)) {
                    return false;
                }
                route.lastRecheck = tickCount;
            }
            // test 33: one re-check isn't enough unless the death is close (guesses about moving
            // objects wobble, and every replan changed the path you see)
            route.recheckFails = lived < length ? route.recheckFails + 1 : 0;
            if (lived < length && (lived < st(90) || route.recheckFails >= 2 || (busy && lived < length - st(6)))) {
                if (routeRechecks < 12) {
                    ++routeRechecks;
                    say("route re-check at tick {}: it now dies {} ticks ahead, not past {} (something moved): planned again from you", at,
                        lived, length);
                }
                if (!routeRebase(layer, p1)) {
                    return false;
                }
                route.lastRecheck = tickCount;
            }
        }
        // the route's saved states behind you aren't needed any more
        while (route.cps.size() > 1 && route.cps[1].tick <= tickCount) {
            snapFree.push_back(route.cps.front().snap);
            route.cps.erase(route.cps.begin());
        }

        // plan: a slice of the frame
        unsigned frame = CCDirector::get()->getTotalFrames();
        if (frame != autoplay.frame) {
            autoplay.frame = frame;
            autoplay.frameMs = 0.0;
        }
        double frameMs = std::max(1.0, CCDirector::get()->getDeltaTime() * 1000.0);
        frameGuard(frameMs);
        // v3.0 test 44: back to about half a frame (test 35's double time dropped the FPS)
#ifdef GEODE_IS_MOBILE
        double budget = std::clamp(frameMs * 0.5, 2.0, 5.0);
#else
        double budget = std::clamp(frameMs * 0.5, 2.0, 8.0);
#endif
        if (route.end - tickCount < st(60) || pf.active) {
            budget *= 1.5;  // the planned part is about to run out (test 58: or the pathfinder is racing you)
        }
        // test 92: never more than your Prediction Budget setting, and less while frames are slow
        budget = std::min(budget, std::max(2.0, buf.userBudget * 1.25)) * fpsScale;
        auto start = std::chrono::steady_clock::now();
        double left = budget - autoplay.frameMs;
        while (left > 0.2) {
            if (pf.active) {
                pfStep(layer, p1);
            }
            else if (beam.active) {
                beamStep(layer, p1);
            }
            else if (route.sprinting) {
                routeSprintStep(layer, p1);
            }
            else if (!routeExtend(layer, p1)) {
                break;
            }
            double used = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            left = budget - autoplay.frameMs - used;
        }
        sweepGhostLayer();
        autoplay.frameMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();

        if (tickCount >= route.end && route.stuck) {
            return false;  // stuck here: the short planner looks after this part
        }
        // (test 28: while the route is being redone from a saved state behind you, you keep its
        // inputs: test 27 let the short planner press here, which put you off the route, and the
        // route started over from nothing again and again)
        // the button as the route has it for this tick
        bool want = route.originHeld;
        for (int f : route.flips) {
            if (f > tickCount) {
                break;
            }
            want = !want;
        }
        if (stepChk.snap && !p1->m_isDead && buf.driftCheck && (tickCount + 1) % 8 == 0) {
            // test 64: your state now, played one tick by the ghost next time
            copyState(stepChk.snap, p1);
            stepChk.tick = tickCount;
            stepChk.held = buf.appliedInput;
            stepChk.want = want;
            realBounds(layer, p1, stepChk.hasB, stepChk.lo, stepChk.hi);
        }
        autoplaySet(layer, want);
        autoplay.plan.clear();
        autoplay.verifyAt = -1;
        autoplay.planSafeUntil = at + std::max(0, route.end - tickCount);
        if (!route.stuck) {
            autoplay.killer = "the route said this was safe";
        }
        routeDraw(p1);
        return true;
    }

    void buildObjIndex(PlayLayer* layer) {
        buf.objIndex.clear();
        if (!layer->m_objects) {
            return;
        }
        uint64_t keep = COLLIDING_TYPES | INTERACT_TYPES | STOP_TYPES | SIZE_TYPES;
        for (auto* o : CCArrayExt<GameObject*>(layer->m_objects)) {
            if (!o) {
                continue;
            }
            auto type = static_cast<unsigned>(o->m_objectType);
            uint64_t bit = type < 64 ? (1ull << type) : 0;
            if (!(keep & bit) && speedPortalValue(o->m_objectID) <= 0.f) {
                continue;
            }
            buf.objIndex[static_cast<int>(std::floor(o->m_positionX / 64.f))].push_back(o);
        }
    }

    // ===== test 72: macros pressed like a bot =====
    // test 74: the game's step counter goes up by 2 a step (the macro's frames by 1: tests 70-73
    // played every macro at double speed). How much it moves a step is measured, and the macro's
    // step is the counter divided by that
    int progressPerStep = 0;
    int lastProgress = -1;
    int progressPerStepNow() {
        return progressPerStep > 0 ? progressPerStep : 2;
    }

    void measureProgress(PlayLayer* layer) {
        int p = static_cast<int>(layer->m_gameState.m_currentProgress);
        int d = p - lastProgress;
        if (lastProgress >= 0 && d >= 1 && d <= 8 && d != progressPerStep) {
            progressPerStep = d;
            say("macro: the game's step counter moves {} a step", d);
        }
        lastProgress = p;
    }

    int macroNow(PlayLayer* layer) {
        if (autoplay.macroXd) {
            return static_cast<int>(layer->m_gameState.m_levelTime * physicsTps()) + 1 + macroOffsetSetting;
        }
        int per = progressPerStep > 0 ? progressPerStep : 2;
        return static_cast<int>(layer->m_gameState.m_currentProgress) / per + macroOffsetSetting + autoplay.macroAutoOffset;
    }

    // test 73: a macro without position records only lines up from the level's start (test 71/72
    // played it by step from a start position too: the wrong inputs in the wrong places)
    bool macroUsable(PlayLayer* layer) {
        if (autoplay.macro.empty() || layer->m_isPracticeMode) {
            return false;
        }
        autoplay.macroByX = autoplay.macroForceX || (layer->m_startPosObject && !autoplay.macroX.empty());
        return !layer->m_startPosObject || autoplay.macroByX;
    }

    bool macroGapAt(int step) {
        for (auto const& [a, b] : autoplay.macroGaps) {
            if (step >= a && step < b) {
                return true;
            }
        }
        return false;
    }

    // ===== v3.1.1: the macro guard =====
    // Near a spot the macro died at before, the ghost plays the macro's next inputs from where you
    // really are (every 0.05 s, 1 s ahead). If it sees that death coming, the inputs before it are
    // tried 1-4 steps earlier or later, one at a time, until one way gets 0.5 s past it; that change
    // is kept in the macro (the rest isn't touched). Only near a known death, so a ghost that's
    // slightly wrong elsewhere never changes a good macro.
    struct MacroGuard {
        bool searching = false;
        int deathStep = 0;              // where the ghost sees it die (macro step)
        int need = 0;                   // ticks a fix has to live
        std::vector<std::pair<size_t, int>> tries;  // (macro index, shift)
        size_t next = 0;
        int lastCheck = -1000;
        int fixes = 0;
        int attemptLogged = -1;
    };
    MacroGuard mguard;
    // alpha.19: a death spot the guard found nothing for this attempt is left alone till the next one
    // (Heliopolis: the same search 20 times an attempt, 20 log lines, and frames lost)
    int mguardGaveUpStep = -1, mguardGaveUpAttempt = -1;

    std::vector<int> macroFlipsFrom(size_t from, int base, size_t changeIdx = SIZE_MAX, int shift = 0) {
        std::vector<int> flips;
        int last = INT_MIN;
        for (size_t i = from; i < autoplay.macro.size(); ++i) {
            int t = base + autoplay.macro[i].first + (i == changeIdx ? shift : 0);
            if (t <= last) {
                return {};  // the shift would cross the next input: not a valid try
            }
            flips.push_back(t);
            last = t;
        }
        return flips;
    }

    void macroGuard(PlayLayer* layer, PlayerObject* p1) {
        if (autoplay.macroXd || (autoplay.macroIsBrain && !autoplay.macroFixes.empty()) || autoplay.macroByX || autoplay.macroTwoPlayer || autoplay.macroDeaths.empty() || !autoplay.macroTuned ||
            autoplay.macroIdx >= autoplay.macro.size()) {
            mguard.searching = false;
            return;
        }
        int nowStep = autoplay.macroStepNow;
        int base = tickCount - nowStep;  // tick = base + macro step
        size_t from = autoplay.macroIdx;
        RoutePoint here { tickCount, nullptr, buf.appliedInput };
        if (!mguard.searching) {
            if (tickCount - mguard.lastCheck < st(12)) {
                return;
            }
            // only within 2 s before a death the macro had
            bool nearDeath = false;  // ("near" is a macro in Windows headers)
            for (int d : autoplay.macroDeaths) {
                if (d > nowStep && d - nowStep < st(480)) {
                    nearDeath = true;
                }
            }
            if (!nearDeath) {
                return;
            }
            mguard.lastCheck = tickCount;
            int length = st(240);
            auto flips = macroFlipsFrom(from, base);
            int lived = routeSim(layer, p1, here, flips, length, false);
            if (lived >= length) {
                return;
            }
            int dStep = nowStep + lived;
            bool known = false;
            for (int d : autoplay.macroDeaths) {
                if (std::abs(d - dStep) < st(30)) {
                    known = true;
                }
            }
            if (!known || lived < st(6)) {
                return;  // not the death it had (or too close to change anything)
            }
            if (mguardGaveUpAttempt == autoplay.attemptNo && std::abs(dStep - mguardGaveUpStep) < st(30)) {
                return;
            }
            mguard.searching = true;
            mguard.deathStep = dStep;
            mguard.need = std::min(length, lived + st(120));
            mguard.tries.clear();
            mguard.next = 0;
            // the inputs before the death, nearest first, each moved by 1..4 steps either way
            std::vector<size_t> idx;
            for (size_t i = from; i < autoplay.macro.size() && autoplay.macro[i].first <= dStep; ++i) {
                if (autoplay.macro[i].first > nowStep) {
                    idx.push_back(i);
                }
            }
            std::reverse(idx.begin(), idx.end());
            if (idx.size() > 6) {
                idx.resize(6);
            }
            for (int d : { 1, -1, 2, -2, 3, -3, 4, -4 }) {
                for (size_t i : idx) {
                    mguard.tries.push_back({ i, d });
                }
            }
            if (mguard.attemptLogged != autoplay.attemptNo) {
                mguard.attemptLogged = autoplay.attemptNo;
                say("macro guard: the ghost sees the macro die at step {} again: trying its inputs a little earlier or later", dStep);
            }
            return;
        }
        // searching: a few tries a tick
        for (int k = 0; k < 8 && mguard.next < mguard.tries.size(); ++k) {
            auto [i, d] = mguard.tries[mguard.next++];
            if (i < from || autoplay.macro[i].first + d <= nowStep) {
                continue;  // already played
            }
            auto flips = macroFlipsFrom(from, base, i, d);
            if (flips.empty()) {
                continue;
            }
            int lived = routeSim(layer, p1, here, flips, mguard.need, false);
            if (lived >= mguard.need) {
                int was = autoplay.macro[i].first;
                autoplay.macro[i].first += d;
                ++mguard.fixes;
                mguard.searching = false;
                say("macro guard: moved the {} at step {} by {:+d} step(s): the ghost gets past step {} that way", autoplay.macro[i].second ? "press" : "release",
                    was, d, mguard.deathStep);
                return;
            }
        }
        if (mguard.next >= mguard.tries.size()) {
            mguard.searching = false;
            mguardGaveUpStep = mguard.deathStep;
            mguardGaveUpAttempt = autoplay.attemptNo;
            say("macro guard: no small change gets past step {}: autoplay plans that part after the next death", mguard.deathStep);
        }
    }

    bool macroPlaying(PlayLayer* layer, PlayerObject* p1) {
        if (!macroUsable(layer)) {
            return false;
        }
        if (autoplay.macroByX) {
            return autoplay.macroIdx < autoplay.macro.size();
        }
        int now = macroNow(layer);
        bool gap = macroGapAt(now);
        if (gap != autoplay.macroInGap) {
            autoplay.macroInGap = gap;
            if (gap) {
                // test 82 (like Nova): the route starts from you holding the macro's own inputs and checks
                // them with the ghost; only where they'd die does it look for others (test 75 planned the
                // stretch from nothing, with half a second to do it)
                routeStart(layer, p1);
                if (route.active) {
                    int base = tickCount - autoplay.macroStepNow;
                    route.flips.clear();
                    route.groups.clear();
                    for (auto const& [m, down] : autoplay.macro) {
                        int t = base + m;
                        if (m >= autoplay.macroStepNow && t > tickCount) {
                            route.flips.push_back(t);
                            route.groups.push_back({ t, t });
                        }
                    }
                }
                say("autoplay: plans the stretch the macro dies in (from step {}), starting from the macro's own inputs", now);
            }
            else {
                // back to the macro: its button as it has it here
                size_t idx = 0;
                while (idx < autoplay.macro.size() && autoplay.macro[idx].first < now) {
                    ++idx;
                }
                autoplay.macroIdx = idx;
                autoplaySet(layer, idx > 0 && autoplay.macro[idx - 1].second);
                say("autoplay: back to the macro at step {}", now);
            }
        }
        return !gap && now < autoplay.macroEnd;
    }

    // the game's own button path (handleButton), as macro bots press
    void macroPress(PlayLayer* layer, bool down) {
        if (buf.appliedInput == down) {
            return;
        }
        buf.injecting = true;
        buf.appliedInput = down;
        layer->handleButton(down, 1, true);
        buf.injecting = false;
        ++autoplay.inputs;
        autoplay.attemptFlips.push_back({ autoplay.attemptTick, down });
        brainRecord(layer, down);
    }

    void macroApplyFix(PlayLayer* layer, PlayerObject* p1, int now);
    bool macroRecordAt(float x, float& y, float& r, bool second = false);
    bool macroPlaceAt(PlayLayer* layer, PlayerObject* p1, float x);
    // test 84: player 2's button in a 2-player level
    void macroPress2(PlayLayer* layer, bool down) {
        if (autoplay.held2 == down) {
            return;
        }
        buf.injecting = true;
        autoplay.held2 = down;
        layer->handleButton(down, 1, false);
        buf.injecting = false;
        ++autoplay.inputs;
    }

    // at the start of each game step, before the players move
    // alpha.26: after GJBaseGameLayer::processCommands, once a frame, as xdBot does (src/main.cpp,
    // handlePlaying): every input up to this frame, then every position record up to it (x, y, angle)
    void macroStepXd(PlayLayer* layer) {
        if (!autoplay.active || autoplay.layer != layer || autoplay.macro.empty() || layer->m_isPracticeMode || buf.simulating ||
            !macroUsable(layer) || layer->m_levelEndAnimationStarted || prog.failing) {
            return;
        }
        int frame = macroNow(layer);
        if (frame == autoplay.xdLastFrame && frame != 0) {
            return;
        }
        autoplay.xdLastFrame = frame;
        autoplay.macroStepNow = frame;
        auto* p1 = layer->m_player1;
        if (!p1) {
            return;
        }
        if (autoplay.macroSyncedFor != autoplay.attemptNo) {
            autoplay.macroSyncedFor = autoplay.attemptNo;
            autoplay.macroMidStart = !layer->m_startPosObject && p1->getPositionX() > 60.f;
            size_t idx = 0;
            while (idx < autoplay.macro.size() && autoplay.macro[idx].first < frame) {
                ++idx;
            }
            autoplay.macroIdx = idx;
            autoplay.macroIdx2 = 0;
            while (autoplay.macroIdx2 < autoplay.macroP2.size() && autoplay.macroP2[autoplay.macroIdx2].first < frame) {
                ++autoplay.macroIdx2;
            }
            autoplay.xdFixIdx = 0;
            while (autoplay.xdFixIdx < autoplay.macroFixes.size() && autoplay.macroFixes[autoplay.xdFixIdx].frame < frame) {
                ++autoplay.xdFixIdx;
            }
            autoplay.macroLogged = false;
            say("autoplay: playing the macro {} like xdBot from frame {}", autoplay.fromMacro, frame);
        }
        if (p1->m_isDead) {
            return;
        }
        while (autoplay.macroIdx < autoplay.macro.size() && frame >= autoplay.macro[autoplay.macroIdx].first) {
            macroPress(layer, autoplay.macro[autoplay.macroIdx].second);
            ++autoplay.macroIdx;
        }
        if (autoplay.macroTwoPlayer) {
            while (autoplay.macroIdx2 < autoplay.macroP2.size() && frame >= autoplay.macroP2[autoplay.macroIdx2].first) {
                macroPress2(layer, autoplay.macroP2[autoplay.macroIdx2].second);
                ++autoplay.macroIdx2;
            }
        }
        if (!macroFixesSetting) {
            return;
        }
        auto& fx = autoplay.macroFixes;
        auto* p2 = layer->m_player2;
        while (autoplay.xdFixIdx < fx.size() && frame >= fx[autoplay.xdFixIdx].frame) {
            auto const& f = fx[autoplay.xdFixIdx];
            if (f.x != 0.f && f.y != 0.f) {
                p1->setPosition({ f.x, f.y });
                ++autoplay.macroFixCount;
            }
            if (f.r != 0.f) {
                p1->setRotation(f.r);
            }
            if (layer->m_gameState.m_isDualMode && p2 && f.p2) {
                if (f.x2 != 0.f && f.y2 != 0.f) {
                    p2->setPosition({ f.x2, f.y2 });
                }
                if (f.r2 != 0.f) {
                    p2->setRotation(f.r2);
                }
            }
            ++autoplay.xdFixIdx;
        }
    }

    void macroStep(PlayLayer* layer) {
        if (!autoplay.active || autoplay.layer != layer || autoplay.macro.empty() || layer->m_isPracticeMode || buf.simulating || prog.failing) {
            return;
        }
        if (autoplay.macroXd) {
            return;  // alpha.26: after the game's commands (macroStepXd)
        }
        if (progressPerStep <= 0) {
            return;  // one more step to know how the counter moves
        }
        autoplay.macroStepNow = macroNow(layer);
        if (!macroUsable(layer)) {
            if (autoplay.macroSyncedFor != autoplay.attemptNo) {
                autoplay.macroSyncedFor = autoplay.attemptNo;
                say("autoplay: the macro {} has no position records, so it only plays from the level's start: autoplay plays this start position itself",
                    autoplay.fromMacro);
            }
            return;
        }
        auto* p1 = layer->m_player1;
        if (!p1 || p1->m_isDead || (autoplay.takeOver && tickCount < autoplay.userUntil)) {
            return;
        }
        int now = macroNow(layer);
        float px = p1->getPositionX();
        // the macro picks up where the attempt is: by step from the level's start, by x from a start pos
        if (autoplay.macroSyncedFor != autoplay.attemptNo) {
            autoplay.macroSyncedFor = autoplay.attemptNo;
            autoplay.macroMidStart = !layer->m_startPosObject && px > 60.f;
            autoplay.macroLastPx = -1.f;
            autoplay.fixPtr = 0;
            autoplay.macroNudged.clear();
            size_t idx = 0;
            while (idx < autoplay.macro.size() && (autoplay.macroByX ? autoplay.macroX[idx] <= px : autoplay.macro[idx].first < now)) {
                ++idx;
            }
            autoplay.macroIdx = idx;
            autoplay.macroLogged = false;
            macroPress(layer, idx > 0 && autoplay.macro[idx - 1].second);
            if (autoplay.macroTwoPlayer) {
                size_t i2 = 0;
                bool byX2 = autoplay.macroByX && autoplay.macroX2.size() == autoplay.macroP2.size();
                while (i2 < autoplay.macroP2.size() && (byX2 ? autoplay.macroX2[i2] <= px : autoplay.macroP2[i2].first < now)) {
                    ++i2;
                }
                autoplay.macroIdx2 = i2;
                autoplay.held2 = !(i2 > 0 && autoplay.macroP2[i2 - 1].second);  // so the next line presses it either way
                macroPress2(layer, i2 > 0 && autoplay.macroP2[i2 - 1].second);
            }
            say("autoplay: playing the macro {} (it comes first) from {}", autoplay.fromMacro,
                autoplay.macroByX ? fmt::format("x {:.0f}", px) : fmt::format("step {}", now));
        }
        if (!autoplay.macroByX && (now >= autoplay.macroEnd || macroGapAt(now))) {
            return;
        }
        if (!autoplay.macroByX && autoplay.macroInGap) {
            return;  // leaving a gap is handled once a step in macroPlaying
        }
        // alpha.10: played by position an input goes in on the step nearest its x (not the first step
        // past it), and you're put exactly where the bot was when it pressed: Grief's mini wave let go
        // up to a step late and peaked 2.6 units higher than the bot, into a spike (1.7%)
        float dx = autoplay.macroLastPx >= 0.f ? px - autoplay.macroLastPx : 0.f;
        autoplay.macroLastPx = px;
        if (dx < 0.f || dx > 8.f) {
            dx = 0.f;
        }
        float ahead = autoplay.macroForceX ? dx * 0.5f : 0.f;
        while (autoplay.macroIdx < autoplay.macro.size() &&
               (autoplay.macroByX ? autoplay.macroX[autoplay.macroIdx] <= px + ahead : autoplay.macro[autoplay.macroIdx].first <= now)) {
            if (!autoplay.macroLogged) {
                autoplay.macroLogged = true;
                say("macro: an input for step {} went in at step {} (x {:.1f})", autoplay.macro[autoplay.macroIdx].first, now, px);
            }
            if (autoplay.macroForceX && macroFixesSetting && dx > 0.f) {
                float mx = autoplay.macroX[autoplay.macroIdx];
                if (std::abs(mx - px) <= dx && macroPlaceAt(layer, p1, mx)) {
                    px = mx;
                }
            }
            macroPress(layer, autoplay.macro[autoplay.macroIdx].second);
            ++autoplay.macroIdx;
        }
        if (autoplay.macroTwoPlayer) {
            bool byX = autoplay.macroByX && autoplay.macroX2.size() == autoplay.macroP2.size();
            while (autoplay.macroIdx2 < autoplay.macroP2.size() &&
                   (byX ? autoplay.macroX2[autoplay.macroIdx2] <= px + ahead : autoplay.macroP2[autoplay.macroIdx2].first <= now)) {
                // alpha.11: as with player 1's list: you're put on the bot's spot as it presses (Grief's
                // clicks are all in this list)
                if (byX && autoplay.macroForceX && macroFixesSetting && dx > 0.f) {
                    float mx = autoplay.macroX2[autoplay.macroIdx2];
                    if (std::abs(mx - px) <= dx && macroPlaceAt(layer, p1, mx)) {
                        px = mx;
                    }
                }
                macroPress2(layer, autoplay.macroP2[autoplay.macroIdx2].second);
                ++autoplay.macroIdx2;
            }
        }
        // alpha.13: the nudge at a spot it keeps dying at; alpha.15: after the presses and just before
        // the spot (10 units): alpha.14 nudged 25 before, and the press after it snapped you back
        if (autoplay.macroForceX && dx > 0.f && !autoplay.macroNudges.empty()) {
            for (auto const& [k, n] : autoplay.macroNudges) {
                if (n > 0 && n <= 3 && px >= k - 10.f && px < k - 2.f && !autoplay.macroNudged.contains(k)) {
                    autoplay.macroNudged.insert(k);
                    float nx = px + dx * MACRO_NUDGE[n];
                    if (macroPlaceAt(layer, p1, nx)) {
                        say("macro: moved {:.2f} units along the bot's path at x {:.1f} (before the spot at x {})", nx - px, px, k);
                        px = nx;
                    }
                    else {
                        say("macro: couldn't move you along the bot's path at x {:.1f} (no record there)", px);
                    }
                }
            }
        }
        macroApplyFix(layer, p1, now);
    }

    // test 89 (as xdBot plays its macros): the bot's position record nearest where you are (by x, the
    // part that doesn't drift) puts you back on the macro's height and angle when you're slightly off,
    // so small physics differences don't add up into a death
    // alpha.10: the bot's height and angle at exactly this x, between its two records around it
    // (the nearest record alone was up to half a record off; with a 360 TPS macro at 240 that's enough
    // for Grief's mini wave to graze a spike)
    bool macroRecordAt(float x, float& y, float& r, bool second) {
        auto& fx = autoplay.macroFixes;
        if (fx.size() < 2) {
            return false;
        }
        if (autoplay.fixPtr >= fx.size() || fx[autoplay.fixPtr].x > x + 50.f) {
            autoplay.fixPtr = 0;
        }
        while (autoplay.fixPtr + 1 < fx.size() && fx[autoplay.fixPtr + 1].x <= x) {
            ++autoplay.fixPtr;
        }
        auto const& a = fx[autoplay.fixPtr];
        // alpha.14: player 2's record too (dual parts)
        auto ya = [&](MacroFix const& f) { return second ? f.y2 : f.y; };
        auto ra = [&](MacroFix const& f) { return second ? f.r2 : f.r; };
        if (second && !a.p2) {
            return false;
        }
        if (autoplay.fixPtr + 1 >= fx.size()) {
            y = ya(a);
            r = ra(a);
            return std::abs(a.x - x) <= 2.5f;
        }
        auto const& b = fx[autoplay.fixPtr + 1];
        float span = b.x - a.x;
        if (x < a.x - 2.5f || span <= 0.f || span > 5.f || (second && !b.p2)) {
            if (std::abs(a.x - x) > 2.5f) {
                return false;
            }
            y = ya(a);
            r = ra(a);
            return true;
        }
        float t = std::clamp((x - a.x) / span, 0.f, 1.f);
        y = ya(a) + (ya(b) - ya(a)) * t;
        float dr = std::remainder(ra(b) - ra(a), 360.f);
        r = ra(a) + dr * t;
        return true;
    }

    // alpha.14: you (and player 2 in a dual part) put on the bot's spot at this x. Alpha.13 left dual
    // parts out, and Grief's 36.1% is one: the nudges never happened
    bool macroPlaceAt(PlayLayer* layer, PlayerObject* p1, float x) {
        float y, r;
        if (!macroRecordAt(x, y, r) || std::abs(y - p1->getPositionY()) > 20.f) {
            return false;
        }
        float shift = x - p1->getPositionX();
        p1->setPosition({ x, y });
        p1->setRotation(r);
        auto* p2 = layer->m_player2;
        if (layer->m_gameState.m_isDualMode && p2 && !p2->m_isDead) {
            float y2, r2;
            if (macroRecordAt(x, y2, r2, true) && std::abs(y2 - p2->getPositionY()) <= 20.f) {
                p2->setPosition({ p2->getPositionX() + shift, y2 });
                p2->setRotation(r2);
            }
            else {
                p2->setPositionX(p2->getPositionX() + shift);
            }
        }
        return true;
    }

    void macroApplyFix(PlayLayer* layer, PlayerObject* p1, int now) {
        if (autoplay.macroFixes.empty() || !macroFixesSetting) {
            return;
        }
        auto& fx = autoplay.macroFixes;
        float px = p1->getPositionX();
        MacroFix const* best = nullptr;
        bool dualNow = layer->m_gameState.m_isDualMode && layer->m_player2 && !layer->m_player2->m_isDead;
        // v3.1.1: a brain run's records (every 3 steps and at each click, same TPS): the bot's height
        // between the two records around your x, near this step
        if (autoplay.macroIsBrain) {
            auto it = std::lower_bound(fx.begin(), fx.end(), now - 8, [](MacroFix const& f, int v) { return f.frame < v; });
            for (; it != fx.end() && std::next(it) != fx.end() && it->frame <= now + 8; ++it) {
                auto const& a = *it;
                auto const& b = *std::next(it);
                if (a.x <= px && px <= b.x && b.x - a.x < 12.f && b.frame - a.frame <= 4) {
                    float t = b.x > a.x ? (px - a.x) / (b.x - a.x) : 0.f;
                    auto put = [&](PlayerObject* p, float ya, float yb, float ra, float rb) {
                        float y = ya + (yb - ya) * t;
                        float dy = y - p->getPositionY();
                        if (std::abs(dy) < 0.01f || std::abs(dy) > 20.f) {
                            return;
                        }
                        p->setPositionY(y);
                        p->setRotation(ra + std::remainder(rb - ra, 360.f) * t);
                        ++autoplay.macroFixCount;
                        autoplay.macroFixMax = std::max(autoplay.macroFixMax, std::abs(dy));
                    };
                    put(p1, a.y, b.y, a.r, b.r);
                    if (dualNow && a.p2 && b.p2) {
                        put(layer->m_player2, a.y2, b.y2, a.r2, b.r2);
                    }
                    break;
                }
            }
            return;
        }
        if (autoplay.macroForceX) {
            float y, r;
            if (macroRecordAt(px, y, r)) {
                float dy = y - p1->getPositionY();
                if (std::abs(dy) >= 0.01f && std::abs(dy) <= 60.f) {
                    p1->setPositionY(y);
                    p1->setRotation(r);
                    ++autoplay.macroFixCount;
                    autoplay.macroFixMax = std::max(autoplay.macroFixMax, std::abs(dy));
                }
            }
            // alpha.14: player 2 in a dual part too, at the same x
            if (dualNow && macroRecordAt(px, y, r, true)) {
                auto* p2 = layer->m_player2;
                float dy = y - p2->getPositionY();
                if (std::abs(dy) >= 0.01f && std::abs(dy) <= 60.f) {
                    p2->setPositionY(y);
                    p2->setRotation(r);
                }
            }
            return;
        }
        if (autoplay.macroForceX) {
            // v3.1.1: by x (its frames are another TPS's): a pointer that moves along with you
            if (autoplay.fixPtr >= fx.size() || fx[autoplay.fixPtr].x > px + 50.f) {
                autoplay.fixPtr = 0;
            }
            while (autoplay.fixPtr + 1 < fx.size() && fx[autoplay.fixPtr + 1].x <= px) {
                ++autoplay.fixPtr;
            }
            for (size_t i = autoplay.fixPtr; i < fx.size() && i < autoplay.fixPtr + 3; ++i) {
                if (!best || std::abs(fx[i].x - px) < std::abs(best->x - px)) {
                    best = &fx[i];
                }
            }
        }
        else {
            auto it = std::lower_bound(fx.begin(), fx.end(), now - 3, [](MacroFix const& f, int v) { return f.frame < v; });
            for (; it != fx.end() && it->frame <= now + 2; ++it) {
                if (!best || std::abs(it->x - px) < std::abs(best->x - px)) {
                    best = &*it;
                }
            }
        }
        if (!best || std::abs(best->x - px) > 2.5f) {
            return;  // no record here, or you're somewhere else (a teleport): leave it
        }
        // v3.1.1: never into a block or a spike (a 6-unit fix pushed Penumbral's wave into the ceiling:
        // a death with no object). The player's box at the new height is checked against what's there.
        // alpha.21: only a fix that puts you deep inside a block (4 units) or into a spike's hitbox is left
        // out. Alpha.4 counted touching too, so a cube on the ground or riding a block lost its fixes
        // (Heliopolis: 93 left out an attempt, dead at 7.1%; v3.1.0, with no check, finished it)
        auto blocked = [&](PlayerObject* p, float dy) {
            auto full = p->getObjectRect();
            full.origin.y += dy;
            auto r = full;
            r.origin.x += 4.f;
            r.origin.y += 4.f;
            r.size.width = std::max(1.f, r.size.width - 8.f);
            r.size.height = std::max(1.f, r.size.height - 8.f);
            int b = static_cast<int>(std::floor(p->getPositionX() / 64.f));
            for (int k = b - 1; k <= b + 1; ++k) {
                auto it = buf.objIndex.find(k);
                if (it == buf.objIndex.end()) {
                    continue;
                }
                for (auto* o : it->second) {
                    auto t = o->m_objectType;
                    if (o->m_isDisabled || o->m_isDisabled2) {
                        continue;
                    }
                    if (t == GameObjectType::Solid && o->getObjectRect().intersectsRect(r)) {
                        return true;
                    }
                    if ((t == GameObjectType::Hazard || t == GameObjectType::AnimatedHazard) && o->getObjectRect().intersectsRect(full)) {
                        return true;
                    }
                }
            }
            return false;
        };
        // alpha.25: as xdBot plays its macros: you're put on the record's spot, x and y (the x only when
        // it's close, so a teleport isn't undone), with no check against what's there. Alpha.4 left out
        // records that touched a spike's box in this game, and those were the ones near spikes: Society
        // (2, 14 left out) and Heliopolis (34) died there; v3.1.0, with no check, finished Heliopolis
        auto fix = [&](PlayerObject* p, float x, float y, float r) {
            float dy = y - p->getPositionY();
            float dx = x - p->getPositionX();
            if ((std::abs(dy) < 0.01f && std::abs(dx) < 0.01f) || std::abs(dy) > (autoplay.macroForceX ? 60.f : 20.f)) {
                return;
            }
            if (!autoplay.macroForceX && std::abs(dx) <= 2.5f) {
                p->setPosition({ x, y });
            }
            else {
                p->setPositionY(y);
            }
            p->setRotation(r);
            ++autoplay.macroFixCount;
            autoplay.macroFixMax = std::max(autoplay.macroFixMax, std::abs(dy));
        };
        (void)blocked;
        float shiftX = std::abs(best->x - p1->getPositionX()) <= 2.5f ? best->x - p1->getPositionX() : 0.f;
        fix(p1, best->x, best->y, best->r);
        if (best->p2 && layer->m_gameState.m_isDualMode && layer->m_player2 && !layer->m_player2->m_isDead) {
            auto* p2 = layer->m_player2;
            fix(p2, p2->getPositionX() + shiftX, best->y2, best->r2);
        }
    }

    void autoplayTick(PlayLayer* layer, PlayerObject* p1) {
        if (!autoplay.active || autoplay.layer != layer || p1->m_isDead || !buf.ghost1 || buf.owner != layer) {
            return;
        }
        measureProgress(layer);  // test 74: once a physics step
        // the progression: you playing with Take Over isn't the bot's attempt; while its mistake is
        // made autoplay's inputs stay off
        if (prog.running && autoplay.takeOver && tickCount < autoplay.userUntil) {
            progStopAttempt();
        }
        if (progTick(layer)) {
            return;
        }
        // v3.1.1: the run's position every 3 steps (for the global brain)
        {
            int step = static_cast<int>(layer->m_gameState.m_currentProgress) / std::max(1, progressPerStepNow());
            if (step % 3 == 0) {
                brainRecordPos(layer, step);
            }
        }
        // Take Over: your clicks go first; the bot plans again once you've stopped for a moment
        if (autoplay.takeOver && tickCount < autoplay.userUntil) {
            autoplay.plan.clear();
            autoplay.verifyAt = -1;
            return;
        }
        int at = autoplay.attemptTick++;
        if (at % trailEvery() == 0 && static_cast<size_t>(at / trailEvery()) == autoplay.attemptTrail.size()) {
            autoplay.attemptTrail.push_back(p1->getPosition());
        }
        // what it learned in earlier attempts: replayed exactly, no searching
        // (not in an attempt autoplay was started in the middle of: the inputs are from the start)
        // v3.0 test 40: not while the route plans (it replayed the inputs that led into a dead end
        // right up to it, so the route had no room: Stereo Madness 60%, 3 deaths on the same tick).
        // Only a whole level learned to the end is replayed.
        // test 70: a macro: played by the game's step counter from the start of the attempt, the way
        // bots play it, up to where it keeps dying (then the route plans from there)
        // test 72: the macro is pressed at the start of the game's step (macroStep, from
        // GJBaseGameLayer::processCommands) the way bots play macros; here autoplay just doesn't plan
        // while the macro plays
        if (macroPlaying(layer, p1)) {
            macroGuard(layer, p1);  // v3.1.1
            return;
        }
        bool replayOk = autoplay.macro.empty();  // test 43: back on, up to 3 s before the last death (see autoplayDied); test 70: not with a macro
        if (replayOk && !layer->m_isPracticeMode && !autoplay.userTouched && at < autoplay.knownUntil) {
            while (autoplay.replayIdx < autoplay.known.size() && autoplay.known[autoplay.replayIdx].first <= at) {
                if (autoplay.known[autoplay.replayIdx].first == at) {
                    autoplaySet(layer, autoplay.known[autoplay.replayIdx].second);
                }
                ++autoplay.replayIdx;
            }
            return;
        }
        bool dual = layer->m_gameState.m_isDualMode && layer->m_player2;
        // v3.0 test 27: the long route (not in dual parts: the short planner does those)
        if (!dual && routeTick(layer, p1, at)) {
            return;
        }
        if (dual && route.active) {
            routeReset();
        }
        auto* p2 = dual ? layer->m_player2 : nullptr;
        bool holdMode = p1->m_isDart || p1->m_isShip || (p2 && (p2->m_isDart || p2->m_isShip));
        // v3.0 test 17: the plan reaches 1.5 s ahead (300 ticks flying, 360 on the ground) and is
        // extended at its far end every frame. A hard part is planned for while it's still far
        // away (dozens of frames of search instead of one or two), and the next few ticks are
        // already settled, so nothing is decided at the last moment.
        bool flyer = isFlying(p1) || (p2 && isFlying(p2));
        PlanCtx c { layer, p1, p2, dual, st(flyer ? 300 : 360), buf.appliedInput, holdMode };
        c.at = at;
        c.banned = layer->m_isPracticeMode ? nullptr : &autoplay.banned;

        // follow the plan: flips due now (the queued plans were built before it, so they go)
        while (!autoplay.plan.empty() && autoplay.plan.front() <= tickCount) {
            autoplay.plan.erase(autoplay.plan.begin());
            autoplayFlip(layer);
            clearQueue();
        }
        c.held0 = buf.appliedInput;
        if (tickCount < autoplay.verifyAt) {
            return;
        }
        unsigned frame = CCDirector::get()->getTotalFrames();
        if (frame != autoplay.frame) {
            autoplay.frame = frame;
            autoplay.frameMs = 0.0;
        }
        // v3.0 test 17: about 45% of a frame for planning (so the frame rate holds at any FPS),
        // at most 8 ms on PC and 5 ms on phones
        double frameMs = std::max(1.0, CCDirector::get()->getDeltaTime() * 1000.0);
#ifdef GEODE_IS_MOBILE
        double frameBudget = std::clamp(frameMs * 0.45, 2.0, 5.0);
#else
        double frameBudget = std::clamp(frameMs * 0.45, 2.0, 8.0);
#endif
        if (at < st(6)) {
            frameBudget *= 3.0;  // the first ticks of an attempt or a respawn: plan properly at once
        }
        double left = frameBudget - autoplay.frameMs;
        if (autoplay.generating) {
            left = 3.0;  // test 26: short looks while it's safe, long ones only near a crash (below)
        }
        if (left < 0.25) {
            return;  // this frame's time is used up: keep following the plan, look again next frame
        }
        autoplay.searchStart = std::chrono::steady_clock::now();
        autoplay.searchCap = left;

        float savedStep = buf.firstStep;
        buf.firstStep = 1.f;  // autoplay acts at the start of a tick: the ghost's first step is whole
        buf.fullHorizon = true;
        std::vector<int> rel;
        for (int t : autoplay.plan) {
            rel.push_back(t - tickCount);
        }
        bool seeded = false;
        if (rel.empty() && c.held0 && !c.holdMode) {
            rel.push_back(0);  // outside wave / ship, holding means jumping again and again: let go
            seeded = true;
        }
        autoplay.sims = 0;
        int survived = simulatePlan(c, rel);
        bool changed = seeded;
        if (survived < st(30)) {
            // a crash is close: this frame may take longer (a tiny hitch beats a death)
            autoplay.searchCap = std::max(autoplay.searchCap, autoplay.generating ? 40.0 : frameBudget * 2.0);
        }
        if (survived >= c.horizon) {
            autoplay.stuck = 0;
        }
        else {
            // v3.0 test 20: work through the queue of plans, carrying on from last frame
            std::vector<int> curAbs;
            for (int t : rel) {
                curAbs.push_back(tickCount + t);
            }
            if (autoplay.queue.empty()) {
                autoplay.seen.clear();
                autoplay.seen.insert(curAbs);
                simulatePlan(c, rel);  // for the orbs it touches
                auto orbs = buf.orbTouches;
                enqueueChildren(c, curAbs, survived, orbs);
                autoplay.queueBase = tickCount;
            }
            int startLen = survived;
            while (!autoplay.queue.empty() && !planOutOfTime() && survived < c.horizon) {
                std::pop_heap(autoplay.queue.begin(), autoplay.queue.end());
                auto item = std::move(autoplay.queue.back());
                autoplay.queue.pop_back();
                std::vector<int> r;
                bool stale = false;
                for (int t : item.plan) {
                    stale = stale || t < tickCount;
                    r.push_back(t - tickCount);
                }
                if (stale) {
                    continue;
                }
                int len = simulatePlan(c, r);
                auto orbs = buf.orbTouches;
                if (len > item.score && !item.plan.empty()) {
                    // the newest press: the first flip added after the parent (a tap adds two)
                    int pressIndex = static_cast<int>(item.plan.size()) - 1;
                    if (pressIndex > 0 && !c.holdMode) {
                        bool tapRelease = (c.held0 != (pressIndex % 2 == 1)) && item.plan[pressIndex] - item.plan[pressIndex - 1] <= st(10);
                        if (tapRelease) {
                            --pressIndex;
                        }
                    }
                    enqueueNeighbours(c, item.plan, len, pressIndex);
                }
                if (len > survived) {
                    // only a plan that really lasts longer replaces the current one (v3.0 test 16
                    // also switched to equally bad plans: the wave turned for no reason)
                    rel = r;
                    survived = len;
                    changed = true;
                }
                if (len < c.horizon) {
                    enqueueChildren(c, item.plan, len, orbs);
                }
            }
            bool timedOut = planOutOfTime();
            if (survived > startLen) {
                autoplay.stuck = 0;
            }
            else if (autoplay.queue.empty() && (!timedOut || ++autoplay.stuck >= 3)) {
                // nothing better from here: take back the last flip that isn't about to happen, mark
                // it as failed there, and look for another way from the shorter plan
                autoplay.stuck = 0;
                for (size_t i = rel.size(); i-- > 0;) {
                    if (rel[i] > st(12)) {
                        if (c.banned) {
                            autoplay.banned.insert(at + rel[i]);
                        }
                        if (autoplay.reports < 8) {
                            ++autoplay.reports;
                            say("autoplay backs up at tick {} ({}): drops the flip at tick {} (plan lasted {} of {})", at,
                                MODE_NAMES[modeIndex(p1, p2)], at + rel[i], survived, c.horizon);
                        }
                        rel.resize(i);
                        changed = true;
                        survived = simulatePlan(c, rel);
                        clearQueue();
                        break;
                    }
                }
            }
        }
        // v3.0 test 18: when the plan still crashes soon, what kills the ghost (logged at a death)
        if (survived < c.horizon && survived < st(90)) {
            buf.captureKiller = true;
            buf.killerSeen = false;
            buf.baseTouchedDown = false;
            buf.baseEscape = -1;
            simulatePlan(c, rel);
            buf.captureKiller = false;
            if (buf.killerSeen) {
                autoplay.killer = fmt::format("ghost hit object {} (type {}{}{}) at x {:.0f} y {:.0f} when at x {:.0f} y {:.0f}", buf.killerId,
                    buf.killerType, buf.killerNoTouch ? ", no-touch" : "", buf.killerDisabled ? ", disabled" : "", buf.killerRect.getMidX(),
                    buf.killerRect.getMidY(), buf.ghostDeathRect.getMidX(), buf.ghostDeathRect.getMidY());
            }
            else {
                autoplay.killer = "ghost didn't hit an object (fell out of the level, or stopped)";
            }
        }
        else {
            autoplay.killer = "ghost thought this was safe";
        }
        buf.fullHorizon = false;
        buf.firstStep = savedStep;
        sweepGhostLayer();
        autoplay.frameMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - autoplay.searchStart).count();
        if (changed) {
            autoplay.plan.clear();
            for (int t : rel) {
                autoplay.plan.push_back(tickCount + t);
            }
            // flips due right now
            while (!autoplay.plan.empty() && autoplay.plan.front() <= tickCount) {
                autoplay.plan.erase(autoplay.plan.begin());
                autoplayFlip(layer);
            }
        }
        autoplay.planSafeUntil = at + survived;
        // a full plan is re-checked every few ticks; one that's still short keeps being worked on
        // (within the frame's time)
        autoplay.verifyAt = tickCount + (survived >= c.horizon ? st(8) : 1);
    }

}

// Choose Macro: the macros of this level on every site, the player picks one
class MacroPicker : public geode::Popup {
    int m_level = 0;
    std::vector<MacroChoice> m_list;
    CCLabelBMFont* m_status = nullptr;
    geode::ScrollLayer* m_scroll = nullptr;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);

    static constexpr float PW = 400.f, PH = 260.f;

public:
    ~MacroPicker() override { *m_alive = false; }

    static MacroPicker* create() {
        auto* ret = new MacroPicker();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }

    bool init() {
        if (!Popup::init(PW, PH, "GJ_square01.png")) {
            return false;
        }
        this->setTitle("Choose Macro");
        auto* pl = GameManager::get()->m_playLayer;
        if (!pl || !pl->m_level) {
            return false;
        }
        m_level = pl->m_level->m_levelID.value();
        std::string name = pl->m_level->m_levelName;
        std::string print = levelFingerprint(pl->m_level);
        int tps = static_cast<int>(settingTps());
        m_status = CCLabelBMFont::create("Looking on the global brain, Hyperbolus, MacroDash and Astral...", "chatFont.fnt");
        m_status->setScale(0.7f);
        m_status->setPosition({ PW / 2.f, PH / 2.f });
        m_mainLayer->addChild(m_status);
        auto alive = m_alive;
        int level = m_level;
        std::thread([alive, level, name, print, tps, this] {
            auto list = listMacroChoices(level, name, print, tps);
            queueInMainThread([alive, list, this] {
                if (*alive) {
                    showList(list);
                }
            });
        }).detach();
        return true;
    }

    void showList(std::vector<MacroChoice> const& list) {
        m_list = list;
        if (m_list.empty()) {
            m_status->setString("No site has a macro of this level.");
            return;
        }
        m_status->setVisible(false);
        float vw = PW - 30.f, vh = PH - 60.f, rowH = 34.f;
        m_scroll = geode::ScrollLayer::create({ vw, vh });
        m_scroll->setPosition({ 15.f, 15.f });
        m_mainLayer->addChild(m_scroll);
        float total = std::max(vh, rowH * m_list.size());
        m_scroll->m_contentLayer->setContentSize({ vw, total });
        auto* menu = CCMenu::create();
        menu->setPosition({ 0.f, 0.f });
        menu->setContentSize({ vw, total });
        m_scroll->m_contentLayer->addChild(menu);
        for (size_t i = 0; i < m_list.size(); ++i) {
            auto const& c = m_list[i];
            float y = total - rowH * (i + 0.5f);
            std::string top = fmt::format("[{}] {}", c.o.source, c.o.file);
            std::string sub;
            if (c.brain) {
                sub = fmt::format("{} inputs, replayed to the end {} time{}, failed {}", c.inputs, c.replays, c.replays == 1 ? "" : "s", c.fails);
            }
            else {
                if (!c.o.author.empty()) sub += "by " + c.o.author;
                if (c.tps > 0) sub += fmt::format("{}{} TPS", sub.empty() ? "" : "  ", c.tps);
                if (c.o.gameVersion > 0.0) sub += fmt::format("{}GD {:.4g}", sub.empty() ? "" : "  ", c.o.gameVersion);
                if (c.o.downloads > 0) sub += fmt::format("{}{} downloads", sub.empty() ? "" : "  ", c.o.downloads);
                if (c.o.approved) sub += "  approved";
                if (!c.o.notes.empty()) sub += "  \"" + c.o.notes.substr(0, 40) + "\"";
            }
            auto* t = CCLabelBMFont::create(top.c_str(), "bigFont.fnt");
            t->setAnchorPoint({ 0.f, 0.5f });
            t->setPosition({ 4.f, y + 6.f });
            t->limitLabelWidth(vw - 80.f, 0.4f, 0.1f);
            menu->addChild(t);
            auto* s = CCLabelBMFont::create(sub.c_str(), "chatFont.fnt");
            s->setAnchorPoint({ 0.f, 0.5f });
            s->setPosition({ 4.f, y - 8.f });
            s->limitLabelWidth(vw - 80.f, 0.55f, 0.1f);
            s->setColor({ 200, 200, 220 });
            menu->addChild(s);
            auto* spr = ButtonSprite::create("Use", "goldFont.fnt", "GJ_button_01.png", 0.6f);
            auto* b = CCMenuItemSpriteExtra::create(spr, this, menu_selector(MacroPicker::onUse));
            b->setTag(static_cast<int>(i));
            b->setPosition({ vw - 30.f, y });
            menu->addChild(b);
        }
        m_scroll->scrollToTop();
    }

    void onUse(CCObject* sender) {
        int i = static_cast<CCNode*>(sender)->getTag();
        if (i < 0 || i >= static_cast<int>(m_list.size())) {
            return;
        }
        useMacroChoice(m_level, m_list[i]);
        this->onClose(nullptr);
    }
};

// The window (Ctrl+Q): start / stop, Take Over, the macro buttons, and the mod's settings.
// The Progression window: the level's target, the attempt it is at, the locked checkpoints and
// the total attempts the game has saved for it; with what the next attempts will be.
class ProgressionPopup : public geode::Popup {
    static constexpr float PW = 380.f, PH = 286.f;
    Ref<GJGameLevel> m_level;
    geode::TextInput* m_target = nullptr;
    geode::TextInput* m_jump = nullptr;
    geode::TextInput* m_total = nullptr;
    geode::TextInput* m_checkpoints = nullptr;
    CCLabelBMFont* m_preview = nullptr;

public:
    static inline std::function<void()> s_changed;  // the main window shows the new numbers

private:
    // where runs start in the level being played (0 outside a level)
    float startNow() {
        auto* layer = GameManager::get()->m_playLayer;
        return layer && layer->m_level == m_level.data() && autoplay.active ? prog.start : 0.f;
    }

    geode::TextInput* addRow(char const* name, float y, char const* filter, size_t most) {
        auto* label = CCLabelBMFont::create(name, "bigFont.fnt");
        label->setScale(0.34f);
        label->setAnchorPoint({ 0.f, 0.5f });
        label->setPosition({ 18.f, y });
        m_mainLayer->addChild(label);
        auto* input = geode::TextInput::create(120.f, "", "bigFont.fnt");
        input->setFilter(filter);
        input->setMaxCharCount(most);
        input->setScale(0.7f);
        input->setPosition({ PW - 64.f, y });
        m_mainLayer->addChild(input);
        return input;
    }

    void fill() {
        progLoad(m_level);
        auto const& m = prog.memory;
        m_target->setString(std::to_string(m.target));
        m_jump->setString(std::to_string(m.attempts + 1));
        m_total->setString(std::to_string(m_level->m_attempts.value()));
        m_checkpoints->setString(forecast::checkpointsText(m));
        showPreview();
    }

    void showPreview() {
        auto const& m = prog.memory;
        float start = startNow();
        auto text = fmt::format("{}\n{}", progCountText(0.f), progUpcoming(0.f, 6));
        if (!forecast::fromStart(start)) {
            text += fmt::format("\n{}\n{}", progCountText(start), progUpcoming(start, 6));
        }
        auto practiced = forecast::practicedText(m);
        if (!practiced.empty()) {
            text += "\nPracticed: " + practiced;
        }
        m_preview->setString(text.c_str());
        m_preview->limitLabelWidth(PW - 30.f, 0.55f, 0.2f);
    }

    static int64_t number(std::string const& text, int64_t fallback) {
        try {
            return text.empty() ? fallback : std::stoll(text);
        }
        catch (...) {
            return fallback;
        }
    }

    void onApply(CCObject*) {
        progLoad(m_level);
        auto const& m = prog.memory;
        int64_t target = number(m_target->getString(), m.target);
        int64_t jump = number(m_jump->getString(), m.attempts + 1);
        int64_t total = number(m_total->getString(), m_level->m_attempts.value());
        if (target != m.target) {
            int64_t before = m.target;
            progSetTarget(target);
            say("progression: the level is now beaten at attempt {} (was {}): {} left", prog.memory.target, before,
                forecast::remaining(prog.memory, 0.f));
        }
        // the saved total first: the progression counts on from it; a number typed in "next attempt" wins
        if (total != m_level->m_attempts.value()) {
            setLevelAttempts(m_level, static_cast<int>(std::clamp<int64_t>(total, 0, 2000000000)));
        }
        else if (jump != prog.memory.attempts + 1) {
            progJumpTo(jump);
            say("progression: jumped to attempt {}: it will end at {}", prog.memory.attempts + 1,
                progPercent(forecast::outcome(prog.memory, 0.f, prog.memory.attempts + 1)));
        }
        std::string cps = m_checkpoints->getString();
        if (cps != forecast::checkpointsText(prog.memory)) {
            progSetCheckpoints(cps);
            say("progression: checkpoints locked: {}", prog.memory.checkpoints.empty() ? std::string("none") : forecast::checkpointsText(prog.memory));
        }
        // an attempt in progress keeps the percentage it started with; the next one uses the new numbers
        fill();
        hudRefresh(GameManager::get()->m_playLayer);
        if (s_changed) {
            s_changed();
        }
    }

    void onReset(CCObject*) {
        Ref<ProgressionPopup> self = this;
        createQuickPopup("Reset Progression",
            "Start this level's progression again? The target goes back to the default, and the checkpoints, the attempt it is at and the "
            "practiced runs are wiped. (The total attempts the game has saved stay as they are.)",
            "Cancel", "Reset", [self](FLAlertLayer*, bool reset) {
                if (!reset) {
                    return;
                }
                progReset(self->m_level);
                self->fill();
                hudRefresh(GameManager::get()->m_playLayer);
                if (s_changed) {
                    s_changed();
                }
            });
    }

protected:
    bool init(GJGameLevel* level) {
        if (!Popup::init(PW, PH, "GJ_square01.png")) {
            return false;
        }
        m_level = level;
        this->setTitle("Attempt Progression");
        auto* name = CCLabelBMFont::create(std::string(level->m_levelName).c_str(), "goldFont.fnt");
        name->setPosition({ PW / 2.f, PH - 40.f });
        name->limitLabelWidth(PW - 40.f, 0.6f, 0.2f);
        m_mainLayer->addChild(name);

        m_target = addRow("Beat the level at attempt", PH - 64.f, "0123456789", 9);
        m_jump = addRow("Next attempt number (jump)", PH - 90.f, "0123456789", 9);
        m_total = addRow("Level total attempts (saved)", PH - 116.f, "0123456789", 9);
        auto* label = CCLabelBMFont::create("Checkpoints: attempt:percent, ...  (200:60, 500:87, 762:97)", "bigFont.fnt");
        label->setScale(0.28f);
        label->setAnchorPoint({ 0.f, 0.5f });
        label->setPosition({ 18.f, PH - 138.f });
        m_mainLayer->addChild(label);
        m_checkpoints = geode::TextInput::create(PW - 36.f, "none", "chatFont.fnt");
        m_checkpoints->setFilter("0123456789:=,;.% ");
        m_checkpoints->setMaxCharCount(400);
        m_checkpoints->setPosition({ PW / 2.f, PH - 160.f });
        m_mainLayer->addChild(m_checkpoints);

        m_preview = CCLabelBMFont::create("", "chatFont.fnt");
        m_preview->setScale(0.55f);
        m_preview->setAlignment(kCCTextAlignmentCenter);
        m_preview->setAnchorPoint({ 0.5f, 1.f });
        m_preview->setPosition({ PW / 2.f, PH - 180.f });
        m_mainLayer->addChild(m_preview);

        auto* menu = CCMenu::create();
        menu->setPosition({ 0.f, 0.f });
        menu->setContentSize({ PW, PH });
        m_mainLayer->addChild(menu);
        auto* apply = CCMenuItemSpriteExtra::create(ButtonSprite::create("Apply", "goldFont.fnt", "GJ_button_01.png", 0.7f), this,
            menu_selector(ProgressionPopup::onApply));
        apply->setPosition({ PW / 2.f - 60.f, 24.f });
        menu->addChild(apply);
        auto* reset = CCMenuItemSpriteExtra::create(ButtonSprite::create("Reset", "goldFont.fnt", "GJ_button_06.png", 0.7f), this,
            menu_selector(ProgressionPopup::onReset));
        reset->setPosition({ PW / 2.f + 60.f, 24.f });
        menu->addChild(reset);
        fill();
        return true;
    }

public:
    static ProgressionPopup* create(GJGameLevel* level) {
        auto* ret = new ProgressionPopup();
        if (ret->init(level)) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

// The window (Ctrl+Q): start / stop, the switches, the macro buttons, the progression and the mod's settings.
class AutoplayMenu : public geode::Popup {
    static constexpr float W = 350.f, H = 292.f;
    static inline AutoplayMenu* s_open = nullptr;
    CCLabelBMFont* m_status = nullptr;
    ButtonSprite* m_startSprite = nullptr;
    CCLabelBMFont* m_progText = nullptr;

    void addButton(CCMenu* menu, char const* text, SEL_MenuHandler action, CCPoint pos, int tag = 0) {
        auto* sprite = ButtonSprite::create(text, "goldFont.fnt", "GJ_button_04.png", 0.6f);
        sprite->setScale(0.75f);
        auto* item = CCMenuItemSpriteExtra::create(sprite, this, action);
        item->setPosition(pos);
        item->setTag(tag);
        menu->addChild(item);
    }

    // a checkbox with its name to the right of it
    void addToggle(CCMenu* menu, char const* text, bool on, SEL_MenuHandler action, CCPoint pos) {
        auto* toggle = CCMenuItemToggler::createWithStandardSprites(this, action, 0.55f);
        toggle->toggle(on);
        toggle->setPosition(pos);
        menu->addChild(toggle);
        auto* name = CCLabelBMFont::create(text, "bigFont.fnt");
        name->setScale(0.32f);
        name->setAnchorPoint({ 0.f, 0.5f });
        name->setPosition({ pos.x + 14.f, pos.y });
        m_mainLayer->addChild(name);
    }

    // the level the progression is about: the one being played, or the one whose page was opened last
    static GJGameLevel* levelNow() {
        auto* layer = GameManager::get()->m_playLayer;
        return layer && layer->m_level ? layer->m_level : lastViewedLevel.data();
    }

    void refresh() {
        auto* layer = GameManager::get()->m_playLayer;
        if (m_status) {
            m_status->setString(layer ? statusText().c_str() : "Open a level to start autoplay");
        }
        if (m_startSprite) {
            m_startSprite->setString(autoplay.active ? "Stop Autoplay" : "Start Autoplay");
        }
        progReadSettings();
        if (m_progText) {
            std::string text;
            auto* level = levelNow();
            if (!level) {
                text = prog.enabled ? "Progression is on: open a level to see its forecast" : "Progression is off";
            }
            else {
                progLoad(level);
                float start = layer && autoplay.active ? prog.start : 0.f;
                text = fmt::format("{}{}: {}\nNext: {}", prog.enabled ? "" : "(off) ", std::string(level->m_levelName), progCountText(start),
                    progUpcoming(start, 4));
                auto practiced = forecast::practicedText(prog.memory);
                if (!practiced.empty()) {
                    text += "\nPracticed: " + practiced;
                }
            }
            m_progText->setString(text.c_str());
            m_progText->limitLabelWidth(W - 24.f, 0.55f, 0.2f);
        }
        hudRefresh(layer);
    }

    // the checkboxes are mod settings (they are in the Geode settings too)
    bool flipSetting(char const* key) {
        bool on = !Mod::get()->getSettingValue<bool>(key);
        Mod::get()->setSettingValue<bool>(key, on);
        return on;
    }

    void onProgressionToggle(CCObject*) {
        bool on = flipSetting("progression-enabled");
        say("progression {}", on ? "on: attempts end where the forecast says (from the next attempt)"
                                 : "off: nothing is counted or forecast, autoplay plays as well as it can");
        if (!on) {
            progStopAttempt();  // an attempt in progress plays on, uncounted
        }
        refresh();
    }

    void onSafeMode(CCObject*) {
        bool on = flipSetting("safe-mode");
        say("safe mode {}", on ? "on: nothing autoplay plays is saved" : "OFF: the game saves progress and completions while autoplay plays");
        if (autoplay.active && autoplay.layer == GameManager::get()->m_playLayer) {
            applySafeMode(autoplay.layer);
        }
    }

    void onHideText(CCObject*) {
        flipSetting("hide-autoplay-text");
        refresh();
    }

    void onForecastHud(CCObject*) {
        flipSetting("progression-hud");
        refresh();
    }

    void onHideCapture(CCObject*) {
        bool on = flipSetting("hide-capture");
#ifdef GEODE_IS_WINDOWS
        say("hide capture {}", on ? "on: the mod's texts in the level are out of the game's picture and shown in a window capture leaves out"
                                  : "off");
#else
        say("hide capture {}", on ? "on: the mod's texts in the level are hidden (only Windows can show them outside the capture)" : "off");
#endif
        refresh();
    }

    void onProgression(CCObject*) {
        auto* level = levelNow();
        if (!level) {
            FLAlertLayer::create("Attempt Progression", "Open a level (or its page) first: the progression is set per level.", "OK")->show();
            return;
        }
        ProgressionPopup::s_changed = [] {
            if (s_open) {
                s_open->refresh();
            }
        };
        if (auto* p = ProgressionPopup::create(level)) {
            p->show();
        }
    }

    void onSettings(CCObject*) {
        geode::openSettingsPopup(Mod::get());
    }

    // v3.0.2: deletes this level's macro (the downloaded one, or yours named after the level) and its
    // remembered shift; autoplay asks the brain / Hyperbolus again next time it starts
    void onForgetMacro(CCObject*) {
        auto* layer = GameManager::get()->m_playLayer;
        if (!layer || !layer->m_level) {
            return;
        }
        int id = layer->m_level->m_levelID.value();
        int removed = 0;
        for (auto const& name : { fmt::format("{}.gdr", id), fmt::format("{}.gdr.json", id), fmt::format("{}.json", id) }) {
            if (asp::fs::remove(macroDir() / name).isOk()) {
                ++removed;
            }
        }
        Mod::get()->setSavedValue(fmt::format("macro-src-{}", id), std::string());
        Mod::get()->setSavedValue(fmt::format("macro-shift-{}", id), std::string());
        Mod::get()->setSavedValue(fmt::format("macro-bad2-{}", id), std::string());
        Mod::get()->setSavedValue(fmt::format("macro-best-{}", id), std::string());
        Mod::get()->setSavedValue(fmt::format("macro-final-{}", id), false);
        Mod::get()->setSavedValue(fmt::format("macro-pick-{}", id), std::string());  // alpha.31
        (void)asp::fs::remove(macroDir() / fmt::format("{}.best.gdr", id));
        (void)asp::fs::remove(macroDir() / fmt::format("{}.best.gdr.json", id));
        say("autoplay: {} for this level: looking again (brain, then Hyperbolus)",
            removed ? "the macro is forgotten" : "no macro file named after this level (one with another name stays: delete it in the Macros folder)");
        // v3.1.1: right away (alpha.2 kept playing the macro it had loaded)
        if (autoplay.active && autoplay.layer == layer) {
            onlineMacroTried.erase(id);
            autoplay.macroDeaths.clear();
            loadMacro(layer);
        }
    }

    // alpha.31
    void onChooseMacro(CCObject*) {
        if (auto* p = MacroPicker::create()) {
            p->show();
        }
    }

    // test 67: where to put a level's GDR macro
    void onMacros(CCObject*) {
        (void)asp::fs::createDirAll(macroDir());
        file::openFolder(macroDir());
    }

    void onTakeOver(CCObject*) {
        bool on = !Mod::get()->getSavedValue<bool>("autoplay-takeover", false);
        Mod::get()->setSavedValue("autoplay-takeover", on);
        if (autoplay.active) {
            autoplay.takeOver = on;
            if (autoplay.tag) {
                autoplay.tag->setString(on ? "AUTOPLAY - TAKE OVER" : "AUTOPLAY");
                hudRefresh(GameManager::get()->m_playLayer);
            }
        }
        say("autoplay take over {}", on ? "on" : "off");
        refresh();
    }

    void onAutoplay(CCObject*) {
        if (autoplay.active) {
            stopAutoplay("");
            refresh();
            return;
        }
        std::string why;
        if (!startAutoplay(&why)) {
            FLAlertLayer::create("Autoplay", why, "OK")->show();
            return;
        }
        refresh();
    }

    // forgets what autoplay learned on this level (its inputs, its trail, the spots it marked);
    // a macro is left alone (Forget Macro)
    void onForget(CCObject*) {
        auto* layer = GameManager::get()->m_playLayer;
        if (!layer) {
            say("autoplay: open the level first, then Forget Level clears what it learned there");
            return;
        }
        bool playing = autoplay.active && autoplay.layer == layer;
        if (!playing) {
            autoplayKey(layer);
        }
        bool removed = !autoplay.saveKey.empty() && asp::fs::remove(autoplayFile()).isOk();
        if (playing) {
            autoplay.known.clear();
            autoplay.knownTrail.clear();
            autoplay.knownUntil = 0;
            autoplay.knowsWholeLevel = false;
            autoplay.replayIdx = 0;
            autoplay.bestReached = -1;
            autoplay.bestFlips.clear();
            autoplay.bestTrail.clear();
            autoplay.banned.clear();
            autoplay.deathTicks.clear();
            autoplay.lastDeath = -1;
            autoplay.sameDeaths = 0;
            buf.autoDangers.clear();
            drawTrail();
        }
        say("autoplay: {}", removed || playing ? "what it learned on this level is forgotten" : "nothing learned on this level yet");
        refresh();
    }

protected:
    bool init() {
        if (!Popup::init(W, H, "GJ_square01.png")) {
            return false;
        }
        this->setTitle("Autoplay");
        s_open = this;
        readSettings();
        progReadSettings();
        auto* mod = Mod::get();

        m_status = CCLabelBMFont::create("", "chatFont.fnt");
        m_status->setScale(0.7f);
        m_status->setPosition({ W / 2.f, H - 42.f });
        m_mainLayer->addChild(m_status);

        auto* menu = CCMenu::create();
        menu->setPosition({ 0.f, 0.f });
        menu->setContentSize({ W, H });
        m_mainLayer->addChild(menu);

        m_startSprite = ButtonSprite::create("Start Autoplay", "goldFont.fnt", "GJ_button_01.png", 0.8f);
        auto* start = CCMenuItemSpriteExtra::create(m_startSprite, this, menu_selector(AutoplayMenu::onAutoplay));
        start->setPosition({ W / 2.f, H - 70.f });
        menu->addChild(start);

        // the switches, two a row
        float colA = 30.f, colB = W / 2.f + 12.f;
        addToggle(menu, "Take Over", mod->getSavedValue<bool>("autoplay-takeover", false), menu_selector(AutoplayMenu::onTakeOver), { colA, H - 100.f });
        addToggle(menu, "Progression", prog.enabled, menu_selector(AutoplayMenu::onProgressionToggle), { colB, H - 100.f });
        addToggle(menu, "Safe Mode", mod->getSettingValue<bool>("safe-mode"), menu_selector(AutoplayMenu::onSafeMode), { colA, H - 121.f });
        addToggle(menu, "Forecast HUD", prog.hud, menu_selector(AutoplayMenu::onForecastHud), { colB, H - 121.f });
        addToggle(menu, "Hide Autoplay Text", mod->getSettingValue<bool>("hide-autoplay-text"), menu_selector(AutoplayMenu::onHideText),
            { colA, H - 142.f });
        addToggle(menu, "Hide Capture", mod->getSettingValue<bool>("hide-capture"), menu_selector(AutoplayMenu::onHideCapture), { colB, H - 142.f });

        // the progression of this level
        m_progText = CCLabelBMFont::create("", "chatFont.fnt");
        m_progText->setScale(0.55f);
        m_progText->setAlignment(kCCTextAlignmentCenter);
        m_progText->setAnchorPoint({ 0.5f, 1.f });
        m_progText->setPosition({ W / 2.f, H - 156.f });
        m_mainLayer->addChild(m_progText);

        float left = W / 2.f - 80.f, right = W / 2.f + 80.f;
        addButton(menu, "Choose Macro", menu_selector(AutoplayMenu::onChooseMacro), { left, H - 216.f });
        addButton(menu, "Macros Folder", menu_selector(AutoplayMenu::onMacros), { right, H - 216.f });
        addButton(menu, "Forget Level", menu_selector(AutoplayMenu::onForget), { left, H - 242.f });
        addButton(menu, "Forget Macro", menu_selector(AutoplayMenu::onForgetMacro), { right, H - 242.f });
        addButton(menu, "Progression", menu_selector(AutoplayMenu::onProgression), { left, H - 268.f });
        addButton(menu, "Settings", menu_selector(AutoplayMenu::onSettings), { right, H - 268.f });

        refresh();
        return true;
    }

public:
    ~AutoplayMenu() override {
        if (s_open == this) {
            s_open = nullptr;
        }
    }

    static AutoplayMenu* create() {
        auto* ret = new AutoplayMenu();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }

    // the menu key again closes it
    static void open() {
        if (s_open) {
            s_open->onClose(nullptr);
            return;
        }
        if (auto* menu = create()) {
            menu->show();
        }
    }
};

// v2.99.1: startup checkpoints in the Geode log (each written once), to find where a phone
// that crashes on start stops
#define CBF_STEP(name)                                  \
    do {                                                \
        static bool cbfStepDone = false;                \
        if (!cbfStepDone) {                             \
            cbfStepDone = true;                         \
            geode::log::info("startup step: {}", name); \
        }                                               \
    } while (false)

$on_mod(Loaded) {
    CBF_STEP("loaded: reading settings");
    buf.console = Mod::get()->getSettingValue<bool>("debug-console");
    readSettings();
    CBF_STEP("loaded: settings read");
#ifdef GEODE_IS_WINDOWS
    if (buf.console) {
        AllocConsole();
        FILE* out = nullptr;
        freopen_s(&out, "CONOUT$", "w", stdout);
        SetConsoleTitleA("Autoplay - Live Console");
    }
#endif
    if (Loader::get()->isModLoaded("syzzi.click_between_frames")) {
        cbfRestore();  // test 78: if the game closed while a macro had it off
    }
    say("Autoplay {} loaded", Mod::get()->getVersion().toVString());
}

class $modify(BufPlayLayer, PlayLayer) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("PlayLayer::destroyPlayer", HOOK_PRIORITY);
        (void)self.setHookPriority("PlayLayer::playEndAnimationToPos", HOOK_PRIORITY);
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        // (v3.0 test 9: the game "kills" you with its hidden anticheat spike in the first ticks of
        // every attempt; that isn't a death, and it made autoplay learn nothing)
        // test 76: player 2 dying in a dual part is a death too (tests 27-75 didn't see it: no log, and a
        // macro that died there was never planned around)
        bool p2Dual = player == m_player2 && m_gameState.m_isDualMode && m_player1 && !m_player1->m_isDead;
        if (prog.failing && autoplay.active && !buf.simulating && (player == m_player1 || p2Dual) && !player->m_isDead &&
            object != m_anticheatSpike && !autoplay.diedThisAttempt) {
            // the progression: a death made on purpose: nothing is learned from it and no spot is marked
            autoplay.diedThisAttempt = true;
        }
        else if (autoplay.active && !buf.simulating && (player == m_player1 || p2Dual) && !player->m_isDead && object != m_anticheatSpike &&
            !autoplay.diedThisAttempt) {
            int at = autoplay.attemptTick;
            bool replaying = !m_isPracticeMode && autoplay.knownUntil > 0 && at <= autoplay.knownUntil;
            bool expected = autoplay.planSafeUntil > at + 2;
            say("autoplay died at {:.1f}% as {} (tick {}): {}", getCurrentPercent(), MODE_NAMES[modeIndex(m_player1, m_gameState.m_isDualMode ? m_player2 : nullptr)], at,
                replaying ? "while replaying what it learned (the replay went differently)"
                          : expected ? fmt::format("the ghost expected to survive {} more ticks (prediction was wrong here)",
                                           autoplay.planSafeUntil - at)
                                     : "no safe route was found in time (search)");
            // v3.0 test 18: what killed you, next to what the ghost thought would
            say("  you hit object {} (type {}) at x {:.0f} y {:.0f} when at x {:.0f} y {:.0f} | {}", object ? object->m_objectID : 0,
                object ? static_cast<int>(object->m_objectType) : -1, object ? object->getPositionX() : 0.f, object ? object->getPositionY() : 0.f,
                player->getPositionX(), player->getPositionY(), autoplay.killer.empty() ? "no ghost report" : autoplay.killer);
            if (p2Dual) {
                say("  (that was player 2, in a dual part)");
            }
            // alpha.24: what the object is: moved from where the level puts it, which groups, high
            // detail, hidden (Heliopolis: two bots passed this exact spot; here the spike kills)
            if (object) {
                std::string groups;
                if (object->m_groups) {
                    for (int g = 0; g < std::min<int>(object->m_groupCount, 10); ++g) {
                        if ((*object->m_groups)[g] > 0) {
                            groups += fmt::format("{}{}", groups.empty() ? "" : ",", (*object->m_groups)[g]);
                        }
                    }
                }
                say("  the object: placed at x {:.0f} y {:.0f} (now {:.0f},{:.0f}), groups [{}], high detail {}, hidden {}, group off {}, visible {}, opacity {}",
                    object->m_startPosition.x, object->m_startPosition.y, object->getPositionX(), object->getPositionY(), groups,
                    object->m_isHighDetail, object->m_isHide, object->m_isGroupDisabled, object->isVisible(), static_cast<int>(object->getOpacity()));
            }
            if (route.active) {
                say("  route: planned {} ticks past you{}; {} tests so far, {:.2f} ms each", route.end - tickCount,
                    route.stuck ? " (stuck)"
                    : route.sprinting ? fmt::format(" (looking for a way past tick {}: at {}, down to {}{})", route.death - route.origin,
                                            route.cand - route.origin, route.lower - route.origin, route.fine ? ", tick by tick" : "")
                                      : "",
                    routeSimCount, routeSimCount ? routeSimMs / routeSimCount : 0.0);
                say("  off-screen objects the route's ghost was given: {} ({} of them after the check)", buf.offscreenAdded,
                    buf.offscreenFallback);
            }
            // v3.0 test 26: the ghost didn't see what killed you: where you died is avoided from now on
            if (expected && !replaying) {
                auto r = player->getObjectRect();
                float w = r.size.width * 0.6f, h = r.size.height * 0.6f;
                // (test 59 also marked what killed you and grew a spot you died at again: in
                // Aquamarine's 48% wave two grown marks closed the gap between them, and every route
                // there was "stuck". Test 60: back to the spot where you died only)
                buf.autoDangers.push_back(CCRect(r.getMidX() - w / 2.f, r.getMidY() - h / 2.f, w, h));
                say("  the ghost didn't see this: the spot is marked, autoplay keeps out of it ({} marked)", buf.autoDangers.size());
            }
            autoplay.diedThisAttempt = true;
        }
        if (buf.simulating && isGhost(player)) {
            buf.ghostDied = true;
            // v2.30 diagnostics: remember the first thing that kills the press-now ghost
            if (buf.captureKiller && !buf.killerSeen) {
                buf.killerSeen = true;
                buf.killerTick = buf.simTick;
                buf.ghostDeathRect = player->getObjectRect();
                if (object) {
                    buf.killerId = object->m_objectID;
                    buf.killerType = static_cast<int>(object->m_objectType);
                    buf.killerNoTouch = object->m_isNoTouch;
                    buf.killerDisabled = object->m_isDisabled;
                    buf.killerRect = object->getObjectRect();
                }
                else {
                    buf.killerId = 0;
                    buf.killerType = -1;
                }
            }
            return;
        }
        // v2.34: let the game (and noclip / other mods) decide first, and only reset if you
        // really died. With noclip this is called every tick you're inside a spike; resetting
        // before it marked the button released each tick, the next tick pressed it again to
        // match you, and a held button turned into 100-200 clicks a second.
        bool wasDead = player && player->m_isDead;
        PlayLayer::destroyPlayer(player, object);
        if (!player || wasDead || !player->m_isDead) {
            return;
        }
        // if the game still has the button down, let go now: the next attempt never starts with
        // the icon holding by itself
        if (autoplay.active && buf.appliedInput && buf.owner == this) {
            sendButton(this, false);
        }
        buf.appliedInput = false;
    }

    bool init(GJGameLevel* level, bool dontCreateObjects) {
        // v2.99.6: the last level was replaced without being quit (seen with Versus, which
        // opens levels on its own). Its nodes are already freed, and the new level can even
        // be created at the same address, so `buf.owner == this` matched during loading and
        // resetLevel touched the old level's freed nodes (crash reading 0xFFFFFFFFFFFFFFFF).
        // Forget all of it before the game starts loading, without touching any of it.
        if (buf.owner) {
            forgetLeftLevel();
        }
        if (!PlayLayer::init(level, dontCreateObjects)) {
            return false;
        }
        dropGhosts();
        readSettings();
        progForgetLayer();  // a new level: nothing of the last one's is touched
        safeLayer = nullptr;
        exportLines.clear();
        logClock = 0;
        buf.ghost1 = makeGhost(this);
        buf.ghost2 = makeGhost(this);
        buf.ghostLayerBase = buf.ghostLayer->getChildrenCount();

        // In-game console (F9): hidden unless the player opens it.
        constexpr float W = PANEL_W;
        constexpr float H = PANEL_H;
        auto win = CCDirector::get()->getWinSize();
        buf.panel = CCNode::create();
        buf.panel->setPosition({ 8.f, win.height - H - 8.f });
        buf.panel->setZOrder(1000);

        // Background: the game's own blue background art, cropped to the panel and
        // darkened from top to bottom so the text stays readable.
        auto* stencil = CCLayerColor::create({ 255, 255, 255, 255 }, W, H);
        auto* clip = CCClippingNode::create(stencil);
        if (auto* art = CCSprite::create("game_bg_01_001.png")) {
            auto size = art->getContentSize();
            art->setScale(std::max(W / size.width, H / size.height));
            art->setPosition({ W / 2.f, H / 2.f });
            art->setColor({ 40, 120, 255 });
            art->setOpacity(150);
            clip->addChild(art);
        }
        auto* shade = CCLayerGradient::create({ 0, 0, 0, 50 }, { 0, 0, 0, 140 }, { 0.f, -1.f });
        shade->setContentSize({ W, H });
        clip->addChild(shade);
        auto* header = CCLayerColor::create({ 0, 0, 0, 80 }, W, 28.f);
        header->setPosition({ 0.f, H - 28.f });
        clip->addChild(header);
        auto* rule = CCLayerColor::create({ 255, 255, 255, 45 }, W - 16.f, 1.f);
        rule->setPosition({ 8.f, H - 46.f });
        clip->addChild(rule);
        buf.panel->addChild(clip);

        if (auto* frame = CCScale9Sprite::create("GJ_square07.png")) {
            frame->setContentSize({ W, H });
            frame->setPosition({ W / 2.f, H / 2.f });
            frame->setOpacity(190);
            buf.panel->addChild(frame);
        }

        auto* title = CCLabelBMFont::create("Autoplay", "goldFont.fnt");
        title->setScale(0.55f);
        title->setAnchorPoint({ 0.f, 0.5f });
        title->setPosition({ 10.f, H - 14.f });
        buf.panel->addChild(title);

        auto* version = CCLabelBMFont::create(Mod::get()->getVersion().toVString().c_str(), "chatFont.fnt");
        version->setScale(0.45f);
        version->setOpacity(150);
        version->setAnchorPoint({ 1.f, 0.5f });
        version->setPosition({ W - 10.f, H - 14.f });
        buf.panel->addChild(version);

        buf.panelTitle = CCLabelBMFont::create("", "bigFont.fnt");
        buf.panelTitle->setScale(0.4f);
        buf.panelTitle->setAnchorPoint({ 0.f, 0.5f });
        buf.panelTitle->setPosition({ 10.f, H - 37.f });
        buf.panel->addChild(buf.panelTitle);

        buf.panelLines.clear();
        for (size_t i = 0; i < PANEL_LINES; ++i) {
            auto* line = CCLabelBMFont::create("", "chatFont.fnt");
            line->setScale(0.55f);
            line->setAnchorPoint({ 0.f, 0.5f });
            line->setPosition({ 10.f, H - 57.f - i * 13.f });
            buf.panel->addChild(line);
            buf.panelLines.push_back(line);
        }

        // v2.79: the hint shows the keys you set
        auto* mod = Mod::get();
        auto keyName = [mod](char const* key) {
            auto binds = mod->getSettingValue<std::vector<Keybind>>(key);
            return binds.empty() ? std::string("-") : binds.front().toString();
        };
        auto hintText = fmt::format("{} menu  {} copy log  {} console", keyName("bind-menu"), keyName("bind-export"),
            keyName("bind-console"));
        auto* hint = CCLabelBMFont::create(hintText.c_str(), "chatFont.fnt");
        hint->setScale(0.45f);
        hint->setColor({ 160, 190, 255 });
        hint->setAnchorPoint({ 0.5f, 0.5f });
        hint->setPosition({ W / 2.f, 9.f });
        buf.panel->addChild(hint);

        this->addChild(buf.panel);
        refreshPanel();

        buf.appliedInput = false;
        buf.owner = this;
        return true;
    }

    // v2.99.6: a level that went away without onQuit. Its nodes may be freed, so they're only
    // forgotten (never touched). The ghosts are let go of the same way (like Android): they
    // still point at the old level, so deleting them isn't safe.
    static void forgetLeftLevel() {
        buf.ghost1 = nullptr;
        buf.ghost2 = nullptr;
        buf.ghostLayer = nullptr;
        dropGhosts();  // with the ghosts gone this only clears pointers and state
        forgetAutoplay();
    }

    void onQuit() {
        stopAutoplay("");
        dropSnaps(true);
        dropGhosts();
        PlayLayer::onQuit();
    }

    void levelComplete() {
        bool wasGenerating = autoplay.active && autoplay.layer == this && autoplay.generating;
        if (autoplay.active && autoplay.layer == this) {
            progAttemptEnd(this, true);
        }
        autoplayFinished(this);
        if (wasGenerating) {
            return;  // the hidden run reached the end: no end screen, the shown run starts next frame
        }
        PlayLayer::levelComplete();
    }

    // v3.0 test 25: while the path is made a death restarts at once (the game's own restart a
    // second later would cut into the next attempt)
    void delayedResetLevel() {
        if (autoplay.active && autoplay.layer == this) {
            double since = std::chrono::duration<double>(std::chrono::steady_clock::now() - autoplay.genEnded).count();
            bool justEnded = autoplay.genEnded.time_since_epoch().count() != 0 && since < 1.5 && !(m_player1 && m_player1->m_isDead);
            if (autoplay.generating || justEnded) {
                return;
            }
        }
        PlayLayer::delayedResetLevel();
    }

    void resetLevel() {
        // v3.0 test 9: an attempt that ended in a real death (the game restarts with you dead)
        // test 81: or player 2 died in a dual part (player 1 isn't dead then)
        bool p2Died = m_gameState.m_isDualMode && m_player2 && m_player2->m_isDead;
        if (autoplay.active && autoplay.layer == this && ((m_player1 && m_player1->m_isDead) || p2Died || autoplay.diedThisAttempt)) {
            // the progression: a death made on purpose counts for it only; autoplay's own learning
            // (the route, a macro's fixes) doesn't see it
            bool onPurpose = prog.failing;
            progAttemptEnd(this, false);
            if (!onPurpose) {
                autoplayDied(this);
            }
        }
        else if (prog.running) {
            progStopAttempt();  // restarted by hand: not an attempt
        }
        triggerChecks.clear();  // v2.84
        attemptStartTick = tickCount;  // v2.84.3
        // v2.84: same on a restart (R, checkpoints, practice): never start an attempt with the
        // game holding a button you already let go of
        // v2.86: the game also restarts the attempt while the level is still loading; sending
        // a button then (v2.84/v2.85) crashed when you left a level and opened one again
        if (buf.owner != this) {
            PlayLayer::resetLevel();
            return;
        }
        // autoplay's own press never carries over into the next attempt (your own clicks are
        // left to the game)
        if (autoplay.active && buf.appliedInput && !m_isPracticeMode) {
            sendButton(this, false);
        }
        PlayLayer::resetLevel();
        // every attempt starts from the game's own button state
        buf.appliedInput = gameHolds(m_player1);
        if (autoplay.active) {
            autoplayAttemptStart(this);
        }
    }

    void playEndAnimationToPos(CCPoint position) {
        if (buf.simulating) {
            return;
        }
        PlayLayer::playEndAnimationToPos(position);
    }

    // v2.78.3: the level's own circle effect (orb / pad hits) is never spawned by a ghost
    void spawnCircle() {
        if (buf.simulating) {
            return;
        }
        PlayLayer::spawnCircle();
    }
};

class $modify(BufEditorLayer, LevelEditorLayer) {
    bool init(GJGameLevel* level, bool noUI) {
        bool ok = LevelEditorLayer::init(level, noUI);
        dropGhosts();
        return ok;
    }
};

class $modify(BufHardStreak, HardStreak) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("HardStreak::addPoint", HOOK_PRIORITY);
    }

    void addPoint(CCPoint point) {
        if (buf.simulating) {
            return;
        }
        HardStreak::addPoint(point);
    }
};

class $modify(BufEffectGameObject, EffectGameObject) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("EffectGameObject::triggerObject", HOOK_PRIORITY);
    }

    void triggerObject(GJBaseGameLayer* layer, int uniqueID, std::vector<int> const* remapKeys) {
        if (buf.simulating) {
            return;
        }
        if (buf.predictTriggers) {
            noteTriggerFire(layer, this);  // v2.84.2: any trigger with a target group, for the self-check
        }
        // v2.81: when a move (v2.83: or rotation) started, so a prediction can follow the rest of it
        if ((m_objectID == 901 || m_objectID == 1346) && buf.predictTriggers && m_duration > 0.f && firedMoves.size() < 256) {
            firedMoves[this] = tickCount;
            startTriggerCheck(layer, this);  // v2.84
        }
        EffectGameObject::triggerObject(layer, uniqueID, remapKeys);
    }

    // v2.78.3: visual only, never from a ghost
    void playTriggerEffect() {
        if (buf.simulating) {
            return;
        }
        EffectGameObject::playTriggerEffect();
    }

    // v2.84.6: a pad's own animation (it played when a ghost touched the pad, before you did:
    // seen after gravity changes)
    void animationTriggered() {
        if (buf.simulating) {
            return;
        }
        EffectGameObject::animationTriggered();
    }
};

class $modify(BufGameObject, GameObject) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("GameObject::playShineEffect", HOOK_PRIORITY);
    }

    void playShineEffect() {
        if (buf.simulating) {
            return;
        }
        GameObject::playShineEffect();
    }

    // v2.78.3: visual only, never from a ghost
    void playDestroyObjectAnim(GJBaseGameLayer* layer) {
        if (buf.simulating) {
            return;
        }
        GameObject::playDestroyObjectAnim(layer);
    }
};

// v2.57: an orb the ghost uses while trying ticks played its "used" animation on the real
// level (seen on dash orbs before you reached them). The state is restored afterwards
// anyway, so ghosts skip the visuals.
class $modify(BufRingObject, RingObject) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("RingObject::powerOnObject", HOOK_PRIORITY);
        (void)self.setHookPriority("RingObject::spawnCircle", HOOK_PRIORITY);
    }

    void powerOnObject(int state) {
        if (buf.simulating) {
            return;
        }
        RingObject::powerOnObject(state);
    }

    void spawnCircle() {
        if (buf.simulating) {
            return;
        }
        RingObject::spawnCircle();
    }

    // v2.78.3: the activation call itself too (orbs and dash orbs still animated early)
    // v2.99.3: not on iOS/macOS. There it is a 12-byte stub that jumps into powerOnObject
    // (hooked above anyway), too short for an arm64 hook, which overwrote powerOnObject's start.
#if !defined(GEODE_IS_IOS) && !defined(GEODE_IS_MACOS)
    void triggerActivated(float xPosition) {
        if (buf.simulating) {
            return;
        }
        RingObject::triggerActivated(xPosition);
    }
#endif
};

class $modify(BufPlayerObject, PlayerObject) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("PlayerObject::playSpiderDashEffect", HOOK_PRIORITY);
        // v2.18: run before Click Between Frames, so this sees each physics tick once, with
        // its full dt, and CBF's mid-tick clicks arrive while inRealUpdate is set.
        (void)self.setHookPriority("PlayerObject::update", HOOK_PRIORITY);
        (void)self.setHookPriority("PlayerObject::incrementJumps", HOOK_PRIORITY);
        (void)self.setHookPriority("PlayerObject::ringJump", HOOK_PRIORITY);
    }

    // v3.0 test 27: a hidden player past the screen: GD has no objects for it out there, so the
    // level index adds the ones near it, inside GD's collision step (before it settles landing),
    // leaving out the ones GD did give it this step
    void postCollision(float dt, bool betweenSteps) {
        if (buf.simulating && buf.inCheck && isGhost(this)) {
            buf.postCollisionSeen = true;
            if (buf.offscreenFill && !buf.objIndex.empty()) {
                if (auto* layer = GameManager::get()->m_playLayer) {
                    injectOffscreen(layer, this, dt);
                }
            }
        }
        PlayerObject::postCollision(dt, betweenSteps);
    }

    // Runs once per physics step per player. Ghost steps (during a simulation) skip straight
    // to the original.
    void update(float dt) {
        if (buf.simulating) {
            PlayerObject::update(dt);
            return;
        }
        auto* layer = GameManager::get()->m_playLayer;
        if (layer && this == layer->m_player1) {
            ++tickCount;
            if (!triggerChecks.empty()) {
                runTriggerChecks(layer);  // v2.84
            }
            ++logClock;
            // at most 10 times a second (a busy log redrew every label every physics step)
            static int lastPanel = -1000;
            if (buf.panelDirty && (tickCount - lastPanel >= 24 || tickCount < lastPanel)) {
                buf.panelDirty = false;
                lastPanel = tickCount;
                refreshPanel();
            }
            if (autoplay.active) {
                autoplayTick(layer, this);
            }
        }

        bool isP1 = layer && this == layer->m_player1;
        float startX = isP1 ? getPosition().x : 0.f;
        PlayerObject::update(dt);
        if (isP1) {
            float dx = getPosition().x - startX;
            if (std::abs(dx) > 0.01f) {
                buf.tickDx = dx;
            }
            // The ghost must step with the dt the real player gets. v2.23: with unlocked FPS the
            // step length jitters from frame to frame, so use a running average; a big jump
            // (FPS cap or time warp changed) is taken over straight away. (P1 only: with CBF,
            // P2 can be stepped in pieces of a tick.)
            if (dt > 0.f) {
                float avg = buf.tickLength;
                buf.tickLength = (avg > 0.f && std::abs(dt - avg) < avg * 0.3f) ? avg * 0.9f + dt * 0.1f : dt;
            }
        }
    }

    void incrementJumps() {
        if (buf.simulating) {
            return;
        }
        PlayerObject::incrementJumps();
    }

    // v2.24: the ghost runs the real player's code, which also spawns visual effects
    // (circles, bump waves, trail fade-outs, spider run sprites, rotation actions). None
    // of it matters for physics, and some of it was added to the real level, so ghosts
    // skip all of it.
    bool ghostEffect() {
        return buf.simulating && isGhost(this);
    }

    void spawnCircle() {
        if (!ghostEffect()) PlayerObject::spawnCircle();
    }

    void spawnDualCircle() {
        if (!ghostEffect()) PlayerObject::spawnDualCircle();
    }

    void spawnPortalCircle(ccColor3B color, float startRadius) {
        if (!ghostEffect()) PlayerObject::spawnPortalCircle(color, startRadius);
    }

    void spawnScaleCircle() {
        if (!ghostEffect()) PlayerObject::spawnScaleCircle();
    }

    void playBumpEffect(int objectType, GameObject* object) {
        if (!ghostEffect()) PlayerObject::playBumpEffect(objectType, object);
    }

    // v2.99.5: these 8 only hide ghost visuals (spawn flash, trails, spider run, rotations).
    // Together they crash the iOS launcher without JIT on the loading screen (Geode's
    // pre-patched helper), so iOS leaves them out; autoplay doesn't depend on them.
#ifndef GEODE_IS_IOS
    void playSpawnEffect() {
        if (!ghostEffect()) PlayerObject::playSpawnEffect();
    }

    void createFadeOutDartStreak() {
        if (!ghostEffect()) PlayerObject::createFadeOutDartStreak();
    }

    void fadeOutStreak2(float duration) {
        if (!ghostEffect()) PlayerObject::fadeOutStreak2(duration);
    }

    void playDynamicSpiderRun() {
        if (!ghostEffect()) PlayerObject::playDynamicSpiderRun();
    }

    void animatePlatformerJump(float scale) {
        if (!ghostEffect()) PlayerObject::animatePlatformerJump(scale);
    }

    void runBallRotation(float speed) {
        if (!ghostEffect()) PlayerObject::runBallRotation(speed);
    }

    void runBallRotation2() {
        if (!ghostEffect()) PlayerObject::runBallRotation2();
    }

    void runNormalRotation(bool notNormalMode, float speed) {
        if (!ghostEffect()) PlayerObject::runNormalRotation(notNormalMode, speed);
    }
#endif

    void toggleGhostEffect(GhostType type) {
        if (!ghostEffect()) PlayerObject::toggleGhostEffect(type);
    }

    void activateStreak() {
        if (!ghostEffect()) PlayerObject::activateStreak();
    }

    void playSpiderDashEffect(CCPoint from, CCPoint to) {
        if (buf.simulating) {
            return;
        }
        PlayerObject::playSpiderDashEffect(from, to);
    }

    void ringJump(RingObject* ring, bool skipCheck) {
        if (buf.simulating) {
            if (!buf.smart || !isGhost(this)) {
                return;
            }
            if (buf.orbsUsed.contains(ring)) {
                return;
            }
            snapshotObject(ring);
            // v2.43: the game can still refuse the orb inside ringJump, so the orb only counts
            // as used if it actually changed the ghost's motion or gravity.
            double vy = m_yVelocity;
            bool upsideDown = m_isUpsideDown;
            bool dashing = m_isDashing;
            PlayerObject::ringJump(ring, skipCheck);
            if (m_yVelocity != vy || m_isUpsideDown != upsideDown || m_isDashing != dashing) {
                buf.orbsUsed.insert(ring);
                if (buf.orbUsedTick < 0) {
                    buf.orbUsedTick = buf.simTick;
                }
            }
            return;
        }
        PlayerObject::ringJump(ring, skipCheck);
    }

    // Dash orbs don't go through ringJump.
    void startDashing(DashRingObject* ring) {
        if (buf.simulating && isGhost(this)) {
            buf.orbsUsed.insert(ring);
            if (buf.orbUsedTick < 0) {
                buf.orbUsedTick = buf.simTick;
            }
        }
        PlayerObject::startDashing(ring);
    }
};

// v2.81: Geode keybinds (mod settings or Geode's keybinds popup; work without F keys too).
// The window opens anywhere; the other keys only act inside a level.
namespace {
    void keyAction(int action) {
        auto* layer = GameManager::get()->m_playLayer;
        if (action == 0) {
            // the window opens anywhere (it is the only way in: there are no buttons for it)
            if (layer && !layer->m_isPaused) {
                layer->pauseGame(true);
            }
            AutoplayMenu::open();
            return;
        }
        if (!layer) {
            return;
        }
        switch (action) {
            case 1:
                exportConsole();
                break;
            case 2:
                buf.panelOpen = !buf.panelOpen;
                refreshPanel();
                break;
        }
    }

    void setupKeybinds() {
        char const* binds[] = { "bind-menu", "bind-export", "bind-console" };
        for (int i = 0; i < 3; ++i) {
            listenForKeybindSettingPresses(binds[i], [i](Keybind const&, bool down, bool repeat, double) {
                if (down && !repeat) {
                    keyAction(i);
                }
                return false;
            });
        }
    }

    // v2.81 update check: once per game start, reads the version in the public repo's mod.json
    // (in the background) and says so on the main menu if a newer one is out.
    constexpr char const* REPO_URL = "https://github.com/ilovechubbyorangecat/-predictive-input-buffer";
    std::string latestVersion;
    bool updateChecked = false;
    bool updateShown = false;

    // v2.91 auto update: "Update now" downloads the .geode from the latest GitHub release and
    // puts it in place of this one; the new version loads on the next start. The file is only
    // installed if it really is this mod and a newer version than the one running.
    constexpr bool INSTALL_UPDATES = true;
    constexpr char const* RELEASE_API = "https://api.github.com/repos/ilovechubbyorangecat/-predictive-input-buffer/releases/latest";
    bool updating = false;
    std::string latestAssetUrl;  // v2.98: the .geode of the release the popup is about
    std::string latestNotes;     // test 90: what's new, from the CBF site
    bool updateAnywhere = false; // test 90: a check from the window shows its popup wherever you are

    // v2.98: the newest GitHub release and its .geode download (empty url if it has none)
    std::string releaseAsset(matjson::Value const& release) {
        auto assets = release["assets"];
        if (assets.isArray()) {
            for (auto const& asset : assets) {
                auto name = asset["name"].asString().unwrapOr("");
                if (name.size() > 6 && name.ends_with(".geode")) {
                    return asset["browser_download_url"].asString().unwrapOr("");
                }
            }
        }
        return "";
    }

    Result<VersionInfo> packageVersion(ByteVector const& data) {
        GEODE_UNWRAP_INTO(auto unzip, file::Unzip::create(ByteSpan(data)));
        GEODE_UNWRAP_INTO(auto bytes, unzip.extract("mod.json"));
        auto json = matjson::parse(std::string_view(reinterpret_cast<char const*>(bytes.data()), bytes.size()));
        if (json.isErr()) {
            return Err("the download has no readable mod.json");
        }
        auto info = json.unwrap();
        if (info["id"].asString().unwrapOr("") != Mod::get()->getID()) {
            return Err("the download is a different mod");
        }
        GEODE_UNWRAP_INTO(auto version, info["version"].asString());
        return VersionInfo::parse(version);
    }

    void updateDone(bool ok, std::string message) {
        updating = false;
        say("update: {}", message);
        if (!ok) {
            createQuickPopup("Update failed", message + "\nYou can still get it from the GitHub page.", "OK", "Open page",
                [](FLAlertLayer*, bool open) {
                    if (open) {
                        web::openLinkInBrowser(std::string(REPO_URL));
                    }
                });
            return;
        }
        createQuickPopup("Updated!", message + "\nRestart the game to use it.", "Later", "Restart", [](FLAlertLayer*, bool restart) {
            if (restart) {
                game::restart(true);
            }
        });
    }

    void installUpdate() {
        if (updating) {
            return;
        }
        updating = true;
        say("update: downloading...");
        std::thread([url = latestAssetUrl]() mutable {
            auto fail = [](std::string why) {
                queueInMainThread([why] { updateDone(false, why); });
            };
            if (url.empty()) {
                auto res = web::WebRequest()
                    .timeout(asp::Duration::fromSecs(15))
                    .userAgent("ClickBeforeFrames")
                    .header("Accept", "application/vnd.github+json")
                    .getSync(RELEASE_API);
                if (!res.ok()) {
                    return fail(fmt::format("Couldn't reach GitHub (error {}).", res.code()));
                }
                auto json = res.json();
                if (json.isErr()) {
                    return fail("GitHub sent something unexpected.");
                }
                url = releaseAsset(json.unwrap());
            }
            if (url.empty()) {
                return fail("The latest release has no .geode file yet.");
            }
            auto file = web::WebRequest()
                .timeout(asp::Duration::fromSecs(120))
                .userAgent("ClickBeforeFrames")
                .followRedirects(true)
                .getSync(url);
            if (!file.ok()) {
                return fail(fmt::format("The download failed (error {}).", file.code()));
            }
            auto data = std::move(file).data();
            auto version = packageVersion(data);
            if (version.isErr()) {
                return fail("The downloaded file isn't a valid Autoplay build.");
            }
            auto newVersion = version.unwrap();
            if (!(newVersion > Mod::get()->getVersion())) {
                return fail(fmt::format("The newest download is {} and you already have {}: it isn't published yet.",
                    newVersion.toVString(), Mod::get()->getVersion().toVString()));
            }
            auto written = file::writeBinarySafe(Mod::get()->getPackagePath(), ByteSpan(data));
            if (written.isErr()) {
                return fail("Couldn't write the new file into the mods folder.");
            }
            std::string done = fmt::format("Installed {}.", newVersion.toVString());
            queueInMainThread([done] { updateDone(true, done); });
        }).detach();
    }

    void showUpdatePopup() {
        if (updateShown || latestVersion.empty() || !CCScene::get()) {
            return;
        }
        updateShown = true;
        say("update: {} is out (you have {})", latestVersion, Mod::get()->getVersion().toVString());
        createQuickPopup("Autoplay", fmt::format("<cp>{}</c> is out! You have {}.{}", latestVersion,
            Mod::get()->getVersion().toVString(), latestNotes.empty() ? std::string() : "\n\n" + latestNotes), "Later", INSTALL_UPDATES ? "Update now" : "Open page", [](FLAlertLayer*, bool yes) {
                if (!yes) {
                    return;
                }
                if (INSTALL_UPDATES) {
                    installUpdate();
                }
                else {
                    web::openLinkInBrowser(std::string(REPO_URL));
                }
            });
    }

    void checkForUpdate();

    // test 90: the window's Updates button
    bool updateAvailable() {
        return !latestVersion.empty() && !latestAssetUrl.empty();
    }

    void checkForUpdate() {
        if (updateChecked || (!updateAnywhere && !Mod::get()->getSettingValue<bool>("check-updates"))) {
            return;
        }
        updateChecked = true;
        // v2.98: the check reads the newest GitHub release, the same file "Update now" installs
        // (it used to read the code's version, which could be ahead of the newest release: the
        // popup said "v2.97 is out" and the install then found only v2.95)
        std::thread([] {
            // test 90: the version uploaded on the CBF site's admin page comes first (GitHub otherwise)
            if (!std::string_view(online::URL).empty()) {
                auto site = web::WebRequest().timeout(asp::Duration::fromSecs(10)).userAgent("ClickBeforeFrames")
                    .getSync(std::string(online::URL) + "/api/latest");
                if (site.ok()) {
                    if (auto j = site.json(); j.isOk()) {
                        auto v = j.unwrap();
                        auto ver = VersionInfo::parse(v["version"].asString().unwrapOr(""));
                        if (ver.isOk() && ver.unwrap() > Mod::get()->getVersion()) {
                            std::string name = ver.unwrap().toVString();
                            std::string url = std::string(online::URL) + "/download/latest";
                            std::string notes = v["notes"].asString().unwrapOr("");
                            queueInMainThread([name, url, notes] {
                                latestVersion = name;
                                latestAssetUrl = url;
                                latestNotes = notes;
                                say("update: {} is on the CBF site{}", name, notes.empty() ? "" : ": " + notes);
                                auto* scene = CCScene::get();
                                if (updateAnywhere || (scene && scene->getChildByID("MenuLayer"))) {
                                    showUpdatePopup();
                                }
                            });
                            return;
                        }
                        if (ver.isOk()) {
                            if (updateAnywhere) {
                                queueInMainThread([] { say("update: you have the newest version ({})", Mod::get()->getVersion().toVString()); });
                            }
                            return;  // the site has nothing newer: that's the newest
                        }
                    }
                }
            }
            auto res = web::WebRequest()
                .timeout(asp::Duration::fromSecs(10))
                .userAgent("ClickBeforeFrames")
                .header("Accept", "application/vnd.github+json")
                .getSync(RELEASE_API);
            if (!res.ok()) {
                return;
            }
            auto json = res.json();
            if (json.isErr()) {
                return;
            }
            auto release = json.unwrap();
            std::string url = releaseAsset(release);
            if (url.empty()) {
                return;
            }
            auto latest = VersionInfo::parse(release["tag_name"].asString().unwrapOr(""));
            if (latest.isErr()) {
                latest = VersionInfo::parse(release["name"].asString().unwrapOr(""));
            }
            if (latest.isErr()) {
                // a release named something else: the version inside its .geode decides
                auto file = web::WebRequest()
                    .timeout(asp::Duration::fromSecs(60))
                    .userAgent("ClickBeforeFrames")
                    .followRedirects(true)
                    .getSync(url);
                if (!file.ok()) {
                    return;
                }
                auto data = std::move(file).data();
                latest = packageVersion(data);
            }
            if (latest.isErr() || !(latest.unwrap() > Mod::get()->getVersion())) {
                return;
            }
            std::string name = latest.unwrap().toVString();
            queueInMainThread([name, url] {
                latestVersion = name;
                latestAssetUrl = url;
                auto* scene = CCScene::get();
                if (scene && scene->getChildByID("MenuLayer")) {
                    showUpdatePopup();
                }
            });
        }).detach();
    }
}

$on_mod(Loaded) {
    CBF_STEP("loaded: keybinds");
    setupKeybinds();
    online::start();
    CBF_STEP("loaded: keybinds done");
    // v2.99.3: shows in the log whether the game reaches its first frame (iOS start crash hunt)
    queueInMainThread([] { CBF_STEP("first frame"); });
}

// the level's page: remembered, so the Progression window can be opened for it outside the level
class $modify(BufLevelInfoLayer, LevelInfoLayer) {
    bool init(GJGameLevel* level, bool challenge) {
        if (!LevelInfoLayer::init(level, challenge)) {
            return false;
        }
        lastViewedLevel = level;
        return true;
    }
};

// the main menu: the update check
class $modify(BufMenuLayer, MenuLayer) {
    bool init() {
        CBF_STEP("main menu: game's menu");
        if (!MenuLayer::init()) {
            return false;
        }
        CBF_STEP("main menu: update check");
        checkForUpdate();
        CBF_STEP("main menu: done");
        if (!latestVersion.empty() && !updateShown) {
            queueInMainThread([] { showUpdatePopup(); });
        }
        return true;
    }
};

// v2.57 custom TPS: above 240 the level is stepped in 1/tps pieces. update() runs once per
// step and getModifiedDelta() hands the step through unrounded, so each call is exactly one
// physics step. (Below 240 the game's own step count would need patching, so 240 is the floor.)
static bool tpsDriving = false;
static double tpsCarry = 0.0;

class $modify(BufBaseGameLayer, GJBaseGameLayer) {
    // test 72: macro inputs go in here, at the start of the step, the way bots press them
    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        if (autoplay.active && !buf.simulating && static_cast<GJBaseGameLayer*>(autoplay.layer) == static_cast<GJBaseGameLayer*>(this)) {
            progKillIfDue(autoplay.layer);  // the progression's "Exact" death
            macroStep(autoplay.layer);
        }
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
        if (autoplay.macroXd && autoplay.active && !buf.simulating && static_cast<GJBaseGameLayer*>(autoplay.layer) == static_cast<GJBaseGameLayer*>(this)) {
            macroStepXd(autoplay.layer);
        }
    }

    void update(float dt) {
        // test 93: the setting is read twice a second, not every frame
        static int tpsSetting = 240;
        static int tpsAge = 1000;
        if (++tpsAge > 30) {
            tpsAge = 0;
            tpsSetting = static_cast<int>(Mod::get()->getSettingValue<int64_t>("tps"));
        }
        // v3.0 test 14: while autoplay plays, physics steps are exactly 1/240 s even at the normal
        // 240 TPS. The game's own steps are frame time / step count, so the same inputs moved
        // you a little differently each attempt (replays went differently, the ghost guessed wrong)
        bool fixedStep = autoplay.active && static_cast<GJBaseGameLayer*>(autoplay.layer) == static_cast<GJBaseGameLayer*>(this);
        int tps = (fixedStep && tpsOverride > 0) ? tpsOverride : tpsSetting;
        if ((tps <= 240 && !fixedStep) || tpsDriving || !typeinfo_cast<PlayLayer*>(this)) {
            GJBaseGameLayer::update(dt);
            return;
        }
        double step = 1.0 / std::max(tps, 240);
        if (fixedStep) {
            auto* pl = static_cast<PlayLayer*>(static_cast<GJBaseGameLayer*>(this));
            if (autoplay.needRestart) {
                autoplay.needRestart = false;
                tpsCarry = 0.0;
                pl->resetLevel();
                return;
            }
            if (autoplay.generating) {
                // v3.0 test 25: the hidden run, as many steps as fit in ~30 ms of this frame
                auto begin = std::chrono::steady_clock::now();
                tpsDriving = true;
                int steps = 0;
                while (autoplay.generating && steps < 20000 &&
                       std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count() < 30.0) {
                    GJBaseGameLayer::update(static_cast<float>(step));
                    ++steps;
                    if (!autoplay.generating || !autoplay.active) {
                        break;
                    }
                    if (pl->m_player1 && pl->m_player1->m_isDead) {
                        updateGenText(pl);
                        ++autoplay.genAttempts;
                        tpsDriving = false;
                        pl->resetLevel();
                        tpsDriving = true;
                        if (autoplay.sameDeaths >= 40) {
                            endGenerating("stuck at one spot, plays what it has");
                        }
                    }
                }
                tpsDriving = false;
                tpsCarry = 0.0;
                if (autoplay.generating) {
                    updateGenText(pl);
                    FMODAudioEngine::sharedEngine()->pauseAllAudio();
                }
                if (autoplay.needRestart) {
                    autoplay.needRestart = false;
                    pl->resetLevel();
                }
                return;
            }
        }
        tpsCarry += dt;
        int steps = static_cast<int>(tpsCarry / step);
        int cap = std::max(1, std::max(tps, 240) / 15);  // after a lag spike, catch up at most 1/15 s
        if (steps > cap) {
            steps = cap;
            tpsCarry = 0.0;
        }
        else {
            tpsCarry -= steps * step;
        }
        tpsDriving = true;
        // alpha.27: an xdBot macro made at a lower FPS: several physics steps a game frame, as then
        // (alpha.28: off: the game didn't take several steps a frame, it only slowed down)
        int chunk = 1;
        if (chunk > 1) {
            static int heldSteps = 0;
            heldSteps += steps;
            while (heldSteps >= chunk) {
                GJBaseGameLayer::update(static_cast<float>(step * chunk));
                heldSteps -= chunk;
            }
        }
        else {
            for (int i = 0; i < steps; ++i) {
                GJBaseGameLayer::update(static_cast<float>(step));
            }
        }
        tpsDriving = false;
    }

    double getModifiedDelta(float dt) {
        if (!tpsDriving) {
            return GJBaseGameLayer::getModifiedDelta(dt);
        }
        m_extraDelta = 0.0;
        if (m_resumeTimer > 0) {
            --m_resumeTimer;
            return 0.0;
        }
        return dt;
    }

    static void onModify(auto& self) {
        (void)self.setHookPriority("GJBaseGameLayer::canBeActivatedByPlayer", HOOK_PRIORITY);
        (void)self.setHookPriority("GJBaseGameLayer::handleButton", HOOK_PRIORITY);
        (void)self.setHookPriority("GJBaseGameLayer::collisionCheckObjects", HOOK_PRIORITY);
        (void)self.setHookPriority("GJBaseGameLayer::playerTouchedRing", HOOK_PRIORITY);
        (void)self.setHookPriority("GJBaseGameLayer::flipGravity", HOOK_PRIORITY);
        (void)self.setHookPriority("GJBaseGameLayer::gameEventTriggered", HOOK_PRIORITY);
        (void)self.setHookPriority("GJBaseGameLayer::playerWillSwitchMode", HOOK_PRIORITY);
    }

    // During a simulation the ghost may use each object once; the real activation
    // state is snapshotted and restored afterwards so the real player is unaffected.
    bool canBeActivatedByPlayer(PlayerObject* player, EffectGameObject* object) {
        if (buf.simulating) {
            if (!buf.smart || !isGhost(player) || !object) {
                return false;
            }
            // v2.16: an orb can be checked on every tick you're inside it. Before, the first
            // check already "spent" it, so the ghost could only click an orb on the very
            // first tick it touched it. Now an orb is only spent once the ghost used it.
            if (typeinfo_cast<RingObject*>(object)) {
                if (buf.orbsUsed.contains(object)) {
                    return false;
                }
                snapshotObject(object);
                return true;
            }
            if (buf.simUsed.contains(object)) {
                return false;
            }
            snapshotObject(object);
            return true;
        }
        return GJBaseGameLayer::canBeActivatedByPlayer(player, object);
    }

    void collisionCheckObjects(PlayerObject* player, std::vector<GameObject*>* objects, int objectCount, float dt) {
        if (!buf.simulating) {
            GJBaseGameLayer::collisionCheckObjects(player, objects, objectCount, dt);
            return;
        }
        static std::vector<GameObject*> relevant;
        relevant.clear();
        if (static_cast<int>(relevant.capacity()) < objectCount) {
            relevant.reserve(objectCount);
        }

        // Hot loop: runs for every nearby object, every ghost tick. One type lookup per
        // object, no bounds-checked at(), and the ghost rect is only fetched if needed.
        uint64_t keep = buf.smart ? (COLLIDING_TYPES | INTERACT_TYPES) : COLLIDING_TYPES;
        bool haveRect = false;
        CCRect ghostRect;
        auto& list = *objects;
        bool noteSeen = buf.offscreenFill;
        for (int i = 0; i < objectCount; ++i) {
            auto* object = list[i];
            if (!object) {
                continue;
            }
            if (noteSeen) {
                buf.seenThisCheck.insert(object);
            }
            auto type = static_cast<unsigned>(object->m_objectType);
            uint64_t bit = type < 64 ? (1ull << type) : 0;
            if (keep & bit) {
                // v2.31: a hazard you're touching right now while alive is one the game doesn't
                // let kill you (a spike made to follow the player, noclip...). Seen in GRIEF:
                // a spike always sitting exactly on the player killed every wave prediction on
                // its first tick.
                // Decided on the first ticks and kept by object, so a spike that follows you
                // stays ignored even when "predict moving objects" moves it along.
                if (!buf.simDisabled.empty() && buf.simDisabled.contains(object)) {
                    continue;
                }
                if (buf.haveRealRect && (bit & HAZARD_TYPES)) {
                    if (!buf.harmless.empty() && buf.harmless.contains(object)) {
                        continue;
                    }
                    if (buf.simTick <= 1) {
                        auto const& r = object->getObjectRect();
                        if (r.intersectsRect(buf.realRect1) || r.intersectsRect(buf.realRect2)) {
                            buf.harmless.insert(object);
                            continue;
                        }
                    }
                }
                relevant.push_back(object);
                if (buf.trackMovers && (COLLIDING_TYPES & bit)) {
                    watchObject(object);
                }
                continue;
            }
            if (!buf.smart) {
                continue;
            }
            bool stop = (STOP_TYPES & bit) != 0;
            bool size = (SIZE_TYPES & bit) != 0;
            float speed = (stop || size) ? 0.f : speedPortalValue(object->m_objectID);
            if (!stop && !size && speed <= 0.f) {
                continue;
            }
            if (!haveRect) {
                ghostRect = player->getObjectRect();
                haveRect = true;
            }
            if (ghostRect.intersectsRect(object->getObjectRect())) {
                if (stop) {
                    // v2.78.1: a mode portal you're still inside when you click was already taken
                    // (you're in its mode now). It stopped every prediction at t0, so nothing right
                    // after a portal was predicted (Amethyst's first pink orb: the click was never
                    // moved onto the orb). Only portals ahead stop a prediction; teleport orbs
                    // still do, since they need a click.
                    auto const& r = object->getObjectRect();
                    if (buf.harmless.contains(object)) {
                        continue;
                    }
                    if (buf.haveStartRects && buf.simTick <= 1 && object->m_objectType != GameObjectType::TeleportOrb &&
                        (r.intersectsRect(buf.realRect1) || r.intersectsRect(buf.realRect2))) {
                        buf.harmless.insert(object);
                        continue;
                    }
                    // v2.79: mode portals ahead are taken by the ghost (once per run)
                    // v2.84: teleport and solo portals too
                    if (buf.portalPredict && isGhost(player) &&
                        (ghostTakePortal(player, object) || ghostTeleport(player, object) || ghostSoloPortal(object) ||
                            ghostDualPortal(player, object))) {
                        buf.harmless.insert(object);
                        continue;
                    }
                    buf.ghostHitPortal = true;
                }
                else if (size) {
                    bool mini = object->m_objectType == GameObjectType::MiniSizePortal;
                    if ((player->m_vehicleSize < 1.f) != mini) {
                        player->togglePlayerScale(mini, true);
                    }
                }
                else if (player->m_playerSpeed != speed) {
                    // v3.0 test 52: the game's own speed change (no effects), not just the speed
                    // number: with only the number, the ghost after a speed portal moved at a slightly
                    // wrong speed and the route fell behind you
                    player->updateTimeMod(speed, true);
                    player->m_playerSpeed = speed;
                }
            }
        }
        // v2.85: objects a predicted toggle switched on: the game leaves switched-off objects
        // out, so the ones near the ghost are added (switched on just for this check)
        static std::vector<GameObject*> woke;
        woke.clear();
        if (!buf.simEnabled.empty() && player) {
            auto pos = player->getPosition();
            for (auto* object : buf.simEnabled) {
                auto type = static_cast<unsigned>(object->m_objectType);
                uint64_t bit = type < 64 ? (1ull << type) : 0;
                if (!(keep & bit) || buf.simDisabled.contains(object) || std::abs(object->m_positionX - pos.x) > 200.f ||
                    std::abs(object->m_positionY - pos.y) > 200.f) {
                    continue;
                }
                if (object->m_isGroupDisabled) {
                    object->m_isGroupDisabled = false;
                    woke.push_back(object);
                }
                relevant.push_back(object);
            }
        }
        GJBaseGameLayer::collisionCheckObjects(player, &relevant, static_cast<int>(relevant.size()), dt);
        for (auto* object : woke) {
            object->m_isGroupDisabled = true;
        }
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        // v3.0: while autoplay plays, your own clicks don't reach the game (Take Over: they do,
        // and the bot steps back for a moment after each one)
        if (autoplay.active && !buf.simulating && !buf.injecting) {
            if (!autoplay.takeOver) {
                return;
            }
            autoplay.userUntil = tickCount + st(down ? 90 : 60);
            autoplay.userTouched = true;
            autoplay.plan.clear();
            autoplay.verifyAt = -1;
        }
        // what the game holds for player 1 (your own clicks with Take Over; autoplay's presses
        // set it themselves). In a 2-player level's dual parts, player 2's side isn't player 1's.
        if (!buf.simulating && !buf.injecting && button == 1) {
            auto* level = this->m_level;
            if (isPlayer1 || !(level && level->m_twoPlayerMode && m_gameState.m_isDualMode)) {
                buf.appliedInput = down;
            }
        }
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    void playerTouchedRing(PlayerObject* player, RingObject* ring) {
        if (buf.simulating) {
            if (!buf.smart || !isGhost(player)) {
                return;
            }
            snapshotObject(ring);
            buf.touchedOrb = true;
            if (buf.firstOrbTick < 0) {
                buf.firstOrbTick = buf.simTick;
            }
            buf.lastOrbTick = buf.simTick;
            if (buf.orbUsedTick >= 0 && !buf.orbsUsed.contains(ring)) {
                buf.laterOrbTouched = true;
            }
        }
        GJBaseGameLayer::playerTouchedRing(player, ring);

        // v2.2 calculation mode: assume you click every orb you touch, on time. Without
        // this the ghost (which only has the one click being tested) misses the next orb in a
        // chain, falls, and the mod thinks a perfectly good click is a death.
        if (buf.simulating && buf.plan && player == buf.ghost1) {
            bool seen = false;
            for (size_t i = 0; i < buf.orbTouches.size(); ++i) {
                if (buf.orbTouches[i].first == ring) {
                    seen = true;
                    if (i < buf.orbTouchLast.size()) {
                        buf.orbTouchLast[i] = buf.simTick;
                    }
                }
            }
            if (!seen) {
                buf.orbTouches.push_back({ ring, buf.simTick });
                buf.orbTouchLast.resize(buf.orbTouches.size() - 1);
                buf.orbTouchLast.push_back(buf.simTick);
            }
        }
        bool autoOrb = buf.orbClick || (buf.orbAfterFirst && buf.orbUsedTick >= 0 && !buf.orbsUsed.contains(ring));
        if (buf.simulating && autoOrb) {
            bool first = player == buf.ghost1;
            bool& held = first ? buf.held1 : buf.held2;
            bool& autoClick = first ? buf.auto1 : buf.auto2;
            int& autoAt = first ? buf.autoAt1 : buf.autoAt2;
            if (buf.orbClickDelay > 0) {
                if (!held && autoAt == -1) {
                    autoAt = buf.simTick + buf.orbClickDelay;  // v2.26: click later inside the orb
                }
            }
            else if (!held && !autoClick) {
                player->pushButton(PlayerButton::Jump);
                autoClick = true;
            }
        }
    }

    // Gravity portals / blue pads / blue orbs: flip only the ghost, no layer effects.
    void flipGravity(PlayerObject* player, bool flip, bool noEffects) {
        if (buf.simulating) {
            if (buf.smart && isGhost(player)) {
                player->flipGravity(flip, true);
            }
            return;
        }
        GJBaseGameLayer::flipGravity(player, flip, noEffects);
    }

    // Never let ghost activity fire event triggers in the real level.
    void gameEventTriggered(GJGameEvent event, int material, int playerID) {
        if (buf.simulating) {
            return;
        }
        GJBaseGameLayer::gameEventTriggered(event, material, playerID);
    }

    // v2.74: nothing the hidden ghost touches during a prediction may change the real level.
    // Toggle orbs, orbs / pads / collectibles with groups, item and counter triggers could
    // otherwise toggle or spawn groups and change item counters for real (once per
    // prediction run, many times a click), which broke triggers in some levels.
    void toggleGroupTriggered(int group, bool activate, std::vector<int> const& remapKeys, int triggerID, int controlID) {
        if (buf.simulating) {
            // v2.75: a toggle orb that switches a group off: the ghost stops colliding with
            // that group for the rest of this prediction (the real objects aren't touched)
            // v2.85: and one that switches a group on, the ghost starts colliding with it
            if (auto* objects = this->getGroup(group)) {
                simToggle(objects, activate);
            }
            return;
        }
        GJBaseGameLayer::toggleGroupTriggered(group, activate, remapKeys, triggerID, controlID);
    }

    void spawnGroup(int group, bool ordered, double delay, std::vector<int> const& remapKeys, int triggerID, int controlID) {
        if (buf.simulating) {
            return;
        }
        // v2.85: a delayed spawn: what it sets off is predicted from when it will happen
        if (buf.predictTriggers && delay > 0.0 && !ordered && remapKeys.empty() && group > 0 && pendingSpawns.size() < 64) {
            float tickLength = buf.tickLength > 0.001f && buf.tickLength < 2.f ? buf.tickLength : TICK;
            pendingSpawns.push_back({ group, tickCount + static_cast<int>(std::lround(delay * 60.0 / tickLength)) });
        }
        GJBaseGameLayer::spawnGroup(group, ordered, delay, remapKeys, triggerID, controlID);
    }

    void toggleGroup(int id, bool activate) {
        if (buf.simulating) {
            return;
        }
        GJBaseGameLayer::toggleGroup(id, activate);
    }

    void pickupItem(EffectGameObject* object) {
        if (buf.simulating) {
            return;
        }
        GJBaseGameLayer::pickupItem(object);
    }

    void updateCounters(int itemId, int value) {
        if (buf.simulating) {
            return;
        }
        GJBaseGameLayer::updateCounters(itemId, value);
    }

    void activateItemEditTrigger(ItemTriggerGameObject* object) {
        if (buf.simulating) {
            return;
        }
        GJBaseGameLayer::activateItemEditTrigger(object);
    }

    void activateItemCompareTrigger(ItemTriggerGameObject* object, std::vector<int> const& remapKeys) {
        if (buf.simulating) {
            return;
        }
        GJBaseGameLayer::activateItemCompareTrigger(object, remapKeys);
    }

    // Safety net in case a mode portal slips through: end prediction, change nothing.
    void playerWillSwitchMode(PlayerObject* player, GameObject* object) {
        if (buf.simulating) {
            buf.ghostHitPortal = true;
            return;
        }
        GJBaseGameLayer::playerWillSwitchMode(player, object);
        // v3.0 test 50: the corridor the game really made, next to the ghost's guess (export)
        if (autoplay.active && object && buf.portalLogs < 12 && boundedMode(object->m_objectType)) {
            ++buf.portalLogs;
            float lo = 0.f, hi = 0.f;
            corridorFor(object->getPositionY(), corridorHeight(this, object->m_objectType), lo, hi);
            say("portal check: {} portal at y {:.0f}: game corridor {:.0f}-{:.0f} (free {}), ghost corridor {:.0f}-{:.0f}",
                static_cast<int>(object->m_objectType), object->getPositionY(), getMinPortalY(), getMaxPortalY(), portalIsFree(this, object), lo,
                hi);
        }
    }
};
