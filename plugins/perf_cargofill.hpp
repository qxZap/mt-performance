// Fill Up's fit check by time, not by tries ([Performance] CargoFillMs, 4; 0 = the game's own count) -- 2026-12-25.
//
// The menu asks every cargo space how many containers fit (exe+5f20610, a binary search per space) and stops for the
// frame after mh.delivery.fillLoadCountProbesPerFrame tries. A fixed count is wrong both ways: 60 froze a big ship when
// each try was dear, 20 made the menu wait when they are cheap. So a frame's share ends after CargoFillMs instead.
#pragma once
#include "perf_cargoplace.hpp"
namespace cargofill {
using namespace mt;
static LONGLONG g_budget, g_freq;
static volatile long long g_tries, g_ticks, g_frames;

// before each try; count = tries done this frame. True: go on next frame (the game's own way out of the loop).
static bool mtFillStop(int count) {
    static thread_local LONGLONG t0;
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    if (!count) { t0 = now.QuadPart; return false; }       // always at least one try a frame, so the check always ends
    if (now.QuadPart - t0 < g_budget) return false;
    g_tries += count; g_ticks += now.QuadPart - t0; g_frames++;
    return true;
}

// cmp [rdi+2Ch],r15d; jge out; movsxd rax,[rbx+10h]; test eax,eax
static const char* SIG = "44 39 7F 2C 0F 8D ?? ?? ?? ?? 48 63 43 10 85 C0";

inline bool start(int ms) {
    if (ms <= 0) return false;
    if (api->size < offsetof(MtApi, module_base) + sizeof(void*) || !api->patch_bytes || !api->module_base) return false;
    auto a = find_sig(SIG);
    if (a.size() != 1) { MT_LOG("cargo fill check: pattern matched %d times -- off (a game update?)", (int)a.size()); return false; }
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_freq = f.QuadPart; g_budget = g_freq * ms / 1000;
    uint8_t* s = cargoplace::nearBlock(api->module_base());
    if (!s) { MT_LOG("cargo fill check: no memory by the exe -- off"); return false; }
    const uintptr_t at = a[0], out = at + 10 + *(int32_t*)(at + 6);
    uint8_t* p = s;
    auto put = [&](std::initializer_list<uint8_t> x) { for (uint8_t y : x) *p++ = y; };
    auto put64 = [&](uintptr_t v) { memcpy(p, &v, 8); p += 8; };
    // inside the loop's own frame: rsp is aligned, its first 20h bytes are call space, no volatile register is live here
    put({0x8B, 0x4F, 0x2C});                               // mov ecx,[rdi+2Ch]
    put({0x48, 0xB8}); put64((uintptr_t)&mtFillStop);
    put({0xFF, 0xD0, 0x84, 0xC0});                         // call rax; test al,al
    put({0x49, 0xBA}); put64(at + 10);                     // mov r10,back
    put({0x74, 0x0A});                                     // je +10
    put({0x49, 0xBA}); put64(out);                         // mov r10,out
    put({0x41, 0xFF, 0xE2});                               // jmp r10
    FlushInstructionCache(GetCurrentProcess(), s, p - s);
    uint8_t j[10]; memset(j, 0x90, sizeof j); j[0] = 0xE9;
    int32_t r = (int32_t)((intptr_t)s - (intptr_t)(at + 5)); memcpy(j + 1, &r, 4);
    if (!api->patch_bytes(at, j, sizeof j)) { MT_LOG("cargo fill check: patch failed -- off"); return false; }
    MT_LOG("cargo fill check: on (exe+%llx): %d ms a frame", (unsigned long long)(at - api->module_base()), ms);
    return true;
}
// full frames only: the last, unfinished share of a check is not counted
inline void report() {
    if (g_frames) MT_LOG("cargo fill check: %lld frames, %.0f tries each, %.3f ms a try", g_frames, (double)g_tries / g_frames, 1000.0 * g_ticks / g_freq / g_tries);
    g_tries = g_ticks = g_frames = 0;
}
}  // namespace cargofill
