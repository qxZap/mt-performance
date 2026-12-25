// Container stacking search ([Performance] CargoStackSkip, 1) -- 2026-12-25.
//
// To stack cargo n the game (exe+6119940) tries every placed cargo j as the base and tests the spot against every placed
// cargo: n^3 for a full ship, once per fit check and once per loaded container (profile 12-25: Fill Up froze the game).
// A base that failed for cargo n-1 fails for an identical cargo n too: the size and height tests are the same and the
// placed cargo only grows. So the search for n starts at the base that took n-1. Same result, n^2.
#pragma once
#include <cstdint>
#include <cstring>

namespace cargostack {
struct Memo {
    uintptr_t space = 0, cargos = 0, key = 0; int n = -1, base = 0; float height = 0; double box[6] = {0}, pos[3] = {0};
};
// where the search for cargo n may start; m is the last cargo stacked
inline int pick(const Memo& m, uintptr_t space, uintptr_t cargos, int n, float height, uintptr_t key, const double* box, const double* lastPos) {
    if (n < 1 || m.n != n - 1 || m.space != space || m.cargos != cargos || m.key != key || m.height != height) return 0;
    if (memcmp(m.box, box, sizeof m.box) || memcmp(m.pos, lastPos, sizeof m.pos)) return 0;   // another cargo, or a new layout
    return m.base;
}
}  // namespace cargostack

#ifndef CARGOSTACK_TEST
#include "perf_cargoplace.hpp"
namespace cargostack {
using namespace mt;
static thread_local Memo g_memo;
static volatile long long g_calls, g_saved;

// frame = the search's rsp: +50h height limit, +58h &rotations, +60h &cargo box, +68h &cargo array, +70h the spot found, +88h the space
static int mtStackStart(uintptr_t f, int n, uintptr_t positions, uintptr_t cargo) {
    uintptr_t box = *(uintptr_t*)(f + 0x60);
    g_calls++;
    if (n < 1 || *(int*)(positions + 8) != n) return 0;
    int j = pick(g_memo, *(uintptr_t*)(f + 0x88), *(uintptr_t*)(f + 0x68), n, *(float*)(f + 0x50), *(uintptr_t*)(cargo + 0x488),
                 (const double*)box, *(const double**)positions + (n - 1) * 3);
    g_saved += j;
    return j;
}
static void mtStackDone(uintptr_t f, int n, int base) {
    Memo& m = g_memo;
    uintptr_t box = *(uintptr_t*)(f + 0x60);
    m.space = *(uintptr_t*)(f + 0x88); m.cargos = *(uintptr_t*)(f + 0x68); m.key = *(uintptr_t*)(box - 0x680 + 0x488);
    m.n = n; m.base = base; m.height = *(float*)(f + 0x50);
    memcpy(m.box, (void*)box, sizeof m.box); memcpy(m.pos, (void*)(f + 0x70), sizeof m.pos);
}

// xor r15d,r15d; movsd xmm15,[rbp+28h]; xor esi,esi; mov [rsp+48h],rsi
static const char* SIG_START = "45 33 FF F2 44 0F 10 7D 28 33 F6 48 89 74 24 48";
// mov r14,[rsp+58h]; movsxd rbx,[r13+8]; lea eax,[rbx+1]; mov [r13+8],eax; cmp eax,[r13+0Ch]
static const char* SIG_DONE = "4C 8B 74 24 58 49 63 5D 08 8D 43 01 41 89 45 08 41 3B 45 0C";

inline bool start() {
    if (api->size < offsetof(MtApi, module_base) + sizeof(void*) || !api->patch_bytes || !api->module_base) return false;
    auto a = find_sig(SIG_START), b = find_sig(SIG_DONE);
    if (a.size() != 1 || b.size() != 1 || b[0] - a[0] != 0x43E) {
        MT_LOG("cargo stack skip: patterns matched %d and %d times -- off (a game update?)", (int)a.size(), (int)b.size()); return false; }
    uint8_t* s = cargoplace::nearBlock(api->module_base());
    if (!s) { MT_LOG("cargo stack skip: no memory by the exe -- off"); return false; }
    uint8_t* p = s;
    auto put = [&](std::initializer_list<uint8_t> x) { for (uint8_t y : x) *p++ = y; };
    auto put64 = [&](uintptr_t v) { memcpy(p, &v, 8); p += 8; };
    // both stubs run inside the search's own frame: rsp is aligned and its first 20h bytes are call space already
    uint8_t* s1 = p; uintptr_t at1 = a[0];
    put({0xF2, 0x44, 0x0F, 0x10, 0x7D, 0x28});        // movsd xmm15,[rbp+28h]      (replaced)
    put({0x48, 0x8B, 0xCC, 0x41, 0x8B, 0xD4});        // mov rcx,rsp; mov edx,r12d
    put({0x4D, 0x8B, 0xC5, 0x4C, 0x8B, 0xCE});        // mov r8,r13; mov r9,rsi
    put({0x48, 0xB8}); put64((uintptr_t)&mtStackStart);
    put({0xFF, 0xD0});                                // call rax
    put({0x8B, 0xC8, 0x89, 0x44, 0x24, 0x40});        // mov ecx,eax; mov [rsp+40h],eax
    put({0x44, 0x8B, 0xF8});                          // mov r15d,eax
    put({0x48, 0x8D, 0x34, 0x40, 0x48, 0xC1, 0xE6, 0x03});  // lea rsi,[rax+rax*2]; shl rsi,3
    put({0x49, 0xBA}); put64(at1 + 11);               // mov r10, back
    put({0x41, 0xFF, 0xE2});                          // jmp r10
    uint8_t* s2 = p; uintptr_t at2 = b[0] + 5;
    put({0x48, 0x8B, 0xCC, 0x41, 0x8B, 0xD4});        // mov rcx,rsp; mov edx,r12d
    put({0x45, 0x8B, 0xC7});                          // mov r8d,r15d
    put({0x48, 0xB8}); put64((uintptr_t)&mtStackDone);
    put({0xFF, 0xD0});                                // call rax
    put({0x49, 0x63, 0x5D, 0x08, 0x8D, 0x43, 0x01});  // movsxd rbx,[r13+8]; lea eax,[rbx+1]   (replaced)
    put({0x49, 0xBA}); put64(at2 + 7);
    put({0x41, 0xFF, 0xE2});
    FlushInstructionCache(GetCurrentProcess(), s, p - s);
    auto jump = [](uintptr_t at, uint8_t* to, int len) {
        uint8_t j[11]; memset(j, 0x90, sizeof j); j[0] = 0xE9;
        int32_t r = (int32_t)((intptr_t)to - (intptr_t)(at + 5)); memcpy(j + 1, &r, 4);
        return api->patch_bytes(at, j, len) != 0; };
    // the recorder first: on its own it changes nothing
    if (!jump(at2, s2, 7) || !jump(at1, s1, 11)) { MT_LOG("cargo stack skip: patch failed -- off"); return false; }
    MT_LOG("cargo stack skip: on (exe+%llx): the stacking search goes on where the last container's ended", (unsigned long long)(at1 - api->module_base()));
    return true;
}
inline void report() {
    if (g_calls) MT_LOG("cargo stack skip: %lld containers stacked or tried, %lld bases not tried again", g_calls, g_saved);
    g_calls = g_saved = 0;
}
}  // namespace cargostack
#endif
