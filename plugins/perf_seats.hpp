// Vehicle seat check without allocations ([Performance] SeatCheck) -- 2026-11-29.
//
// Every vehicle, parked ones too, runs exe+5af28a0 (2026-11-16 exe) each frame: for seat kinds 1, 5 and 4 in turn it
// copies the car's seats of that kind (0.7.21: vehicle+0x8e8, count +0x8f0, kind seat+0x29c) into a heap TArray, looks for one
// with an occupant (seat+0x318) and frees the array. Any occupant zeroes the car's idle timer (+0x328c), else the
// frame's time is added to it; the rest of the function reads only that. ~1.5% of the frame in the city (sampler).
// The stub answers the same question in one pass with no allocation and rejoins the function at the two places the
// original loop leaves to, so the result is identical. Pattern-found over the whole loop (calls wildcarded): any
// change to it in an update and this stays off.
#pragma once
#include <windows.h>
#include <vector>
#include "../include/mt_plugin.hpp"

namespace seats {
using namespace mt;

// 5af28be..5af29c0: lea r12,[rbp-50h]; movaps xmm6,xmm1; seat kinds {1,5,4}; the three passes; occupied: timer = 0 /
// empty: timer += dt.
static const char* SIG =
    "4C 8D 65 B0 0F 28 F1 66 C7 45 B0 01 05 48 8B F1 C6 45 B2 04 41 B7 01 48 8B 9E E8 08 00 00 45 33 C0 48 63 86 F0 08 "
    "00 00 33 FF 33 C9 4C 89 45 B8 48 89 7D C0 4C 8D 34 C3 49 3B DE 74 4C 0F 1F 44 00 00 48 8B 03 48 85 C0 74 36 44 38 "
    "B8 9C 02 00 00 75 2D 8D 47 01 89 45 C0 3B C1 76 0F 8B D7 48 8D 4D B8 E8 ?? ?? ?? ?? 4C 8B 45 B8 48 8B 03 48 63 CF "
    "49 89 04 C8 8B 4D C4 8B 7D C0 4C 8B 45 B8 48 83 C3 08 49 3B DE 75 B9 48 63 C7 49 8B D0 49 8D 0C C0 4C 3B C1 74 1B "
    "48 8B 02 48 85 C0 74 0A 48 83 B8 18 03 00 00 00 75 2C 48 83 C2 08 48 3B D1 75 E5 4D 85 C0 74 08 49 8B C8 E8 ?? ?? "
    "?? ?? 49 FF C4 48 8D 45 B3 4C 3B E0 74 26 45 0F B6 3C 24 E9 41 FF FF FF 4D 85 C0 74 08 49 8B C8 E8 ?? ?? ?? ?? C7 "
    "86 8C 32 00 00 00 00 00 00 0F 57 F6 EB 10 F3 0F 58 B6 8C 32 00 00 F3 0F 11 B6 8C 32 00 00";
static const int OCCUPIED = 0xe3;   // mov dword [rsi+328Ch],0 (xmm6 = 0 follows)
static const int EMPTY = 0xf2;      // addss xmm6,[rsi+328Ch]

static uint8_t* nearBlock(uintptr_t base) {
    for (uintptr_t p = (base & ~(uintptr_t)0xFFFF) - 0x10000; base - p < 0x70000000; p -= 0x10000)
        if (auto s = (uint8_t*)VirtualAlloc((void*)p, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)) return s;
    return nullptr;
}

static uintptr_t g_at; static uint8_t g_jmp[7];
inline void start() {
    if (api->size < offsetof(MtApi, module_base) + sizeof(void*) || !api->patch_bytes || !api->module_base) return;
    auto hits = find_sig(SIG);
    if (hits.size() != 1) { MT_LOG("seat check: pattern matched %d times, not once -- off (a game update?)", (int)hits.size()); return; }
    uintptr_t at = hits[0];
    uint8_t* c = nearBlock(api->module_base());
    if (!c) { MT_LOG("seat check: no memory by the exe -- off"); return; }
    uint8_t* p = c;
    auto put = [&](std::initializer_list<uint8_t> b) { for (uint8_t x : b) *p++ = x; };
    auto jmpAbs = [&](uintptr_t to) { put({0xFF, 0x25, 0, 0, 0, 0}); memcpy(p, &to, 8); p += 8; };
    auto j8 = [&](uint8_t op) { put({op, 0}); return p - 1; };               // returns the rel8 to fill
    auto to = [&](uint8_t* rel, uint8_t* dst) { *rel = (uint8_t)(int8_t)(dst - (rel + 1)); };
    put({0x48, 0x8B, 0xF1});                                // mov rsi,rcx      (as the original)
    put({0x0F, 0x28, 0xF1});                                // movaps xmm6,xmm1 (dt)
    put({0x48, 0x8B, 0x9E, 0xE8, 0x08, 0, 0});              // mov rbx,[rsi+8E8h]
    put({0x48, 0x63, 0x86, 0xF0, 0x08, 0, 0});              // movsxd rax,[rsi+8F0h]
    put({0x4C, 0x8D, 0x34, 0xC3});                          // lea r14,[rbx+rax*8]
    uint8_t* loop = p;
    put({0x49, 0x3B, 0xDE});                                // cmp rbx,r14
    uint8_t* toEmpty = j8(0x73);                            // jae EMPTY
    put({0x48, 0x8B, 0x03});                                // mov rax,[rbx]
    put({0x48, 0x83, 0xC3, 0x08});                          // add rbx,8
    put({0x48, 0x85, 0xC0});                                // test rax,rax
    to(j8(0x74), loop);                                     // jz loop
    put({0x0F, 0xB6, 0x88, 0x9C, 0x02, 0, 0});              // movzx ecx,byte [rax+29Ch]
    put({0x80, 0xF9, 0x01}); uint8_t* k1 = j8(0x74);        // kind 1
    put({0x80, 0xF9, 0x04}); uint8_t* k4 = j8(0x74);        // kind 4
    put({0x80, 0xF9, 0x05}); to(j8(0x75), loop);            // kind 5, else next seat
    to(k1, p); to(k4, p);
    put({0x48, 0x83, 0xB8, 0x18, 0x03, 0, 0, 0x00});        // cmp qword [rax+318h],0
    to(j8(0x74), loop);                                     // empty seat: next
    jmpAbs(at + OCCUPIED);
    to(toEmpty, p);
    jmpAbs(at + EMPTY);
    FlushInstructionCache(GetCurrentProcess(), c, p - c);
    uint8_t j[7] = {0xE9, 0, 0, 0, 0, 0x90, 0x90};          // over lea r12 + movaps
    int32_t r = (int32_t)((intptr_t)c - (intptr_t)(at + 5)); memcpy(j + 1, &r, 4);
    if (!api->patch_bytes(at, j, 7)) { MT_LOG("seat check: patch failed -- off"); return; }
    g_at = at; memcpy(g_jmp, j, 7);
    MT_LOG("seat check: on (exe+%llx)", (unsigned long long)(at - api->module_base()));
}
}  // namespace seats
