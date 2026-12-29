// Performance Town -- a frame-rate governor, as plugins\mt_plugin_PerformanceTown.dll (was mt_plugin_Performance.dll until 12-18).
//
// Measures the game-thread frame rate and, when it stays under TargetFPS, steps render settings
// down one at a time: screen percentage first (TSR upscales it back), then
// foliage, grass, volumetric fog, reflections. When the target has held for a while it steps one back up;
// a step up that has to be undone within 10 s doubles the wait before the next try (hysteresis).
// Only r.* / foliage.* / grass.* render variables: nothing a server checks, no game data.
//
// Ctrl+<Hotkey> (F7) switches it off and on, putting the original values back when off, and logs
// the mean fps of the last 10 s of the state it leaves -- the A/B test. Settings:
// plugins\performance_town.ini (was performance.ini), [General] Disabled, [Performance] TargetFPS, MinScreenPercentage,
// Governor (0 = screen percentage only), Hotkey. Every CPU saving below is its own switch (1 on, 0 off):
//   Lighting (+GI), Physics, GCSeconds (0 = the game's own), LeanWorld (master for the rest), Mirrors, ParkedEngines,
//   DespawnTimers, ParkedWheels (0 / 1 beyond ParkedWheelsMeters / 2 all; WheelsSinkCm), ParkedCars, FarCarsAsleep
//   (FarMeters), SlowWidgets, SlowMarkers, FarLogic (FarLogicMeters), SlowCarMods, NearUnseenCars (UnseenNearMeters), AnimDistance,
//   OwnMirrors (OwnMirrorsHz).
//
// Lean lighting ([Performance] Lighting, 0 by default since 12-25): Motor Town turns Lumen on at every GI quality, Low included
// (its DefaultScalability sets r.Lumen.DiffuseIndirect.Allow=1 at GI 0 and 1), and with Nanite off its shadows are
// virtual shadow maps over plain meshes -- the dear way. While the plugin is on: GI -> screen space (GI=2, 0 = none),
// reflections -> screen space (shadows stay the game's since 12-18). Its look is flat colours, so these cost it little; Ctrl+<Hotkey>
// puts the game's own back and logs the fps of each state.
//
// Physics ([Performance] Physics): lets resting bodies sleep and the solver run in parallel; see the ini read.
//
// Values are set with KismetSystemLibrary.ExecuteConsoleCommand and read back with
// GetConsoleVariableFloatValue; a knob that does not read back what was set is dropped and logged.
// They are set "by console", which outranks the graphics menu: a knob this plugin has touched
// ignores the menu until the game restarts. Native dynamic resolution (r.DynamicRes.*) is not used:
// its current resolution is not readable through reflection, so it could not be proven to work.

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>
#include <string>
#include <vector>
#include "../include/mt_plugin.hpp"
#include "perf_navcull.hpp"
#include "perf_navskip.hpp"
#include "perf_minitick.hpp"
#include "perf_smoke.hpp"
#include "perf_nosmoke.hpp"
#include "perf_cargoplace.hpp"
#include "perf_cargostack.hpp"
#include "perf_cargofill.hpp"
#include "map_join.hpp"
namespace perftown {   // Boater Town links this file in too: its generic struct names must not meet the boats code's
static bool cargoPlaceOn;   // [Performance] CargoPlaceSkip
static bool cargoStackOn;   // [Performance] CargoStackSkip
static bool cargoFillOn;    // [Performance] CargoFillMs
static bool noSmokeSrc;   // the source fix for idle tire smoke is in
static bool miniHalfOn = false; // [Performance] MinimapHalfRate (perf_minitick.hpp, 2026-11-29; off since 11-30: icons jitter at low fps, boats)
static bool navSkipOn = true;   // [Performance] MinimapNodeSkip (perf_navskip.hpp, 2026-11-28)
static bool navCullOn = true;   // [Performance] MinimapRoadCull (perf_navcull.hpp, 2026-11-28)

using namespace mt;

static const wchar_t* INI = L"performance_town.ini";
static double target;
// TargetFPS=0 (the default since 12-15): the monitor's refresh rate, or the game's frame cap (t.MaxFPS, 0 = none) when
// that is lower, at most 144 and at least 30. The user: most players have 140-144 Hz screens, 60 would leave frames
// on the table. A step that gains nothing is undone, so a CPU-bound PC is not made to look worse chasing it.
// shortcut: untested on a 144 Hz screen at the time of writing; the 17:00 test (12-15) is for it.
static bool autoTarget;
static double autoFps(float cap) {
    double t = 144;
    DEVMODEW dm{}; dm.dmSize = sizeof dm;
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1 && dm.dmDisplayFrequency < t) t = dm.dmDisplayFrequency;
    if (cap >= 20 && cap < t) t = cap;
    if (t < 30) t = 30;
    return t;
}
static int hotkey;  // a virtual-key code; Ctrl+<it> switches lean world off/on
static std::string hotkeyName;
static uintptr_t ksl, fExec, fRead, statics, fTime;
static volatile uintptr_t pc;
// A dedicated server has no player controller while nobody is on it: there `pc` is the GameState (a world context
// for the engine calls) and pcIsCtl is false, so nothing reads a pawn off it. Lean world then runs only its
// position-free savings: parked cars (no controller, standing still) with their engine/gearbox/actor tick off.
static volatile bool pcIsCtl = true;
static bool dedicated;
static volatile LONG queued, toggle;

// ---- console variables ----
static void fstr(unsigned char* at, const wchar_t* s) {
    struct { const wchar_t* data; int num, max; } f = {s, (int)wcslen(s) + 1, (int)wcslen(s) + 1};
    memcpy(at, &f, sizeof f);
}
static float readCvar(const wchar_t* key) {
    unsigned char p[0x40] = {0};
    fstr(p + off(fRead, "VariableName"), key);
    api->process_event(ksl, fRead, p);
    float out = 0;
    memcpy(&out, p + off(fRead, "ReturnValue"), 4);
    return out;
}
static void exec(const wchar_t* cmd) {
    unsigned char p[0x40] = {0};
    uintptr_t ctx = pc;
    memcpy(p + off(fExec, "WorldContextObject"), &ctx, 8);
    fstr(p + off(fExec, "Command"), cmd);
    api->process_event(ksl, fExec, p);
}

// ---- the knobs ----
// A step sets one variable; level k means steps[0..k) are applied, later steps winning.
struct Step { const wchar_t* key; float v; };
static std::vector<Step> steps;
struct Knob { float orig, cur; bool dead, useless; };
static std::map<std::wstring, Knob> knobs;
static std::vector<Step> lean;                 // fixed while on, the game's own while off
static std::map<std::wstring, float> leanOrig;
static void applyLean(bool want) {
    static bool told;
    if (!told) {  // 2026-11-10: the first A/B logged no change at all -- what the game reads back, before anything is set
        told = true;
        MT_LOG("lean (lighting, physics): %zu settings, %s", lean.size(), lean.empty() ? "off in the ini" : "game's values:");
        for (auto& s : lean) MT_LOG("  %ls = %g (want %g)", s.key, readCvar(s.key), s.v);
    }
    for (auto& s : lean) {
        if (!leanOrig.count(s.key)) leanOrig[s.key] = readCvar(s.key);
        // 1 is the costly choice on all three (Lumen GI, Lumen reflections, virtual shadows). Replacing any other
        // value can only add work: on 2026-11-10 GI sat at 0 (none) and "lean" turned SSGI on.
        if (s.key[0] == L'r' && fabs(leanOrig[s.key] - 1) > 1e-4f) continue;
        float v = want ? s.v : leanOrig[s.key];
        float now = readCvar(s.key);
        if (fabs(now - v) < 1e-4f) continue;
        wchar_t cmd[128];
        swprintf(cmd, 128, L"%ls %g", s.key, v);
        exec(cmd);
        float got = readCvar(s.key);
        MT_LOG("lean %ls: %g -> %g%s", s.key, now, got, fabs(got - v) > 1e-3f ? " (DOES NOT TAKE)" : "");
    }
}
static int level, secCount;
static bool on = true, started;

// ---- bench ([Performance] Bench=1) ----
// Ctrl+<Hotkey> starts it (and stops it early). Each test state runs between two windows of the game as it is,
// so a state is judged against what the same stretch of road gave just before and after it; three rounds, then
// traffic, which needs minutes to thin out. Logs a median change per state at the end.
// 2026-11-10: the GPU idles at 35% and the game thread sits at 100%, so the bench is a CPU bench now: each state
// switches the per-frame update (tick) of a group of classes off on everything but the players' own vehicles, and
// the fps it buys is that group's cost. Ticks are put back exactly as they were (only the ones this switched off).
// LEAN_ACTOR: a parked car's own (actor) tick off, any distance. LEAN_FAR: a parked car over FarMeters from the player
// with every tick it has off. Both wake the car the moment it moves or gets a driver, like the wheels.
// 2026-11-24: LEAN_UNSEEN moving cars nobody sees at 10/s, LEAN_ANIM pedestrians' animation by distance, LEAN_OWNMIR the
// player's own mirror captures at OwnMirrorsHz.
enum { LEAN_WHEELS = 1, LEAN_ACTOR = 2, LEAN_FAR = 4, LEAN_UNSEEN = 8, LEAN_ANIM = 16, LEAN_OWNMIR = 32 };
static int leanFlags, unstableCars;
static bool leanPaused;   // the bench's "lean world OFF" state
static void leanRestore();
// slow > 0: the ticksOff classes tick every `slow` seconds instead of being switched off
// special: 1 = static meshes over 1.5 km hidden (what streaming those cells out would give), 2 = everything that is
// not a car and ticks, over 300 m, at 2 per second
// without: LEAN_ flags forced off in this state (the baseline of an A/B of a saving that is on by default)
struct BState { const char* name; std::vector<Step> set; std::vector<const char*> ticksOff; int lean = 0; float slow = 0; int special = 0; int without = 0; };
static int leanFlagsBench(int st);
static std::vector<BState> bStates;
struct BWin { int st, len, skip; };
static std::vector<BWin> bSeq;
static std::vector<double> bRes;
static std::map<std::wstring, float> bOrig;
static int bPos = -1, bAt, bN;
static double bSum;
static bool bench;

// ---- switching ticks ----
static uintptr_t cActorT, cCompT, fCompIs, fCompSet, fActIs, fActSet, cPawn, cPC;
static int oIsComp, oSetComp, oIsAct, oSetAct, oCtrl;
static bool tickFnsReady() {
    if (fCompSet) return true;
    cActorT = api->find_object("Class", "Actor", "/Script/Engine");
    cCompT = api->find_object("Class", "ActorComponent", "/Script/Engine");
    cPawn = api->find_object("Class", "Pawn", "/Script/Engine");
    cPC = api->find_object("Class", "PlayerController", "/Script/Engine");
    fCompIs = api->find_object("Function", "IsComponentTickEnabled", "ActorComponent");
    fCompSet = api->find_object("Function", "SetComponentTickEnabled", "ActorComponent");
    fActIs = api->find_object("Function", "IsActorTickEnabled", "Actor");
    fActSet = api->find_object("Function", "SetActorTickEnabled", "Actor");
    if (!fCompIs || !fCompSet || !fActIs || !fActSet || !cPawn || !cPC) { MT_LOG("tick functions not found"); fCompSet = 0; return false; }
    oIsComp = off(fCompIs, "ReturnValue"); oSetComp = off(fCompSet, "bEnabled");
    oIsAct = off(fActIs, "ReturnValue"); oSetAct = off(fActSet, "bEnabled");
    oCtrl = off(cPawn, "Controller");
    return true;
}
static bool tickOn(uintptr_t o, bool actor) {
    unsigned char p[16] = {0};
    api->process_event(o, actor ? fActIs : fCompIs, p);
    return p[actor ? oIsAct : oIsComp] != 0;
}
static void setTick(uintptr_t o, bool actor, bool on) {
    unsigned char p[16] = {0};
    p[actor ? oSetAct : oSetComp] = on;
    api->process_event(o, actor ? fActSet : fCompSet, p);
}
// A player's own vehicle (or character) keeps everything: its Controller is a PlayerController.
static bool players(uintptr_t actor) {
    if (!api->is_a(classOf(actor), cPawn)) return false;
    uintptr_t c = get<uintptr_t>(actor + oCtrl);
    return c && api->is_a(classOf(c), cPC);
}
static void setTickInterval(uintptr_t o, bool actor, float v);
struct Off { uintptr_t o; int idx; bool actor; float iv; };  // iv < 0: was switched off, else its own interval
static std::vector<Off> bOff;
static bool intervalFnsReady();
static float tickInterval(uintptr_t o, bool actor);
struct Hid { uintptr_t o; int idx; };
static std::vector<Hid> bHidden;
static uintptr_t fHide, fLocB;
static int oHide = -1, oLocB = -1;
static bool locOf(uintptr_t a, double out[3]) {
    if (!fLocB) { fLocB = api->find_object("Function", "K2_GetActorLocation", "Actor"); if (fLocB) oLocB = off(fLocB, "ReturnValue"); }
    if (!fLocB || oLocB < 0 || !a) return false;
    unsigned char p[32] = {0};
    api->process_event(a, fLocB, p);
    memcpy(out, p + oLocB, 3 * sizeof(double));
    return true;
}
static bool playerLoc(double out[3]) {
    static int oPawnB = -2;
    if (oPawnB == -2) { uintptr_t c = api->find_object("Class", "Controller", "/Script/Engine"); oPawnB = c ? off(c, "Pawn") : -1; }
    uintptr_t pawn = pc && pcIsCtl && oPawnB >= 0 ? get<uintptr_t>(pc + oPawnB) : 0;
    return pawn && locOf(pawn, out);
}
static void setHidden(uintptr_t a, bool h) {
    if (!fHide) { fHide = api->find_object("Function", "SetActorHiddenInGame", "Actor"); if (fHide) oHide = off(fHide, "bNewHidden"); }
    if (!fHide || oHide < 0) return;
    unsigned char p[16] = {0};
    p[oHide] = h;
    api->process_event(a, fHide, p);
}
static void benchSpecial(int which) {
    double me[3];
    if (!playerLoc(me) || !tickFnsReady() || !intervalFnsReady()) { MT_LOG("bench: no player position -- skipped"); return; }
    static uintptr_t cSMA = api->find_object("Class", "StaticMeshActor", "/Script/Engine");
    static uintptr_t cVehB = api->find_object("Class", "MTVehicle", "/Script/MotorTown");
    double lim = which == 1 ? 150000.0 : 30000.0;
    // which 3: AI-driven cars over 300 m, the car and all its parts at 10 a second (round 7: is moving traffic the cost?)
    std::unordered_map<uintptr_t, bool> farAI;  // vehicle -> far and AI-driven
    static uintptr_t cAICtl = api->find_object("Class", "AIController", "/Script/AIModule");
    auto farAIOf = [&](uintptr_t a) -> bool {
        auto it = farAI.find(a);
        if (it != farAI.end()) return it->second;
        bool r = false;
        if (a && cVehB && api->is_a(classOf(a), cVehB)) {
            uintptr_t ctl = get<uintptr_t>(a + oCtrl);
            double at[3];
            if (ctl && cAICtl && api->is_a(classOf(ctl), cAICtl) && locOf(a, at)) {
                double dx = at[0] - me[0], dy = at[1] - me[1];
                r = dx * dx + dy * dy > lim * lim;
            }
        }
        return farAI[a] = r;
    };
    std::unordered_map<uintptr_t, int> farOwner;  // actor -> 0 near, 1 far, 2 not ours (a car, a player)
    auto farOf = [&](uintptr_t a) -> int {
        auto it = farOwner.find(a);
        if (it != farOwner.end()) return it->second;
        int r = 2;
        if (a && api->is_a(classOf(a), cActorT) && !(cVehB && api->is_a(classOf(a), cVehB)) && !players(a)) {
            double at[3];
            if (locOf(a, at)) {
                double dx = at[0] - me[0], dy = at[1] - me[1];
                r = dx * dx + dy * dy > lim * lim ? 1 : 0;
            }
        }
        farOwner[a] = r;
        return r;
    };
    int n = 0;
    for (int i = 0, c = api->num_objects(); i < c; i++) {
        uintptr_t o = api->object(i);
        if (!o || (get<uint32_t>(o + L().obj_flags) & 0x30)) continue;
        uintptr_t cls = classOf(o);
        if (which == 1) {
            if (cls != cSMA || farOf(o) != 1) continue;
            setHidden(o, true);
            bHidden.push_back({o, i});
            n++;
        } else if (which == 3) {
            bool actor = api->is_a(cls, cActorT);
            if (!actor && !api->is_a(cls, cCompT)) continue;
            if (!farAIOf(actor ? o : outerOf(o))) continue;
            if (!tickOn(o, actor)) continue;
            float was = tickInterval(o, actor);
            if (was >= 0.1f) continue;
            setTickInterval(o, actor, 0.1f);
            bOff.push_back({o, i, actor, was});
            n++;
        } else {
            bool actor = api->is_a(cls, cActorT);
            if (!actor && !api->is_a(cls, cCompT)) continue;
            if (farOf(actor ? o : outerOf(o)) != 1) continue;
            if (!tickOn(o, actor)) continue;
            float was = tickInterval(o, actor);
            if (was >= 0.5f) continue;
            setTickInterval(o, actor, 0.5f);
            bOff.push_back({o, i, actor, was});
            n++;
        }
    }
    int cars = 0; for (auto& [k, v] : farAI) cars += v;
    if (which == 3) MT_LOG("bench: %d ticks of %d far AI-driven cars slowed to 10/s", n, cars);
    else MT_LOG("bench: %d %s", n, which == 1 ? "static meshes over 1.5 km hidden" : "far non-car ticks slowed");
}
static void ticksBack() {
    int n = 0;
    for (auto& h : bHidden)
        if (api->object(h.idx) == h.o) { setHidden(h.o, false); n++; }
    bHidden.clear();
    for (auto& x : bOff)
        if (api->object(x.idx) == x.o) {  // still the same object
            if (x.iv < 0) setTick(x.o, x.actor, true); else setTickInterval(x.o, x.actor, x.iv);
            n++;
        }
    if (!bOff.empty()) MT_LOG("bench: %d ticks back on", n);
    bOff.clear();
}
static uintptr_t fActIvSet, fActIvGet, fCompIvSet, fCompIvGet;
static int oActIvSet, oActIvGet, oCompIvSet, oCompIvGet;
static bool intervalFnsReady() {
    if (fCompIvSet) return true;
    fActIvSet = api->find_object("Function", "SetActorTickInterval", "Actor");
    fActIvGet = api->find_object("Function", "GetActorTickInterval", "Actor");
    fCompIvSet = api->find_object("Function", "SetComponentTickInterval", "ActorComponent");
    fCompIvGet = api->find_object("Function", "GetComponentTickInterval", "ActorComponent");
    if (!fActIvSet || !fActIvGet || !fCompIvSet || !fCompIvGet) { MT_LOG("tick interval functions not found"); fCompIvSet = 0; return false; }
    oActIvSet = off(fActIvSet, "TickInterval"); oActIvGet = off(fActIvGet, "ReturnValue");
    oCompIvSet = off(fCompIvSet, "TickInterval"); oCompIvGet = off(fCompIvGet, "ReturnValue");
    return true;
}
static float tickInterval(uintptr_t o, bool actor) {
    unsigned char p[16] = {0};
    api->process_event(o, actor ? fActIvGet : fCompIvGet, p);
    float v; memcpy(&v, p + (actor ? oActIvGet : oCompIvGet), 4);
    return v;
}
static void setTickInterval(uintptr_t o, bool actor, float v) {
    unsigned char p[16] = {0};
    memcpy(p + (actor ? oActIvSet : oCompIvSet), &v, 4);
    api->process_event(o, actor ? fActIvSet : fCompIvSet, p);
}
static void ticksOff(const std::vector<const char*>& names, float slow = 0) {
    if (slow > 0 && !intervalFnsReady()) return;
    if (names.empty() || !tickFnsReady()) return;
    std::map<std::string, int> got;
    std::map<uintptr_t, bool> wantCls;  // by class pointer: a name lookup per object is too slow for 600k objects
    for (int i = 0, n = api->num_objects(); i < n; i++) {
        uintptr_t o = api->object(i);
        if (!o || (get<uint32_t>(o + L().obj_flags) & 0x30)) continue;
        uintptr_t cls = classOf(o);
        auto w = wantCls.find(cls);
        if (w == wantCls.end()) {
            std::string n2 = objName(cls);
            bool y = false;
            for (const char* x : names) if (n2 == x) { y = true; break; }
            w = wantCls.emplace(cls, y).first;
        }
        if (!w->second) continue;
        std::string cn = objName(cls);
        bool actor = api->is_a(classOf(o), cActorT);
        uintptr_t owner = actor ? o : outerOf(o);
        if (owner && players(owner)) continue;
        if (!tickOn(o, actor)) continue;
        if (slow > 0) {
            float was = tickInterval(o, actor);
            if (was >= slow) continue;
            setTickInterval(o, actor, slow);
            bOff.push_back({o, i, actor, was});
        } else {
            setTick(o, actor, false);
            bOff.push_back({o, i, actor, -1});
        }
        got[cn]++;
    }
    std::string s;
    for (auto& [k, v] : got) { char b[96]; snprintf(b, sizeof b, " %s %d", k.c_str(), v); s += b; }
    MT_LOG("bench: ticks %s:%s", slow > 0 ? "slowed" : "off", s.empty() ? " none were running" : s.c_str());
}

static void benchSet(int st) {
    ticksBack();
    for (auto& b : bStates) for (auto& x : b.set) if (!bOrig.count(x.key)) bOrig[x.key] = readCvar(x.key);
    for (auto& [k, o] : bOrig) {
        float v = o;
        if (st >= 0) for (auto& x : bStates[st].set) if (k == x.key) v = x.v;
        if (fabs(readCvar(k.c_str()) - v) < 1e-4f) continue;
        wchar_t cmd[128];
        swprintf(cmd, 128, L"%ls %g", k.c_str(), v);
        exec(cmd);
        float got = readCvar(k.c_str());
        if (fabs(got - v) > 1e-3f * (1 + fabs(v))) MT_LOG("bench %ls: set %g, reads %g (DOES NOT TAKE)", k.c_str(), v, got);
    }
    if (st >= 0) ticksOff(bStates[st].ticksOff, bStates[st].slow);
    if (st >= 0 && bStates[st].special) benchSpecial(bStates[st].special);
    leanFlagsBench(st);
    bool pause = st >= 0 && bStates[st].lean < 0;
    if (pause && !leanPaused) leanRestore();
    leanPaused = pause;
}
static void benchStart() {
    // round 3 (2026-11-10), lean world on: the game's own update-rate settings, and the small groups slowed instead of
    // switched off (the user: 2% each compounds). Distances are halved from what the game has now.
    static const wchar_t* const show[] = {L"mh.vehicleLOD1Distance", L"mh.vehicleLOD2Distance", L"mh.vehicleLOD3Distance",
        L"mh.vehicleLOD4Distance", L"mh.vehicleMinLOD", L"mh.vehicleLOD0MaxOverride", L"mh.vehicleLOD1MaxOverride",
        L"mh.vehicleLOD2MaxOverride", L"mh.characterLOD1Distance", L"mh.characterTickRateOptimize", L"mh.aICharacterUseResidentSimulation",
        L"mh.aICharacterTickResidentPerFrame", L"mh.trafficTickPerFrame", L"mh.useMultithreadTire", L"mh.vehicleNavModifierTickInterval",
        L"mh.useAIVehicleAsyncSweep", L"tick.AllowBatchedTicks", L"tick.AllowConcurrentTickQueue", L"tick.AllowAsyncTickDispatch",
        L"tick.AllowAsyncComponentTicks", L"a.ParallelAnimUpdate", L"a.URO.ForceAnimRate", L"p.Chaos.Solver.Iterations.Position",
        L"p.Chaos.Solver.Iterations.Velocity"};
    for (auto k : show) MT_LOG("  now %ls = %g", k, readCvar(k));
    // round 7 (2026-11-10, Jeju): the profiler puts ~60% of the game thread in engine core code; the suspect is moving
    // traffic (hundreds of attached parts per car moved every frame). Far AI cars slowed; then traffic at 25% as one long
    // block (it thins out over minutes), and both.
    // 2026-11-24: A/B of the three newer savings, each against the lean world without them (state 0), then all three.
    const int all3 = LEAN_UNSEEN | LEAN_ANIM | LEAN_OWNMIR;
    bStates = {
        {"lean world, new 3 off", {}, {}, 0, 0, 0, all3},
        {"near unseen cars 10/s", {}, {}, LEAN_UNSEEN, 0, 0, all3 & ~LEAN_UNSEEN},
        {"animation by distance", {}, {}, LEAN_ANIM, 0, 0, all3 & ~LEAN_ANIM},
        {"own mirrors at half rate", {}, {}, LEAN_OWNMIR, 0, 0, all3 & ~LEAN_OWNMIR},
        {"all three", {}, {}, all3, 0, 0, 0},
    };
    bSeq.clear(); bRes.clear();
    for (int r = 0; r < 2; r++) for (int st = 1; st <= 4; st++) { bSeq.push_back({0, 25, 8}); bSeq.push_back({st, 25, 8}); }
    bSeq.push_back({0, 25, 8});
    int total = 0;
    for (auto& w : bSeq) total += w.len;
    bench = true; bPos = 0; bAt = secCount; bSum = 0; bN = 0;
    benchSet(-1);
    MT_LOG("BENCH START: %zu windows, %d min -- drive as you normally would, anywhere", bSeq.size(), (total + 59) / 60);
}
static void benchEnd(bool early) {
    benchSet(-1);
    bench = false;
    MT_LOG("BENCH %s (%d cars came loose with their wheels off)", early ? "STOPPED (Ctrl+F7) -- results so far:" : "DONE", unstableCars);
    for (int st = 1; st < (int)bStates.size(); st++) {
        std::vector<double> r;
        for (int i = 0; i < (int)bRes.size(); i++) {
            if (bSeq[i].st != st) continue;
            double s = 0; int n = 0;
            for (int j : {i - 1, i + 1}) if (j >= 0 && j < (int)bRes.size() && bSeq[j].st == 0 && bRes[j] > 0) { s += bRes[j]; n++; }
            if (n && bRes[i] > 0) r.push_back(bRes[i] / (s / n));
        }
        if (r.empty()) continue;
        std::sort(r.begin(), r.end());
        double m = r[r.size() / 2];
        std::string all;
        for (double x : r) { char b[16]; snprintf(b, sizeof b, " %+.0f%%", 100 * (x - 1)); all += b; }
        MT_LOG("  %-24s median %+5.1f%%  (each:%s)", bStates[st].name, 100 * (m - 1), all.c_str());
    }
}
static void benchSecond(double fps) {
    BWin& w = bSeq[bPos];
    int t = secCount - bAt;
    if (t > w.skip) { bSum += fps; bN++; }
    if (t < w.len) return;
    double mean = bN ? bSum / bN : 0;
    bRes.push_back(mean);
    MT_LOG("bench %2d/%zu %-24s %6.1f fps", bPos + 1, bSeq.size(), bStates[w.st].name, mean);
    if (++bPos == (int)bSeq.size()) { benchEnd(false); return; }
    if (bSeq[bPos].st != w.st) benchSet(bSeq[bPos].st);
    bAt = secCount; bSum = 0; bN = 0;
}

// Higher is cheaper only for the fog grid; everything else is cheaper lower. r.ScreenPercentage 0 is 100.
static bool cheaper(const std::wstring& k, float a, float b) {
    if (k == L"r.ScreenPercentage") { if (a <= 0) a = 100; if (b <= 0) b = 100; }
    return k == L"r.VolumetricFog.GridPixelSize" ? a > b : a < b;
}
static std::map<std::wstring, float> wanted(int lv) {
    std::map<std::wstring, float> w;
    for (auto& [k, n] : knobs) w[k] = n.orig;
    for (int i = 0; i < lv; i++) {
        auto& n = knobs[steps[i].key];
        // a step that would make the setting dearer than the user's own is skipped
        if (!n.dead && !n.useless && cheaper(steps[i].key, steps[i].v, n.orig)) w[steps[i].key] = steps[i].v;
    }
    return w;
}
// Sets whatever differs; returns how many variables changed.
static int apply(int lv) {
    int changed = 0;
    for (auto& [k, v] : wanted(lv)) {
        Knob& n = knobs[k];
        if (n.dead || fabs(n.cur - v) < 1e-4f) continue;
        wchar_t cmd[128];
        swprintf(cmd, 128, L"%ls %g", k.c_str(), v);
        exec(cmd);
        float got = readCvar(k.c_str());
        if (fabs(got - v) > 1e-3f * (1 + fabs(v))) {
            MT_LOG("knob %ls: set %g, reads %g -- does not take, dropped", k.c_str(), v, got);
            n.dead = true;
            continue;
        }
        MT_LOG("knob %ls %g -> %g (level %d/%zu)", k.c_str(), n.cur, v, lv, steps.size());
        n.cur = v; changed++;
    }
    return changed;
}
static void stepTo(int dir) {
    for (int lv = level + dir; lv >= 0 && lv <= (int)steps.size(); lv += dir)
        if (apply(lv)) { level = lv; return; }
    level = dir > 0 ? (int)steps.size() : 0;
}
// Only while nothing is applied (level 0): the menu's values arrive after the plugin starts.
static void readOriginals() {
    bool same = true;
    for (auto& [k, n] : knobs) {
        float v = readCvar(k.c_str());
        same = same && v == n.orig;
        n.orig = n.cur = v; n.dead = n.useless = false;
    }
    if (same) return;
    std::string s;
    for (auto& [k, n] : knobs) { char b[96]; snprintf(b, sizeof b, " %ls=%g", k.c_str(), n.cur); s += b; }
    MT_LOG("originals:%s", s.c_str());
}

// ---- measuring and governing, on the game thread ----
static LARGE_INTEGER freq, lastQpc;
static double lastTime = -1, secSum;
static double worstDt;  // the slowest frame of the 10 s window, hitches included (the fps mean leaves them out)
static int hitches;     // frames over 100 ms in it
static int secFrames;
struct Sec { double fps; bool on; };
static Sec hist[10];
static int overSec, okSec, upWait = 20, lastUp = -1000, lastDown = -1000, lastFail = -1000;
// The last step down is judged 3..8 s after it, against the 6 s before it: a step that does not buy
// 5% is undone (fps at one spot wanders +-10% with traffic, so shorter windows judge noise) and its knob skipped, so a scene the settings cannot speed up (CPU bound) keeps its looks.
// shortcut: a skipped knob stays skipped until the plugin is switched off and on.
static std::wstring probeKey;
static double probeBefore;

static double meanSecs(int from, int to) {  // seconds [from, to) by secCount, within the last 10
    double s = 0; int n = 0;
    for (int i = from; i < to; i++) if (i >= 0 && secCount - i <= 10 && secCount - i >= 1 && hist[i % 10].fps > 0) { s += hist[i % 10].fps; n++; }
    return n ? s / n : 0;
}
static std::wstring changedKey(const std::map<std::wstring, float>& was) {
    for (auto& [k, n] : knobs) if (fabs(was.at(k) - n.cur) > 1e-4f) return k;
    return L"";
}

static double meanLast(bool state) {
    double s = 0; int n = 0;
    for (auto& h : hist) if (h.fps > 0 && h.on == state) { s += h.fps; n++; }
    return n ? s / n : 0;
}
static bool benchMode;
static void census();
static void dumpSymbols();
static bool autoCensus = false, symbolsWanted = false;   // [Performance] AutoCensus / Symbols (11-29)
static std::wstring symbolsPath() {   // plugins\logs\Performance\symbols.txt next to the game's exe
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring dir(path);
    return dir.substr(0, dir.rfind(L'\\')) + L"\\plugins\\logs\\Performance\\symbols.txt";
}
static volatile LONG leanCars;  // vehicles the last lean scan found: "in a world" for the bench
// ---- cvar bench ([Performance] CvarBench="name=value;name=value"; 2026-11-25) ----
// 40 s into a world: baseline, then each variable at its value, alternating, 25 s windows (the first 5 s of each
// thrown away), two rounds; every original is put back after its window and at the end. Logs each window and the
// median change per variable against the baselines either side. Console variables only (live), nothing saved.
// StartCvars ([Performance] StartCvars="name=value;name=value", 2026-11-28): set once, 5 s into a world, for the whole
// session -- an A/B of variables together (the bench switches one at a time). Saved\Config Engine.ini is read-only here.
static std::vector<std::pair<std::wstring, float>> startCvars;
// TrafficLOD4Meters ([Performance], 120; 0 = the game's own 200 m; 2026-12-01): AI traffic between 100 and 200 m runs a
// kinematic move with ground line traces every frame (exe+5b09fe0, vehicle LOD 2-3); the band fills while the player
// stands, 104 -> 72 fps in 5 min. LOD 4 from 120 m: 4 sessions at the user's save 86.5 / 100.5 / 100.2 / 85.2 fps
// (base, 120 m, 100 m, base), last 4 min 82 -> 101; nothing seen off by the user at 600 km/h.
static int lod4Meters = 120;
// EngineParallel ([Performance] EngineParallel, 1; 2026-11-28): tick.AllowBatchedTicks (runs ticks of one kind as a
// batch: less of the per-tick DoTask overhead) and a.ForceParallelAnimUpdate (characters' animation update on worker
// threads). Both 0 in this build. A/B a session each, 4 pairs at the city save: +2.0 / +1.2 / +4.5 / +3.0 fps; a 20-min
// soak with them on: 98.3 fps mean, no crash. Off: the engine's defaults are left alone.
static bool engineParallel = true;
// OpenJoin ([Performance], 1; 2026-12-23): differing mods do not end a connection. As a host or dedicated server a
// player's extra map cells are ignored instead of closing (net.SkipMissingLevelDisconnect); as a client a blueprint a mod
// changed on one side only does not disconnect (net.IgnoreNetworkChecksumMismatch), and the island's cells are not
// reported to a server without it (map_join.hpp). An actor whose assets are missing the engine skips by itself. The
// server's own GameDataValidation rules are not touched.
static bool openJoin = true;
struct CvItem { std::wstring key; float v, orig; std::vector<double> gain; };
static std::vector<CvItem> cvItems;
static int cvPos = -1, cvSec = 0, cvRounds = 2;
static double cvSum = 0, cvLastBase = 0; static int cvN = 0;
static void cvarBenchSecond(double fps, int inWorld) {
    if (cvItems.empty() || cvPos == -2) return;
    if (cvPos == -1) {
        if (inWorld < 40) return;
        for (auto& it : cvItems) it.orig = readCvar(it.key.c_str());
        MT_LOG("CVAR BENCH START: %zu variables x %d rounds, 25 s windows", cvItems.size(), cvRounds);
        cvPos = 0; cvSec = 0; cvSum = 0; cvN = 0;
    }
    int n = (int)cvItems.size(), total = cvRounds * n * 2;
    bool isVar = cvPos % 2 == 1;
    CvItem* it = isVar ? &cvItems[(cvPos / 2) % n] : nullptr;
    if (cvSec == 0 && it) {
        wchar_t c[160]; swprintf(c, 160, L"%ls %g", it->key.c_str(), it->v); exec(c);
        float got = readCvar(it->key.c_str());
        if (fabsf(got - it->v) > 1e-3f * (1 + fabsf(it->v))) MT_LOG("cvar bench %ls: set %g, reads %g (DOES NOT TAKE)", it->key.c_str(), it->v, got);
    }
    if (++cvSec > 5) { cvSum += fps; cvN++; }
    if (cvSec < 25) return;
    double mean = cvN ? cvSum / cvN : 0;
    MT_LOG("cvar bench %2d/%d %-56ls %6.1f fps", cvPos + 1, total, it ? it->key.c_str() : L"baseline", mean);
    if (it) {
        wchar_t c[160]; swprintf(c, 160, L"%ls %g", it->key.c_str(), it->orig); exec(c);
        it->gain.push_back(cvLastBase > 0 ? mean / cvLastBase - 1 : 0);  // against the baseline just before
    } else cvLastBase = mean;
    cvPos++; cvSec = 0; cvSum = 0; cvN = 0;
    if (cvPos >= total) {
        MT_LOG("CVAR BENCH DONE");
        for (auto& x : cvItems) {
            std::vector<double> g = x.gain; std::sort(g.begin(), g.end());
            std::string each; for (double v : x.gain) { char b[16]; sprintf_s(b, " %+.0f%%", 100 * v); each += b; }
            MT_LOG("  %-56ls %g (was %g)  median %+5.1f%%  (each:%s)", x.key.c_str(), x.v, x.orig, g.empty() ? 0 : 100 * g[g.size() / 2], each.c_str());
            wchar_t c[160]; swprintf(c, 160, L"%ls %g", x.key.c_str(), x.orig); exec(c);
        }
        cvPos = -2;
    }
}

static void second(double fps) {
    hist[secCount % 10] = {fps, on};
    secCount++;
    if (secCount % 10 == 0 && !bench)  // the timeline other plugins' switches (MTNet's temper) are read against
        { MT_LOG("fps %.1f last 10 s, %s, level %d/%zu, worst frame %.0f ms, %d over 100 ms", meanLast(on), on ? "on" : "off", level,
                 steps.size(), 1000 * worstDt, hitches);
          worstDt = 0; hitches = 0; }
    // In a world = the player controller has a pawn (the main menu has none) and a car exists.
    static int inWorld, oPawn = -2;
    if (oPawn == -2) {
        uintptr_t cCtl = api->find_object("Class", "Controller", "/Script/Engine");
        oPawn = cCtl ? off(cCtl, "Pawn") : -1;
    }
    uintptr_t me = pc;
    bool world = (me && pcIsCtl && oPawn >= 0 && get<uintptr_t>(me + oPawn) && leanCars >= 1) || (dedicated && me && leanCars >= 1);
    inWorld = world ? inWorld + 1 : 0;
    if (!benchMode) cvarBenchSecond(fps, inWorld);
    if (navCullOn && inWorld > 0 && inWorld % 60 == 0) navcull::report();
    if (noSmokeSrc && inWorld > 0 && inWorld % 10 == 0) nosmoke::report();
    if (cargoPlaceOn && inWorld > 0 && inWorld % 10 == 0) cargoplace::report();
    if (cargoStackOn && inWorld > 0 && inWorld % 10 == 0) cargostack::report();
    if (cargoFillOn && inWorld > 0 && inWorld % 10 == 0) cargofill::report();
    static bool startDone;
    if (!startDone && inWorld >= 5 && (!startCvars.empty() || engineParallel || lod4Meters > 0)) {
        startDone = true;
        if (engineParallel)   // [Performance] EngineParallel (2026-11-28): the engine's own batching / parallel anim
            for (const wchar_t* c : {L"tick.AllowBatchedTicks 1", L"a.ForceParallelAnimUpdate 1"}) exec(c);
        if (engineParallel) MT_LOG("engine parallel: tick.AllowBatchedTicks %g, a.ForceParallelAnimUpdate %g", readCvar(L"tick.AllowBatchedTicks"), readCvar(L"a.ForceParallelAnimUpdate"));
        if (lod4Meters > 0) {
            wchar_t c[96]; swprintf(c, 96, L"mh.vehicleLOD4Distance %d", lod4Meters * 100); exec(c);
            MT_LOG("traffic: vehicle LOD 4 from %d m (mh.vehicleLOD4Distance reads %g)", lod4Meters, readCvar(L"mh.vehicleLOD4Distance"));
        }
        for (auto& [k, v] : startCvars) {
            wchar_t c[160]; swprintf(c, 160, L"%ls %g", k.c_str(), v); exec(c);
            MT_LOG("start cvar %ls = %g (reads %g)", k.c_str(), v, readCvar(k.c_str()));
        }
    }
    if (autoTarget && inWorld % 10 == 1) {   // the player may change the game's frame cap or the monitor while playing
        double t = autoFps(readCvar(L"t.MaxFPS"));
        if (t != target) { MT_LOG("target %g -> %g fps (auto: the monitor's refresh rate or the game's frame cap, at most 144)", target, t); target = t; }
    }
    // [Performance] LogCvars="name;name" (2026-11-30): their values, 10 s into a world and every 2 min after
    static std::wstring logCvars = iniGet(INI, L"Performance", L"LogCvars");
    if (!logCvars.empty() && inWorld >= 10 && inWorld % 120 == 10) {
        std::string line;
        for (size_t a = 0; a < logCvars.size();) {
            size_t b = logCvars.find(L';', a); if (b == std::wstring::npos) b = logCvars.size();
            std::wstring k = logCvars.substr(a, b - a); a = b + 1;
            if (k.empty()) continue;
            char t[200]; snprintf(t, sizeof t, " %ls=%g", k.c_str(), readCvar(k.c_str())); line += t;
        }
        MT_LOG("cvars:%s", line.c_str());
    }
    // a census of what is left, 60 s into a world and every 5 min after (not while the bench switches lean off)
    // only with logging on: with it off there is nowhere to write them, and a census is a ~70 ms frame. 11-29: and only
    // with [Performance] AutoCensus=1 -- with logging on it froze the game 53-63 ms every 5 min (Ctrl+F6 still runs one)
    if (autoCensus && loggingOn() && inWorld >= 60 && inWorld % 300 == 60 && !(bench && bSeq[bPos].st > 0)) census();
    static bool symbolsDone;
    // 11-29: a 30 ms frame; the names only change with the exe, so only when the file is missing or [Performance] Symbols=1
    if (loggingOn() && inWorld == 30 && !symbolsDone) { symbolsDone = true; if (symbolsWanted) dumpSymbols(); }
    if (benchMode) {
        // starts itself (the user: no key to remember), 20 s after entering a world -- traffic or not -- in every
        // world joined: leaving one re-arms it, and stops a bench still running there
        static bool autoDone;
        static int outOfWorld;
        outOfWorld = world ? 0 : outOfWorld + 1;
        if (outOfWorld >= 3) { if (bench) benchEnd(true); autoDone = false; }
        if (!bench && !autoDone && inWorld >= 20) { autoDone = true; MT_LOG("bench starts by itself"); benchStart(); }
        if (bench) benchSecond(fps);
        return;
    }
    if (!on) return;
    if (level == 0 && secCount % 10 == 0) readOriginals();
    if (!probeKey.empty() && secCount - lastDown >= 9) {
        double after = meanSecs(lastDown + 3, lastDown + 9);
        if (after < probeBefore * 1.05) {
            MT_LOG("%ls: %.1f -> %.1f fps, no gain: undone, skipped from now on", probeKey.c_str(), probeBefore, after);
            knobs[probeKey].useless = true;
            apply(level);
        } else MT_LOG("%ls: %.1f -> %.1f fps, kept", probeKey.c_str(), probeBefore, after);
        probeKey.clear();
    }
    if (fps < target * 0.92) { overSec++; okSec = 0; }
    else if (fps >= target * 0.98) { okSec++; overSec = 0; }
    else overSec = okSec = 0;
    if (secCount - lastFail > 300) upWait = 20;  // conditions change: try again sooner after a calm 5 min
    if (overSec >= 3 && probeKey.empty() && secCount - lastDown >= 9 && level < (int)steps.size()) {
        if (secCount - lastUp < 10) { upWait = upWait * 2 > 600 ? 600 : upWait * 2; lastFail = secCount; }
        MT_LOG("%.1f fps under %g: step down", fps, target);
        std::map<std::wstring, float> was;
        for (auto& [k, n] : knobs) was[k] = n.cur;
        probeBefore = meanSecs(secCount - 6, secCount);
        stepTo(+1); lastDown = secCount; overSec = 0;
        probeKey = changedKey(was);
    } else if (okSec >= upWait && level > 0) {
        MT_LOG("%.0f s at target: step up (next wait %d s)", (double)okSec, upWait);
        stepTo(-1); lastUp = secCount; okSec = 0;
    }
}

// ---- census (Ctrl+F6): what is alive in the world, by class ----
// 2026-11-10: Jeju runs badly even on Arini, with no traffic and few cars, while a simple map gets 180 fps online --
// so the cost is something world-wide. Run it on both maps and compare. "can tick" reads FTickFunction.bCanEverTick
// (bit 1 of its bitfield byte, after bTickEvenWhenPaused); a class that never ticks costs little however many.
static volatile LONG censusWanted;
// ---- symbols for the outside sampler (tools/gt_profile.py), once per launch, 30 s into a world ----
// The game ships without names, but every class's default object points at its vtable: an address that first
// appears in class C's vtable at slot k (its super has something else there) is written "C::v[k]". That names the
// virtual overrides -- Tick, TickComponent and the rest -- by the class that owns them. File: logs\Performance\symbols.txt,
// lines "rva name", rva from the exe's base.
static void dumpSymbols() {
    uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
    auto* dos = (IMAGE_DOS_HEADER*)base;
    auto* nt = (IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
    uintptr_t lo = base, hi = base + nt->OptionalHeader.SizeOfImage;
    std::unordered_map<uintptr_t, uintptr_t> vtOf;  // class -> its CDO's vtable
    for (int i = 0, n = api->num_objects(); i < n; i++) {
        uintptr_t o = api->object(i);
        if (!o || !isCDO(o)) continue;
        uintptr_t vt = get<uintptr_t>(o);
        if (vt > lo && vt < hi) vtOf[classOf(o)] = vt;
    }
    std::unordered_map<uintptr_t, std::string> name_;
    std::vector<uintptr_t> slots(600);
    for (auto& [cls, vt] : vtOf) {
        uintptr_t sup = get<uintptr_t>(cls + L().struct_super);
        auto sv = vtOf.find(sup);
        int n = 0;
        if (!api->read(vt, slots.data(), slots.size() * 8)) continue;
        for (; n < (int)slots.size(); n++) if (slots[n] < lo || slots[n] >= hi) break;
        std::string cn = objName(cls);
        for (int k = 0; k < n; k++) {
            uintptr_t a = slots[k];
            if (sv != vtOf.end()) { uintptr_t b = get<uintptr_t>(sv->second + 8ull * k); if (b == a) continue; }  // inherited
            if (name_.count(a)) continue;
            char b[160]; snprintf(b, sizeof b, "%s::v[%d]", cn.c_str(), k);
            name_[a] = b;
        }
    }
    FILE* f = _wfopen(symbolsPath().c_str(), L"w");
    if (!f) { MT_LOG("symbols: could not write the file"); return; }
    for (auto& [a, nm] : name_) fprintf(f, "%llx %s\n", (unsigned long long)(a - base), nm.c_str());
    fclose(f);
    MT_LOG("symbols: %zu functions from %zu classes' vtables written for the profiler", name_.size(), vtOf.size());
}

static void census() {
    LARGE_INTEGER a, b; QueryPerformanceCounter(&a);
    static uintptr_t cActor = api->find_object("Class", "Actor", "/Script/Engine");
    static uintptr_t cComp = api->find_object("Class", "ActorComponent", "/Script/Engine");
    static uintptr_t sTick = api->find_object("ScriptStruct", "TickFunction", "/Script/Engine");
    int oActorTick = off(cActor, "PrimaryActorTick"), oCompTick = off(cComp, "PrimaryComponentTick");
    int oCan = sTick ? off(sTick, "bCanEverTick") : -1;
    struct C { int n = 0, ticks = 0, on = 0; };
    bool canAsk = tickFnsReady();
    std::map<std::string, C> actors, comps;
    std::map<std::string, int> levels;
    int nObj = api->num_objects(), nA = 0, nC = 0, tA = 0, tC = 0, onA = 0, onC = 0;
    for (int i = 0; i < nObj; i++) {
        uintptr_t o = api->object(i);
        // RF_ClassDefaultObject | RF_ArchetypeObject: a Blueprint's component templates are not in the world
        if (!o || (get<uint32_t>(o + L().obj_flags) & 0x30)) continue;
        uintptr_t cls = classOf(o);
        bool isA = api->is_a(cls, cActor), isC = !isA && api->is_a(cls, cComp);
        if (!isA && !isC) continue;
        int to = isA ? oActorTick : oCompTick;
        bool can = to >= 0 && oCan >= 0 && (get<uint8_t>(o + to + oCan) & 2);
        C& c = (isA ? actors : comps)[objName(cls)];
        c.n++; if (can) c.ticks++;
        if (can && canAsk && tickOn(o, isA)) { c.on++; (isA ? onA : onC)++; }
        if (isA) { nA++; tA += can; levels[objName(outerOf(outerOf(o)))]++; }
        else { nC++; tC += can; }
    }
    QueryPerformanceCounter(&b);
    MT_LOG("CENSUS: %d objects, %d actors (%d can tick, %d ticking now), %d components (%d can tick, %d ticking now), %.0f ms",
           nObj, nA, tA, onA, nC, tC, onC,
           1000.0 * (b.QuadPart - a.QuadPart) / freq.QuadPart);
    auto top = [](const char* what, std::map<std::string, C>& m, int k) {
        std::vector<std::pair<std::string, C>> v(m.begin(), m.end());
        std::sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.second.n > y.second.n; });
        MT_LOG("  top %s by count (count / can tick / ticking now):", what);
        for (int i = 0; i < (int)v.size() && i < k; i++) MT_LOG("    %6d %6d %6d  %s", v[i].second.n, v[i].second.ticks, v[i].second.on, v[i].first.c_str());
        std::sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.second.on > y.second.on; });
        MT_LOG("  top %s ticking now:", what);
        for (int i = 0; i < (int)v.size() && i < k && v[i].second.on; i++) MT_LOG("    %6d  %s", v[i].second.on, v[i].first.c_str());
    };
    top("actors", actors, 40);
    top("components", comps, 40);
    std::vector<std::pair<std::string, int>> lv(levels.begin(), levels.end());
    std::sort(lv.begin(), lv.end(), [](auto& x, auto& y) { return x.second > y.second; });
    MT_LOG("  %zu levels/cells loaded; most actors:", lv.size());
    for (int i = 0; i < (int)lv.size() && i < 15; i++) MT_LOG("    %6d  %s", lv[i].second, lv[i].first.c_str());
}

// ---- lean world ([Performance] LeanWorld, 1): the per-frame work nobody sees ----
// The CPU bench (2026-11-10, Jeju, game thread at 100%) found ~670 vehicles alive map-wide, and on the ones nobody
// drives: mirrors + their scene captures (~3000 ticks, +12% fps off), engines + gearboxes (+14..18% with the wheels),
// despawn timers (350, +6..13%). So, on every vehicle whose Controller is not a PlayerController:
//   mirrors      tick off (a mirror only matters to the one driving)
//   engine, box  tick off while it also has no AI driver and stands still ([Performance] ParkedEngines, 1)
//   despawn      ticks once a second instead of every frame
// Wheels are left alone: they hold the car on its springs. What this turned off goes back on when the car gets a
// driver, and all of it when Ctrl+<Hotkey> switches the plugin off -- only what this itself turned off.
// The object scan runs on the plugin thread every 5 s; the game thread only flips what changed, once a second.
enum { K_NONE, K_VEH, K_MIRROR, K_ENGINE, K_DESPAWN, K_WHEEL, K_WIDGET, K_MARKER, K_OTHER, K_FARACTOR, K_SKEL, K_CARMOD, K_HALF, K_CARGO, K_PANEL, K_WIPER };  // K_OTHER: any other component of a car
// Slowed, not switched off (bench round 3, 2026-11-10): 3D widgets 4 times a second (+6.5%), map markers and spawners
// once a second (+4.3%), except on a player's own vehicle or character. [Performance] SlowWidgets, SlowMarkers.
struct LSlow { uintptr_t o; int idx; bool actor; uint8_t kind; uintptr_t owner; };
static std::vector<LSlow> leanSlowList;
struct Slowed { int idx; bool actor; float iv; bool byDist = false; float cur = 0; unsigned stamp = 0; char why = 0; };  // stamp/why: an AnimDistance marker (iv < 0) is good for one 8 s epoch; why 1 = tick off, 2 = already slower  // byDist: far logic, given back when near
static std::unordered_map<uintptr_t, Slowed> leanSlowed;
static bool slowWidgets = true, slowMarkers = true, slowCarMods = true;
static float carModsIv = 5.0f;   // [Performance] SlowCarModsSeconds (A/B 11-26: 0.5 s 70.5 fps, 5 s 75.1, pak off 76.7)
// Car mods' per-car actors ([Performance] SlowCarMods, 2026-11-26): AusV Tuning puts one BP_Firebird_ECUTuner on every car
// in the world (~360) and its tick runs ten Blueprint functions a frame with no early-out; switching the pak off gave
// 59 -> 76 fps. On a car no player is in (no PlayerController, no PlayerState) it ticks every 5 s; a player's
// own and a remote player's car keep every frame. Its car is read each pass (VehicleRef, else Owner).
static const char* const kCarMods[] = {"BP_AusV_RoadTurboTuner_C", "BP_Firebird_ECUTuner_C"};
// Three more savings (2026-11-24), each its own switch:
//   NearUnseenCars (UnseenNearMeters 60): a moving car that is not a player's (no PlayerController, no PlayerState: a remote
//     player's car has one), over that far from the player, within FarMeters and not rendered for a second
//     (Actor.WasRecentlyRendered) has its tick, and every component's, at 10/s; back the moment it is seen or comes near.
//   AnimDistance: a character's skeletal meshes tick by distance: <30 m as they are, <100 m 20/s, <300 m 5/s, beyond 2/s.
//     Never a player's character.
//   OwnMirrors (OwnMirrorsHz 30): the player's own mirror captures (SceneCaptureComponent2D, as Mirrors finds them) tick
//     at that rate; a capture-every-frame component captures from its tick, so this is the capture rate.
static bool unseenOn = true, animOn = true, ownMirOn = true;
static float nearCm = 6000, ownMirIv = 1.0f / 30;
static std::unordered_map<uintptr_t, struct Slowed> leanUnseen;   // iv < 0: looked at, not ours to restore
static std::unordered_map<uintptr_t, int> unseenCars;             // car -> object index
static std::unordered_map<uintptr_t, struct Slowed> leanAnimS;    // cur = interval wanted now
static std::unordered_map<uintptr_t, int> ownMirs;  // the captures this slowed (a count kept by hand went to -2: a leanSlowed entry is not always ours)
// Far logic ([Performance] FarLogic, 1; FarLogicMeters, 300): anything that is not a car and ticks, more than that far
// from the player, ticks twice a second (bench round 6, 2026-11-10: +9..+18% every round). Not touched: cars (their own
// rules above), AI controllers and their components (a controller stands where it spawned, not with its car), the
// game's managers (Info actors, and anything standing at the world origin), and classes named for sky, sun, weather,
// time, water or ocean. The first passes log which classes were slowed.
struct LFar { uintptr_t o; int idx; bool actor; uintptr_t owner; int ownerIdx; };
static std::vector<LFar> leanFarList;
static std::vector<LFar> leanAnimList;   // a character's skeletal meshes (AnimDistance)
static bool farLogic = true;
// FTickFunction.bCanEverTick, as the census reads it: a static mesh actor never ticks and is left out of the list
static bool canEverTick(uintptr_t o, bool actor) {
    static int oA = -2, oC, oCan;
    if (oA == -2) {
        uintptr_t sTick = api->find_object("ScriptStruct", "TickFunction", "/Script/Engine");
        oA = off(cActorT, "PrimaryActorTick"); oC = off(cCompT, "PrimaryComponentTick"); oCan = sTick ? off(sTick, "bCanEverTick") : -1;
    }
    int t = actor ? oA : oC;
    return t >= 0 && oCan >= 0 && (get<uint8_t>(o + t + oCan) & 2);
}
static float farLogicCm = 30000;
static float dashIv = 1.0f / 30, roadSideIv = 0;   // [Performance] DashboardHz (30; 0 = off; 11-30: ship dashboard 1.17 -> 0.42 ms) / RoadSideHz (off) -> tick interval
// [Performance] CargoSeconds (0.5; 0 = off), 2026-11-30: a loaded cargo actor (Net_CarrierComponent set) ticks at this
// interval instead of every frame. 100 containers on a ship cost 6.8 ms a frame (0.068 ms each, Container_20ft_C's own tick);
// the interval passes the summed delta, so timers keep their pace. Back to its own interval as soon as it is unloaded.
static float cargoIv = 0.5f;
// [Performance] HidePanelMap (2026-11-30, test): the vehicle control panel's cargo list carries a map (ControlPanelCargoListWidget
// .MapWidget); with hundreds of cargo loaded, frames while the panel is open go to Slate line drawing (exe+1b19fda, segment
// joints) and loading gets slower with every container. 1 = that map is collapsed whenever the panel exists.
static bool hidePanelMap = false;
static int oPanelMap = -1;
static int oCarrier = -1;
static bool noIdleSmoke = true;   // [Performance] NoIdleSmoke (perf_smoke.hpp, 2026-11-30)
static const char* const kMarkers[] = {"TrashBagSpawner_01_C", "TrashBag_C", "TrashBin_Spawner_01_C", "TrashBin_Spawner_02_C",
    "VehicleSellerMarker_C", "MTDealerVehicleSpawnPoint", "DeliveryMarker_C", "MWorldVehicleSpawnPoint", "TrailerMarker_C",
    "TruckJobMarker_C", "VehicleDeliveryMarker_C", "PriceMarker_C", "MTCargoSpawner", "TowRequestMarker_C",
    "RescueRequestMarker_C", "FireJobMarker_C", "ConstructionMarker_C", "PoliceJobMarker_C", "TaxiPassengerMarker_C",
    "HitchhikerMarker_C", "HouseForSaleMarker_C", "VehicleBuyerMarker_C", "BusJobMarker_C", "TaxiJobMarker_C",
    "WaterPumpMarker_C", "MilitarySupplyBoxEmptySpawner_01_C"};
// Parked cars' wheels ([Performance] ParkedWheels, 1 since the bench gave +5.5%; bench state "parked cars' wheels"): a wheel holds
// its car on its springs, so the car's body is put to sleep with them, and a guard watches every frozen car -- one that
// moves or drops 10 cm gets its wheels back at once and is never frozen again (logged as "unstable").
static int leanFlagsIni;
struct VWatch { double z0 = 0; bool frozen = false, unstable = false; };
static std::unordered_map<uintptr_t, VWatch> vwatch;
static uintptr_t fLoc, fRoot, fSleep, cPrim;
static int oLocRet = -1, oRootRet = -1;
struct LComp { uintptr_t o; int idx; uint8_t kind; };
struct LVeh { uintptr_t v; int idx; std::vector<LComp> comps; };
static std::mutex leanLock;
static std::vector<LVeh> leanVehs;
static bool leanWorld = true, parkedEngines = true, leanMirrors = true, slowDespawn = true;
// Wipers (2026-12-26): every car in the world ticks its wipers every frame, dry and parked: 1.1-1.25 ms of a 12.8 ms frame on
// the unmodded map (411 of them, gt2.py + WCOST). Off on an empty car beyond 30 m (not mid-sweep as you get out) and on an AI car beyond 100 m.
static bool leanWipers = true;
// [Performance] ParkedWheels: 0 never, 1 parked cars beyond ParkedWheelsMeters (default: out of sight, so nobody sees
// one sit low), 2 every parked car (the bench's +5.5%, but a car near you can look sunk). WheelsSinkCm: how far a
// frozen car may drop before it gets its wheels back for good.
static int wheelsScope = 1;
static float wheelsCm = 15000, sinkCm = 10;
static int gcSeconds;
static std::set<uintptr_t> leanOff;                        // ticks this turned off
static std::set<uintptr_t> leanActorOff;                   // cars whose own tick this turned off
static float farCm = 100000;                               // [Performance] FarMeters (1000)
static std::unordered_map<uintptr_t, float> leanInterval;  // despawn timers slowed: their own interval
static uintptr_t fVel, fSetIv, fGetIv;
static int oVelRet = -1, oSetIv = -1, oGetIv = -1;

static uintptr_t cCapP;
static bool leanFns() {   // the scan thread, before its first list: ~10 lookups on the game thread were a 60 ms frame
    static bool done;
    if (done) return true;
    fSetIv = api->find_object("Function", "SetComponentTickInterval", "ActorComponent");
    fGetIv = api->find_object("Function", "GetComponentTickInterval", "ActorComponent");
    fVel = api->find_object("Function", "GetVelocity", "Actor");
    if (!fVel || !fSetIv || !fGetIv) { MT_LOG("lean world: engine functions not found -- off"); leanWorld = false; return false; }
    oVelRet = off(fVel, "ReturnValue"); oSetIv = off(fSetIv, "TickInterval"); oGetIv = off(fGetIv, "ReturnValue");
    fLoc = api->find_object("Function", "K2_GetActorLocation", "Actor");
    fRoot = api->find_object("Function", "K2_GetRootComponent", "Actor");
    fSleep = api->find_object("Function", "PutAllRigidBodiesToSleep", "PrimitiveComponent");
    cPrim = api->find_object("Class", "PrimitiveComponent", "/Script/Engine");
    cCapP = api->find_object("Class", "SceneCaptureComponent2D", "/Script/Engine");
    if (fLoc) oLocRet = off(fLoc, "ReturnValue");
    if (fRoot) oRootRet = off(fRoot, "ReturnValue");
    intervalFnsReady();
    return done = true;
}
static void leanScan() {
    leanWipers = iniInt(INI, L"Performance", L"Wipers", 1) != 0;  // read every scan (5 s): switch it with the game running
    static uintptr_t cVehL = api->find_object("Class", "MTVehicle", "/Script/MotorTown");
    static uintptr_t cMir = api->find_object("Class", "MTMirrorComponent", "/Script/MotorTown");
    static uintptr_t cCap = api->find_object("Class", "SceneCaptureComponent2D", "/Script/Engine");
    static uintptr_t cEng = api->find_object("Class", "MTEngineComponent", "/Script/MotorTown");
    static uintptr_t cBox = api->find_object("Class", "MHTransmissionComponent", "/Script/MotorTown");
    static uintptr_t cDes = api->find_object("Class", "MTWorldVehicleDespawnComponent", "/Script/MotorTown");
    static uintptr_t cWip = api->find_object("Class", "MTVehicleWiperComponent", "/Script/MotorTown");
    static uintptr_t cWhl = api->find_object("Class", "MHWheelComponent", "/Script/MotorTown");
    static uintptr_t cWid = api->find_object("Class", "WidgetComponent", "/Script/UMG");
    static uintptr_t cSkel = api->find_object("Class", "SkeletalMeshComponent", "/Script/Engine");
    static uintptr_t cChar = api->find_object("Class", "Character", "/Script/Engine");
    static bool toldSkel;
    if (animOn && (!cSkel || !cChar) && !toldSkel) { toldSkel = true; MT_LOG("lean world: SkeletalMeshComponent/Character not found -- AnimDistance skipped"); }
    if (!cVehL || !tickFnsReady() || !leanFns()) return;
    static std::unordered_map<uintptr_t, uint8_t> kind;
    static int scans;
    if (++scans % 60 == 0) kind.clear();  // a freed class's address could come back as another class
    auto kindOf = [&](uintptr_t c) -> uint8_t {
        auto k = kind.find(c);
        if (k != kind.end()) return k->second;
        uint8_t r = K_NONE;
        if (api->is_a(c, cVehL)) r = K_VEH;
        else if ((cMir && api->is_a(c, cMir)) || (cCap && api->is_a(c, cCap))) r = K_MIRROR;
        else if ((cEng && api->is_a(c, cEng)) || (cBox && api->is_a(c, cBox))) r = K_ENGINE;
        else if (cWip && api->is_a(c, cWip)) r = K_WIPER;
        else if (cDes && api->is_a(c, cDes)) r = K_DESPAWN;
        else if (cWhl && api->is_a(c, cWhl)) r = K_WHEEL;
        else if (animOn && cSkel && cChar && api->is_a(c, cSkel)) r = K_SKEL;
        else if (slowWidgets && cWid && api->is_a(c, cWid)) r = K_WIDGET;
        else if (slowMarkers) {
            std::string n = objName(c);
            for (const char* m : kMarkers) if (n == m) { r = K_MARKER; break; }
        }
        if (r == K_NONE && slowCarMods) {
            std::string n = objName(c);
            for (const char* m : kCarMods) if (n == m) { r = K_CARMOD; break; }
        }
        // 2026-11-30: the player's own dashboard (0.35 ms/frame in a car, 0.47 at 500 km/h) and the road-side list
        // (0.03 ms at 80 km/h, up to 0.59 at 500): slowed for everyone, the player included ([Performance] DashboardHz, RoadSideHz)
        if (r == K_NONE && hidePanelMap) {
            static uintptr_t cPanelW = api->find_object("Class", "ControlPanelCargoListWidget", "/Script/MotorTown");
            if (cPanelW && oPanelMap < 0) oPanelMap = off(cPanelW, "MapWidget");
            if (cPanelW && oPanelMap >= 0 && api->is_a(c, cPanelW)) r = K_PANEL;
        }
        if (r == K_NONE && cargoIv > 0) {
            static uintptr_t cCargo = api->find_object("Class", "MTCargo", "/Script/MotorTown");
            if (cCargo && oCarrier < 0) oCarrier = off(cCargo, "Net_CarrierComponent");
            if (cCargo && oCarrier >= 0 && api->is_a(c, cCargo)) r = K_CARGO;
        }
        if (r == K_NONE && (dashIv > 0 || roadSideIv > 0)) {
            std::string n = objName(c);
            if ((dashIv > 0 && n == "MTDashboard") || (roadSideIv > 0 && n == "MTRoadSideList")) r = K_HALF;
        }
        if (r == K_NONE && cCompT && api->is_a(c, cCompT)) r = K_OTHER;
        if (r == K_NONE && farLogic && api->is_a(c, cActorT)) {
            static uintptr_t cCtl = api->find_object("Class", "Controller", "/Script/Engine");
            static uintptr_t cInfo = api->find_object("Class", "Info", "/Script/Engine");
            std::string n = objName(c), l = n;
            for (auto& ch : l) ch = (char)tolower(ch);
            bool skip = (cCtl && api->is_a(c, cCtl)) || (cInfo && api->is_a(c, cInfo));
            for (const char* w : {"sky", "sun", "weather", "time", "water", "ocean"}) if (l.find(w) != std::string::npos) skip = true;
            if (!skip) r = K_FARACTOR;
        }
        kind.emplace(c, r);
        return r;
    };
    std::unordered_map<uintptr_t, size_t> at;
    std::vector<LVeh> out;
    std::vector<std::pair<uintptr_t, LComp>> comps;
    std::vector<LSlow> slow;
    std::vector<LFar> farList, animList;
    std::unordered_map<uintptr_t, int> farAt;
    for (int i = 0, n = api->num_objects(); i < n; i++) {
        uintptr_t o = api->object(i);
        if (!o || (get<uint32_t>(o + L().obj_flags) & 0x30)) continue;  // CDOs and Blueprint templates
        uint8_t k = kindOf(classOf(o));
        if (k == K_VEH) { at[o] = out.size(); out.push_back({o, i, {}}); }
        else if (k == K_WIDGET) slow.push_back({o, i, false, k, outerOf(o)});
        else if (k == K_MARKER) slow.push_back({o, i, true, k, o});
        else if (k == K_CARMOD) slow.push_back({o, i, true, k, 0});   // owner: read each pass
        else if (k == K_CARGO) slow.push_back({o, i, true, k, 0});
        else if (k == K_PANEL) slow.push_back({o, i, false, k, 0});
        else if (k == K_HALF) slow.push_back({o, i, api->is_a(classOf(o), cActorT) != 0, k, 0});
        else if (k == K_FARACTOR) { farAt[o] = i; if (canEverTick(o, true)) farList.push_back({o, i, true, o, i}); }
        else if (k != K_NONE) comps.push_back({outerOf(o), {o, i, k}});
    }
    static int toldOrphans;
    int mirOn = 0, mirOrphan = 0;
    for (auto& [owner, c] : comps) {
        if (c.kind == K_MIRROR) {  // 2026-11-24: 1107 of 1128 captures were still ticking: they are not always the vehicle's own components
            uintptr_t p = owner;
            for (int h = 0; h < 4 && p && !at.count(p); h++) p = outerOf(p);
            if (p && at.count(p)) { owner = p; mirOn++; }
            else {
                mirOrphan++;
                if (toldOrphans < 6) {
                    toldOrphans++;
                    std::string chain = objName(classOf(c.o));
                    for (uintptr_t q = owner; q && chain.size() < 300; q = outerOf(q)) chain += " <- " + objName(classOf(q)) + "(" + objName(q) + ")";
                    // Whose is it, and does it draw? Bit 0 of the flags byte is bCaptureEveryFrame, bit 1 bCaptureOnMovement.
                    static int oEvery = cCap ? off(cCap, "bCaptureEveryFrame") : -1, oTex = cCap ? off(cCap, "TextureTarget") : -1;
                    static int oSmc = off(api->find_object("Class", "StaticMeshActor", "/Script/Engine"), "StaticMeshComponent");
                    static int oMesh = off(api->find_object("Class", "StaticMeshComponent", "/Script/Engine"), "StaticMesh");
                    bool cap = cCap && api->is_a(classOf(c.o), cCap);
                    uintptr_t tex = cap && oTex >= 0 ? get<uintptr_t>(c.o + oTex) : 0, mesh = 0;
                    if (oSmc >= 0 && oMesh >= 0 && objName(classOf(owner)) == "StaticMeshActor")
                        if (uintptr_t m = get<uintptr_t>(owner + oSmc)) mesh = get<uintptr_t>(m + oMesh);
                    double pos[3] = {0, 0, 0};
                    if (api->is_a(classOf(owner), cActorT)) locOf(owner, pos);
                    MT_LOG("lean world: mirror component with no vehicle above it: %s | capture flags %02x, target %s, mesh %s, at %.0f %.0f %.0f", chain.c_str(),
                        cap && oEvery >= 0 ? get<uint8_t>(c.o + oEvery) : 0, tex ? objName(tex).c_str() : "none", mesh ? objName(mesh).c_str() : "none", pos[0], pos[1], pos[2]);
                }
            }
        }
        auto v = at.find(owner);
        if (v != at.end()) { if (c.kind == K_SKEL) c.kind = K_OTHER; out[v->second].comps.push_back(c); continue; }
        if (c.kind == K_SKEL) {  // a character's mesh: AnimDistance owns its interval (far logic leaves it alone)
            if (owner && api->is_a(classOf(owner), cChar)) animList.push_back({c.o, c.idx, false, owner, get<int>(owner + L().obj_index, -1)});
            continue;
        }
        auto f = farAt.find(owner);
        if (f != farAt.end() && c.kind == K_OTHER && canEverTick(c.o, false)) farList.push_back({c.o, c.idx, false, owner, f->second});
    }
    std::lock_guard<std::mutex> g(leanLock);
    leanVehs.swap(out);
    leanSlowList.swap(slow);
    leanFarList.swap(farList);
    leanAnimList.swap(animList);
    leanCars = (LONG)leanVehs.size();
    static int toldMir;
    if (toldMir++ < 3) MT_LOG("lean world: mirror components: %d on a vehicle, %d with none above them", mirOn, mirOrphan);
}
static bool alive(uintptr_t o, int idx) { return api->object(idx) == o; }
static idlesmoke::VehWheels smokeVehicles() {   // idle smoke (perf_smoke.hpp): every vehicle with its wheel components
    idlesmoke::VehWheels r;
    std::lock_guard<std::mutex> g(leanLock);
    for (auto& v : leanVehs) {
        if (!alive(v.v, v.idx)) continue;
        std::vector<uintptr_t> w;
        for (auto& c : v.comps) if (c.kind == K_WHEEL && alive(c.o, c.idx)) w.push_back(c.o);
        if (!w.empty()) r.push_back({v.v, w});
    }
    return r;
}
static void setInterval(uintptr_t o, float v) {
    unsigned char p[16] = {0};
    memcpy(p + oSetIv, &v, 4);
    api->process_event(o, fSetIv, p);
}
static void leanRestore() {
    std::lock_guard<std::mutex> g(leanLock);
    int n = 0;
    for (auto& v : leanVehs)
        for (auto& c : v.comps) {
            if (!alive(c.o, c.idx)) continue;
            if (leanOff.erase(c.o)) { setTick(c.o, false, true); n++; }
            auto iv = leanInterval.find(c.o);
            if (iv != leanInterval.end()) { setInterval(c.o, iv->second); leanInterval.erase(iv); n++; }
        }
    for (auto& v : leanVehs)
        if (alive(v.v, v.idx) && leanActorOff.erase(v.v)) { setTick(v.v, true, true); n++; }
    leanOff.clear();
    leanActorOff.clear();
    leanInterval.clear();
    if (intervalFnsReady())
        for (auto& [o, w] : leanSlowed)
            if (alive(o, w.idx)) { setTickInterval(o, w.actor, w.iv); n++; }
    leanSlowed.clear();
    int animWasOn = 0, animNowOn = 0, animFixed = 0, unseenWasOn = 0, unseenNowOn = 0, unseenFixed = 0;
    if (intervalFnsReady()) {
        for (auto* m : {&leanUnseen, &leanAnimS})
            for (auto& [o, w] : *m)
                if (w.iv >= 0 && alive(o, w.idx)) {
                    bool wasOn = tickOn(o, w.actor);
                    setTickInterval(o, w.actor, w.iv); n++;
                    // 2026-11-24: after a Ctrl+F7 ~300 character meshes read "tick off". Only tick-on ones are ever slowed, so one
                    // that is off after the interval goes back is put on again, and the counts are logged.
                    bool isOn = tickOn(o, w.actor);
                    (m == &leanAnimS ? animWasOn : unseenWasOn) += wasOn;
                    (m == &leanAnimS ? animNowOn : unseenNowOn) += isOn;
                    if (!isOn) { setTick(o, w.actor, true); (m == &leanAnimS ? animFixed : unseenFixed)++; }
                }
    }
    if (animWasOn + animNowOn + animFixed + unseenWasOn + unseenNowOn + unseenFixed)
        MT_LOG("lean world off: restored meshes tick on %d before / %d after the interval went back, %d turned on again; unseen cars' ticks %d / %d, %d turned on again", animWasOn, animNowOn, animFixed, unseenWasOn, unseenNowOn, unseenFixed);
    leanUnseen.clear(); leanAnimS.clear(); unseenCars.clear(); ownMirs.clear();
    for (auto& [k, w] : vwatch) w.frozen = false;  // their wheels are back on; a stale z0 would read as "sank"
    MT_LOG("lean world off: %d put back", n);
}
// One look at everything a second, in slices of at most LEAN_SLICE_MS a frame (2026-12-26: whole passes 4 times a second were
// 8-13 ms frames, 782 of them in a 29-minute drive). leanStage: 0 cars, 1 far list, 2 slow list, 3 done until the next
// second; leanIdx is the next entry. A new scan's list may shift under the cursor: what that skips is seen next second.
static const double LEAN_SLICE_MS = 1.0;
static int leanStage = 3;
static size_t leanIdx;
static DWORD leanCycleAt;
static double msSince(const LARGE_INTEGER& t) { LARGE_INTEGER n; QueryPerformanceCounter(&n); return 1000.0 * (n.QuadPart - t.QuadPart) / freq.QuadPart; }
static void leanPass() {
    LARGE_INTEGER t0; QueryPerformanceCounter(&t0);
    std::unique_lock<std::mutex> g(leanLock, std::try_to_lock);
    if (!g.owns_lock() || leanVehs.empty() && leanFarList.empty() && leanSlowList.empty()) return;   // busy, or before the first scan
    if (leanStage == 3) {
        if (GetTickCount() - leanCycleAt < 1000) return;
        leanCycleAt = GetTickCount(); leanStage = 0; leanIdx = 0;
    }
    auto spent = [&] { return msSince(t0) >= LEAN_SLICE_MS; };
    int offNow = 0, onNow = 0, slowed = 0, cars = 0, mirN = 0;
    double me[3] = {0, 0, 0};
    bool haveMe = false;
    if (leanStage == 0 && ((leanFlags & LEAN_FAR) || ((leanFlags & LEAN_WHEELS) && wheelsScope == 1)) && fLoc && oLocRet >= 0) {
        static int oPawnL = -2;
        if (oPawnL == -2) { uintptr_t cCtl = api->find_object("Class", "Controller", "/Script/Engine"); oPawnL = cCtl ? off(cCtl, "Pawn") : -1; }
        uintptr_t pawn = pc && oPawnL >= 0 ? get<uintptr_t>(pc + oPawnL) : 0;
        if (pawn) {
            unsigned char p[32] = {0};
            api->process_event(pawn, fLoc, p);
            memcpy(me, p + oLocRet, sizeof me);
            haveMe = true;
        }
    }
    // whether a car stands still matters only to the settings for parked cars, all off by default
    const bool needParked = parkedEngines || (leanFlags & (LEAN_WHEELS | LEAN_ACTOR | LEAN_FAR));
    if (leanStage == 0) {
      while (leanIdx < leanVehs.size() && !spent() && offNow + onNow < 300) {
        auto& v = leanVehs[leanIdx++];
        if (!alive(v.v, v.idx)) continue;
        uintptr_t ctrl = get<uintptr_t>(v.v + oCtrl);
        bool player = ctrl && api->is_a(classOf(ctrl), cPC);
        bool parked = false;
        if (!ctrl && needParked) {
            unsigned char p[32] = {0};
            api->process_event(v.v, fVel, p);
            double* vel = (double*)(p + oVelRet);
            parked = vel[0] * vel[0] + vel[1] * vel[1] + vel[2] * vel[2] < 50.0 * 50.0;  // under 0.5 m/s
        }
        bool engineOff = parked && parkedEngines;
        bool isFar = false, wheelsFar = wheelsScope == 2;
        if (parked && haveMe) {
            unsigned char p[32] = {0};
            api->process_event(v.v, fLoc, p);
            double* at = (double*)(p + oLocRet);
            double dx = at[0] - me[0], dy = at[1] - me[1], d2 = dx * dx + dy * dy;
            isFar = (leanFlags & LEAN_FAR) && d2 > (double)farCm * farCm;
            if (wheelsScope == 1) wheelsFar = d2 > (double)wheelsCm * wheelsCm;
        }
        // the car's own tick
        {
            bool want = parked && ((leanFlags & LEAN_ACTOR) || isFar);
            bool ours = leanActorOff.count(v.v) != 0;
            if (want && !ours && offNow + onNow < 300) {
                if (tickOn(v.v, true)) { setTick(v.v, true, false); leanActorOff.insert(v.v); offNow++; }
            } else if (!want && ours) { setTick(v.v, true, true); leanActorOff.erase(v.v); onNow++; }
        }
        bool wheelsOff = false;
        if ((leanFlags & LEAN_WHEELS) && wheelsScope && fLoc && oLocRet >= 0) {
            VWatch& w = vwatch[v.v];
            double z = 0;
            if (w.frozen || (parked && wheelsFar && !w.unstable)) {
                unsigned char p[32] = {0};
                api->process_event(v.v, fLoc, p);
                z = ((double*)(p + oLocRet))[2];
            }
            if (w.frozen && (!parked || fabs(z - w.z0) > sinkCm)) {
                w.unstable = true; w.frozen = false; unstableCars++;
                MT_LOG("lean world: %s %s with its wheels off (%.0f cm) -- wheels back, never again", objName(classOf(v.v)).c_str(),
                       parked ? "sank" : "moved", z - w.z0);
            }
            wheelsOff = parked && wheelsFar && !w.unstable;
            if (wheelsOff && !w.frozen) {
                w.frozen = true; w.z0 = z;
                if (fRoot && fSleep && oRootRet >= 0) {
                    unsigned char p[16] = {0};
                    api->process_event(v.v, fRoot, p);
                    uintptr_t root = *(uintptr_t*)(p + oRootRet);
                    if (root && cPrim && api->is_a(classOf(root), cPrim)) { unsigned char q[8] = {0}; api->process_event(root, fSleep, q); }
                }
            }
            if (!wheelsOff) w.frozen = false;
        }
        int wipState = -1;
        auto wiperOff = [&]() -> bool {   // asked at most once a car
            if (wipState < 0) {
                static int oPS = off(cPawn, "PlayerState");
                double a[3], b[3];
                if (player || (oPS >= 0 && get<uintptr_t>(v.v + oPS))) wipState = 0;   // ours, or a remote player's
                else wipState = playerLoc(a) && locOf(v.v, b) && (a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) > (ctrl ? 1e8 : 9e6);
            }
            return wipState == 1;
        };
        for (auto& c : v.comps) {
            if (!alive(c.o, c.idx)) continue;
            if (c.kind == K_DESPAWN) {
                if (!slowDespawn || player || leanInterval.count(c.o)) continue;
                unsigned char p[16] = {0};
                api->process_event(c.o, fGetIv, p);
                float was;
                memcpy(&was, p + oGetIv, 4);
                if (was >= 1.0f) continue;
                leanInterval[c.o] = was;
                setInterval(c.o, 1.0f);
                slowed++;
                continue;
            }
            if (c.kind == K_MIRROR && cCapP && intervalFnsReady() && api->is_a(classOf(c.o), cCapP)) {  // OwnMirrors
                bool want = player && ownMirOn && (leanFlags & LEAN_OWNMIR);
                auto it = leanSlowed.find(c.o);
                bool mine = ownMirs.count(c.o) != 0;
                if (want && it == leanSlowed.end() && offNow + onNow + mirN < 300) {
                    if (tickOn(c.o, false)) {
                        float was = tickInterval(c.o, false);
                        if (was < ownMirIv) { setTickInterval(c.o, false, ownMirIv); leanSlowed[c.o] = {c.idx, false, was}; ownMirs[c.o] = c.idx; mirN++; }
                    }
                } else if (!want && mine && it != leanSlowed.end()) {
                    setTickInterval(c.o, false, it->second.iv); leanSlowed.erase(it); ownMirs.erase(c.o); mirN++;
                } else if (!want && mine) ownMirs.erase(c.o);
            }
            bool wantOff = isFar || (c.kind == K_MIRROR ? leanMirrors && !player : c.kind == K_WHEEL ? wheelsOff : c.kind == K_WIPER ? leanWipers && wiperOff() : c.kind == K_OTHER ? false : engineOff);
            bool ours = leanOff.count(c.o) != 0;
            if (offNow + onNow >= 300) continue;  // the rest next pass: 2600 flips in one frame was a 400 ms hitch
            if (wantOff && !ours) {
                if (!tickOn(c.o, false)) continue;  // the game had it off already: not ours to touch
                setTick(c.o, false, false);
                leanOff.insert(c.o);
                offNow++;
            } else if (!wantOff && ours) {
                setTick(c.o, false, true);
                leanOff.erase(c.o);
                onNow++;
            }
        }
      }
      if (leanIdx >= leanVehs.size()) { leanStage = 1; leanIdx = 0; }
    }
    int slowedNow = 0;
    double meF[3];
    if (leanStage == 1 && !(farLogic && intervalFnsReady() && playerLoc(meF))) { leanStage = 2; leanIdx = 0; }
    if (leanStage == 1) {
        // positions of the far list's owners are kept 10 s: almost all of them never move
        static std::unordered_map<uintptr_t, std::pair<std::array<double, 3>, DWORD>> locCache;
        DWORD nowT = GetTickCount();
        if (locCache.size() > 20000) locCache.clear();
        std::unordered_map<uintptr_t, int> farOf;  // owner -> 1 far, 0 near or not ours
        std::map<std::string, int> told;
        static int toldPasses;
        int farNow = 0;
        while (leanIdx < leanFarList.size() && !spent() && offNow + onNow + farNow < 300) {
            auto& x = leanFarList[leanIdx++];
            if (!alive(x.o, x.idx) || !alive(x.owner, x.ownerIdx)) continue;
            auto f = farOf.find(x.owner);
            if (f == farOf.end()) {
                int r = 0;
                double at[3];
                bool have = false;
                auto lc = locCache.find(x.owner);
                if (lc != locCache.end() && nowT - lc->second.second < 10000) { memcpy(at, lc->second.first.data(), sizeof at); have = true; }
                else if (locOf(x.owner, at)) { locCache[x.owner] = {{at[0], at[1], at[2]}, nowT}; have = true; }
                if (have && !players(x.owner) && (fabs(at[0]) > 100 || fabs(at[1]) > 100)) {  // the origin: a manager
                    double dx = at[0] - meF[0], dy = at[1] - meF[1];
                    r = dx * dx + dy * dy > (double)farLogicCm * farLogicCm;
                }
                f = farOf.emplace(x.owner, r).first;
            }
            auto it = leanSlowed.find(x.o);
            if (f->second && it == leanSlowed.end()) {
                if (!tickOn(x.o, x.actor)) continue;
                float was = tickInterval(x.o, x.actor);
                if (was >= 0.5f) continue;
                setTickInterval(x.o, x.actor, 0.5f);
                leanSlowed[x.o] = {x.idx, x.actor, was, true};
                farNow++;
                if (toldPasses < 3) told[objName(classOf(x.o))]++;
            } else if (!f->second && it != leanSlowed.end() && it->second.byDist) {
                setTickInterval(x.o, x.actor, it->second.iv);
                leanSlowed.erase(it);
                farNow++;
            }
        }
        if (toldPasses < 3 && !told.empty()) {
            toldPasses++;
            std::vector<std::pair<int, std::string>> v;
            for (auto& [k, n] : told) v.push_back({n, k});
            std::sort(v.rbegin(), v.rend());
            std::string line;
            for (size_t i = 0; i < v.size() && i < 25; i++) { char b[96]; snprintf(b, sizeof b, " %s %d", v[i].second.c_str(), v[i].first); line += b; }
            MT_LOG("lean world: far logic slowed (%zu classes):%s", v.size(), line.c_str());
        }
        slowedNow += farNow;
        if (leanIdx >= leanFarList.size()) { leanStage = 2; leanIdx = 0; }
    }
    static int oOwnerA = -2, oPSA = -1;
    if (oOwnerA == -2) { oOwnerA = off(cActorT, "Owner"); oPSA = off(cPawn, "PlayerState"); }
    if (leanStage == 2 && !intervalFnsReady()) leanStage = 3;
    if (leanStage == 2) {
        while (leanIdx < leanSlowList.size() && !spent() && offNow + onNow + slowedNow < 300) {
            auto& x = leanSlowList[leanIdx++];
            if (!alive(x.o, x.idx)) continue;
            if (x.kind == K_PANEL) {   // collapse the panel's map (ESlateVisibility 1 = Collapsed)
                static uintptr_t fSetVis = api->find_object("Function", "SetVisibility", "Widget");
                static uintptr_t fGetVis = api->find_object("Function", "GetVisibility", "Widget");
                uintptr_t m = get<uintptr_t>(x.o + oPanelMap);
                if (!m || !fSetVis || !fGetVis) continue;
                unsigned char g[8] = {0}; api->process_event(m, fGetVis, g);
                if (g[0] == 1) continue;
                unsigned char p[8] = {1}; api->process_event(m, fSetVis, p);
                static int toldPanel;
                if (toldPanel++ < 5) MT_LOG("lean world: control panel map hidden (%s)", objName(classOf(m)).c_str());
                continue;
            }
            if (x.kind == K_CARGO) {   // whoever's cargo: slowed while loaded, restored when not
                bool loaded = get<uintptr_t>(x.o + oCarrier) != 0;
                auto it = leanSlowed.find(x.o);
                if (loaded && it == leanSlowed.end()) {
                    if (!tickOn(x.o, true)) continue;
                    float was = tickInterval(x.o, true);
                    // 0.8-1.2 x the interval, per actor: slowed in one pass, equal intervals tick all together (one ~26 ms frame
                    // per interval at 380 containers); unequal ones drift apart within a few cycles
                    float want = cargoIv * (0.8f + 0.4f * (float)((x.o >> 4) % 97) / 96.0f);
                    if (was >= want) continue;
                    setTickInterval(x.o, true, want);
                    leanSlowed[x.o] = {x.idx, true, was};
                    slowedNow++;
                    static int toldCargo;
                    if (++toldCargo % 50 == 1) MT_LOG("lean world: loaded cargo slowed: %d so far (%s)", toldCargo, objName(classOf(x.o)).c_str());
                } else if (!loaded && it != leanSlowed.end()) {
                    setTickInterval(x.o, true, it->second.iv);
                    leanSlowed.erase(it);
                    slowedNow++;
                }
                continue;
            }
            if (x.kind == K_HALF) {   // no owner test: the point is the player's own car
                float want = x.actor ? roadSideIv : dashIv, was = tickInterval(x.o, x.actor);
                if (want <= 0 || leanSlowed.count(x.o) || !tickOn(x.o, x.actor) || was >= want) continue;
                setTickInterval(x.o, x.actor, want);
                leanSlowed[x.o] = {x.idx, x.actor, was};
                slowedNow++;
                static int toldHalf;
                if (toldHalf++ < 5) MT_LOG("lean world: %s at %.0f Hz", objName(classOf(x.o)).c_str(), 1 / want);
                continue;
            }
            uintptr_t ow = x.owner;
            if (x.kind == K_CARMOD) {   // its car: VehicleRef (set from GetParentActor every tick, on a client too), else Owner
                static std::unordered_map<uintptr_t, int> oRef;
                uintptr_t c = classOf(x.o);
                auto r = oRef.find(c);
                if (r == oRef.end()) r = oRef.emplace(c, off(c, "VehicleRef")).first;
                ow = r->second >= 0 ? get<uintptr_t>(x.o + r->second) : 0;
                if (!ow && oOwnerA >= 0) ow = get<uintptr_t>(x.o + oOwnerA);
            }
            bool mine = ow && (players(ow) || (x.kind == K_CARMOD && oPSA >= 0 && api->is_a(classOf(ow), cPawn) && get<uintptr_t>(ow + oPSA)));
            auto it = leanSlowed.find(x.o);
            if (!mine && it == leanSlowed.end()) {
                if (!tickOn(x.o, x.actor)) continue;
                float want = x.kind == K_WIDGET ? 0.25f : x.kind == K_CARMOD ? carModsIv : 1.0f, was = tickInterval(x.o, x.actor);
                if (was >= want) continue;
                setTickInterval(x.o, x.actor, want);
                leanSlowed[x.o] = {x.idx, x.actor, was};
                slowedNow++;
                static int toldCarMods;
                if (x.kind == K_CARMOD && ++toldCarMods % 100 == 1) MT_LOG("lean world: car mod actors slowed: %d so far (%s)", toldCarMods, objName(classOf(x.o)).c_str());
            } else if (mine && it != leanSlowed.end()) {
                setTickInterval(x.o, x.actor, it->second.iv);
                leanSlowed.erase(it);
                slowedNow++;
            }
        }
        if (leanIdx >= leanSlowList.size()) leanStage = 3;
    }
    static int changed, cycOff, cycOn;
    changed += offNow + onNow + slowedNow; cycOff += offNow; cycOn += onNow;
    static int told;
    if (leanStage == 3 && (told < 3 || changed >= 100)) {
        told++;
        MT_LOG("lean world: %d cars, %d ticks off (+%d now, %d back), %d widgets/markers slowed", (int)leanVehs.size(), (int)leanOff.size(), cycOff, cycOn,
               (int)leanSlowed.size());
    }
    if (leanStage == 3) changed = cycOff = cycOn = 0;
    // once a minute: what this costs the game thread
    static double sum, worst; static int slices, cycles; static DWORD costAt = GetTickCount();
    double ms = msSince(t0);
    sum += ms; slices++; cycles += leanStage == 3; if (ms > worst) worst = ms;
    if (GetTickCount() - costAt >= 60000) {
        MT_LOG("lean world cost: %.1f ms a second in %d slices, longest %.1f ms; %d rounds over %zu cars, %zu far, %zu slowed things",
               sum * 1000 / (GetTickCount() - costAt), slices, worst, cycles, leanVehs.size(), leanFarList.size(), leanSlowList.size());
        sum = worst = 0; slices = cycles = 0; costAt = GetTickCount();
    }
}
// NearUnseenCars and AnimDistance (both off by default): a quarter of their lists 4 times a second, as before 12-26
static void leanSeen() {
    if (!tickFnsReady()) return;
    std::unique_lock<std::mutex> g(leanLock, std::try_to_lock);
    if (!g.owns_lock()) return;
    static unsigned phase;
    phase++;
    const int offNow = 0, onNow = 0, slowedNow = 0, mirN = 0;
    int unseenNow = 0, animNow = 0, animChg = 0;
    bool unseenActive = unseenOn && (leanFlags & LEAN_UNSEEN), animActive = animOn && (leanFlags & LEAN_ANIM);
    double meU[3];
    bool haveU = (unseenActive || animActive || !unseenCars.empty() || !leanAnimS.empty()) && intervalFnsReady() && playerLoc(meU);
    static uintptr_t fRecent, cAIC;
    static int oRecTol = -2, oRecRet, oPS;
    if (haveU && oRecTol == -2) {
        fRecent = api->find_object("Function", "WasRecentlyRendered", "Actor");
        cAIC = api->find_object("Class", "AIController", "/Script/AIModule");
        oPS = off(cPawn, "PlayerState");
        oRecTol = fRecent ? off(fRecent, "Tolerance") : -1;
        oRecRet = fRecent ? off(fRecent, "ReturnValue") : -1;
        if (!fRecent || oRecTol < 0 || oRecRet < 0 || !cAIC || oPS < 0) { oRecTol = -1; MT_LOG("lean world: WasRecentlyRendered / AIController / Pawn.PlayerState not found -- NearUnseenCars skipped"); }
    }
    if (haveU && oRecTol >= 0 && (unseenActive || !unseenCars.empty())) {
        for (auto& v : leanVehs) {
            if (!alive(v.v, v.idx)) continue;
            bool inSet = unseenCars.count(v.v) != 0;
            if (!inSet && ((size_t)(&v - leanVehs.data()) & 3) != (phase & 3)) continue;  // slowed cars are looked at every pass: seen again = back at once
            if (offNow + onNow + slowedNow + unseenNow >= 300) break;
            bool want = false;
            uintptr_t ctrl = get<uintptr_t>(v.v + oCtrl);
            if (unseenActive && !(ctrl && !api->is_a(classOf(ctrl), cAIC)) && !get<uintptr_t>(v.v + oPS)) {
                double at[3];
                if (locOf(v.v, at)) {
                    double dx = at[0] - meU[0], dy = at[1] - meU[1], d2 = dx * dx + dy * dy;
                    if (d2 > (double)nearCm * nearCm && d2 < (double)farCm * farCm) {
                        unsigned char p[32] = {0};
                        api->process_event(v.v, fVel, p);
                        double* vel = (double*)(p + oVelRet);
                        if (vel[0] * vel[0] + vel[1] * vel[1] + vel[2] * vel[2] >= 50.0 * 50.0) {  // parked cars have their own rules
                            unsigned char q[16] = {0};
                            float tol = 1.0f;
                            memcpy(q + oRecTol, &tol, 4);
                            api->process_event(v.v, fRecent, q);
                            want = q[oRecRet] == 0;
                        }
                    }
                }
            }
            if (want) {
                unseenCars[v.v] = v.idx;
                auto slow = [&](uintptr_t o, int idx, bool actor) {
                    if (offNow + onNow + slowedNow + unseenNow >= 300 || leanUnseen.count(o)) return;
                    unseenNow++;
                    float was = tickOn(o, actor) ? tickInterval(o, actor) : 1e9f;
                    if (was >= 0.1f) { leanUnseen[o] = {idx, actor, -1}; return; }  // off, or slower than this already: not ours
                    setTickInterval(o, actor, 0.1f);
                    leanUnseen[o] = {idx, actor, was};
                };
                slow(v.v, v.idx, true);
                for (auto& c : v.comps) if (c.kind != K_MIRROR && c.kind != K_DESPAWN && alive(c.o, c.idx)) slow(c.o, c.idx, false);
            } else if (inSet) {
                bool done = true;
                auto back = [&](uintptr_t o) {
                    auto it = leanUnseen.find(o);
                    if (it == leanUnseen.end()) return;
                    if (it->second.iv >= 0) {
                        if (offNow + onNow + slowedNow + unseenNow >= 300) { done = false; return; }
                        if (alive(o, it->second.idx)) setTickInterval(o, it->second.actor, it->second.iv);
                        unseenNow++;
                    }
                    leanUnseen.erase(it);
                };
                back(v.v);
                for (auto& c : v.comps) back(c.o);
                if (done) unseenCars.erase(v.v);
            }
        }
    }
    if (haveU && (animActive || !leanAnimS.empty())) {
        std::unordered_map<uintptr_t, float> wantOf;  // owner -> interval wanted, 0 = the mesh's own
        for (size_t xi = 0; xi < leanAnimList.size(); xi++) {
            if ((xi & 3) != (phase & 3)) continue;
            if (offNow + onNow + slowedNow + unseenNow + animNow >= 300) break;
            auto& x = leanAnimList[xi];
            if (!alive(x.o, x.idx) || !alive(x.owner, x.ownerIdx)) continue;
            auto w = wantOf.find(x.owner);
            if (w == wantOf.end()) {
                float r = 0;
                double at[3];
                if (animActive && !players(x.owner) && locOf(x.owner, at)) {
                    double dx = at[0] - meU[0], dy = at[1] - meU[1], d2 = dx * dx + dy * dy;
                    r = d2 < 3000.0 * 3000 ? 0.f : d2 < 10000.0 * 10000 ? 0.05f : d2 < 30000.0 * 30000 ? 0.2f : 0.5f;
                }
                w = wantOf.emplace(x.owner, r).first;
            }
            float want = w->second;
            auto it = leanAnimS.find(x.o);
            if (it != leanAnimS.end() && it->second.cur == want && (it->second.iv >= 0 || it->second.stamp == (unsigned)(phase >> 5))) continue;  // a marker is looked at again every 8 s: the game turns meshes' ticks on and off
            if (it != leanAnimS.end() && it->second.iv >= 0) {
                if (want == 0) { setTickInterval(x.o, false, it->second.iv); leanAnimS.erase(it); }
                else { setTickInterval(x.o, false, want); it->second.cur = want; }
                animNow++; animChg++;
                continue;
            }
            if (it != leanAnimS.end()) leanAnimS.erase(it);  // a marker
            if (want == 0) continue;
            animNow++;
            bool tOn = tickOn(x.o, false);
            float was = tOn ? tickInterval(x.o, false) : 1e9f;
            if (was >= want) { leanAnimS[x.o] = {x.idx, false, -1, false, want, (unsigned)(phase >> 5), (char)(tOn ? 2 : 1)}; continue; }  // off, or slower already: not ours
            setTickInterval(x.o, false, want);
            leanAnimS[x.o] = {x.idx, false, was, false, want};
            animChg++;
        }
    }
    {
        static int told2;
        told2++;
        if (told2 % 8 == 0) {  // meshes and cars the game streamed out or destroyed leave the sets
            for (auto* m : {&leanUnseen, &leanAnimS})
                for (auto i = m->begin(); i != m->end();) i = alive(i->first, i->second.idx) ? std::next(i) : m->erase(i);
            for (auto i = unseenCars.begin(); i != unseenCars.end();) i = alive(i->first, i->second) ? std::next(i) : unseenCars.erase(i);
        }
        if (told2 <= 3 || told2 % 20 == 0 || unseenNow + animChg + mirN >= 100) {
            int uT = 0, aT = 0, aOff = 0, aSlow = 0, mT = 0;
            for (auto& [o, i] : ownMirs) mT += alive(o, i);
            for (auto& [o, w] : leanUnseen) uT += w.iv >= 0 && alive(o, w.idx);
            for (auto& [o, w] : leanAnimS) if (alive(o, w.idx)) { aT += w.iv >= 0; aOff += w.iv < 0 && w.why == 1; aSlow += w.iv < 0 && w.why == 2; }
            MT_LOG("lean world 2: unseen cars %zu (%d ticks at 10/s, %d changed now), anim meshes %d slowed (%d tick off, %d already slower) of %zu (%d changed now), own mirror captures %d at %.0f Hz (%d now)",
                   unseenCars.size(), uT, unseenNow, aT, aOff, aSlow, leanAnimList.size(), animChg, mT, 1.0f / ownMirIv, mirN);
        }
    }
}

static int leanFlagsBench(int st) {
    leanFlags = (leanFlagsIni | (st >= 0 && bStates[st].lean > 0 ? bStates[st].lean : 0)) & ~(st >= 0 ? bStates[st].without : 0);
    if (!(leanFlags & LEAN_WHEELS)) for (auto& [k, w] : vwatch) w.frozen = false;  // a stale z0 would read as "sank" next time
    return leanFlags;
}

// The memory watch (2026-11-15: "a memory leak on world join"): the object count and the process's working set, every
// 10 s. A leak that grows with the objects is the game's own (something is never collected); one that grows without
// them is native memory -- a texture, a mesh, a buffer.
static void memoryWatch() {
    static double last;
    double now = GetTickCount64() / 1000.0;
    if (now - last < 10) return;
    last = now;
    DWORD handles = 0;
    GetProcessHandleCount(GetCurrentProcess(), &handles);
    MT_LOG("memory: %d objects alive, %u handles open", api->num_objects(), handles);
}

// ---- hitch profile (27 Nov 2026; [Performance] HitchProfile=1, off by default) ----
// Loading containers onto the big ship gets slower with every container, and the cost is the game's own. To find the
// function to fix, a sampler thread watches the frame: while one frame has run over 40 ms (and under 3 s: longer is a
// load), it suspends the game thread every 2 ms, walks its stack (no allocation while it is frozen) and counts every
// function on it. Every 10 s with samples it logs the functions that were on the stack most often (inclusive) and the
// ones at its top (exclusive), as module+offset of the function's start. Nothing runs while frames are fast.
static bool hitchProfile = false;
static double hitchMs = 40;   // [Performance] HitchMs: sample frames running longer than this (0 = every frame: a whole-frame profile)
// [Performance] ProfileFocus=<exe offsets, hex, comma-separated>: also break down, per function, what runs directly under
// it and what called it (counts are samples; the report gives shares of all samples)
static std::vector<uintptr_t> hpFoci;
static volatile DWORD hpTid;
static volatile LONGLONG hpFrameAt;   // QPC at the last frame boundary the tick saw
static std::string hpMod(uintptr_t pc) {
    HMODULE m = nullptr; char b[300];
    if (!pc || !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)pc, &m) || !m) {
        sprintf_s(b, "%llx", (unsigned long long)pc); return b;
    }
    char file[MAX_PATH] = {0}; GetModuleFileNameA(m, file, MAX_PATH);
    const char* base = strrchr(file, '\\');
    sprintf_s(b, "%s+%llx", base ? base + 1 : file, (unsigned long long)(pc - (uintptr_t)m));
    return b;
}
// one sample: the start of each function on the game thread's stack, innermost first; returns how many
static int hpSample(HANDLE th, uintptr_t (&fn)[64]) {
    int n = 0;
    if (SuspendThread(th) == (DWORD)-1) return 0;
    CONTEXT c = {}; c.ContextFlags = CONTEXT_FULL;
    // 11-28: the unwind faulted on a thread caught mid world load (access violation in RtlVirtualUnwind) and took the
    // game with it; a bad walk now ends the sample
    if (GetThreadContext(th, &c)) __try {
        for (; n < 64 && c.Rip; n++) {
            DWORD64 img = 0;
            PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &img, nullptr);
            if (!f) { fn[n] = (uintptr_t)c.Rip; c.Rip = *(DWORD64*)c.Rsp; c.Rsp += 8; continue; }   // a leaf: its own address
            fn[n] = (uintptr_t)(img + f->BeginAddress);
            void* hd = nullptr; DWORD64 fr = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, img, c.Rip, f, &c, &hd, &fr, nullptr);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    ResumeThread(th);
    return n;
}
// the heaviest call path (2026-12-01): from the outermost frame, always into the busiest callee, with each step's share
// of all samples and any other callee over 4% at that step -- the exact chain, where the flat lists only rank functions
static std::vector<std::vector<uintptr_t>> hpStacks;   // per report window, outermost first
static void hpHotPath(int samples) {
    if (hpStacks.size() < 20) return;
    std::vector<const std::vector<uintptr_t>*> cur;
    for (auto& v : hpStacks) cur.push_back(&v);
    std::string out;
    for (size_t d = 0; d < 40 && cur.size() * 100 >= (size_t)samples * 3; d++) {
        std::unordered_map<uintptr_t, int> n;
        for (auto* v : cur) if (v->size() > d) n[(*v)[d]]++;
        if (n.empty()) break;
        std::vector<std::pair<int, uintptr_t>> r;
        for (auto& e : n) r.push_back({e.second, e.first});
        std::sort(r.rbegin(), r.rend());
        char b[64]; snprintf(b, sizeof b, "\n    %2zu %5.1f%% ", d, 100.0 * r[0].first / samples);
        out += b + hpMod(r[0].second);
        for (size_t k = 1; k < r.size() && k < 4; k++)
            if (r[k].first * 100 >= samples * 4) { snprintf(b, sizeof b, "   | also %.1f%% ", 100.0 * r[k].first / samples); out += b + hpMod(r[k].second); }
        uintptr_t pick = r[0].second;
        std::vector<const std::vector<uintptr_t>*> nx;
        for (auto* v : cur) if (v->size() > d && (*v)[d] == pick) nx.push_back(v);
        cur.swap(nx);
    }
    MT_LOG("hitch profile: heaviest path (outermost first):%s", out.c_str());
}
static void hpReport(std::unordered_map<uintptr_t, int>& incl, std::unordered_map<uintptr_t, int>& self, int samples, double slowMs,
                     std::map<std::pair<uintptr_t, uintptr_t>, int>& under, std::map<std::pair<uintptr_t, uintptr_t>, int>& callers, std::map<uintptr_t, int>& inF) {
    auto top = [](std::unordered_map<uintptr_t, int>& m, size_t k) {
        std::vector<std::pair<int, uintptr_t>> v;
        for (auto& e : m) v.push_back({e.second, e.first});
        std::sort(v.rbegin(), v.rend());
        if (v.size() > k) v.resize(k);
        return v;
    };
    std::string a, b;
    for (auto& e : top(incl, 45)) a += "\n    " + std::to_string(100 * e.first / samples) + "% " + hpMod(e.second);
    for (auto& e : top(self, 10)) b += "\n    " + std::to_string(100 * e.first / samples) + "% " + hpMod(e.second);
    MT_LOG("hitch profile: %d samples in %.0f ms of slow frames; on the stack:%s\n  at the top:%s", samples, slowMs, a.c_str(), b.c_str());
    for (uintptr_t f : hpFoci) {   // shares of ALL samples ("self" = in the function itself)
        if (!inF[f]) continue;
        auto list = [&](std::map<std::pair<uintptr_t, uintptr_t>, int>& m, size_t k) {
            std::vector<std::pair<int, uintptr_t>> v;
            for (auto& e : m) if (e.first.first == f) v.push_back({e.second, e.first.second});
            std::sort(v.rbegin(), v.rend());
            std::string c;
            for (size_t i = 0; i < v.size() && i < k; i++)
                c += "\n    " + std::to_string(1000 * v[i].first / samples / 10.0).substr(0, 4) + "% " + (v[i].second ? hpMod(v[i].second) : std::string("self"));
            return c;
        };
        std::string u = list(under, 15), c = list(callers, 5);
        MT_LOG("hitch profile: FOCUS %s on the stack in %.1f%% of samples; under it:%s\n  called from:%s", hpMod(f).c_str(), 100.0 * inF[f] / samples, u.c_str(), c.c_str());
    }
}
// the cargo-list widgets' own C++ functions: where their vtables differ from UUserWidget's, so a profile frame can be named
static void hpWidgetVtables() {
    uintptr_t base = api->find_object("UserWidget", "Default__UserWidget", "/Script/UMG");
    uintptr_t bv = base ? get<uintptr_t>(base) : 0;
    for (const char* c : {"LoadedCargoListWidget", "LoadedCargoEntryWidget", "ControlPanelCargoListWidget"}) {
        std::string cdo = std::string("Default__") + c;
        uintptr_t o = api->find_object(c, cdo.c_str(), "/Script/MotorTown");
        uintptr_t v = o ? get<uintptr_t>(o) : 0;
        if (!v || !bv) { MT_LOG("hitch profile: %s not found", c); continue; }
        std::string own;
        for (int i = 0; i < 400; i++) {
            uintptr_t f = get<uintptr_t>(v + 8ull * i), g = get<uintptr_t>(bv + 8ull * i);
            if (!f) break;
            if (f != g) own += " [" + std::to_string(i) + "]" + hpMod(f);
        }
        MT_LOG("hitch profile: %s vtable %s, its own functions:%s", c, hpMod(v).c_str(), own.c_str());
    }
}
static DWORD WINAPI hitchThread(LPVOID) {
    if (!api->wait_engine(INFINITE)) return 0;
    hpWidgetVtables();
    MT_LOG("hitch profile on: frames over %.0f ms are sampled every 2 ms, a report every 10 s", hitchMs);
    std::unordered_map<uintptr_t, int> incl, self;
    std::map<std::pair<uintptr_t, uintptr_t>, int> under, callers; std::map<uintptr_t, int> inF;
    int samples = 0; double slowMs = 0; DWORD reportAt = GetTickCount();
    HANDLE th = nullptr; DWORD thOf = 0;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    for (;;) {
        if (api->stopping()) return 0;
        Sleep(2);
        DWORD tid = hpTid;
        if (tid && tid != thOf) {
            if (th) CloseHandle(th);
            th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
            thOf = tid;
        }
        LARGE_INTEGER q; QueryPerformanceCounter(&q);
        LONGLONG at = hpFrameAt;
        double ms = at ? 1000.0 * (q.QuadPart - at) / f.QuadPart : 0;
        if (th && ms > hitchMs && ms < 3000) {
            uintptr_t fn[64];
            int n = hpSample(th, fn);
            if (n > 0) {
                samples++; slowMs += 2;
                if (hpStacks.size() < 8000) hpStacks.emplace_back(std::vector<uintptr_t>(std::make_reverse_iterator(fn + n), std::make_reverse_iterator(fn)));
                self[fn[0]]++;
                for (int i = 0; i < n; i++) {
                    bool seen = false;   // a recursive function counts once per sample
                    for (int j = 0; j < i && !seen; j++) seen = fn[j] == fn[i];
                    if (!seen) incl[fn[i]]++;
                }
                for (uintptr_t f : hpFoci)
                    for (int i = 0; i < n; i++)
                        if (fn[i] == f) { inF[f]++; under[{f, i ? fn[i - 1] : 0}]++; callers[{f, i + 1 < n ? fn[i + 1] : 0}]++; break; }
            }
        }
        if (GetTickCount() - reportAt >= 10000) {
            reportAt = GetTickCount();
            if (samples >= 20) { hpReport(incl, self, samples, slowMs, under, callers, inF); hpHotPath(samples); }
            hpStacks.clear();
            incl.clear(); self.clear(); under.clear(); callers.clear(); inF.clear(); samples = 0; slowMs = 0;
        }
    }
}
static void tick(void*) {
    hpTid = GetCurrentThreadId();
    InterlockedExchange(&queued, 0);
    memoryWatch();
    if (InterlockedExchange(&censusWanted, 0)) census();
    if (benchMode) {
        started = true;
        if (InterlockedExchange(&toggle, 0)) { if (bench) benchEnd(true); else benchStart(); }
    }
    if (!started) {
        readOriginals(); applyLean(true); started = true;
        if (openJoin) {
            exec(L"net.SkipMissingLevelDisconnect 1"); exec(L"net.IgnoreNetworkChecksumMismatch 1");
            MT_LOG("open join: extra map cells %s, changed blueprints %s", readCvar(L"net.SkipMissingLevelDisconnect") == 1 ? "tolerated" : "DID NOT TAKE",
                   readCvar(L"net.IgnoreNetworkChecksumMismatch") == 1 ? "tolerated" : "DID NOT TAKE");
        }
        // [Performance] GCSeconds (600; 0 = the game's own 61): the 200-400 ms hitches every minute or two look like garbage
        // collection over ~680k objects; running it less often is the safe test (incremental reachability is not:
        // game code written without write barriers can have live objects freed under it).
        if (gcSeconds > 0) {
            float was = readCvar(L"gc.TimeBetweenPurgingPendingKillObjects");
            wchar_t c[96]; swprintf(c, 96, L"gc.TimeBetweenPurgingPendingKillObjects %d", gcSeconds); exec(c);
            MT_LOG("garbage collection every %g s -> %g s", was, readCvar(L"gc.TimeBetweenPurgingPendingKillObjects"));
        }
    }
    if (InterlockedExchange(&toggle, 0)) {
        double was = meanLast(on);
        on = !on;
        probeKey.clear();
        if (on) { for (auto& [k, n] : knobs) n.orig = -1; readOriginals(); level = 0; overSec = okSec = 0; }
        else { for (auto& [k, n] : knobs) n.useless = false; apply(0); level = 0; }
        applyLean(on);
        if (!on && leanWorld) leanRestore();
        MT_LOG("switched %s: last 10 s %s averaged %.1f fps", on ? "ON" : "OFF", on ? "off" : "on", was);
    }
    static DWORD leanAt;
    // only while the player is in a world: nothing is touched while one is being torn down (a quit to the menu)
    static int oPawnT = -2;
    if (oPawnT == -2) { uintptr_t cCtl = api->find_object("Class", "Controller", "/Script/Engine"); oPawnT = cCtl ? off(cCtl, "Pawn") : -1; }
    uintptr_t meT = pc;
    bool inWorldT = (meT && pcIsCtl && oPawnT >= 0 && get<uintptr_t>(meT + oPawnT)) || (dedicated && meT && leanCars >= 1);
    if (on && leanWorld && !leanPaused && inWorldT && GetTickCount() != leanAt) {   // the tick count moves every ~16 ms: at most one slice a frame
        leanAt = GetTickCount(); leanPass();
        static DWORD seenAt;
        if ((unseenOn || animOn) && leanAt - seenAt >= 250) { seenAt = leanAt; leanSeen(); }
    }
    // the hook drains queued work more than once a frame: count a frame only when world time moved
    struct { uintptr_t ctx; double ret; } t = {pc, 0};
    api->process_event(statics, fTime, &t);
    if (t.ret == lastTime) return;
    lastTime = t.ret;
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    hpFrameAt = q.QuadPart;
    double dt = lastQpc.QuadPart ? double(q.QuadPart - lastQpc.QuadPart) / freq.QuadPart : 0;
    lastQpc = q;
    if (dt > 0 && dt < 3) { if (dt > worstDt) worstDt = dt; if (dt > 0.1) hitches++; }
    // a gap over 250 ms is a pause, a load or a streaming hitch, not the settings
    if (dt <= 0 || dt > 0.25) return;
    secSum += dt; secFrames++;
    if (secSum >= 1) { second(secFrames / secSum); secSum = 0; secFrames = 0; }
}

// ---- plugin thread ----
static uintptr_t findPc() {
    static uintptr_t cls = api->find_object("Class", "PlayerController", "/Script/Engine");
    static uintptr_t gs = api->find_object("Class", "GameStateBase", "/Script/Engine");
    uintptr_t state = 0;
    for (int i = 0, n = api->num_objects(); i < n; i++) {
        uintptr_t o = api->object(i);
        if (!o || isCDO(o)) continue;
        if (api->is_a(classOf(o), cls)) { pcIsCtl = true; return o; }
        if (dedicated && !state && gs && api->is_a(classOf(o), gs)) state = o;
    }
    pcIsCtl = state == 0;
    return state;
}
static bool pcAlive() {
    static uintptr_t cls = api->find_object("Class", "PlayerController", "/Script/Engine");
    uintptr_t o = pc;
    if (!o) return false;
    int idx = get<int>(o + L().obj_index, -1);
    if (idx < 0 || api->object(idx) != o) return false;
    // the GameState stand-in is looked up again every 3 s, so a joining player's controller takes over
    return api->is_a(classOf(o), cls);
}

static DWORD WINAPI leanThread(LPVOID) {
    for (;;) {
        if (api->stopping()) return 0;   // the game is closing: this thread ends with it
        // 12-24: a bad_alloc in the scan (std::terminate on this thread took the game) skips one pass; the lists swap
        // in only at the scan's end, so nothing is half-built
        if (leanWorld && api->game_thread_ready()) try { leanScan(); } catch (const std::exception& e) { MT_LOG("lean world: scan skipped (%s)", e.what()); }
        Sleep(5000);
    }
}

static DWORD WINAPI run(LPVOID) {
    if (!api->wait_engine(INFINITE)) return 0;
    if (navCullOn && !dedicated) navcull::start();
    if (iniInt(INI, L"Performance", L"CargoPlaceSkip", 1) != 0 && !dedicated) cargoPlaceOn = cargoplace::start();
    if (iniInt(INI, L"Performance", L"CargoStackSkip", 1) != 0 && !dedicated) cargoStackOn = cargostack::start();
    { int ms = iniInt(INI, L"Performance", L"CargoFillMs", 4); if (!dedicated) cargoFillOn = cargofill::start(ms); }
    if (navSkipOn && !dedicated) navskip::start();
    if (miniHalfOn && !dedicated) minitick::start();
    // 12-01: at the source (two spawn sites) when the patterns match, plus the 11-30 hiding pass
    if (noIdleSmoke && !dedicated) { noSmokeSrc = nosmoke::start(); idlesmoke::vehicles = smokeVehicles; idlesmoke::playerAt = playerLoc; idlesmoke::start(); }   // the hiding pass stays as a backstop
    bool cellsOn = openJoin && mapjoin::start();
    ksl = api->find_object("KismetSystemLibrary", "Default__KismetSystemLibrary", "/Script/Engine");
    fExec = api->find_object("Function", "ExecuteConsoleCommand", "KismetSystemLibrary");
    fRead = api->find_object("Function", "GetConsoleVariableFloatValue", "KismetSystemLibrary");
    statics = api->find_object("GameplayStatics", "Default__GameplayStatics", "/Script/Engine");
    fTime = api->find_object("Function", "GetTimeSeconds", "GameplayStatics");
    if (!ksl || !fExec || !fRead || !statics || !fTime) { MT_LOG("FAILED: engine functions not found"); return 0; }
    MT_LOG("Performance loaded: target %g fps, %zu steps, Ctrl+%s switches it off/on", target, steps.size(), hotkeyName.c_str());
    if (dedicated) MT_LOG("dedicated server: lean world runs without a local player (parked cars only, nothing by distance)");
    QueryPerformanceFrequency(&freq);
    bool down = false;
    DWORD findAt = 0;
    for (;;) {
        if (api->stopping()) return 0;   // the game is closing: this thread ends with it
        DWORD now = GetTickCount();
        if (now - findAt >= 3000 && api->game_thread_ready() && !pcAlive()) { pc = findPc(); findAt = now; }
        static DWORD cellsAt;
        if (cellsOn && now - cellsAt >= 1000) { cellsAt = now; if (!mapjoin::held.empty()) api->run_on_game_thread(mapjoin::check, nullptr); }
        bool k = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(hotkey) & 0x8000);
        if (k && !down) InterlockedExchange(&toggle, 1);
        down = k;
        static bool cDown;
        bool c = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_F6) & 0x8000);
        if (c && !cDown) InterlockedExchange(&censusWanted, 1);
        cDown = c;
        if (pc && api->game_thread_ready() && !InterlockedCompareExchange(&queued, 1, 0)) api->run_on_game_thread(tick, nullptr);
        Sleep(2);
    }
}

#ifdef PERFORMANCE_PART   // built into mt_plugin_BoaterTown.dll (23 Dec 2026, the user): sea.cpp calls this
extern "C" int PerformanceTownInit(const MtApi* a) {
#else
extern "C" __declspec(dllexport) int PluginInit(const MtApi* a) {
#endif
    { wchar_t exe[MAX_PATH] = {}; GetModuleFileNameW(nullptr, exe, MAX_PATH); dedicated = wcsstr(exe, L"MotorTownServer") != nullptr; }
    if (!attach(a)) return 1;
#ifdef PERFORMANCE_PART
    // The file, not a mutex: Boater Town loads first (alphabetical), and a Performance Town from before today knows no mutex.
    if (GetFileAttributesW((gameDir() + L"plugins\\mt_plugin_PerformanceTown.dll").c_str()) != INVALID_FILE_ATTRIBUTES) {
        MT_LOG("performance: Performance Town is installed and does this -- the built-in copy stays off");
        return 0;
    }
#endif
    // renamed 12-18: the old dll loads first (alphabetical) and would patch the same code twice
    if (HMODULE m = GetModuleHandleW(L"mt_plugin_Performance.dll")) {
        wchar_t p[MAX_PATH] = {}; GetModuleFileNameW(m, p, MAX_PATH);
        bool moved = MoveFileExW(p, (std::wstring(p) + L".old").c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
        MT_LOG("the old mt_plugin_Performance.dll is running: Performance Town stays off this time (old dll %s, restart the game)", moved ? "renamed to .old" : "could not be renamed, delete it");
        return 0;
    }
    if (GetFileAttributesW(iniPath(INI).c_str()) == INVALID_FILE_ATTRIBUTES)
        MoveFileW(iniPath(L"performance.ini").c_str(), iniPath(INI).c_str());   // keep the player's settings
    if (iniDisabled(INI)) return 0;
    target = iniNum(INI, L"Performance", L"TargetFPS", 0);   // 0 = auto (12-15, the user: plug and play, nobody tunes it)
    autoTarget = target <= 0;
    int minSp = iniInt(INI, L"Performance", L"MinScreenPercentage", 70);
    bool governor = iniInt(INI, L"Performance", L"Governor", 1) != 0;
    // Ctrl+Delete by default (11-24: Ctrl+F7 is bound in the game). "Delete", or 1-12 for Ctrl+F<n> as before.
    iniSet(INI, L"Performance", L"Hotkey", L"Delete");
    std::wstring hk = iniGet(INI, L"Performance", L"Hotkey");
    int fn = _wtoi(hk.c_str());
    if (fn >= 1 && fn <= 12) { hotkey = VK_F1 + fn - 1; hotkeyName = "F" + std::to_string(fn); }
    else { hotkey = VK_DELETE; hotkeyName = "Delete"; }
    if (autoTarget) target = autoFps(0);
    if (target < 10) target = 10;
    benchMode = iniInt(INI, L"Performance", L"Bench", 0) != 0;
    openJoin = iniInt(INI, L"Performance", L"OpenJoin", 1) != 0;
    leanWorld = iniInt(INI, L"Performance", L"LeanWorld", 1) != 0;
    slowWidgets = iniInt(INI, L"Performance", L"SlowWidgets", 1) != 0;
    slowMarkers = iniInt(INI, L"Performance", L"SlowMarkers", 1) != 0;
    slowCarMods = iniInt(INI, L"Performance", L"SlowCarMods", 1) != 0;
    navCullOn = iniInt(INI, L"Performance", L"MinimapRoadCull", 1) != 0;
    navSkipOn = iniInt(INI, L"Performance", L"MinimapNodeSkip", 1) != 0;
    miniHalfOn = iniInt(INI, L"Performance", L"MinimapHalfRate", 0) != 0;
    autoCensus = iniInt(INI, L"Performance", L"AutoCensus", 0) != 0;
    symbolsWanted = iniInt(INI, L"Performance", L"Symbols", 0) != 0 || GetFileAttributesW(symbolsPath().c_str()) == INVALID_FILE_ATTRIBUTES;
    engineParallel = iniInt(INI, L"Performance", L"EngineParallel", 1) != 0 && !dedicated;
    hidePanelMap = iniInt(INI, L"Performance", L"HidePanelMap", 0) != 0;
    noIdleSmoke = iniInt(INI, L"Performance", L"NoIdleSmoke", 1) != 0;
    { std::wstring v = iniGet(INI, L"Performance", L"CargoSeconds"); if (!v.empty()) cargoIv = (float)_wtof(v.c_str()); }
    { std::wstring v = iniGet(INI, L"Performance", L"DashboardHz"); if (!v.empty()) dashIv = _wtof(v.c_str()) > 0 ? 1.0f / (float)_wtof(v.c_str()) : 0; }
    { std::wstring v = iniGet(INI, L"Performance", L"RoadSideHz"); if (!v.empty() && _wtof(v.c_str()) > 0) roadSideIv = 1.0f / (float)_wtof(v.c_str()); }
    { std::wstring v = iniGet(INI, L"Performance", L"SlowCarModsSeconds"); if (!v.empty() && _wtof(v.c_str()) > 0) carModsIv = (float)_wtof(v.c_str()); }
    unseenOn = iniInt(INI, L"Performance", L"NearUnseenCars", 0) != 0;
    nearCm = 100.0f * iniInt(INI, L"Performance", L"UnseenNearMeters", 60);
    animOn = iniInt(INI, L"Performance", L"AnimDistance", 0) != 0;  // off by default (11-24): the game already switches distant characters' meshes off itself
    ownMirOn = iniInt(INI, L"Performance", L"OwnMirrors", 1) != 0;
    int hz = iniInt(INI, L"Performance", L"OwnMirrorsHz", 30);
    ownMirIv = 1.0f / (float)(hz > 1 ? hz : 1);
    farLogic = iniInt(INI, L"Performance", L"FarLogic", 1) != 0;
    farLogicCm = 100.0f * iniInt(INI, L"Performance", L"FarLogicMeters", 300);
    farCm = 100.0f * iniInt(INI, L"Performance", L"FarMeters", 1000);
    {   // CvarBench="name=value;name=value" (empty = off)
        std::wstring cb = iniGet(INI, L"Performance", L"CvarBench");
        size_t at = 0;
        while (at < cb.size()) {
            size_t semi = cb.find(L';', at); if (semi == std::wstring::npos) semi = cb.size();
            std::wstring item = cb.substr(at, semi - at); at = semi + 1;
            size_t eq = item.find(L'=');
            if (eq != std::wstring::npos && eq > 0) cvItems.push_back({item.substr(0, eq), (float)_wtof(item.c_str() + eq + 1), 0, {}});
        }
        if (!cvItems.empty()) MT_LOG("cvar bench armed: %zu variables", cvItems.size());
        // cargo Fill Up (12-25): fewer fit probes a frame (60 froze a big ship), unloading paced; confirmed in game
        iniSet(INI, L"Performance", L"StartCvars", L"mh.delivery.fillLoadIntervalSeconds=0.1;mh.delivery.fillLoadCountProbesPerFrame=20");
        std::wstring sc = iniGet(INI, L"Performance", L"StartCvars");
        for (size_t at2 = 0; at2 < sc.size();) {
            size_t semi = sc.find(L';', at2); if (semi == std::wstring::npos) semi = sc.size();
            std::wstring item = sc.substr(at2, semi - at2); at2 = semi + 1;
            size_t eq = item.find(L'=');
            if (eq != std::wstring::npos && eq > 0) startCvars.push_back({item.substr(0, eq), (float)_wtof(item.c_str() + eq + 1)});
        }
    }
    lod4Meters = iniInt(INI, L"Performance", L"TrafficLOD4Meters", 120);
    gcSeconds = iniInt(INI, L"Performance", L"GCSeconds", 600);  // 2026-11-10: every ~61 s gave 200-400 ms frames each minute; at 600 one 154 ms frame in 10 min, memory flat
    parkedEngines = iniInt(INI, L"Performance", L"ParkedEngines", 0) != 0;  // 2026-11-26 the user: stopped cars woke up abruptly (wheels sunk, ships never active); the five vehicle savings are off by default
    leanMirrors = iniInt(INI, L"Performance", L"Mirrors", 1) != 0;       // mirrors off on cars nobody drives (+12%)
    slowDespawn = iniInt(INI, L"Performance", L"DespawnTimers", 1) != 0; // despawn timers once a second
    wheelsScope = iniInt(INI, L"Performance", L"ParkedWheels", 0);
    if (wheelsScope < 0 || wheelsScope > 2) wheelsScope = 0;
    wheelsCm = 100.0f * iniInt(INI, L"Performance", L"ParkedWheelsMeters", 150);
    sinkCm = (float)iniInt(INI, L"Performance", L"WheelsSinkCm", 10);
    leanFlags = leanFlagsIni = (wheelsScope ? LEAN_WHEELS : 0) |
                               (iniInt(INI, L"Performance", L"ParkedCars", 0) ? LEAN_ACTOR : 0) |
                               (iniInt(INI, L"Performance", L"FarCarsAsleep", 0) ? LEAN_FAR : 0) |
                               (unseenOn ? LEAN_UNSEEN : 0) | (animOn ? LEAN_ANIM : 0) | (ownMirOn ? LEAN_OWNMIR : 0);  // bench 2026-11-10: wheels +5.5%; own update +5.9%, far asleep +5.5%, both +6.2% (they overlap)
    if (leanWorld) CloseHandle(CreateThread(nullptr, 0, leanThread, nullptr, 0, nullptr));
    if (benchMode) MT_LOG("bench mode: governor and lean settings off; Ctrl+%s starts the bench", hotkeyName.c_str());
    if (minSp < 30) minSp = 30;
    // screen percentage first: the cheapest big GPU win under TSR
    for (int sp = 90; sp > minSp; sp -= 10) steps.push_back({L"r.ScreenPercentage", (float)sp});
    if (minSp < 100) steps.push_back({L"r.ScreenPercentage", (float)minSp});
    if (governor) {
        static const Step rest[] = {
            // no r.ViewDistanceScale steps (12-27): one use left it "set by console", so the View Distance menu did nothing for
            // the rest of the session (Cinematic kept High's 1.6 km of trees), and the frame is CPU-bound anyway
            // no shadow steps at all: shortened far shadows looked too buggy (12-17), the rest suspected of flicker (12-18)
            {L"foliage.DensityScale", 0.4f}, {L"grass.densityScale", 0.3f},
            {L"r.VolumetricFog.GridPixelSize", 16}, {L"r.SSR.Quality", 1}};
        steps.insert(steps.end(), std::begin(rest), std::end(rest));
    }
    for (auto& s : steps) knobs[s.key] = {};
    if (iniInt(INI, L"Performance", L"Lighting", 0)) {
        int gi = iniInt(INI, L"Performance", L"GI", 2);  // r.DynamicGlobalIlluminationMethod: 0 none, 1 Lumen, 2 screen space
        lean = {{L"r.DynamicGlobalIlluminationMethod", (float)gi}, {L"r.ReflectionMethod", 2}};   // shadows left to the game (12-18)
    }
    // Physics ([Performance] Physics, 1; an experiment, 2026-11-10): the game's DefaultEngine.ini sets the sleep
    // threshold to 0, so no parked car, trailer or cargo ever stops simulating, and runs the solver's island groups
    // serially. Off by default (2026-11-23): no gain measured (11-10), the threshold never takes, and parallel island
    // groups crashed the game in Chaos' Integrate ParallelFor a second after lean world came on -- the serial mode is
    // the game's on purpose.
    if (iniInt(INI, L"Performance", L"Physics", 0)) {
        lean.push_back({L"p.ChaosSolverCollisionDefaultLinearSleepThreshold", 1});  // cm/s, a physical material's own default
        lean.push_back({L"p.Chaos.Solver.IslandGroups.ParallelMode", 1});
    }
    hitchProfile = iniInt(INI, L"Performance", L"HitchProfile", 0) != 0;
    { std::wstring v = iniGet(INI, L"Performance", L"HitchMs"); if (!v.empty()) hitchMs = _wtof(v.c_str()); }
    { std::wstring v = iniGet(INI, L"Performance", L"ProfileFocus"); for (size_t a = 0; a < v.size();) {
        size_t b = v.find(L',', a); if (b == std::wstring::npos) b = v.size();
        uintptr_t o = wcstoull(v.substr(a, b - a).c_str(), nullptr, 16);
        if (o) hpFoci.push_back((uintptr_t)GetModuleHandleW(nullptr) + o);
        a = b + 1;
    } }
    if (hitchProfile) CloseHandle(CreateThread(nullptr, 0, hitchThread, nullptr, 0, nullptr));
    CloseHandle(CreateThread(nullptr, 0, run, nullptr, 0, nullptr));
    return 0;
}
}  // namespace perftown
