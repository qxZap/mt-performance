// No smoke from vehicles nobody drives ([Performance] NoIdleSmoke, 2026-11-30).
//
// Tire smoke is P_TireSmoke spawned loose at the wheel (from DataAsset/FX, owner WorldSettings, no attach parent) every
// time a wheel slips -- and wheels of a car standing on a moving ferry deck, strapped on a trailer or being towed slip
// all the time: the smoke probe saw 850-1150 of these components alive. They are pooled and reused, so:
//  - every 1 s (own thread): the list of P_TireSmoke components, and the wheels of vehicles within 100 m of the player
//    with whether someone drives them (a controller or a player state);
//  - ~50 times a second (game thread): each ACTIVE one (UActorComponent.bIsActive, a bit, read directly) is matched to
//    any idle vehicle's wheel within 2 m: then it is hidden and deactivated. A hidden one stays hidden in the pool and is
//    shown again (within ~20 ms) the next time it is used away from idle wheels, so normal smoke is never lost.
// Visual only: the cars themselves are not touched.
#pragma once
#include <windows.h>
#include <cmath>
#include <map>
#include <mutex>
#include <set>
#include <vector>
#include "../include/mt_plugin.hpp"

namespace idlesmoke {
using namespace mt;

struct W { double x, y, z; bool driven; };
static std::mutex lk;
static std::vector<uintptr_t> fx;        // P_TireSmoke components (pool included)
static std::vector<uintptr_t> wheels;    // wheel components near the player
static std::vector<bool> wheelDriven;
static std::set<uintptr_t> hidden;
static uintptr_t fLocC, fVis, fDeact, fActLoc;
static int oLocC = -1, oVisNew = -1, oActive = -1, oActLoc = -1;
static volatile LONG busy;
static int killed, shown;

static bool locC(uintptr_t c, double o[3]) {
    unsigned char p[32] = {0};
    api->process_event(c, fLocC, p);
    memcpy(o, p + oLocC, 24);
    return true;
}
static void vis(uintptr_t c, bool on) { unsigned char p[16] = {0}; p[oVisNew] = on; api->process_event(c, fVis, p); }

static LONGLONG spentQpc;   // game-thread time in pass + refresh, logged per minute
static void pass(void*) {
    LARGE_INTEGER t0; QueryPerformanceCounter(&t0);
    std::vector<uintptr_t> f, wh; std::vector<bool> dr;
    { std::lock_guard<std::mutex> g(lk); f = fx; wh = wheels; dr = wheelDriven; }
    // an idle one stays as it is: shown-on-finish made every reuse at an idle wheel flash for a frame (11-30, ~3000 a
    // minute on the ferry). On its next use it is shown within a pass if it is not at an idle vehicle's wheel.
    std::vector<uintptr_t> act;
    for (uintptr_t c : f) if (get<uint8_t>(c + oActive) & 8) act.push_back(c);
    // 11-30: the wheels were looked up (a ProcessEvent each) 50 times a second whether or not anything smoked; now only
    // when a puff is active, and only idle vehicles' wheels (a driven one never decides anything)
    std::vector<W> w;
    if (!act.empty())
        for (size_t i = 0; i < wh.size(); i++) { if (dr[i]) continue; double l[3]; if (locC(wh[i], l)) w.push_back({l[0], l[1], l[2], false}); }
    for (uintptr_t c : act) {
        bool hid = hidden.count(c) != 0;
        double l[3]; locC(c, l);
        // any idle vehicle's wheel within 2 m: on a ferry the driven ferry/car can be nearer than the idle car's wheel (11-30)
        bool kill = false;
        for (size_t i = 0; i < w.size() && !kill; i++) {
            if (w[i].driven) continue;
            double dx = w[i].x - l[0], dy = w[i].y - l[1], dz = w[i].z - l[2];
            kill = dx * dx + dy * dy + dz * dz < 200.0 * 200.0;
        }
        if (kill && !hid) { vis(c, false); unsigned char p[8] = {0}; api->process_event(c, fDeact, p); hidden.insert(c); killed++; }
        else if (!kill && hid) { vis(c, true); hidden.erase(c); shown++; }
    }
    LARGE_INTEGER t1; QueryPerformanceCounter(&t1); spentQpc += t1.QuadPart - t0.QuadPart;
    InterlockedExchange(&busy, 0);
}

// lean world's vehicle list: (vehicle, its wheel components), and the player's location (game thread); from performance.cpp
using VehWheels = std::vector<std::pair<uintptr_t, std::vector<uintptr_t>>>;
static VehWheels (*vehicles)();
static bool (*playerAt)(double out[3]);
static VehWheels cand;            // all vehicles, refreshed every 2 s on the thread
static int oCtlV = -1, oPSV = -1, oRoot = -1, oAttach = -1, oRelLoc = -1;
static void refresh(void*) {      // game thread, every second: keep the wheels of vehicles within 100 m of the player
    LARGE_INTEGER t0; QueryPerformanceCounter(&t0);
    VehWheels c; { std::lock_guard<std::mutex> g(lk); c = cand; }
    std::vector<uintptr_t> wh; std::vector<bool> dr; double me[3];
    if (playerAt && playerAt(me))
        for (auto& [v, ws] : c) {
            // 11-30: a ProcessEvent per vehicle (~530) was ~10 ms a second; a root attached to nothing has its world
            // location as its relative one, read directly. Attached (on a trailer, say): ask the game.
            unsigned char p[32] = {0};
            double* a = (double*)(p + oActLoc);
            uintptr_t root = oRoot >= 0 ? get<uintptr_t>(v + oRoot) : 0;
            if (root && oAttach >= 0 && oRelLoc >= 0 && !get<uintptr_t>(root + oAttach)) a = (double*)(root + oRelLoc);
            else api->process_event(v, fActLoc, p);
            double dx = a[0] - me[0], dy = a[1] - me[1];
            if (dx * dx + dy * dy > 10000.0 * 10000.0) continue;
            bool driven = get<uintptr_t>(v + oCtlV) || (oPSV >= 0 && get<uintptr_t>(v + oPSV));
            for (uintptr_t w : ws) { wh.push_back(w); dr.push_back(driven); }
        }
    { std::lock_guard<std::mutex> g(lk); wheels.swap(wh); wheelDriven.swap(dr); }
    LARGE_INTEGER t1; QueryPerformanceCounter(&t1); spentQpc += t1.QuadPart - t0.QuadPart;
    InterlockedExchange(&busy, 0);
}

static DWORD WINAPI thread(LPVOID) {
    if (!api->wait_engine(INFINITE)) return 0;
    while (!api->game_thread_ready()) Sleep(2000);
    uintptr_t cPSC = api->find_object("Class", "ParticleSystemComponent", "/Script/Engine");
    uintptr_t cAC = api->find_object("Class", "ActorComponent", "/Script/Engine");
    uintptr_t cPawn = api->find_object("Class", "Pawn", "/Script/Engine");
    fLocC = api->find_object("Function", "K2_GetComponentLocation", "SceneComponent");
    fVis = api->find_object("Function", "SetVisibility", "SceneComponent");
    fDeact = api->find_object("Function", "Deactivate", "ActorComponent");
    fActLoc = api->find_object("Function", "K2_GetActorLocation", "Actor");
    int oTpl = cPSC ? off(cPSC, "Template") : -1, oCtl = cPawn ? off(cPawn, "Controller") : -1, oPS = cPawn ? off(cPawn, "PlayerState") : -1;
    oActive = cAC ? off(cAC, "bIsActive") : -1;
    if (!cPSC || !fLocC || !fVis || !fDeact || !fActLoc || oTpl < 0 || oActive < 0 || oCtl < 0) { MT_LOG("no idle smoke: engine parts not found -- off"); return 0; }
    oCtlV = oCtl; oPSV = oPS;
    {
        uintptr_t cActor = api->find_object("Class", "Actor", "/Script/Engine"), cScene = api->find_object("Class", "SceneComponent", "/Script/Engine");
        if (cActor) oRoot = off(cActor, "RootComponent");
        if (cScene) { oAttach = off(cScene, "AttachParent"); oRelLoc = off(cScene, "RelativeLocation"); }
    }
    oLocC = off(fLocC, "ReturnValue"); oVisNew = off(fVis, "bNewVisibility"); oActLoc = off(fActLoc, "ReturnValue");
    MT_LOG("no idle smoke: on (tire smoke at the wheels of vehicles nobody drives is hidden)");
    std::map<uintptr_t, int> isPSC;
    uintptr_t tireTpl = 0;
    DWORD lastScan = 0, lastLog = GetTickCount();
    for (;;) {
        if (api->stopping()) return 0;
        Sleep(20);   // ~50 passes a second: a new puff is hidden within a frame or two (11-30: 5 Hz left visible puffs)
        if (GetTickCount() - lastScan > 1000) {   // the pool grows while smoking (32 -> 724): pick new ones up within a second
            lastScan = GetTickCount();
            std::vector<uintptr_t> f;
            for (int i = 0, n = api->num_objects(); i < n; i++) {
                uintptr_t o = api->object(i);
                if (!o || isCDO(o)) continue;
                uintptr_t c = classOf(o);
                auto k = isPSC.find(c);
                if (k == isPSC.end()) k = isPSC.emplace(c, api->is_a(c, cPSC) ? 1 : 0).first;
                if (!k->second) continue;
                uintptr_t t = get<uintptr_t>(o + oTpl);
                if (!t) continue;
                if (!tireTpl && objName(t) == "P_TireSmoke") tireTpl = t;
                if (t == tireTpl) f.push_back(o);
            }
            VehWheels c = vehicles ? vehicles() : VehWheels{};
            { std::lock_guard<std::mutex> g(lk); fx.swap(f); cand.swap(c); }
            while (busy) Sleep(5);
            InterlockedExchange(&busy, 1);
            if (!api->run_on_game_thread(refresh, nullptr)) InterlockedExchange(&busy, 0);
            continue;
        }
        if (!busy && !fx.empty() && !wheels.empty()) { InterlockedExchange(&busy, 1); if (!api->run_on_game_thread(pass, nullptr)) InterlockedExchange(&busy, 0); }
        if (GetTickCount() - lastLog > 60000) {
            lastLog = GetTickCount();
            LARGE_INTEGER hz; QueryPerformanceFrequency(&hz);
            MT_LOG("no idle smoke: %zu tire smoke components, %zu wheels; %d hidden, %d shown again in the last minute; %.0f ms of game thread",
                   fx.size(), wheels.size(), killed, shown, 1000.0 * spentQpc / hz.QuadPart);
            killed = shown = 0; spentQpc = 0;
        }
    }
}
inline void start() { CloseHandle(CreateThread(nullptr, 0, thread, nullptr, 0, nullptr)); }
}  // namespace idlesmoke
