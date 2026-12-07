// Hollow Halls Progression's game layout (see layout_table.h). No game state is touched here: only the exe's code
// and data are read, so this file also builds into the offline replay (tools/patchsim/replay).
#include "layout_table.h"

namespace hhp_layout {

Layout L{};

namespace {

// The player system and the teleport-apply system, and the entity iterator both call per entity.
constexpr char kPlayer[] =
    "48 89 4C 24 08 55 53 48 8D AC 24 ?? F5 FF FF 48 81 EC ?? 0B 00 00 41 B8 ?? 05 00 00 "
    "48 8D 55 F0 48 8B D9 E8 ?? ?? ?? ?? 41 B8 ?? 05 00 00 48 8D 55 F0 48 8B CB E8 ?? ?? ?? ?? "
    "84 C0 0F 84 ?? ?? ?? ??"; // frame and block sizes wildcarded: the block grew 0x5b0 -> 0x5c8 on 2026-12-01
constexpr char kApply[] =
    "40 55 56 48 8D AC 24 A8 FD FF FF 48 81 EC 58 03 00 00 41 B8 B0 01 00 00 48 8D 55 90 "
    "48 8B F1 E8 ?? ?? ?? ?? 41 B8 B0 01 00 00 48 8D 55 90 48 8B CE E8 ?? ?? ?? ?? 84 C0 "
    "0F 84 ?? ?? ?? ?? 48 89 9C 24 70 03 00 00";
constexpr char kNext[] =
    "40 57 48 83 EC 20 4C 8B 01 48 8B FA 8B 41 08 4C 8B C9 49 3B 80 ?? 08 00 00 75 ?? 32 C0 "
    "48 83 C4 20 5F C3 41 0F B6 80 B0 04 00 00 49 8D 88 70 04 00 00 48 89 5C 24 38 45 33 DB "
    "41 0F B7 98 BA 04 00 00";
constexpr char kEntity[] =
    "8B 41 08 4C 8B C2 85 C0 75 ?? 89 02 48 8B C2 C3 8D 50 FF 48 8B 01 48 03 D2 48 8B 88 "
    "?? 08 00 00 8B 04 D1 41 89 00 49 8B C0 C3 CC CC CC CC CC CC 8B 05 ?? ?? ?? ?? 48 85 C9 "
    "74 ?? 8B 41 10 C3 CC";
constexpr char kRay[] =
    "48 8B C4 48 89 50 10 55 53 57 41 54 48 8D A8 58 FF FF FF 48 81 EC 88 01 00 00 41 0F 28 08 "
    "48 8B F9 F2 0F 10 05 ?? ?? ?? ?? 49 8B D9 0F 29 70 A8 4D 8B E0 41 0F 28 31 0F 29 78 98 "
    "0F 28 FE 44 0F 29 40 88";
constexpr char kDirty[] =
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 54 41 56 41 57 48 83 EC 30 "
    "48 8B B1 90 02 00 00 49 8B D9 0F B7 6C 24 70 4D 8B F8 4C 8B D2 4C 8B F1 44 8B A6 DC 04 00 00 "
    "48 85 D2";
constexpr char kQueue[] =
    "48 89 74 24 10 57 48 83 EC 20 44 8B 52 10 48 8B FA 41 8B C2 83 E0 0F 74 ?? 44 2B D0 41 83 C2 10 "
    "43 8D 34 0A 8B C6 48 3B 42 08 76 ?? 33 C0 48 8B 74 24 38 48 83 C4 20 5F C3 41 8B D2 48 89 5C 24 30";
constexpr char kNotify[] =
    "40 53 48 83 EC 30 8B C2 41 B9 10 00 00 00 41 8B D8 89 44 24 20 45 0F B6 C1 48 8D 51 10 E8 ?? ?? ?? ?? "
    "48 85 C0 75 ?? 48 83 C4 30 5B C3 89 58 0C B0 01 48 83 C4 30 5B C3 CC CC CC CC CC CC CC CC";
constexpr char kComponent[] =
    "40 53 48 83 EC 20 48 8B D9 E8 ?? ?? ?? ?? 48 8B C3 48 83 C4 20 5B C3 CC CC CC CC CC CC CC CC CC 4C 8B D1";
constexpr char kReceive[] = "40 55 53 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 D8 F6 FF FF 48 81 EC 28 0A 00 00 4C 8B E9";
constexpr char kReceive2[] = "40 55 53 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 98 F9 FF FF 48 81 EC 68 07 00 00 4C 8B F9";
constexpr char kChat[] = "40 55 56 41 54 41 55 41 57 48 83 EC 30 49 8B 41 08 33 ED";

// A function's start from the exe's own function table (code inside it may be matched instead of its prologue).
uint8_t* FunctionOf(const layout::Source& s, uint8_t* code)
{
    if (!code) return nullptr;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(s.base + reinterpret_cast<IMAGE_DOS_HEADER*>(s.base)->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    auto* table = reinterpret_cast<const RUNTIME_FUNCTION*>(s.base + dir.VirtualAddress);
    const size_t count = dir.Size / sizeof(RUNTIME_FUNCTION);
    const uint32_t rva = uint32_t(code - s.base);
    size_t lo = 0, hi = count;
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (table[mid].EndAddress <= rva) lo = mid + 1;
        else hi = mid;
    }
    if (lo >= count || table[lo].BeginAddress > rva) return nullptr;
    const RUNTIME_FUNCTION* fn = &table[lo];
    for (int depth = 0; depth < 8; ++depth) {
        const uint8_t* unwind = s.base + fn->UnwindData;
        if (!(unwind[0] >> 3 & 0x4)) return s.base + fn->BeginAddress; // not chained
        const uint8_t codes = unwind[2];
        fn = reinterpret_cast<const RUNTIME_FUNCTION*>(unwind + 4 + ((codes + 1) & ~1u) * 2);
    }
    return nullptr;
}

// addEntry (push onto a 16-entry list) has a byte-identical twin elsewhere, so it is taken from the calls the map's
// own menu builder makes. It starts "sub rsp, 28h; movzx eax, byte [rcx+count]": the count's place gives the list's
// layout (16 entries of count/16 bytes: 0x480 = 16 x 0x48 up to 11-04, 0x500 = 16 x 0x50 since 2026-12-01).
uint8_t* FindAddEntry(const layout::Table& t, uint8_t* build, uint64_t& count)
{
    static const uint8_t kHead[] = {0x48, 0x83, 0xEC, 0x28, 0x0F, 0xB6, 0x81};
    const auto& s = t.Src();
    for (size_t i = 0; build && i < 0x400; ++i) {
        uint8_t* target = t.CallTarget(build + i);
        if (!target || target + sizeof(kHead) + 4 > s.base + s.size) continue;
        uint8_t head[sizeof(kHead) + 4]{};
        s.read(target, head, sizeof(head));
        uint32_t n = 0;
        memcpy(&n, head + sizeof(kHead), 4);
        if (memcmp(head, kHead, sizeof(kHead)) || n % 16 || n / 16 < 0x40 || n / 16 > 0x80) continue;
        count = n;
        return target;
    }
    return nullptr;
}

} // namespace

void Resolve(layout::Table& t, bool client)
{
    t.Declare("saving", "Saving the Return Beacons you reach");
    t.Declare("endChests", "Finishing a hall at its end chests");
    t.Declare("travel", "Beacon travel");
    t.Declare("requests", "Beacon travel on a server or a friend's world");

    // ---- host side ----
    L.player = t.Function("fn.playerSystem", "saving,endChests,travel", kPlayer);
    L.apply = t.Function("fn.applySystem", "travel", kApply);
    L.next = t.Function("fn.iteratorNext", "saving,endChests,travel", kNext);
    L.entityOf = t.Function("fn.iteratorEntity", "saving,endChests,travel", kEntity);
    L.dirty = t.Function("fn.markDirty", "travel", kDirty);
    L.ray = t.Function("fn.terrainRay", "travel", kRay);
    L.queue = t.Function("fn.queueCommand", "travel", kQueue);
    L.notify = t.Function("fn.notifyTeleport", "travel", kNotify);
    L.component = t.Function("fn.componentOf", "saving,travel", kComponent);
    L.receive = t.FunctionAny("fn.serverReceive", "requests", {kReceive, kReceive2});
    L.chat = t.Function("fn.chatAppend", "requests", kChat);
    // The per-entity calls to next that are redirected: each must call next.
    struct Site { const char* name; uint8_t* fn; int at; uint8_t** out; const char* features; };
    const Site sites[] = {{"call.playerFirst", L.player, 0x35, &L.playerFirst, "saving,endChests,travel"},
                          {"call.playerMore", L.player, 0x11c6, &L.playerMore, "saving,endChests,travel"},
                          {"call.applyFirst", L.apply, 0x31, &L.applyFirst, "travel"},
                          {"call.applyMore", L.apply, 0x7be, &L.applyMore, "travel"}};
    for (const auto& s : sites) {
        uint8_t* site = s.fn ? s.fn + s.at : nullptr;
        const bool ok = site && L.next && t.CallTarget(site) == L.next;
        *s.out = ok ? site : nullptr;
        t.Derived(s.name, s.features, ok ? int64_t(site - t.Src().base) : -1, "no call to next there");
    }
    L.serverSlots = t.Fixed("server.slots", "requests", 0x1e0, "server player slots; no resolver yet");
    L.slotStride = t.Fixed("server.slotStride", "requests", 0x148, "no resolver yet");
    L.slotEntity = t.Fixed("server.slotEntity", "requests", 0x18, "small field");
    L.slotAccount = t.Fixed("server.slotAccount", "requests", 0x48, "small field");
    L.ctxStorage = t.Fixed("ctx.storage", "saving,endChests,travel", 0x30, "small field of the iterator context");
    // Code reads anchored in the game functions that work on these structs (tools/patchsim/anchor.py, sitesig.py):
    // a pattern that lands anywhere else counts as missing.
    // The registry's terrain getter and the context's realm getter sit side by side in the exe.
    constexpr char kGetters[] = "48 8B 81 ?? ?? ?? ?? C3 CC CC CC CC CC CC CC CC 48 8B 81 ?? ?? ?? ?? C3 CC CC CC CC CC CC CC CC "
                                "48 8B 01 0F B6 80 ?? ?? ?? ??";
    L.storageTerrain = t.Code1("storage.terrain", "travel", kGetters, 3, 4, 0x100, 0x10000);
    L.ctxRealm = t.Code("ctx.realm", "travel", kGetters, 38, "45 0F B6 B8 ?? ?? ?? ?? 0F 85 ?? ?? ?? ??", 4, 0x10, 0x1000);
    uint8_t* getters = L.storageTerrain ? t.Src().find(kGetters) : nullptr;
    t.Anchor("ctx.realm", {L.next, getters ? getters + 32 : nullptr}); // the realm getter: the third function there
    L.ctxAuthority = t.Code1("ctx.authority", "saving,endChests,travel", "80 B8 ?? ?? ?? ?? 00 0F 94 C0 C3 CC", 2, 4, 0x10, 0x1000);
    t.Anchor("ctx.authority", {L.player, L.apply});
    // the terrain ray: imul rcx, rax, realmStride / add rcx, [rdx+realms]
    constexpr char kRealms[] = "48 69 C8 ?? ?? ?? ?? 8B 05 ?? ?? ?? ?? 48 03 8A ?? ?? ?? ??";
    L.realmStride = t.Imm("terrain.realmStride", "travel", kRealms, 3, 4, 0x100, 0x100000);
    t.Anchor("terrain.realmStride", {L.ray});
    L.terrainRealms = t.Code1("terrain.realms", "travel", kRealms, 16, 4, 0x100, 0x100000);
    t.Anchor("terrain.realms", {L.ray});
    // {pointer, count}: the count follows the pointer
    L.terrainCount = t.Derived("terrain.realmCount", "travel", L.terrainRealms ? int64_t(L.terrainRealms + 8) : -1, "from terrain.realms");
    // the entity registry, read by markDirty and by the player system's entity lookup
    L.regMap = t.Code("registry.map", "endChests", "48 8D 8F ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 3B 87 ?? ?? ?? ?? 0F 83 ?? ?? ?? ?? 48 8B 8F ?? ?? ?? ?? 4C 8D 04 C1", 3,
                      "48 8D 8B ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 3B 83 ?? ?? ?? ?? 73 ?? 48 8B 8B ?? ?? ?? ?? 48 8D 04 C1 48 85 C0 74 ?? 48 8B 00 48 8B 5C 24 20", 3, 0x10, 0x10000);
    t.Anchor("registry.map", {L.dirty, L.player});
    L.regRecords = t.Code("registry.records", "endChests", "48 8B 8F ?? ?? ?? ?? 4C 8D 04 C1", 3,
                          "48 8B 8B ?? ?? ?? ?? 48 8D 04 C1 48 85 C0 74 ?? 48 8B 00 48 8B 5C 24 20", 3, 0x10, 0x10000);
    t.Anchor("registry.records", {L.dirty, L.player});
    // an archetype's component offsets and sizes (u16 per type), read by componentOf and by markDirty
    L.archSizes = t.Code("archetype.sizes", "endChests", "43 0F B7 94 4A ?? ?? ?? ?? 41 8B 40 30", 5, "43 0F B7 8C 4A ?? ?? ?? ?? 48 0F AF C8", 5, 0x10, 0x10000);
    t.Anchor("archetype.sizes", {L.component, L.dirty});
    L.archOffsets = t.Code("archetype.offsets", "endChests", "43 0F B7 8C 4A ?? ?? ?? ?? 48 0F AF C2", 5, "43 0F B7 84 4A ?? ?? ?? ?? 48 03 C8", 5, 0x10, 0x10000);
    t.Anchor("archetype.offsets", {L.component, L.dirty});
    // the record's row is the disp8 right after the sizes read (mov eax, [r8+row])
    L.recRow = t.Code1("record.row", "endChests", "43 0F B7 94 4A ?? ?? ?? ?? 41 8B 40 ??", 12, 1, 0x8, 0x78);
    t.Anchor("record.row", {L.component});
    L.recArch = t.Fixed("record.archetype", "endChests", 0x18, "small field");
    L.recData = t.Fixed("record.data", "endChests", 0x20, "small field");
    L.entryLabel = t.Fixed("entry.label", "menu", 0x20, "action entry text {ptr, length, hash}");
    L.markerPos = t.Fixed("marker.position", "menu", 0x10, "map marker x (z at +16)");
    L.applyTeleport = t.Fixed("apply.teleport", "travel", 0x100, "descriptor slot; no resolver yet");
    L.teleportCancelled = t.Fixed("teleport.cancelled", "travel", 0x48, "small field");
    L.teleportRelative = t.Fixed("teleport.relative", "travel", 0x38, "small field");
    L.teleportFlag49 = t.Fixed("teleport.flag49", "travel", 0x49, "small field");
    L.teleportHash = t.Fixed("teleport.typeHash", "travel", 0x23384d40, "component type hash; no resolver yet");
    L.teleportCommandSize = t.Fixed("teleport.commandSize", "travel", 0xbc, "no resolver yet");
    L.commandData = t.Fixed("teleport.commandData", "travel", 0x6c, "small field");
    L.commandDataSizeAt = t.Fixed("teleport.commandDataSize", "travel", 0x4c, "small field");
    L.ctxQueue = t.Fixed("ctx.queue", "travel", 8, "small field");
    L.wrapperTracker = t.Fixed("wrapper.tracker", "travel", 0x28, "small field");
    L.mapCapacity = t.Fixed("entityMap.capacity", "endChests", 0x10, "small field");
    L.mapUsed = t.Fixed("entityMap.used", "endChests", 0x08, "small field");
    L.mapIds = t.Fixed("entityMap.ids", "endChests", 0x28, "small field");
    L.gridShift = t.Fixed("grid.shift", "travel", 0x10, "small field (then nx, ny)");
    L.gridOrigin = t.Fixed("grid.origin", "travel", 0x70, "small field");
    L.hitAvailable = t.Fixed("rayHit.available", "travel", 0x12, "small field (then hit)");
    L.clientChatStore = t.Fixed("client.chatStore", "requests", 0xf8, "no resolver yet");

    if (!client) {
        L.saving = t.On("saving");
        L.endChests = t.On("endChests");
        L.travel = t.On("travel");
        L.requests = t.On("requests");
        return;
    }

    // ---- client ----
    t.Declare("pictures", "Pictures on the loading screen");
    t.Declare("gameText", "Notices in the game's language");
    t.Declare("notices", "Notices and the loading screen");
    t.Declare("arrival", "Ending the loading screen on arrival");
    t.Declare("menu", "Return Beacon buttons on the map");
    // The world map's input function (its frame and registers changed in the 2026-12-01 patch); its rip-relative load
    // gives the UI root.
    L.mapTail = t.Function("fn.mapInput", "menu,notices", "48 8D AC 24 ?? F8 FF FF 48 81 EC ?? ?? 00 00 48 8B 05 ?? ?? ?? ?? 4C 8B ?? 4C 8B ?? 08 33 C9");
    L.uiRoot = reinterpret_cast<void**>(t.Global("global.uiRoot", "menu,notices", "48 8D AC 24 ?? F8 FF FF 48 81 EC ?? ?? 00 00 48 8B 05 ?? ?? ?? ?? 4C 8B ?? 4C 8B ?? 08 33 C9", 0x12));
    // UiCommandLoop by the code after its prologue, its start from the exe's function table.
    uint8_t* loopBody = t.Function("fn.uiLoopBody", "menu,requests,arrival", "48 81 EC ?? ?? 00 00 48 8D 81 ?? ?? 03 00 48 8B F9 48 8B C8");
    L.loop = FunctionOf(t.Src(), loopBody);
    t.Derived("fn.uiLoop", "menu,requests,arrival", L.loop ? int64_t(L.loop - t.Src().base) : -1, "no function table entry");
    L.send = t.Function("fn.uiDispatch", "requests", "4C 8B DC 55 56 57 49 8D AB ?? ?? FF FF 48 81 EC ?? ?? 00 00 0F B6 02 48 8B F2 FF");
    L.play = t.Function("fn.playStateUi", "notices,arrival", "4C 8B DC 55 49 8D AB E8 FD FF FF 48 81 EC 10 03 00 00");
    // The map's call that builds a marker's menu: mov rdx, rsi; call build; movups xmm1, [rip+x]; lea rax, [rbp+x].
    uint8_t* buildAt = t.Function("call.menuBuild", "menu", "48 8B D6 E8 ?? ?? ?? ?? 0F 10 0D ?? ?? ?? ?? 48 8D 85 ?? 00 00 00");
    L.buildCall = buildAt ? buildAt + 3 : nullptr;
    L.build = t.CallTarget(L.buildCall);
    t.Derived("fn.menuBuild", "menu", L.build ? int64_t(L.build - t.Src().base) : -1, "no call at the build site");
    L.button = t.Function("fn.menuButton", "menu", "40 55 53 57 48 8D AC 24 C0 FD FF FF");
    L.buttons = t.Function("fn.menuButtons", "menu", "48 8B C4 57 48 81 EC A0 00 00 00 48 8B 91 B0 00 00 00");
    L.buttonCall = L.buttons && L.button && t.CallTarget(L.buttons + 0xae) == L.button ? L.buttons + 0xae : nullptr;
    t.Derived("call.menuButton", "menu", L.buttonCall ? int64_t(L.buttonCall - t.Src().base) : -1, "no call to the button at +0xae");
    // makeEntry writes its default action first (mov word [rcx], action): the beacons use that action, whose number
    // moves when the game adds actions (0x5b up to 11-04, 0x5e since the 2026-12-01 patch).
    L.makeEntry = t.Function("fn.makeEntry", "menu", "40 53 48 83 EC ?? 45 33 D2 66 C7 01 ?? 00");
    L.beaconAction = uint8_t(t.Imm("id.beaconAction", "menu", "40 53 48 83 EC ?? 45 33 D2 66 C7 01 ?? 00", 12, 1, 0x20, 0xff));
    L.addEntry = FindAddEntry(t, L.build, L.entryCount);
    t.Derived("fn.addEntry", "menu", L.addEntry ? int64_t(L.addEntry - t.Src().base) : -1, "no addEntry call in the menu builder");
    L.entrySize = L.entryCount / 16;
    t.Derived("menu.entrySize", "menu", L.addEntry ? int64_t(L.entrySize) : -1, "from addEntry");
    // the label's has-value byte: +0x1b up to 11-04 (0x48-byte entries), +0x38 since 12-01 (0x50)
    L.entryLabelSet = L.entrySize >= 0x50 ? 0x38 : 0x1b;
    t.Derived("entry.labelSet", "menu", L.addEntry ? int64_t(L.entryLabelSet) : -1, "from menu.entrySize");

    // Code pairs from tools/patchcheck/dispsig.py, checked on the 11-04, 12-01 and 12-03 builds (each value moved
    // on 12-01, so a pair that read right on all three sits on the right struct).
    L.appUi = t.Code("app.ui", "menu,requests,arrival", "8B 81 ?? ?? ?? ?? 4C 8B C2 4C 8B C9", 2,
                     "8B B7 ?? ?? ?? ?? 48 8B D8 48 89 45 67", 2, 0x1000, 0x100000);
    L.uiClient = t.Fixed("ui.client", "menu,requests,arrival", 0x1b8, "no resolver yet");
    L.clientHandle = t.Code("client.playerHandle", "requests,arrival", "39 BF ?? ?? ?? ?? 75 ?? 4C 39 7C 24 58", 2,
                            "8D 9E ?? ?? ?? ?? E9 ?? ?? ?? ?? FF C9", 2, 0x10000, 0x1000000);
    L.clientWorld = t.Code("client.world", "requests,arrival", "8B 8F ?? ?? ?? ?? 33 DB 0F 10 72 04", 2,
                           "83 B9 ?? ?? ?? ?? 00 8B FA 48 8B D9", 2, 0x10000, 0x1000000);
    L.worldPlayerPos = t.Code("world.playerPos", "arrival", "11 8F ?? ?? ?? ?? 4D 89 AF ?? ?? ?? ??", 2,
                              "89 BB ?? ?? ?? ?? 48 89 BB ?? ?? ?? ?? 48 89 BB ?? ?? ?? ?? C7 83 ?? ?? ?? ?? 00 00 80 3F", 2, 0x100, 0x10000);
    // cmp byte [rdi+allowed],0 / jne / cmp byte [rdx+1],4 in the chat command.
    L.textChatAllowed = t.Code("client.textChatAllowed", "requests", "80 BF ?? ?? ?? ?? 00 75 ?? 80 7A 01 04", 2,
                               "80 BE ?? ?? ?? ?? 00 75 ?? 41 80 3F 04", 2, 1, 0x800000);
    // movzx ecx, byte [rsi+disp32] ... mov [rsi+disp32], al: the ready-for-gameplay latch.
    L.areaReady = t.Code("client.areaReady", "arrival",
                          "0F B6 8E ?? ?? ?? ?? 84 DB 74 12 45 84 F6 74 0D 45 84 FF 75 08 84 C0 75 04 B0 01 EB 02 32 C0 0A C1 88 86", 3,
                          "88 8F ?? ?? ?? ?? C6 87 ?? ?? ?? ?? 01", 2, 1, 0x800000);
    L.chatTextLength = t.Fixed("chatCommand.textLength", "requests", 0x402, "no resolver yet");

    // ---- notices ----
    L.uiBegin = t.Function("fn.uiBegin", "notices", "40 53 48 83 EC 20 48 8B 05 ?? ?? ?? ?? 48 8B D9 45 33 C0");
    L.uiEnd = t.Function("fn.uiEnd", "notices", "48 89 5C 24 18 48 89 74 24 20 57 48 83 EC 60 80 79 20 00");
    L.uiSize = t.Function("fn.uiSize", "notices", "48 89 54 24 08 0F 57 C0 F3 0F 10 54 24 08");
    L.uiLayer = t.Function("fn.uiLayer", "notices", "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 50 48 8B 05 ?? ?? ?? ?? 45 8B D9 44 8B 8C 24 80 00 00 00 41 0F B6 D8");
    L.uiEndLayer = t.Function("fn.uiEndLayer", "notices", "40 53 48 83 EC 20 48 89 74 24 38 48 8B D9 48 8B 35 ?? ?? ?? ?? 48 89 7C 24 40 48 8B 79 10 48 8B 09 E8");
    L.uiNamed = t.Function("fn.uiNamed", "notices", "48 89 5C 24 08 57 48 83 EC 20 48 8B 05 ?? ?? ?? ?? 48 8B F9 48 8B DA 45 33 C0 48 8B 52 10 48 8B 48 18 48 89 0F 48 C7 47");
    L.uiOpaque = t.Function("fn.uiOpaque", "notices", "40 53 48 83 EC 20 F3 0F 10 0D ?? ?? ?? ?? 48 8B D9 48 8B 49 08 0F 28 C1 0F 14 C1 66 48 0F 7E C2 E8");
    L.uiLabel = t.Function("fn.uiLabel", "notices", "48 89 5C 24 08 48 89 74 24 10 48 89 7C 24 18 41 56 48 83 EC 50 48 8B DA 41 0F B6 F9");
    L.uiEndLabel = t.Function("fn.uiEndLabel", "notices", "40 55 56 57 48 8D 6C 24 B9 48 81 EC F0 00 00 00 0F 29 BC 24 B0 00 00 00");
    L.uiDraw = t.Function("fn.uiDrawImage", "notices", "4D 8B 09 45 8B 00 E9 ?? ?? ?? ?? CC");
    L.uiLoca = t.Function("fn.locaText", "gameText", "48 89 5C 24 10 48 89 74 24 18 55 57 41 55 41 56 41 57 48 8D AC 24 F0 F8 FF FF");
    L.uiCtx = t.Function("fn.uiContext", "pictures", "48 8B 05 ?? ?? ?? ?? C3 CC CC CC CC CC CC CC CC 4C 8B 41 28");
    L.uiUpload = t.Function("fn.textureUpload", "pictures", "40 53 56 57 41 56 41 57 48 81 EC F0 00 00 00 48 83 7A 18 00 48 8B F2 48 8B F9");
    L.uiDrawSub = t.Function("fn.uiDrawSubImage", "pictures", "48 83 EC 48 48 8B 41 08 48 8B 48 50 48 8B 49 18 48 85 C9 74 36 83 79 08 04");
    L.rootBundle = t.Fixed("uiRoot.bundle", "notices,gameText", 0xc8, "no resolver yet");
    // The UI bundle's text styles and texts, by name from the game's reflection.
    L.styleSmallText = t.Field("bundle.textStyle", "notices", "keen::FbUiBundle", "namedStyles.defaultStyle");
    L.styleOutline = t.Field("bundle.textStyleOutline", "notices", "keen::FbUiBundle", "namedStyles.defaultStyleOutline");
    L.locaLegendary = t.Field("bundle.locaLegendary", "gameText", "keen::FbUiBundle", "locatags.rpgTerms.rarityLegendary");

    L.saving = t.On("saving");
    L.endChests = t.On("endChests");
    L.travel = t.On("travel");
    L.requests = t.On("requests");
    L.menu = t.On("menu");
    L.arrival = t.On("arrival");
    L.notices = t.On("notices");
    L.gameText = t.On("gameText");
    L.pictures = t.On("pictures");
}

} // namespace hhp_layout
