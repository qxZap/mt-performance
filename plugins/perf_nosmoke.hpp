// No idle smoke, at the source ([Performance] NoIdleSmoke, 1) -- 2026-12-01.
//
// Tire smoke is spawned by one function (exe+57681c0 in the 2026-11-30 exe), called twice from the wheel tick: it scales
// the slip, and when it is over a threshold (comiss xmm10, ...; jb skip) it asks the object for its world, takes the FX
// asset (GameInstance+0x258 -> +0x7d0) and spawns FX.TireSmokeParticle with SpawnEmitterAtLocation. Found with a
// hardware breakpoint on the FX fields (fx_watch.cpp) and a scan for +0x7d0 -> +0x98.
// The jb is routed through a stub: a vehicle nobody drives (no Controller, no PlayerState: parked, strapped on a deck or
// trailer, on the ferry, towed) takes the game's own "no smoke" branch. AI traffic and players smoke as before.
// The 11-30 hiding pass (perf_smoke.hpp) is the fallback when the pattern does not match once.
#pragma once
#include <windows.h>
#include <unordered_map>
#include "../include/mt_plugin.hpp"

namespace nosmoke {
using namespace mt;

static uintptr_t cVeh;
static int oCtl = -1, oPS = -1;
static std::unordered_map<uintptr_t, char> isVeh;   // class -> is an MTVehicle (game thread only)
static volatile long long g_asked, g_skipped, g_bad;

extern "C" int __fastcall mtSmokeAllowed(uintptr_t obj) {
    g_asked++;
    __try {
        uintptr_t v = obj;
        for (int h = 0; h < 4 && v; h++) {
            uintptr_t c = classOf(v);
            auto k = isVeh.find(c);
            if (k == isVeh.end()) k = isVeh.emplace(c, api->is_a(c, cVeh) ? 1 : 0).first;
            if (k->second) {
                bool driven = get<uintptr_t>(v + oCtl) || (oPS >= 0 && get<uintptr_t>(v + oPS));
                if (!driven) { g_skipped++; return 0; }
                return 1;
            }
            v = outerOf(v);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { g_bad++; }
    return 1;
}

static uint8_t* nearBlock(uintptr_t base) {
    for (uintptr_t p = (base & ~(uintptr_t)0xFFFF) - 0x10000; base - p < 0x70000000; p -= 0x10000)
        if (auto s = (uint8_t*)VirtualAlloc((void*)p, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)) return s;
    return nullptr;
}

// comiss xmm10,[rip+x]; jb skip; mov rcx,rdi; call <get>; test rax,rax; je ...; mov rcx,[rax+9C8h] -- 0.7.21 (exe+5d42bcb;
// up to 0.7.20 the call was a virtual one, [rax+198h]). Same stack frame and saved rsi as before.
static const char* SIG = "44 0F 2F 15 ?? ?? ?? ?? 0F 82 ?? ?? ?? ?? 48 8B CF E8 ?? ?? ?? ?? 48 85 C0 0F 84 ?? ?? ?? ?? 48 8B 88 C8 09 00 00";

// 12-01, second site: the ferry smoke kept coming. MTVehicle::Tick (exe+5afd760, rbx = the vehicle) calls the surface
// particle spawner (exe+57684c0: FX.WheelSurfaceParticles, +0x200, by the wheel's surface -- asphalt/metal give
// P_TireSmoke) once per wheel on surfaces 1/2/7/10/11. That call goes through a stub: a vehicle nobody drives skips it
// (no surface smoke or dust at all); anyone else calls the original with the arguments untouched.
static const char* SIG2 = "4C 8D 8F 68 02 00 00 E8 ?? ?? ?? ?? 48 81 C7 F0 04 00 00 48 3B FE";
static volatile long long g_wheelSkipped;
extern "C" int __fastcall mtSurfaceAllowed(uintptr_t veh) {
    int ok = mtSmokeAllowed(veh);
    if (!ok) g_wheelSkipped++;
    return ok;
}
static void surface(uint8_t* p) {   // p: free space in the stub block
    auto hits = find_sig(SIG2);
    if (hits.size() != 1) { MT_LOG("no idle smoke (surface): pattern matched %d times, not once -- off", (int)hits.size()); return; }
    uintptr_t call = hits[0] + 7;
    int32_t rel; if (!rd(call + 1, &rel, 4)) return;
    uintptr_t orig = call + 5 + rel;
    uint8_t* s = p;
    auto put = [&](std::initializer_list<uint8_t> b) { for (uint8_t x : b) *p++ = x; };
    auto put64 = [&](uintptr_t v) { memcpy(p, &v, 8); p += 8; };
    // entry: rsp = 8 mod 16, args rcx, xmm1, r8, r9, stack (untouched)
    put({0x51, 0x52, 0x41, 0x50, 0x41, 0x51});        // push rcx, rdx, r8, r9      (rsp = 8 mod 16)
    put({0x48, 0x83, 0xEC, 0x48});                    // sub rsp,48h                (rsp = 0 mod 16)
    put({0x0F, 0x11, 0x4C, 0x24, 0x20});              // movups [rsp+20h], xmm1
    put({0x48, 0x8B, 0xCB});                          // mov rcx, rbx               the vehicle
    put({0x48, 0xB8}); put64((uintptr_t)&mtSurfaceAllowed);
    put({0xFF, 0xD0});                                // call rax
    put({0x0F, 0x10, 0x4C, 0x24, 0x20});              // movups xmm1, [rsp+20h]
    put({0x48, 0x83, 0xC4, 0x48});                    // add rsp,48h
    put({0x41, 0x59, 0x41, 0x58, 0x5A, 0x59});        // pop r9, r8, rdx, rcx
    put({0x84, 0xC0});                                // test al,al
    put({0x74, 0x05});                                // jz +5 -> ret
    put({0xE9}); { int32_t r = (int32_t)((intptr_t)orig - (intptr_t)(p + 4)); memcpy(p, &r, 4); p += 4; }   // jmp original
    put({0xC3});                                      // ret (skipped)
    FlushInstructionCache(GetCurrentProcess(), s, p - s);
    uint8_t j[5] = {0xE8}; int32_t r = (int32_t)((intptr_t)s - (intptr_t)(call + 5)); memcpy(j + 1, &r, 4);
    if (!api->patch_bytes(call, j, 5)) { MT_LOG("no idle smoke (surface): patch failed -- off"); return; }
    MT_LOG("no idle smoke (surface): on (exe+%llx): no surface smoke/dust from vehicles nobody drives", (unsigned long long)(call - api->module_base()));
}

// true when the source fix is in
inline bool start() {
    if (api->size < offsetof(MtApi, module_base) + sizeof(void*) || !api->patch_bytes || !api->module_base) return false;
    cVeh = api->find_object("Class", "MTVehicle", "/Script/MotorTown");
    uintptr_t cPawn = api->find_object("Class", "Pawn", "/Script/Engine");
    oCtl = cPawn ? off(cPawn, "Controller") : -1; oPS = cPawn ? off(cPawn, "PlayerState") : -1;
    if (!cVeh || oCtl < 0) { MT_LOG("no idle smoke (source): classes not found -- off"); return false; }
    auto hits = find_sig(SIG);
    if (hits.size() != 1) { MT_LOG("no idle smoke (source): pattern matched %d times, not once -- the hiding pass instead", (int)hits.size()); return false; }
    uintptr_t at = hits[0] + 8;                       // the jb (6 bytes) + mov rcx,rdi (3) + the call (5) = 14 bytes moved
    int32_t rel; if (!rd(at + 2, &rel, 4)) return false;
    int32_t getRel; if (!rd(at + 10, &getRel, 4)) return false;
    uintptr_t skip = at + 6 + rel, back = at + 14, getter = back + getRel;
    uint8_t* s = nearBlock(api->module_base());
    if (!s) { MT_LOG("no idle smoke (source): no memory by the exe -- off"); return false; }
    uint8_t* p = s;
    auto put = [&](std::initializer_list<uint8_t> b) { for (uint8_t x : b) *p++ = x; };
    auto put64 = [&](uintptr_t v) { memcpy(p, &v, 8); p += 8; };
    auto rel32 = [&](uintptr_t target) { int32_t r = (int32_t)((intptr_t)target - (intptr_t)(p + 4)); memcpy(p, &r, 4); p += 4; };
    put({0x0F, 0x82}); rel32(skip);                   // jb skip          (the game's own test, flags untouched)
    put({0x48, 0x83, 0xEC, 0x20});                    // sub rsp,20h      (rsp is 16-aligned in this function)
    // 12-01: rdi is not a UObject (fx_watch2: class "None"); the wheel component is the caller's rsi, saved by this
    // function's prologue at [entry rsp+20h] = [rsp+108h] here (push rdi; sub rsp,0E0h), +20h for our own sub
    put({0x48, 0x8B, 0x8C, 0x24, 0x28, 0x01, 0x00, 0x00});   // mov rcx,[rsp+128h]   the wheel component (its outer is the car)
    put({0x48, 0xB8}); put64((uintptr_t)&mtSmokeAllowed);
    put({0xFF, 0xD0});                                // call rax
    put({0x48, 0x83, 0xC4, 0x20});                    // add rsp,20h
    put({0x84, 0xC0});                                // test al,al
    put({0x0F, 0x84}); rel32(skip);                   // jz skip
    put({0x48, 0x8B, 0xCF, 0xE8}); rel32(getter);     // the moved call
    put({0xE9}); rel32(back);                         // jmp back (test rax,rax)
    FlushInstructionCache(GetCurrentProcess(), s, p - s);
    uint8_t j[14]; memset(j, 0x90, sizeof j);
    j[0] = 0xE9; int32_t r = (int32_t)((intptr_t)s - (intptr_t)(at + 5)); memcpy(j + 1, &r, 4);
    if (!api->patch_bytes(at, j, sizeof j)) { MT_LOG("no idle smoke (source): patch failed -- off"); return false; }
    MT_LOG("no idle smoke (source): on (exe+%llx): vehicles nobody drives spawn no tire smoke", (unsigned long long)(at - api->module_base()));
    surface(s + 0x200);
    return true;
}
inline void report() { MT_LOG("no idle smoke (source): %lld asked, %lld skipped (nobody driving; %lld of them wheel surface calls), %lld faults", g_asked, g_skipped, g_wheelSkipped, g_bad); }
}  // namespace nosmoke
