// Cargo already in place ([Performance] CargoPlaceSkip, 1) -- 2026-12-01.
//
// Loading a container (MotorTownPlayerController::ServerAcceptDelivery) makes its cargo space build the positions of ALL
// its cargo (exe+5a58a50) and call MulticastSetCargoLocations, whose implementation (exe+5a59cc0) then, for every cargo:
// teleports it (AActor::SetActorLocationAndRotation, exe+39c3390), runs a cargo update (exe+5639bc0) and switches its
// physics state off and on again (exe+5531f10 twice). So the 100th container re-places and rebuilds the 99 that are
// already there: the user's ship loading slows with every container (profile 12-01: ~66% of loading frames).
// The teleport call goes through a stub: a cargo whose transform already is the target (within 1 cm, same rotation)
// skips the teleport, the update and the physics rebuild -- the loop's own "nothing more to do" path (exe+5a5a72f).
// New or moved cargo is placed exactly as before.
#pragma once
#include <windows.h>
#include <cmath>
#include "../include/mt_plugin.hpp"

namespace cargoplace {
using namespace mt;

static uintptr_t fC2W;
static int oRoot = -1, oRet = -1, oC2W = 0;   // oC2W: 0 = not looked for yet, -1 = not found
static volatile long long g_placed, g_skipped, g_bad;

// true = the cargo's transform already is (loc, quat); may fault (callers wrap it)
static bool inPlace(uintptr_t cargo, const double* loc, const double* quat) {
        uintptr_t root = cargo && oRoot >= 0 ? get<uintptr_t>(cargo + oRoot) : 0;
        if (!root || !loc || !quat) return false;
        alignas(16) unsigned char p[0x80] = {0};
        const double *q, *t;
        if (oC2W > 0) {                                       // 12-01: read in place, no ProcessEvent per cargo
            q = (const double*)(root + oC2W); t = (const double*)(root + oC2W + 0x20);
        } else {
            api->process_event(root, fC2W, p);
            q = (const double*)(p + oRet);                    // FTransform: Rotation (quat) at 0, Translation at 0x20
            t = (const double*)(p + oRet + 0x20);
            if (oC2W == 0) {                                  // once: where the component keeps that transform (16-aligned, 0x60 bytes)
                oC2W = -1;
                for (int o = 0x80; o + 0x60 <= 0x400; o += 16)
                    if (!memcmp((const void*)(root + o), p + oRet, 0x60)) { oC2W = o; break; }
                MT_LOG("cargo place skip: ComponentToWorld at +0x%x%s", oC2W > 0 ? oC2W : 0, oC2W > 0 ? " (read in place from now on)" : " not found (ProcessEvent per cargo)");
            }
        }
        double dx = t[0] - loc[0], dy = t[1] - loc[1], dz = t[2] - loc[2];
        double dot = q[0] * quat[0] + q[1] * quat[1] + q[2] * quat[2] + q[3] * quat[3];
        return dx * dx + dy * dy + dz * dz < 1.0 && fabs(dot) > 0.99999;
}

// 1 = already in place (skip)
extern "C" int __fastcall mtCargoInPlace(uintptr_t cargo, const double* loc, const double* quat) {
    __try {
        if (inPlace(cargo, loc, quat)) { g_skipped++; return 1; }
    } __except (EXCEPTION_EXECUTE_HANDLER) { g_bad++; }
    g_placed++;
    return 0;
}

// 12-01, server side (the user: "just calculate the position for the new one"). Before the multicast, the cargo space's
// own loop (exe+5a58a50) does the same to every cargo: teleport (39c3390), then 554e5e0 (physics mode "loaded":
// 5531f10 1,3) and on a ship-type space also 554d360 (cargo update 5639bc0, physics off/on, AttachToActor to the
// space's owner). Profile 12-01 11:13: ~55% of a loading burst. A cargo already at its target AND attached went through
// exactly this when it was loaded, so it skips all three. Branch 1 (only 554e5e0) also needs the mode bytes it would set.
// shortcut: +599/+2fa/+608 (in SIG_SRV) and +4c4/+4c5 (byte-checked in 5531f10) are hardcoded; a game update that moves
// them makes the pattern or the byte check fail and this part stays off -- re-read 5a58a50's loop then.
static int oAttachParent = -1;
static volatile long long g_srvPlaced, g_srvSkipped;
extern "C" int __fastcall mtCargoSettled(uintptr_t cargo, const double* loc, const double* quat, uintptr_t space) {
    __try {
        uintptr_t root = get<uintptr_t>(cargo + oRoot);
        if (root && get<uintptr_t>(root + oAttachParent) && inPlace(cargo, loc, quat)) {
            bool onlyMode = !get<uint8_t>(space + 0x599) && !get<uint8_t>(cargo + 0x2fa) && !get<uintptr_t>(cargo + 0x608);
            if (!onlyMode || (get<uint8_t>(cargo + 0x4c4) == 1 && get<uint8_t>(cargo + 0x4c5) == 3)) { g_srvSkipped++; return 1; }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { g_bad++; }
    g_srvPlaced++;
    return 0;
}

static uint8_t* nearBlock(uintptr_t base) {
    for (uintptr_t p = (base & ~(uintptr_t)0xFFFF) - 0x10000; base - p < 0x70000000; p -= 0x10000)
        if (auto s = (uint8_t*)VirtualAlloc((void*)p, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)) return s;
    return nullptr;
}

// movsd [rsp+40h],xmm10; call SetActorLocationAndRotation; mov rcx,rsi; call <cargo update>; mov rax,[rsi+300h]; test rax,rax; je <next>
static const char* SIG = "F2 44 0F 11 54 24 40 E8 ?? ?? ?? ?? 48 8B CE E8 ?? ?? ?? ?? 48 8B 86 00 03 00 00 48 85 C0 74 ??";

// movsd [rbp-60h],xmm8; call SetActorLocationAndRotation; cmp byte [rdi+599h],0; jne; cmp byte [rbx+2FAh],0; jne;
// cmp qword [rbx+608h],0; jne; mov rcx,rbx; call 554e5e0; jmp <next cargo>   (the offsets the check reads are in it)
static const char* SIG_SRV = "F2 44 0F 11 45 A0 E8 ?? ?? ?? ?? 80 BF 99 05 00 00 00 75 1D 80 BB FA 02 00 00 00 75 14 48 83 BB 08 06 00 00 00 75 0A 48 8B CB E8 ?? ?? ?? ?? EB 10";
static void server(uint8_t* p) {
    uintptr_t cScene = api->find_object("Class", "SceneComponent", "/Script/Engine");
    oAttachParent = cScene ? off(cScene, "AttachParent") : -1;
    if (oAttachParent < 0) { MT_LOG("cargo place skip (server loop): AttachParent not found -- off"); return; }
    auto hits = find_sig(SIG_SRV);
    if (hits.size() != 1) { MT_LOG("cargo place skip (server loop): pattern matched %d times, not once -- off", (int)hits.size()); return; }
    uintptr_t h = hits[0], call = h + 6;
    int32_t rel; if (!rd(call + 1, &rel, 4)) return;
    uintptr_t orig = call + 5 + rel, next = h + 0x31 + 0x10;
    // the mode bytes (+4c4/+4c5) belong to 5531f10: 554e5e0 ends in "jmp 5531f10", which writes them at +2a / +3a
    if (!rd(h + 0x2a + 1, &rel, 4)) return;
    uintptr_t fMode = h + 0x2a + 5 + rel; uint8_t b[5];
    if (!rd(fMode + 0x32, b, 5) || b[0] != 0xE9) { MT_LOG("cargo place skip (server loop): mode function not as expected -- off"); return; }
    memcpy(&rel, b + 1, 4); uintptr_t f5531 = fMode + 0x32 + 5 + rel;
    static const uint8_t w1[] = {0x88, 0x91, 0xC4, 0x04, 0x00, 0x00}, w2[] = {0x44, 0x88, 0xB1, 0xC5, 0x04, 0x00, 0x00};
    uint8_t c1[6], c2[7];
    if (!rd(f5531 + 0x2a, c1, 6) || !rd(f5531 + 0x3a, c2, 7) || memcmp(c1, w1, 6) || memcmp(c2, w2, 7)) {
        MT_LOG("cargo place skip (server loop): physics mode fields moved -- off"); return;
    }
    uint8_t* s = p;
    auto put = [&](std::initializer_list<uint8_t> x) { for (uint8_t y : x) *p++ = y; };
    auto put64 = [&](uintptr_t v) { memcpy(p, &v, 8); p += 8; };
    put({0x51, 0x52, 0x41, 0x50, 0x41, 0x51});        // push rcx, rdx, r8, r9      (rsp = 8 mod 16)
    put({0x48, 0x83, 0xEC, 0x28});                    // sub rsp,28h
    put({0x4C, 0x8B, 0xCF});                          // mov r9, rdi   the cargo space
    put({0x48, 0xB8}); put64((uintptr_t)&mtCargoSettled);
    put({0xFF, 0xD0});                                // call rax
    put({0x48, 0x83, 0xC4, 0x28});                    // add rsp,28h
    put({0x41, 0x59, 0x41, 0x58, 0x5A, 0x59});        // pop r9, r8, rdx, rcx
    put({0x84, 0xC0});                                // test al,al
    put({0x75, 0x0C});                                // jnz skip
    put({0x48, 0xB8}); put64(orig);                   // mov rax, SetActorLocationAndRotation
    put({0xFF, 0xE0});                                // jmp rax
    put({0x48, 0x83, 0xC4, 0x08});                    // skip: add rsp,8   (drop the return address)
    put({0x48, 0xB8}); put64(next);                   // mov rax, the loop's next cargo
    put({0xFF, 0xE0});                                // jmp rax
    FlushInstructionCache(GetCurrentProcess(), s, p - s);
    uint8_t j[5] = {0xE8}; int32_t r = (int32_t)((intptr_t)s - (intptr_t)(call + 5)); memcpy(j + 1, &r, 4);
    if (!api->patch_bytes(call, j, 5)) { MT_LOG("cargo place skip (server loop): patch failed -- off"); return; }
    MT_LOG("cargo place skip (server loop): on (exe+%llx): cargo already loaded is not re-placed, re-moded or re-attached", (unsigned long long)(call - api->module_base()));
}

inline bool start() {
    if (api->size < offsetof(MtApi, module_base) + sizeof(void*) || !api->patch_bytes || !api->module_base) return false;
    uintptr_t cActor = api->find_object("Class", "Actor", "/Script/Engine");
    fC2W = api->find_object("Function", "K2_GetComponentToWorld", "SceneComponent");
    oRoot = cActor ? off(cActor, "RootComponent") : -1;
    oRet = fC2W ? off(fC2W, "ReturnValue") : -1;
    if (oRoot < 0 || oRet < 0) { MT_LOG("cargo place skip: engine parts not found -- off"); return false; }
    auto hits = find_sig(SIG);
    if (hits.size() != 1) { MT_LOG("cargo place skip: pattern matched %d times, not once -- off (a game update?)", (int)hits.size()); return false; }
    uintptr_t call = hits[0] + 7;
    int32_t rel; if (!rd(call + 1, &rel, 4)) return false;
    uintptr_t orig = call + 5 + rel;
    uintptr_t je = hits[0] + 30; int8_t r8; if (!rd(je + 1, &r8, 1)) return false;
    uintptr_t next = je + 2 + r8;
    uint8_t* s = nearBlock(api->module_base());
    if (!s) { MT_LOG("cargo place skip: no memory by the exe -- off"); return false; }
    uint8_t* p = s;
    auto put = [&](std::initializer_list<uint8_t> b) { for (uint8_t x : b) *p++ = x; };
    auto put64 = [&](uintptr_t v) { memcpy(p, &v, 8); p += 8; };
    // entry: [rsp] = return address, rsp = 8 mod 16; rcx = cargo, rdx = &location, r8 = &quat, r9 + stack args untouched
    put({0x51, 0x52, 0x41, 0x50, 0x41, 0x51});        // push rcx, rdx, r8, r9      (rsp = 8 mod 16)
    put({0x48, 0x83, 0xEC, 0x28});                    // sub rsp,28h                (rsp = 0 mod 16)
    put({0x48, 0xB8}); put64((uintptr_t)&mtCargoInPlace);
    put({0xFF, 0xD0});                                // call rax  (rcx, rdx, r8 as given)
    put({0x48, 0x83, 0xC4, 0x28});                    // add rsp,28h
    put({0x41, 0x59, 0x41, 0x58, 0x5A, 0x59});        // pop r9, r8, rdx, rcx
    put({0x84, 0xC0});                                // test al,al
    put({0x75, 0x0C});                                // jnz skip
    put({0x48, 0xB8}); put64(orig);                   // mov rax, SetActorLocationAndRotation
    put({0xFF, 0xE0});                                // jmp rax   (returns to the game's call site)
    // skip:
    put({0x48, 0x83, 0xC4, 0x08});                    // add rsp,8  (drop the return address)
    put({0x48, 0xB8}); put64(next);                   // mov rax, the loop's next-cargo path
    put({0xFF, 0xE0});                                // jmp rax
    FlushInstructionCache(GetCurrentProcess(), s, p - s);
    uint8_t j[5] = {0xE8}; int32_t r = (int32_t)((intptr_t)s - (intptr_t)(call + 5)); memcpy(j + 1, &r, 4);
    if (!api->patch_bytes(call, j, 5)) { MT_LOG("cargo place skip: patch failed -- off"); return false; }
    MT_LOG("cargo place skip: on (exe+%llx): cargo already in place is not re-placed when more is loaded", (unsigned long long)(call - api->module_base()));
    server(s + 0x200);
    return true;
}
inline void report() {
    if (g_placed || g_skipped) MT_LOG("cargo place skip: %lld placed, %lld already in place (skipped), %lld faults", g_placed, g_skipped, g_bad);
    if (g_srvPlaced || g_srvSkipped) MT_LOG("cargo place skip (server loop): %lld placed, %lld already loaded (skipped)", g_srvPlaced, g_srvSkipped);
    g_placed = g_skipped = g_srvPlaced = g_srvSkipped = 0;
}
}  // namespace cargoplace
