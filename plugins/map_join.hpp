// Map cells the server does not have (2026-12-23). A client tells the server about every streaming level it shows
// (ServerUpdateLevelVisibility); one whose package the server cannot find closes the connection
// (UNetConnection::UpdateLevelVisibilityInternal, ENetCloseResult::MissingLevelPackage). The island build names all
// its own cells _Generated_/MOD<hex> and none of vanilla's, so on a server without the island those reports are held
// back: the cells stay local scenery. Nothing else changes: the server still sees the real tables and their mismatch.
//
// A server that does have the island needs the reports, or actors in those cells never replicate. Such a server has
// ISLAND_MARK in its server message (MTServerRuntimeConfig.ServerMessage, replicated on the game state); once it is
// seen, everything held back is sent and later reports pass. The host's own copy of the plugin adds the mark when a
// player's first report arrives (hostHasIsland, set by the plugin that ships with the island).
//
// Performance Town carries this for everybody and Boater Town for those without it: one copy per game works, the first
// to start (two would hold back each other's re-sent reports). The island flag is shared through the environment.
//
// The same functions fire on a host, dedicated or not, for the reports of the players who join: those always pass.
#pragma once
#include <map>
#include <string>
#include <vector>
#include "../include/mt_plugin.hpp"

namespace mapjoin {
using namespace mt;
static const wchar_t* const ISLAND_MARK = L"\x2063\x2064\x2063";  // invisible characters

static const wchar_t* const ISLAND_ENV = L"MT_HOST_HAS_ISLAND";
static bool hostHasIsland;                                 // set before start()
static uintptr_t cState, fOne, fConcat, oLib;
static int oPkg = -1, oVis = -1, size = 0, oMsg = -1, oRole = -1, oGS = -1;
static std::map<uint32_t, bool> ours;                      // FName index -> one of the island's cells
static std::map<uint32_t, std::vector<uint8_t>> held;      // package -> its report
static uintptr_t player;                                   // the controller that reported them
static bool island, sending;
static int heldEver;

inline bool isOurCell(const std::string& pkg) { return pkg.find("/_Generated_/MOD") != std::string::npos; }

static bool ourCell(uintptr_t info) {
    uint32_t i = get<uint32_t>(info + oPkg);
    auto it = ours.find(i);
    if (it == ours.end()) it = ours.emplace(i, isOurCell(name(i))).first;
    return it->second;
}
// true: do not send. Only "now visible" closes the connection; "gone" must pass, the client waits for its answer.
static bool hold(uintptr_t info) {
    if (island || !ourCell(info)) return false;
    uint32_t i = get<uint32_t>(info + oPkg);
    if (!(get<uint8_t>(info + oVis) & 1)) { held.erase(i); return false; }
    std::vector<uint8_t> b(size);
    if (!rd(info, b.data(), size)) return false;
    held[i] = b;
    if (!heldEver++) MT_LOG("map: this server has no island as far as we know -- its cells are not reported");
    return true;
}
static uintptr_t gameState(uintptr_t pc) {
    uintptr_t w = pc ? outerOf(outerOf(pc)) : 0;               // controller -> level -> world
    uintptr_t gs = w ? get<uintptr_t>(w + oGS) : 0;
    return gs && api->is_a(classOf(gs), cState) ? gs : 0;
}
static bool marked(uintptr_t gs) {
    uintptr_t t = get<uintptr_t>(gs + oMsg); int n = get<int>(gs + oMsg + 8);
    if (!t || n <= 0 || n > 4096) return false;
    std::wstring m(n, L'\0');
    return rd(t, &m[0], n * 2) && m.find(ISLAND_MARK) != std::wstring::npos;
}
struct Str { const wchar_t* d; int n, max; };
// The engine joins the texts, so the buffer is its own and it may free it. The old one is left to leak: a few bytes,
// once per config load.
static void mark(uintptr_t gs) {
    struct { Str a, b, r; } p{};
    if (!rd(gs + oMsg, &p.a, sizeof(Str))) return;
    p.b = {ISLAND_MARK, 4, 4};
    api->process_event(oLib, fConcat, &p);
    if (!p.r.d || p.r.n < 4) return;
    wr(gs + oMsg, &p.r, sizeof(Str));
    MT_LOG("map: host marked as having the island: %s", marked(gs) ? "yes" : "FAILED");
}
static bool fromAPlayer(uintptr_t pc) {                        // we are the host (ROLE_Authority)
    if (get<uint8_t>(pc + oRole) != 3) return false;
    uintptr_t gs = hostHasIsland || GetEnvironmentVariableW(ISLAND_ENV, nullptr, 0) ? gameState(pc) : 0;
    if (gs && !marked(gs)) mark(gs);
    return true;
}
// A dedicated server marks itself as soon as its world stands, not at the first report: the game sends the config with a player's first
// data and never looks at it again, so a mark written after that reached nobody (29 Dec 2026: no cell of ours was ever reported there).
static void markServer(void*) {
    static uintptr_t gs; static int ix = -1;
    if (ix < 0 || api->object(ix) != gs) {
        ix = -1;
        for (int i = 0, n = api->num_objects(); i < n && ix < 0; i++) { const uintptr_t o = api->object(i); if (o && api->is_a(classOf(o), cState) && !isCDO(o)) { gs = o; ix = i; } }
    }
    if (ix >= 0 && !marked(gs)) mark(gs);
}
static int onOne(uintptr_t pc, uintptr_t, void* parms, void*) {
    if (sending || fromAPlayer(pc)) return 0;
    if (pc != player) { player = pc; held.clear(); island = false; }
    return hold((uintptr_t)parms) ? 1 : 0;
}
// Sent once per connection, with the cells already loaded: drop ours from the array in place (plain data).
static int onMany(uintptr_t pc, uintptr_t, void* parms, void*) {
    if (fromAPlayer(pc)) return 0;
    player = pc; held.clear(); island = false;
    uintptr_t data = get<uintptr_t>((uintptr_t)parms); int n = get<int>((uintptr_t)parms + 8), keep = 0;
    if (!data || n <= 0) return 0;
    for (int i = 0; i < n; i++) {
        uintptr_t e = data + (uintptr_t)i * size;
        if (hold(e)) continue;
        if (keep != i) memmove((void*)(data + (uintptr_t)keep * size), (void*)e, size);
        keep++;
    }
    MT_LOG("map: joined with %d cells loaded, %d held back", n, n - keep);
    if (keep == n) return 0;
    wr((uintptr_t)parms + 8, &keep, 4);
    return keep == 0;
}

// Game thread, once a second: has the server said it has the island? `player` may be gone after leaving a server:
// its slot in the object table is checked first.
static void check(void*) {
    if (island || held.empty()) return;
    int ix = get<int>(player + L().obj_index, -1);
    if (ix < 0 || api->object(ix) != player) { held.clear(); player = 0; return; }
    uintptr_t gs = gameState(player);
    if (!gs || !marked(gs)) return;
    island = true;
    MT_LOG("map: the server has the island -- reporting %d cells", (int)held.size());
    auto h = held; held.clear();
    sending = true;
    for (auto& e : h) api->process_event(player, fOne, e.second.data());
    sending = false;
}

static bool firstCopy() {
    if (hostHasIsland) SetEnvironmentVariableW(ISLAND_ENV, L"1");
    std::wstring n = L"Local\\mt_map_join_" + std::to_wstring(GetCurrentProcessId());
    HANDLE h = CreateMutexW(nullptr, FALSE, n.c_str());        // kept until the game ends
    return h && GetLastError() != ERROR_ALREADY_EXISTS;
}
static bool start() {
    if (!firstCopy()) { MT_LOG("map: another plugin already does this"); return false; }
    uintptr_t s = api->find_object("ScriptStruct", "UpdateLevelVisibilityLevelInfo", "/Script/Engine");
    uintptr_t sCfg = api->find_object("ScriptStruct", "MTServerRuntimeConfig", "/Script/MotorTown");
    cState = api->find_object("Class", "MotorTownGameState", "/Script/MotorTown");
    fOne = api->find_object("Function", "ServerUpdateLevelVisibility", "PlayerController");
    fConcat = api->find_object("Function", "Concat_StrStr", "KismetStringLibrary");
    oLib = api->find_object("KismetStringLibrary", "Default__KismetStringLibrary", "/Script/Engine");
    uintptr_t cWorld = api->find_object("Class", "World", "/Script/Engine"), cActor = api->find_object("Class", "Actor", "/Script/Engine");
    if (!s || !sCfg || !cState || !fOne || !fConcat || !oLib || !cWorld || !cActor) { MT_LOG("map: engine names not found -- cells are reported as usual"); return false; }
    oPkg = off(s, "PackageName"); oVis = off(s, "bIsVisible");
    size = get<int>(s + L().struct_child_props + 8);
    int a = off(cState, "Net_ServerConfig"), b = off(sCfg, "ServerMessage");
    oRole = off(cActor, "Role"); oGS = off(cWorld, "GameState");
    if (oRole < 0 || oGS < 0 || oPkg < 0 || oVis < 0 || size < 16 || size > 128 || a < 0 || b < 0) { MT_LOG("map: layout not understood -- cells are reported as usual"); return false; }
    oMsg = a + b;
    static const char *one[] = {"ServerUpdateLevelVisibility"}, *many[] = {"ServerUpdateMultipleLevelsVisibility"};
    bool ok = api->watch_functions(one, 1, onOne, nullptr) && api->watch_functions(many, 1, onMany, nullptr);
    MT_LOG("map: %s (report %d bytes, name +%d, visible +%d)", ok ? "watching the cell reports" : "the reports cannot be watched", size, oPkg, oVis);
    return ok;
}
}  // namespace mapjoin
