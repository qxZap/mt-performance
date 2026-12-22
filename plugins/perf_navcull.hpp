// Minimap road cull ([Performance] MinimapRoadCull, 1) -- 2026-11-28.
//
// The minimap's navigation paint (exe+597f540, 2026-11-16 exe) draws the roads: every frame it walks
// MotorTownGameState.Roads (632 MotorTownRoad), asks each road's spline for its point count (exe+3c37530) and evaluates
// every segment (exe+59ad400 -> exe+3cc2dc0) -- ~2.7% of the game thread, for a view ~200 m across on a 20 km map.
// The count call is routed through a stub: a road whose own SplineBounds (an FBox, world space) lies wholly outside the
// minimap's view gets 0 points, which is the engine's own path for an empty road. The view: origin = widget+0x4a0,
// size = the paint's local size (caller rbp+0x50) over its scale (caller rsp+0x68) -- the rectangle the paint's own
// segment test uses -- widened by 21% of its size (a minimap that turns with the car shows its corners) and 20 m plus
// the road's draw width. Nav cull probe 11-28: 606 of 623 roads skipped a frame, 0 faults, the minimap identical in
// screenshots; two A/B sessions +2.8% / +4.3% fps. Pattern-found, all or nothing.
#pragma once
#include <windows.h>
#include "../include/mt_plugin.hpp"

namespace navcull {
using namespace mt;

typedef int(__fastcall* CountFn)(uintptr_t spline);
static CountFn g_orig;
static int oBounds = -1, oWidth = -1;
static long long g_seen, g_culled, g_bad;

extern "C" int __fastcall mtNavCull(int n, uintptr_t road, uintptr_t crsp, uintptr_t crbp) {
    g_seen++;
    if (n <= 0 || oBounds < 0) return n;
    __try {
        uintptr_t widget = *(uintptr_t*)(crbp - 0x78);  // 0.7.21 (was rsp+70h, now the road iterator)
        double ox = *(double*)(widget + 0x4a0), oy = *(double*)(widget + 0x4a8);
        float scale = *(float*)(crsp + 0x68);
        double sx = *(double*)(crbp + 0x50), sy = *(double*)(crbp + 0x58);
        if (!(scale > 1e-9f) || !(sx > 0) || !(sy > 0)) return n;
        double w = sx / scale, h = sy / scale;
        if (!*(uint8_t*)(road + oBounds + 48)) return n;             // FBox.IsValid
        const double* b = (const double*)(road + oBounds);          // Min xyz, Max xyz
        double m = 0.21 * (w > h ? w : h) + 2000 + (oWidth >= 0 ? *(float*)(road + oWidth) : 0);
        if (b[3] + m < ox || b[0] - m > ox + w || b[4] + m < oy || b[1] - m > oy + h) { g_culled++; return 0; }
    } __except (EXCEPTION_EXECUTE_HANDLER) { g_bad++; }
    return n;
}

static uint8_t* nearBlock(uintptr_t base) {
    for (uintptr_t p = (base & ~(uintptr_t)0xFFFF) - 0x10000; base - p < 0x70000000; p -= 0x10000)
        if (auto s = (uint8_t*)VirtualAlloc((void*)p, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)) return s;
    return nullptr;
}

// mov byte [rsp+60h],0; mov rcx,r14; call <point count>; mov r13d,eax; test rdi,rdi; je ...
static const char* SIG = "C6 44 24 60 00 49 8B CE E8 ?? ?? ?? ?? 44 8B E8 48 85 FF 0F 84 ?? ?? ?? ??";
// the segment test after the loop: mov r13,[rbp-78h] (the widget); movsd xmm6,[rdi+10h]; movsd xmm7,[rdi+18h];
// movsxd rbx,[rsp+58h]; movss xmm0,[rsp+68h] (the scale); subsd xmm6,[r13+4A0h] -- the frame slots mtNavCull reads
static const char* FRAME = "4C 8B 6D 88 F2 0F 10 77 10 F2 0F 10 7F 18 48 63 5C 24 58 F3 0F 10 44 24 68 F2 41 0F 5C B5 A0 04 00 00";

inline void start() {
    if (api->size < offsetof(MtApi, module_base) + sizeof(void*) || !api->patch_bytes || !api->module_base) return;
    uintptr_t cRoad = api->find_object("Class", "MotorTownRoad", "/Script/MotorTown");
    oBounds = cRoad ? off(cRoad, "SplineBounds") : -1; oWidth = cRoad ? off(cRoad, "MapDrawWidth") : -1;
    if (oBounds < 0) { MT_LOG("minimap road cull: MotorTownRoad.SplineBounds not found -- off"); return; }
    auto hits = find_sig(SIG);
    if (hits.size() != 1) { MT_LOG("minimap road cull: pattern matched %d times, not once -- off (a game update?)", (int)hits.size()); return; }
    if (find_sig(FRAME).size() != 1) { MT_LOG("minimap road cull: the paint's frame changed -- off"); return; }
    uintptr_t call = hits[0] + 8;
    int32_t rel; if (!rd(call + 1, &rel, 4)) return;
    g_orig = (CountFn)(call + 5 + rel);
    uint8_t* s = nearBlock(api->module_base());
    if (!s) { MT_LOG("minimap road cull: no memory by the exe -- off"); return; }
    uint8_t* p = s;
    auto put = [&](std::initializer_list<uint8_t> b) { for (uint8_t x : b) *p++ = x; };
    auto put64 = [&](uintptr_t v) { memcpy(p, &v, 8); p += 8; };
    put({0x48, 0x83, 0xEC, 0x28});                          // sub rsp,28h
    put({0x48, 0xB8}); put64((uintptr_t)g_orig);             // mov rax, the original count
    put({0xFF, 0xD0});                                       // call rax (rcx = the spline, untouched)
    put({0x8B, 0xC8});                                       // mov ecx, eax
    put({0x48, 0x8B, 0xD3});                                 // mov rdx, rbx      the road
    put({0x4C, 0x8D, 0x44, 0x24, 0x30});                     // lea r8, [rsp+30h] the paint's rsp
    put({0x4C, 0x8B, 0xCD});                                 // mov r9, rbp       the paint's rbp
    put({0x48, 0xB8}); put64((uintptr_t)&mtNavCull);         // mov rax, mtNavCull
    put({0xFF, 0xD0});                                       // call rax
    put({0x48, 0x83, 0xC4, 0x28});                           // add rsp,28h
    put({0xC3});                                             // ret
    FlushInstructionCache(GetCurrentProcess(), s, p - s);
    uint8_t j[5] = {0xE8}; int32_t r = (int32_t)((intptr_t)s - (intptr_t)(call + 5)); memcpy(j + 1, &r, 4);
    if (!api->patch_bytes(call, j, 5)) { MT_LOG("minimap road cull: patch failed -- off"); return; }
    MT_LOG("minimap road cull: on (exe+%llx)", (unsigned long long)(call - api->module_base()));
}
// One line a minute while the plugin logs: how many roads the minimap drew and skipped.
inline void report() {
    static long long s0, c0;
    if (g_seen > s0) MT_LOG("minimap road cull: %lld roads asked, %lld skipped in the last minute, %lld faults", g_seen - s0, g_culled - c0, g_bad);
    s0 = g_seen; c0 = g_culled;
}
}  // namespace navcull
