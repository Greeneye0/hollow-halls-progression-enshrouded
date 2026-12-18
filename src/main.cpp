#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "kiln_controls.h"
#include <windows.h>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include "dev_admin.h"
#include "greeneye.h"
#include "ui_commands.h"
#include "halls.h"
#include "host.h"
#include "impact_watch.h"
#include "layout_table.h"
#include "map_link.h"
#include "notice.h"
#include "progress.h"
#include "protocol.h"

namespace {
using namespace hhp;
using hhp_layout::L;
template <class T>
T& at(void* p, size_t n) { return *reinterpret_cast<T*>(static_cast<uint8_t*>(p) + n); }

constexpr const char* kVersion = "1.0.11";
// The game's "Return Beacon" (its name in the game's text tables).
constexpr uint32_t kReturnBeaconLoca = 2316234444u;

using LoopFn = void (*)(void*);
using DispatchFn = void (*)(void*, void*);
using BuildFn = void (*)(void*, void*, void*);
using ButtonFn = uint64_t (*)(uint8_t*, void*);
using EntryFn = uint8_t* (*)(uint8_t*, uint8_t, uint8_t);
using AddFn = void (*)(void*, uint8_t*);
LoopFn nextLoop{}, nextPlay{};
DispatchFn dispatch{};
BuildFn nextBuild{};
ButtonFn nextButton{};
EntryFn makeEntry{};
// The game's action entry (menus and hint bars): 0x48 bytes up to 11-04, 0x50 since the 2026-12-01 patch;
// L.entrySize / L.entryCount from the game's addEntry, the beacons' action from makeEntry (layout_table.cpp).
constexpr size_t kMaxEntrySize = 0x80;

AddFn addEntry{};
void** root = nullptr;
// Client flag: the server allows text chat (read from the chat command's own check; 0 = unknown).
int32_t textChatAllowed = 0;
std::atomic<bool> paused{false}, broken{false};

void Log(const char* s) { greeneye::Host()->log(s); }

// UI snapshots and the live game client are distinct objects. The command loop's live client holds the world, the
// player handle and the chat command dispatch (every offset from the layout table).
void* GameClient(void* app) {
    auto ui = app ? at<void*>(app, L.appUi) : nullptr;
    return ui ? at<void*>(ui, L.uiClient) : nullptr;
}
// The local player: the client world's player position (32.32 fixed point x, y, z) and its handle
// (entity id = (handle & 0x3f) + 1), as in Quick Deposit. Without the position's place the arrival check is off
// (the loading screen then ends on its timeout) instead of reading a wrong field.
bool LocalPosition(uint8_t* world, float& x, float& y, float& z) {
    if (!L.arrival) return false;
    x = float(double(at<int64_t>(world, L.worldPlayerPos)) / 4294967296.0);
    y = float(double(at<int64_t>(world, L.worldPlayerPos + 8)) / 4294967296.0);
    z = float(double(at<int64_t>(world, L.worldPlayerPos + 16)) / 4294967296.0);
    return x > 1.0f && x < 12000.0f && z > 1.0f && z < 12000.0f && std::isfinite(y);
}
uint32_t LocalEntity(void* client) {
    const uint32_t handle = at<uint32_t>(client, L.clientHandle);
    return handle ? (handle & 0x3f) + 1 : 0;
}

// The game numbers its UI commands per build: the chat command only with the table it is numbered for.
bool commandsOk = false;

void SendLine(void* client, std::string_view text) {
    if (!commandsOk) return;
    alignas(8) uint8_t command[0x410]{};
    command[0] = greeneye::uicmd::kSendChat;  // 0x74 before the 2026-12-01 patch
    command[1] = protocol::kChatType;
    std::memcpy(command + 2, text.data(), text.size());
    at<uint16_t>(command, L.chatTextLength) = uint16_t(text.size());
    // The game sends chat only while the server allows text chat, or system lines (type 4).
    // Hidden protocol lines must also reach servers with text chat off, so allow this one send.
    if (!textChatAllowed) {
        dispatch(client, command);
        return;
    }
    auto& allowed = at<uint8_t>(client, size_t(textChatAllowed));
    auto saved = allowed;
    allowed = 1;
    dispatch(client, command);
    allowed = saved;
}

// --- What this player has unlocked, from the host -----------------------------------------------
// A remote host is asked (twice at most) per world whether it runs the mod. Until it answers, the
// client sends nothing else: on a host without the mod the lines would show up as player chat.
enum class HostMod { present, checking, absent };
struct Link {
    void* client{};
    void* world{};
    uint64_t helloAt{}, deadline{};
    int asked{};
    bool absent{};
} link;
std::atomic<bool> hostAnswered{false};
enum class Source { none, local, remote };
struct Known {
    protocol::Masks masks{};
    bool have{};
    Source source{};
    uint64_t askAt{};
} known;
uint64_t hostedAt = 0;

// This game hosts the world (single player, hosting), or did moments ago: the host's player system
// stops while the game pauses (menus, loading), and the chat path must not take over meanwhile. It
// answers from the host's record of this player's account, which can differ from the local player's.
bool Hosting(uint64_t now) {
    if (host::HostsWorld()) {
        hostedAt = now;
        return true;
    }
    return hostedAt && now - hostedAt < 30000;
}
struct Pending {
    uint64_t nonce{}, until{};
    int hall{}, beacon{};
} pending;
// Answers arrive on the chat path (another thread than the command loop); handed over here.
std::atomic<bool> answerReady{false}, travelAnswered{false};
protocol::Masks answeredMasks{};
uint64_t answeredNonce{};
protocol::Answer answeredCode{};
SRWLOCK answerLock = SRWLOCK_INIT;

void OnHostAnswer(std::string_view line) {
    protocol::Masks m{};
    uint64_t nonce = 0;
    protocol::Answer code{};
    AcquireSRWLockExclusive(&answerLock);
    if (line == protocol::kHelloReply) hostAnswered = true;
    else if (protocol::ParseMasks(line, m)) answeredMasks = m, answerReady = true, hostAnswered = true;
    else if (protocol::ParseAnswer(line, nonce, code)) answeredNonce = nonce, answeredCode = code, travelAnswered = true;
    ReleaseSRWLockExclusive(&answerLock);
}

HostMod CheckHost(void* client, void* world) {
    if (Hosting(GetTickCount64()) || hostAnswered) return HostMod::present;
    const auto now = GetTickCount64();
    if (link.client != client || link.world != world || !link.deadline) link = {client, world, now + 3000, now + 15000};
    // Ask twice (3 s and 9 s after joining), in case the first hello is lost while the world loads.
    if (link.asked < 2 && now >= link.helloAt) {
        ++link.asked;
        link.helloAt = now + 6000;
        SendLine(client, protocol::kHello);
        Log(link.asked == 1 ? "Hollow Halls Progression: asking the host whether it runs the mod" : "Hollow Halls Progression: asking the host again");
    }
    if (now < link.deadline) return HostMod::checking;
    if (!link.absent) {
        link.absent = true;
        Log("Hollow Halls Progression: host did not answer; beacon travel is off in this world");
    }
    return HostMod::absent;
}

int HallAt(float x, float y, float z) {
    for (const auto& b : halls::kBoxes)
        if (x >= b.minX && x < b.maxX && y >= b.minY && y < b.maxY && z >= b.minZ && z < b.maxZ) return b.hall;
    return -1;
}

int Count(uint8_t mask) {
    int n = 0;
    for (; mask; mask &= uint8_t(mask - 1)) ++n;
    return n;
}

// New beacons and resets since the last answer, as notices. The first answer in a world, or the first
// from another source, only sets what is known.
void Accept(const protocol::Masks& now, Source source) {
    if (known.have && known.source == source) {
        for (int h = 0; h < halls::kHallCount; ++h) {
            const uint8_t was = known.masks.hall[h], is = now.hall[h];
            if (was && !is && now.resetOnBoss) {
                notice::Show(notice::Say(text::Title), notice::Say(text::Reset), 7000);
                continue;
            }
            for (int b = 0; b < halls::kHalls[h].count; ++b) {
                if (!(is >> b & 1) || (was >> b & 1)) continue;
                char message[512];
                sprintf_s(message, notice::Say(text::Reached), unsigned(halls::ShownNumber(h, b)), unsigned(halls::kHalls[h].count));
                notice::Show(notice::Say(text::Title), message, 7000);
                char line[160];
                sprintf_s(line, "Hollow Halls Progression: notice: Return Beacon %d of %d reached in hall %d", halls::ShownNumber(h, b), int(halls::kHalls[h].count), h);
                Log(line);
            }
        }
    } else if (known.have) {
        char line[200];
        sprintf_s(line, "Hollow Halls Progression: beacons now %s; no notices for this reading (Springlands %u)",
                  source == Source::local ? "read from this game's own record" : "asked of the host over chat", unsigned(now.hall[0]));
        Log(line);
    }
    known.masks = now;
    known.have = true;
    known.source = source;
    map_link::Publish(now.hall, halls::kHallCount, true); // the world map mod's beacon numbers
}

std::atomic<int> clickedHall{-1}, clickedBeacon{-1};

// --- The loading screen during a journey (as Town Portal's arrival) ----------------------------
// It covers the screen from the click until the area round the beacon has loaded here. The game's
// own signal is the client's "ready for gameplay" byte: it drops to 0 when the teleport reaches this
// client and returns to 1 once the area has loaded. Its offset is read from the instruction that
// stores it. A short hop may never drop it; then smooth frames after arriving decide.
constexpr uint64_t kArrivalTimeoutMs = 15000;
constexpr double kHitchMs = 45.0;
int32_t areaReady = 0;  // game client offset of the ready-for-gameplay byte
struct Arrival {
    uint64_t since{}, arrivedAt{}, nativeReadyAt{}, smoothSince{};
    bool sawLoading{};
    float x{}, y{}, z{};
} arrival;
double typicalFrameMs = 0.0;

int ReadAreaReady(void* client) {
    if (!areaReady || !client) return -1;
    __try {
        return at<uint8_t>(client, size_t(areaReady)) ? 1 : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

void BeginArrival(int hall, int beacon) {
    const auto& b = halls::kBeacons[halls::kHalls[hall].first + beacon];
    arrival = {GetTickCount64(), 0, 0, 0, false, b.x, b.y + 0.5f, b.z + 2.0f};
    char caption[256];
    sprintf_s(caption, notice::Say(text::Travelling), unsigned(halls::ShownNumber(hall, beacon)));
    notice::ShowLoading(hall, caption);
    notice::SetLoadingProgress(0.08f);
}

void EndArrival(const char* line) {
    notice::HideLoading();
    arrival = {};
    if (line) Log(line);
}

// The estimate shown as "Loading… N%": each stage creeps toward the next while it waits.
void Progress(float from, float to, uint64_t since, uint64_t now) {
    notice::SetLoadingProgress(from + (to - from) * float(1.0 - std::exp(-double(now - since) / 4000.0)));
}

void CheckArrival(void* client, bool positioned, float px, float pz) {
    if (!arrival.since) return;
    const uint64_t now = GetTickCount64();
    const int ready = ReadAreaReady(client);
    if (ready == 0) arrival.sawLoading = true;
    if (now - arrival.since > kArrivalTimeoutMs) {
        char line[192];
        sprintf_s(line, "Hollow Halls Progression: loading screen timed out (area flag %d, saw loading %d, %.1f m from the beacon)", ready,
                  int(arrival.sawLoading), positioned ? std::sqrt((px - arrival.x) * (px - arrival.x) + (pz - arrival.z) * (pz - arrival.z)) : -1.0f);
        EndArrival(line);
        return;
    }
    const float dx = px - arrival.x, dz = pz - arrival.z;
    if (!positioned || dx * dx + dz * dz > 8.0f * 8.0f) {  // not moved yet
        Progress(0.2f, 0.55f, arrival.since, now);
        return;
    }
    if (!arrival.arrivedAt) arrival.arrivedAt = now;
    // Streaming shows up as long frames: a frame over 45 ms and over twice the usual time.
    static LARGE_INTEGER frequency{}, last{};
    if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    const double frameMs = last.QuadPart ? double(counter.QuadPart - last.QuadPart) * 1000.0 / double(frequency.QuadPart) : 0.0;
    last = counter;
    const bool hitch = frameMs > kHitchMs && frameMs > 2.0 * typicalFrameMs;
    if (frameMs > 0.0 && frameMs < 1000.0 && (!hitch || typicalFrameMs == 0.0))
        typicalFrameMs = typicalFrameMs == 0.0 ? frameMs : typicalFrameMs * 0.9 + frameMs * 0.1;
    if (hitch || !arrival.smoothSince) arrival.smoothSince = now;
    Progress(0.6f, 0.95f, arrival.arrivedAt, now);
    char line[128];
    if (arrival.sawLoading) {
        // The game's signal dropped and is back: a short pause lets the first loaded frames reach
        // the screen before the cover fades.
        if (ready != 1) {
            arrival.nativeReadyAt = 0;
            return;
        }
        if (!arrival.nativeReadyAt) arrival.nativeReadyAt = now;
        if (now - arrival.nativeReadyAt < 400) return;
        sprintf_s(line, "Hollow Halls Progression: arrived; the game reports the area loaded after %llu ms",
                  static_cast<unsigned long long>(now - arrival.since));
        EndArrival(line);
        return;
    }
    // The signal never dropped (not found, or a hop too short to reset it): two seconds after
    // arriving, then a second of smooth frames.
    if (now - arrival.arrivedAt < 2000 || now - arrival.smoothSince < 1000) return;
    sprintf_s(line, "Hollow Halls Progression: arrived; loading screen held %llu ms", static_cast<unsigned long long>(now - arrival.since));
    EndArrival(line);
}

void Travel(void* client, int hall, int beacon) {
    if (!kiln_controls::link.enabled) return;
    const auto now = GetTickCount64();
    if (pending.nonce && now < pending.until) {
        notice::Show(notice::Say(text::Title), notice::Say(text::Busy), 3000);
        return;
    }
    if (Hosting(now)) {
        const auto answer = host::TravelLocal(hall, beacon);
        if (answer != protocol::Answer::queued) {
            notice::Show(notice::Say(text::Title),
                         notice::Say(answer == protocol::Answer::locked ? text::Locked : answer == protocol::Answer::busy ? text::Busy : text::Failed), 4000);
            return;
        }
        BeginArrival(hall, beacon);
        notice::SetLoadingProgress(0.2f);
    } else {
        const auto mod = CheckHost(client, at<void*>(client, L.clientWorld));
        if (mod != HostMod::present) {
            notice::Show(notice::Say(text::Title), notice::Say(mod == HostMod::checking ? text::Checking : text::Missing), 6000);
            return;
        }
        static uint64_t lastNonce = 0;
        lastNonce = now > lastNonce ? now : lastNonce + 1;
        pending = {lastNonce, now + 8000, hall, beacon};
        char line[64];
        int n = protocol::FormatTravel(line, sizeof(line), {pending.nonce, hall, beacon});
        if (n <= 0) return;
        SendLine(client, {line, size_t(n)});
        BeginArrival(hall, beacon);
    }
    // Back to play, as a finished map hold in Embervale Teleport does.
    alignas(8) uint8_t openPlay[0x410]{};
    openPlay[0] = 0x01;
    openPlay[1] = 1;
    dispatch(client, openPlay);
}

#ifdef HHP_DEV
void DevTrip();
#endif

// Every frame from the command loop.
void ClientFrame(void* app) {
    auto& controls=kiln_controls::link;
    if(controls.Poll("hollow-halls-progression")) {
        controls.Field(1,controls.enabled);
        bool show=hhp::notice::Banners();
        if(controls.Field(2,show) && WritePrivateProfileStringW(L"Messages",L"ShowNotices",show?L"true":L"false",progress::SettingsIni().c_str()))
            hhp::notice::Banners(show);
        controls.Done();
    }

    auto* client = GameClient(app);
    auto* world = client ? at<void*>(client, L.clientWorld) : nullptr;
    float x = 0, y = 0, z = 0;
    const bool positioned = world && LocalPosition(static_cast<uint8_t*>(world), x, y, z);
    host::SetClient(world ? client : nullptr, positioned, x, y, z, world ? LocalEntity(client) : 0);
    static void* lastWorld = nullptr;
    if (!world || world != lastWorld) {
        // A new session can reuse the old client and world addresses, so forget the old host here.
        link = {};
        hostAnswered = false;
        known = {};
        hostedAt = 0;
        map_link::Publish(known.masks.hall, halls::kHallCount, false);
        pending = {};
        clickedHall = -1;
        lastWorld = world;
        if (arrival.since) EndArrival(nullptr);
        if (!world) {
            notice::Clear();
            return;
        }
    }
    CheckArrival(client, positioned, x, z);
#ifdef HHP_DEV
    // Development builds: greeneye\hollow-halls-progression\loadtest.txt holding a hall number (0-5)
    // shows its loading screen for eight seconds without travelling, then the file is deleted.
    static uint64_t testAt = 0, testUntil = 0;
    if (const auto t = GetTickCount64(); t >= testAt) {
        testAt = t + 1000;
        if (testUntil && t >= testUntil) {
            testUntil = 0;
            notice::HideLoading();
        }
        const auto file = std::wstring(greeneye::Host()->modDir) + L"loadtest.txt";
        FILE* f = nullptr;
        if (!_wfopen_s(&f, file.c_str(), L"rb") && f) {
            int testHall = -1;
            const int read = fscanf_s(f, "%d", &testHall);
            fclose(f);
            DeleteFileW(file.c_str());
            if (read == 1 && testHall >= 0 && testHall < halls::kHallCount) {
                char caption[256];
                sprintf_s(caption, notice::Say(text::Travelling), 1u);
                notice::ShowLoading(testHall, caption);
                notice::SetLoadingProgress(0.6f);
                testUntil = t + 8000;
            }
        }
    }
    DevTrip();
#endif
    const auto now = GetTickCount64();
    const int hall = positioned ? HallAt(x, y, z) : -1;
    if (Hosting(now)) {
        // Hosting (or single player): the record is right here. Paused meanwhile: nothing changes.
        if (host::HostsWorld() && now >= known.askAt) {
            known.askAt = now + 500;
            Accept(host::LocalMasks(), Source::local);
        }
    } else if (CheckHost(client, world) == HostMod::present) {
        if (answerReady.exchange(false)) {
            AcquireSRWLockShared(&answerLock);
            auto m = answeredMasks;
            ReleaseSRWLockShared(&answerLock);
            Accept(m, Source::remote);
        }
        if (travelAnswered.exchange(false)) {
            AcquireSRWLockShared(&answerLock);
            const auto nonce = answeredNonce;
            const auto code = answeredCode;
            ReleaseSRWLockShared(&answerLock);
            if (nonce == pending.nonce && code == protocol::Answer::queued) notice::SetLoadingProgress(0.2f);
            if (nonce == pending.nonce && code != protocol::Answer::queued) {
                EndArrival("Hollow Halls Progression: the host refused the journey");
                notice::Show(notice::Say(text::Title),
                             notice::Say(code == protocol::Answer::locked ? text::Locked : code == protocol::Answer::busy ? text::Busy : text::Failed), 4000);
            }
            if (nonce == pending.nonce) pending = {};
        }
        // Asked every two seconds inside a hall (new beacons show soon), every 20 s elsewhere.
        if (now >= known.askAt) {
            known.askAt = now + (hall >= 0 || !known.have ? 2000 : 20000);
            SendLine(client, protocol::kQuery);
        }
    }
    const int h = clickedHall.exchange(-1);
    if (h >= 0) Travel(client, h, clickedBeacon.load());
    // A beacon clicked on the world map mod's dungeon map (only one it showed as reached)
    int mapHall = -1, mapBeacon = -1;
    if (map_link::TakeRequest(mapHall, mapBeacon) && mapHall < halls::kHallCount && mapBeacon < halls::kHalls[mapHall].count)
        Travel(client, mapHall, mapBeacon);
}

void SafeClient(void* app) {
    __try {
        ClientFrame(app);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        broken = true;
        Log("Hollow Halls Progression: client disabled after invalid game state");
    }
}

void LoopHook(void* app) {
    greeneye::Lease lease;
    nextLoop(app);
    if (lease && !paused && !broken) SafeClient(app);
    if (lease && !paused) impact_watch::Poll(); // every 10 s: is the game's hit pool filling up?
}

// A fault while drawing leaves the game's UI layers unbalanced (the layer it was in is never
// ended), and the game's next new layer then stops the game. So the first fault ends this mod's
// drawing for the session, and where it happened is logged for a bug report.
std::atomic<bool> drawingOff{false};
int DrawFault(EXCEPTION_POINTERS* info) {
    char line[200];
    auto* module = static_cast<uint8_t*>(static_cast<void*>(GetModuleHandleW(nullptr)));
    const auto* address = static_cast<uint8_t*>(info->ExceptionRecord->ExceptionAddress);
    HMODULE owner{};
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(address), &owner);
    sprintf_s(line, "Hollow Halls Progression: drawing failed (exception %08lx at %s+0x%llx); notices and the loading screen are off until restart",
              info->ExceptionRecord->ExceptionCode, owner == reinterpret_cast<HMODULE>(module) ? "game" : "module",
              static_cast<unsigned long long>(address - static_cast<const uint8_t*>(static_cast<void*>(owner ? owner : reinterpret_cast<HMODULE>(module)))));
    Log(line);
    return EXCEPTION_EXECUTE_HANDLER;
}
void DrawNotice() {
    __try {
        notice::Draw();
    } __except (DrawFault(GetExceptionInformation())) {
        drawingOff = true;
        notice::Clear();
    }
}
void PlayHook(void* self) {
    greeneye::Lease lease;
    if (lease && !paused && !drawingOff) DrawNotice();
    nextPlay(self);
}

// --- The map marker menu ------------------------------------------------------------------------
// The world map builds a clicked marker's menu (Fast Travel / Send Ping / Set as Waypoint) as up to
// 16 entries of 0x48 bytes (count at +0x480; 0x50 and +0x500 since 2026-12-01), drawn by the game's ContextMenuWindow as its stone
// buttons. For a Hollow Halls marker one entry per unlocked beacon is added: action 0x5b (no input
// binding, ignored by the map's own handlers), enabled, with its own label at +0x20 (text, length,
// FNV-1a hash). A click is caught where the window draws each entry (it returns 1 when clicked).
struct MenuEntry {
    uint8_t* entry;
    int hall, beacon;
};
MenuEntry menuEntries[16];
int menuCount = 0;
char labels[16][128];
std::string beaconWord;
int beaconWordLang = -1;

uint64_t Fnv64(const char* s, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; ++i) h = (h ^ uint8_t(s[i])) * 0x100000001b3ull;
    return h;
}

// The game's word in the current language, else the mod's own.
void UpdateBeaconWord() {
    const int lang = int(notice::Language());
    if (lang != beaconWordLang) {
        beaconWord = notice::GameText(kReturnBeaconLoca);
        if (beaconWord.empty() || beaconWord.size() > 96) beaconWord = notice::Say(text::ReturnBeacon);
        beaconWordLang = lang;
    }
}

// A Hollow Halls entrance marker: within 40 m of one (marker +0x10 / +0x20: 32.32 fixed x / z).
int HallOfMarker(void* marker) {
    const double mx = double(at<int64_t>(marker, L.markerPos)) / 4294967296.0, mz = double(at<int64_t>(marker, L.markerPos + 16)) / 4294967296.0;
    for (int h = 0; h < halls::kHallCount; ++h) {
        const double dx = mx - halls::kHalls[h].entranceX, dz = mz - halls::kHalls[h].entranceZ;
        if (dx * dx + dz * dz <= 40.0 * 40.0) return h;
    }
    return -1;
}

void AddBeacons(uint8_t* entries, void* marker) {
    menuCount = 0;
    if (!kiln_controls::link.enabled || !entries || !marker || !L.menu) return;
    const int hall = HallOfMarker(marker);
    if (hall < 0) return;
    const uint8_t mask = Hosting(GetTickCount64()) ? host::LocalMasks().hall[hall] : known.masks.hall[hall];
    if (!mask) return;
    notice::PrepareLoading(hall);  // the picture is ready by the time a beacon is chosen
    UpdateBeaconWord();
    // In the order shown (the order you reach them), not the stored one
    for (int shown = 1; shown <= halls::kHalls[hall].count; ++shown) {
        const int b = halls::BeaconShownAs(hall, shown);
        if (!(mask >> b & 1) || at<uint8_t>(entries, L.entryCount) >= 16 || menuCount >= 16) continue;
        auto& label = labels[menuCount];
        const int n = sprintf_s(label, "%s %d", beaconWord.c_str(), shown);
        if (n <= 0) continue;
        alignas(16) uint8_t entry[kMaxEntrySize]{};
        makeEntry(entry, L.beaconAction, 1);
        at<const char*>(entry, L.entryLabel) = label;
        at<uint64_t>(entry, L.entryLabel + 8) = uint64_t(n);
        at<uint64_t>(entry, L.entryLabel + 16) = Fnv64(label, size_t(n));
        // the label counts as set: +0x1b up to 11-04; since 12-01 the label is optional with its has-value byte at
        // +0x38, and the button drew no text with only +0x1b set (blank Return Beacon buttons, 2026-12-02)
        at<uint8_t>(entry, L.entryLabelSet) = 1;
        const uint8_t index = at<uint8_t>(entries, L.entryCount);
        addEntry(entries, entry);
        menuEntries[menuCount++] = {entries + size_t(index) * L.entrySize, hall, b};
    }
}

#ifdef HHP_DEV
// Development builds: greeneye\hollow-halls-progression\trip.txt holding "hall number" (hall 0-5, the beacon number
// as the menu shows it) takes the same path as clicking that beacon on the world map's menu: the host's checks,
// the loading screen and the arrival. It first logs the labels the hall's menu would show. Polled once a second;
// the file is deleted when read. For tests without the mouse or focus (MCP enshrouded_halls_trip).
void DevTrip() {
    static uint64_t nextAt = 0;
    const auto t = GetTickCount64();
    if (t < nextAt) return;
    nextAt = t + 1000;
    const auto file = std::wstring(greeneye::Host()->modDir) + L"trip.txt";
    FILE* f = nullptr;
    if (_wfopen_s(&f, file.c_str(), L"rb") || !f) return;
    int hall = -1, shown = -1;
    const int read = fscanf_s(f, "%d %d", &hall, &shown);
    fclose(f);
    DeleteFileW(file.c_str());
    char line[1024];
    if (read != 2 || hall < 0 || hall >= halls::kHallCount || shown < 1 || shown > halls::kHalls[hall].count) {
        Log("Hollow Halls Progression [dev]: trip.txt needs \"hall number\" (hall 0-5, the beacon number shown in the menu)");
        return;
    }
    const int beacon = halls::BeaconShownAs(hall, shown);
    const uint8_t mask = Hosting(t) ? host::LocalMasks().hall[hall] : known.masks.hall[hall];
    // The game's word is read only inside a UI frame (the menu build): outside one the game's text lookup faults.
    const std::string word = beaconWord.empty() ? std::string(notice::Say(text::ReturnBeacon)) : beaconWord;
    int n = sprintf_s(line, "Hollow Halls Progression [dev]: trip test: hall %d beacon %d (stored %d, %s); menu would show (%s word):", hall,
                      shown, beacon, mask >> beacon & 1 ? "reached" : "NOT reached", beaconWord.empty() ? "the mod's" : "the game's");
    int listed = 0;
    for (int s2 = 1; s2 <= halls::kHalls[hall].count && n > 0 && n < int(sizeof(line)) - 140; ++s2) {
        const int b = halls::BeaconShownAs(hall, s2);
        if (!(mask >> b & 1)) continue;
        const int k = sprintf_s(line + n, sizeof(line) - size_t(n), " [%s %d]", word.c_str(), s2);
        if (k > 0) n += k;
        ++listed;
    }
    if (!listed && n > 0) sprintf_s(line + n, sizeof(line) - size_t(n), " nothing (no beacon reached here)");
    Log(line);
    if (!L.travel && Hosting(t)) Log("Hollow Halls Progression [dev]: trip test: travel is off in this game version");
    clickedBeacon = beacon;
    clickedHall = hall;
}
#endif

void SafeAddBeacons(uint8_t* entries, void* marker) {
    __try {
        AddBeacons(entries, marker);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        menuCount = 0;
        broken = true;
        Log("Hollow Halls Progression: map menu disabled after invalid game state");
    }
}

void BuildHook(void* entries, void* mapState, void* marker) {
    greeneye::Lease lease;
    nextBuild(entries, mapState, marker);
    if (lease && !paused && !broken) SafeAddBeacons(static_cast<uint8_t*>(entries), marker);
}

uint64_t ButtonHook(uint8_t* entry, void* style) {
    greeneye::Lease lease;
    const uint64_t result = nextButton(entry, style);
    if (lease && (result & 0xff)) {
        for (int i = 0; i < menuCount; ++i) {
            // by its label only: the map mod puts its Dungeon Map entry above the beacons, which moves them down one
            if (at<const char*>(entry, L.entryLabel) != labels[i]) continue;
            clickedBeacon = menuEntries[i].beacon;
            clickedHall = menuEntries[i].hall;
            menuCount = 0;
            break;
        }
    }
    return result;
}

bool Prepare() {
    paused = true;
    if (!host::Prepare()) {
        paused = false;
        return false;
    }
    progress::Save();
    notice::Clear();
    notice::StopLoading();
    map_link::Withdraw(); // the map mod offers no journeys while this generation is gone
    return true;
}
bool Ready() { return true; }
void Resume() {
    paused = false;
    host::Resume();
    map_link::Publish(known.masks.hall, halls::kHallCount, known.have);
}
}  // namespace

GREENEYE_MOD_START {
    if (!greeneye::HostHasHooks(host) || !host->find || !host->read || !host->redirectCall) return false;
    greeneye::UseHost(host);
    if (!greeneye::ClaimProcess(L"HollowHallsProgression", host)) return false;
    const bool serverSide = host->side == kGreeneyeServer;
    progress::Init(host->modDir);
    progress::Save(); // writes beacons added from a stray progress.txt (Kiln's Library) at once
    // Every game value this mod uses, found in this game version; a feature whose values are missing is off.
    {
        layout::Table table(layout::GameSource(host, Log), "Hollow Halls Progression");
        hhp_layout::Resolve(table, !serverSide);
        notice::SetOffFeatures(table.Report());
    }
    const bool hostSide = host::Init(host);
    if (!hostSide && serverSide) return false;
    host::OnAnswer(OnHostAnswer);
    char line[160];
    if (serverSide) {
        dev_admin::Init(host);
        sprintf_s(line, "Hollow Halls Progression %s: server companion loaded", kVersion);
        Log(line);
        return true;
    }
    if (!L.menu && !L.requests && !L.arrival && !L.notices) {
        Log("Hollow Halls Progression: this game version is not supported yet; the map menu is off");
        return true; // the host side (beacons saved for players) may still be running
    }
    makeEntry = reinterpret_cast<EntryFn>(L.makeEntry);
    addEntry = reinterpret_cast<AddFn>(L.addEntry);
    root = L.uiRoot;
    if (L.notices && !notice::Init(host, root)) Log("Hollow Halls Progression: notice bindings unavailable");
    textChatAllowed = L.requests ? int32_t(L.textChatAllowed) : 0;
    areaReady = L.arrival ? int32_t(L.areaReady) : 0;
    dispatch = reinterpret_cast<DispatchFn>(L.send);
    commandsOk = L.send && greeneye::uicmd::TableMatches(L.send, [host](const void* p, void* out, size_t n) { host->read(p, out, n); });
    if (!commandsOk) Log("Hollow Halls Progression: travel requests off: the game's UI commands are numbered differently in this game version");
    if (L.menu) {
        nextBuild = reinterpret_cast<BuildFn>(host->redirectCall(L.buildCall, reinterpret_cast<void*>(BuildHook)));
        nextButton = reinterpret_cast<ButtonFn>(host->redirectCall(L.buttonCall, reinterpret_cast<void*>(ButtonHook)));
    }
    if (L.loop) nextLoop = reinterpret_cast<LoopFn>(host->hook(L.loop, reinterpret_cast<void*>(LoopHook), 13, nullptr, 0));
    if (L.play) nextPlay = reinterpret_cast<LoopFn>(host->hook(L.play, reinterpret_cast<void*>(PlayHook), 18, nullptr, 0));
    if ((L.menu && (!nextBuild || !nextButton)) || (L.loop && !nextLoop) || (L.play && !nextPlay)) {
        paused = true;
        Log("Hollow Halls Progression: hook installation failed");
        return false;
    }
    sprintf_s(line, "Hollow Halls Progression %s: click a Hollow Halls on the world map to travel to its Return Beacons", kVersion);
    Log(line);
    return true;
}
GREENEYE_MOD_HOT {
    static const GreeneyeHot api{sizeof(GreeneyeHot), Prepare, Ready, Resume};
    return &api;
}
BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(instance);
    return TRUE;
}
