// Minimap road-node walk skip ([Performance] MinimapNodeSkip) -- 2026-11-28.
//
// After drawing the roads, the minimap's navigation paint (exe+597f540, 2026-11-16 exe) walks every node of the road
// graph -- MotorTownNavigation+0x3d0 (+0x438 in 0.7.21): 36,317 nodes of 0xb0 bytes, ~6.4 MB -- and draws a node's links only if bit 3 of
// its flag word (node+0x7c) is set. In the city no node has it (nav_probe 11-28), so the walk draws nothing. The
// loop's entry (cmp r13,r12; je exit -- r15 the graph) jumps to a stub that records the graph and leaves the loop
// while a check, every 250 ms on its own thread, has found no flagged node in that same graph; a flagged node brings
// the walk back within 250 ms. (With an active job its blue route still showed and no node was flagged: the route is
// not drawn by this walk.) A/B a session each, with the road cull on: 98.9 / 98.1 vs 96.4 / 94.8 fps. Pattern-found,
// all or nothing.
#pragma once
#include <windows.h>
#include <vector>
#include "../include/mt_plugin.hpp"

namespace navskip {
using namespace mt;

// mov r15,[r14+438h]; mov r13,[r15+10h]; movsxd rax,[r15+18h]; imul r12,rax,0B0h; add r12,r13; mov [rsp+78h],r12;
// cmp r13,r12; je exit
static const char* SIG = "4D 8B BE 38 04 00 00 4D 8B 6F 10 49 63 47 18 4C 69 E0 B0 00 00 00 4D 03 E5 4C 89 64 24 78 4D 3B EC 0F 84 ?? ?? ?? ??";
static const int AT = 0x1e;   // the cmp r13,r12
struct Shared { volatile uintptr_t graph, skipFor; volatile uint8_t skip; };
static Shared* g_sh;

static uint8_t* nearBlock(uintptr_t base) {
    for (uintptr_t p = (base & ~(uintptr_t)0xFFFF) - 0x10000; base - p < 0x70000000; p -= 0x10000)
        if (auto s = (uint8_t*)VirtualAlloc((void*)p, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)) return s;
    return nullptr;
}

static bool install() {
    auto hits = find_sig(SIG);
    if (hits.size() != 1) { MT_LOG("minimap node skip: pattern matched %d times, not once -- off (a game update?)", (int)hits.size()); return false; }
    uintptr_t at = hits[0] + AT;
    int32_t rel; if (!rd(at + 5, &rel, 4)) return false;
    uintptr_t exitTo = at + 9 + rel, back = at + 9;
    uint8_t* blk = nearBlock(api->module_base());
    if (!blk) { MT_LOG("minimap node skip: no memory by the exe -- off"); return false; }
    g_sh = (Shared*)blk;
    uint8_t* c = blk + 64; uint8_t* p = c;
    auto put = [&](std::initializer_list<uint8_t> b) { for (uint8_t x : b) *p++ = x; };
    auto put32 = [&](int32_t v) { memcpy(p, &v, 4); p += 4; };
    auto jmpAbs = [&](uintptr_t to) { put({0xFF, 0x25, 0, 0, 0, 0}); memcpy(p, &to, 8); p += 8; };
    { int32_t r = (int32_t)((uintptr_t)&g_sh->graph - (uintptr_t)(p + 7)); put({0x4C, 0x89, 0x3D}); put32(r); }       // mov [graph], r15
    { int32_t r = (int32_t)((uintptr_t)&g_sh->skip - (uintptr_t)(p + 7)); put({0x80, 0x3D}); put32(r); put({0x00}); } // cmp byte [skip], 0
    put({0x74, 7 + 2 + 14});                                                                                          // je ORIG
    { int32_t r = (int32_t)((uintptr_t)&g_sh->skipFor - (uintptr_t)(p + 7)); put({0x4C, 0x39, 0x3D}); put32(r); }     // cmp [skipFor], r15
    put({0x75, 14});                                                                                                  // jne ORIG
    jmpAbs(exitTo);                                                                                                   // nothing flagged: no walk
    put({0x4D, 0x3B, 0xEC});                                                                                          // ORIG: cmp r13,r12
    put({0x75, 14});
    jmpAbs(exitTo);
    jmpAbs(back);
    FlushInstructionCache(GetCurrentProcess(), c, p - c);
    uint8_t j[9] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90};
    int32_t r = (int32_t)((intptr_t)c - (intptr_t)(at + 5)); memcpy(j + 1, &r, 4);
    if (!api->patch_bytes(at, j, 9)) { MT_LOG("minimap node skip: patch failed -- off"); return false; }
    MT_LOG("minimap node skip: on (exe+%llx)", (unsigned long long)(at - api->module_base()));
    return true;
}

// Every 250 ms: does the graph the paint last walked have any node with bit 3 of +0x7c?
static DWORD WINAPI watch(LPVOID) {
    std::vector<uint8_t> buf;
    uintptr_t lastGraph = 0; int lastState = -1;
    for (;; Sleep(250)) {
        uintptr_t g = g_sh->graph;
        if (!g) continue;
        uintptr_t nodes = get<uintptr_t>(g + 0x10); int num = get<int32_t>(g + 0x18);
        bool flagged = true;   // unsure = walk
        if (nodes && num > 0 && num < 2000000) {
            const int CH = 512;
            buf.resize((size_t)CH * 0xb0);
            bool ok = true; flagged = false;
            for (int k = 0; k < num && ok && !flagged; k += CH) {
                int n = num - k < CH ? num - k : CH;
                ok = rd(nodes + (uintptr_t)k * 0xb0, buf.data(), (size_t)n * 0xb0);
                for (int i = 0; ok && i < n; i++) { uint32_t w; memcpy(&w, &buf[(size_t)i * 0xb0 + 0x7c], 4); if (w >> 3 & 1) { flagged = true; break; } }
            }
            if (!ok) flagged = true;
        }
        if (flagged) g_sh->skip = 0;
        else { g_sh->skipFor = g; MemoryBarrier(); g_sh->skip = 1; }
        int state = flagged ? 1 : 0;
        if (state != lastState || g != lastGraph) MT_LOG("minimap node skip: graph %p, %d nodes, %s", (void*)g, num, flagged ? "flagged nodes: the walk runs" : "none flagged: the walk is skipped");
        lastState = state; lastGraph = g;
    }
}

inline void start() {
    if (api->size < offsetof(MtApi, module_base) + sizeof(void*) || !api->patch_bytes || !api->module_base) return;
    if (!install()) return;
    CloseHandle(CreateThread(nullptr, 0, watch, nullptr, 0, nullptr));
}
}  // namespace navskip
