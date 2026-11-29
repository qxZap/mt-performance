// Minimap icon update at half rate ([Performance] MinimapHalfRate) -- 2026-11-29.
//
// The minimap's per-icon update (exe+5986080, 2026-11-16 exe: for each icon entry, 0x1d0 bytes, count this+0x398, a
// per-type position update; ~2.7% of the game thread in the city) is called every frame and its return value is
// unused by both callers. An entry stub returns at once every second call, so the icons move at half the frame rate
// (~50 Hz at 100 fps). In-session A/B (minitick_ab.cpp, 10 pairs, ABBA): 100.0 vs 98.2 fps. Pattern-found, all or
// nothing.
#pragma once
#include <windows.h>
#include <initializer_list>
#include "../include/mt_plugin.hpp"

namespace minitick {
using namespace mt;

static const char* SIG = "40 55 53 57 41 55 41 56 48 8D 6C 24 C0 48 81 EC 40 01 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 45 20 48 8B F9 48 89 4C 24 78 E8";

static uint8_t* nearBlock(uintptr_t base) {
    for (uintptr_t p = (base & ~(uintptr_t)0xFFFF) - 0x10000; base - p < 0x70000000; p -= 0x10000)
        if (auto s = (uint8_t*)VirtualAlloc((void*)p, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)) return s;
    return nullptr;
}

inline void start() {
    if (api->size < offsetof(MtApi, module_base) + sizeof(void*) || !api->patch_bytes || !api->module_base) return;
    auto hits = find_sig(SIG);
    if (hits.size() != 1) { MT_LOG("minimap half rate: pattern matched %d times -- off", (int)hits.size()); return; }
    uintptr_t at = hits[0];
    uint8_t* blk = nearBlock(api->module_base());
    if (!blk) { MT_LOG("minimap half rate: no code block -- off"); return; }
    volatile uint8_t* tog = blk;
    uint8_t* c = blk + 64; uint8_t* p = c;
    auto put = [&](std::initializer_list<uint8_t> b) { for (uint8_t x : b) *p++ = x; };
    put({0x80, 0x35}); { int32_t r = (int32_t)((intptr_t)tog - (intptr_t)(p + 5)); memcpy(p, &r, 4); p += 4; } put({0x01});  // xor byte [tog],1
    put({0x75, 0x01});                                       // jnz: tog went 0 -> 1, run this call
    put({0xC3});                                             // tog went 1 -> 0: skip this call
    put({0x40, 0x55, 0x53, 0x57, 0x41, 0x55, 0x41, 0x56});   // the original's pushes
    put({0xFF, 0x25, 0, 0, 0, 0}); uintptr_t back = at + 8; memcpy(p, &back, 8); p += 8;
    FlushInstructionCache(GetCurrentProcess(), c, p - c);
    uint8_t j[8] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
    int32_t r = (int32_t)((intptr_t)c - (intptr_t)(at + 5)); memcpy(j + 1, &r, 4);
    if (api->patch_bytes(at, j, 8)) MT_LOG("minimap half rate: on (exe+%llx)", (unsigned long long)(at - api->module_base()));
    else MT_LOG("minimap half rate: patch failed -- off");
}
}  // namespace minitick
