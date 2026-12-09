#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "progress.h"
#include "greeneye.h"
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace hhp::progress {
namespace {

std::mutex g_lock;
std::wstring g_file, g_ini;
std::vector<std::wstring> g_merged;  // stray progress.txt files added in; renamed once the merge is saved
Settings g_settings;
std::map<uint64_t, protocol::Masks> g_players;
bool g_dirty = false;

void Log(const char* s) {
    if (auto* h = greeneye::Host(); h && h->log) h->log(s);
}

bool Switch(const wchar_t* section, const wchar_t* key, bool fallback, const std::wstring& ini) {
    wchar_t value[32]{};
    GetPrivateProfileStringW(section, key, fallback ? L"true" : L"false", value, 32, ini.c_str());
    std::wstring v(value);
    for (auto& c : v) c = wchar_t(towlower(c));
    while (!v.empty() && iswspace(v.back())) v.pop_back();
    while (!v.empty() && iswspace(v.front())) v.erase(v.begin());
    if (v == L"true" || v == L"on" || v == L"yes" || v == L"1") return true;
    if (v == L"false" || v == L"off" || v == L"no" || v == L"0") return false;
    return fallback;
}

constexpr wchar_t kIni[] = L"hollow-halls-progression.ini";

bool Exists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

std::wstring Full(const std::wstring& path) {
    wchar_t out[MAX_PATH * 2]{};
    const DWORD n = GetFullPathNameW(path.c_str(), DWORD(std::size(out)), out, nullptr);
    return n && n < std::size(out) ? std::wstring(out, n) : path;
}

// The same file or folder on disk, however the two paths are spelled (case, short names, junctions, links): compared by
// volume and file id; by the full path text only when either can't be opened.
bool SameFolder(const std::wstring& a, const std::wstring& b) {
    auto id = [](const std::wstring& p, BY_HANDLE_FILE_INFORMATION* info) {
        HANDLE h = CreateFileW(p.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        const bool ok = GetFileInformationByHandle(h, info) != 0;
        CloseHandle(h);
        return ok;
    };
    BY_HANDLE_FILE_INFORMATION x{}, y{};
    if (id(a, &x) && id(b, &y))
        return x.dwVolumeSerialNumber == y.dwVolumeSerialNumber && x.nFileIndexHigh == y.nFileIndexHigh && x.nFileIndexLow == y.nFileIndexLow;
    return _wcsicmp(Full(a).c_str(), Full(b).c_str()) == 0;
}

// The mod.json in dir names this mod ("id": "hollow-halls-progression").
bool HoldsThisMod(const std::wstring& dir) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, (dir + L"mod.json").c_str(), L"rb") || !f) return false;
    char text[4096]{};
    const size_t n = fread(text, 1, sizeof(text) - 1, f);
    fclose(f);
    text[n] = 0;
    const char* key = strstr(text, "\"id\"");
    const char* colon = key ? strchr(key + 4, ':') : nullptr;
    const char* open = colon ? strchr(colon, '"') : nullptr;
    constexpr char kId[] = "hollow-halls-progression";
    return open && _strnicmp(open + 1, kId, sizeof(kId) - 1) == 0 && open[sizeof(kId)] == '"';
}

// The mod's folder in <game>\greeneye\ (beside enshrouded.exe or enshrouded_server.exe): where progress.txt and the
// ini live whichever folder the mod runs from. Kiln runs a mod from its Library (a new folder per version) when the
// player's own folder is in greeneye\, so the folder the loader names can't hold anything that must outlive an update.
// modDir when it is in <game>\greeneye\ (Greeneye Loader, or Kiln's own copy); else the folder there whose mod.json
// is this mod (the player's install, under any name); else <game>\greeneye\hollow-halls-progression\.
std::wstring GameDataDir(const std::wstring& modDir) {
    wchar_t exe[MAX_PATH * 2]{};
    const DWORD n = GetModuleFileNameW(nullptr, exe, DWORD(std::size(exe)));
    if (!n || n >= std::size(exe)) return {};
    std::wstring dir(exe, n);
    const size_t slash = dir.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return {};
    dir.resize(slash + 1);
    const std::wstring root = Full(dir + L"greeneye\\");
    std::wstring mod = modDir.empty() ? std::wstring() : Full(modDir);
    if (!mod.empty() && mod.back() != L'\\') mod += L'\\';
    if (!mod.empty() && _wcsnicmp(mod.c_str(), root.c_str(), root.size()) == 0) return mod;
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW((root + L"*").c_str(), &fd);
    std::wstring found;
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
            const std::wstring d = root + fd.cFileName + L"\\";
            if (HoldsThisMod(d)) {
                found = d;
                break;
            }
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
    return found.empty() ? root + L"hollow-halls-progression\\" : found;
}

void MakeFolders(const std::wstring& file) {
    const size_t slash = file.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return;
    const std::wstring dir = file.substr(0, slash);
    const size_t up = dir.find_last_of(L"\\/");
    if (up != std::wstring::npos) CreateDirectoryW(dir.substr(0, up).c_str(), nullptr);
    CreateDirectoryW(dir.c_str(), nullptr);
}

// One player a line: "<account in hex>=<mask hall 0>,...,<mask hall 5>". merge: OR into what is loaded (beacons
// saved elsewhere are added, none taken away). Returns the players read, -1 when the file can't be opened.
int Load(const std::wstring& file, bool merge) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, file.c_str(), L"rb") || !f) return -1;
    char line[256];
    int players = 0;
    while (fgets(line, sizeof(line), f)) {
        unsigned long long account = 0;
        unsigned m[halls::kHallCount]{};
        static_assert(halls::kHallCount == 6, "progress.txt lines carry six halls");
        if (line[0] == '#' || sscanf_s(line, "%llx=%u,%u,%u,%u,%u,%u", &account, &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 7 || !account)
            continue;
        auto& p = g_players[account];
        for (int h = 0; h < halls::kHallCount; ++h) {
            const uint8_t mask = uint8_t(m[h] & ((1u << halls::kHalls[h].count) - 1));
            if (merge && (mask & ~p.hall[h])) g_dirty = true;
            p.hall[h] = merge ? uint8_t(p.hall[h] | mask) : mask;
        }
        ++players;
    }
    fclose(f);
    return players;
}

// A progress.txt in the folder the mod runs from, when that is not the game's (Kiln's Library), and in the other
// versions beside it (<library>\greeneye\hollow-halls-progression\<version>+<hash>\): beacons saved there by
// 1.0.7 and older are added once, and the file is renamed so a hall reset (ResetOnBossKill) stays reset.
void MergeStray(const std::wstring& modDir) {
    std::vector<std::wstring> files{modDir + L"progress.txt"};
    std::wstring parent = Full(modDir);
    while (!parent.empty() && (parent.back() == L'\\' || parent.back() == L'/')) parent.pop_back();
    const size_t slash = parent.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        parent.resize(slash);
        const size_t up = parent.find_last_of(L"\\/");
        if (up != std::wstring::npos && _wcsicmp(parent.c_str() + up + 1, L"hollow-halls-progression") == 0) {
            WIN32_FIND_DATAW fd{};
            HANDLE find = FindFirstFileW((parent + L"\\*").c_str(), &fd);
            if (find != INVALID_HANDLE_VALUE) {
                do {
                    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
                    const std::wstring file = parent + L"\\" + fd.cFileName + L"\\progress.txt";
                    if (!SameFolder(file, files[0])) files.push_back(file);
                } while (FindNextFileW(find, &fd));
                FindClose(find);
            }
        }
    }
    for (const auto& file : files) {
        // never the game folder's own progress.txt, whatever path reaches it: it is the one kept
        if (!Exists(file) || SameFolder(file, g_file)) continue;
        const int players = Load(file, true);
        if (players < 0) continue;
        g_merged.push_back(file);
        g_dirty = true;
        char text[MAX_PATH * 3];
        sprintf_s(text, "Hollow Halls Progression: added the Return Beacons of %d player(s) saved in %ls", players, file.c_str());
        Log(text);
    }
}

}  // namespace

void Init(const wchar_t* dir) {
    std::lock_guard guard(g_lock);
    const std::wstring base(dir ? dir : L"");
    std::wstring data = GameDataDir(base);
    if (data.empty()) data = base;
    // The ini the player edits: the game folder's, else the one the mod came with
    g_ini = Exists(data + kIni) || base.empty() ? data + kIni : base + kIni;
    const auto& ini = g_ini;
    g_settings.resetOnBoss = Switch(L"Progress", L"ResetOnBossKill", false, ini);
    g_settings.unlockAll = Switch(L"Testing", L"UnlockAll", false, ini);
    if (g_settings.unlockAll) Log("Hollow Halls Progression: testing, every Return Beacon counts as reached ([Testing] UnlockAll=true)");
    g_file = data + L"progress.txt";
    g_players.clear();
    g_merged.clear();
    g_dirty = false;
    const int players = Load(g_file, false);
    if (!base.empty() && !SameFolder(base, data)) {
        char text[MAX_PATH * 3];
        sprintf_s(text, "Hollow Halls Progression: runs from %ls; progress is kept in %ls", base.c_str(), data.c_str());
        Log(text);
        MergeStray(base);
    }
    char text[160];
    sprintf_s(text, "Hollow Halls Progression: loaded the Return Beacons of %d player(s)", int(g_players.size()));
    Log(text);
    (void)players;
    Log(g_settings.resetOnBoss ? "Hollow Halls Progression: a hall's Return Beacons reset when its boss fight is over (ResetOnBossKill=true)"
                               : "Hollow Halls Progression: Return Beacons stay unlocked for good (ResetOnBossKill=false)");
}

const std::wstring& SettingsIni() { return g_ini; }

Settings Current() {
    std::lock_guard guard(g_lock);
    return g_settings;
}

protocol::Masks Get(uint64_t account) {
    std::lock_guard guard(g_lock);
    protocol::Masks m{};
    if (auto it = g_players.find(account); it != g_players.end()) m = it->second;
    if (g_settings.unlockAll)
        for (int h = 0; h < halls::kHallCount; ++h) m.hall[h] = uint8_t((1u << halls::kHalls[h].count) - 1);
    m.resetOnBoss = g_settings.resetOnBoss;
    return m;
}

bool Has(uint64_t account, int hall, int beacon) {
    std::lock_guard guard(g_lock);
    if (g_settings.unlockAll && hall >= 0 && hall < halls::kHallCount && beacon >= 0 && beacon < halls::kHalls[hall].count) return true;
    auto it = g_players.find(account);
    return it != g_players.end() && hall >= 0 && hall < halls::kHallCount && (it->second.hall[hall] >> beacon & 1);
}

bool Unlock(uint64_t account, int hall, int beacon) {
    std::lock_guard guard(g_lock);
    if (!account || hall < 0 || hall >= halls::kHallCount || beacon < 0 || beacon >= halls::kHalls[hall].count) return false;
    auto& mask = g_players[account].hall[hall];
    if (mask >> beacon & 1) return false;
    mask = uint8_t(mask | (1u << beacon));
    g_dirty = true;
    return true;
}

bool ResetHall(uint64_t account, int hall) {
    std::lock_guard guard(g_lock);
    auto it = g_players.find(account);
    if (it == g_players.end() || hall < 0 || hall >= halls::kHallCount || !it->second.hall[hall]) return false;
    it->second.hall[hall] = 0;
    g_dirty = true;
    return true;
}

void Save() {
    std::string text = "# Hollow Halls Progression: the Return Beacons each player has reached.\n"
                       "# <account>=<one mask per hall: Springlands, Revelwood, Nomad Highlands, Veilwater Basin, Albaneve Summits, Kindlewastes>\n"
                       "# Bit 1 is the hall's first beacon. Delete a line to reset that player; edit only while the game or server is closed.\n";
    std::wstring file, temp;
    std::vector<std::wstring> merged;
    {
        std::lock_guard guard(g_lock);
        if (!g_dirty || g_file.empty()) return;
        merged.swap(g_merged);
        for (const auto& [account, m] : g_players) {
            bool any = false;
            for (auto v : m.hall) any = any || v;
            if (!any) continue;
            char line[128];
            sprintf_s(line, "%llx=%u,%u,%u,%u,%u,%u\n", static_cast<unsigned long long>(account), m.hall[0], m.hall[1], m.hall[2],
                      m.hall[3], m.hall[4], m.hall[5]);
            text += line;
        }
        g_dirty = false;
        file = g_file;
    }
    MakeFolders(file);
    temp = file + L".tmp";
    FILE* f = nullptr;
    if (_wfopen_s(&f, temp.c_str(), L"wb") || !f) {
        Log("Hollow Halls Progression: could not write progress.txt");
        std::lock_guard guard(g_lock);
        g_dirty = true;
        g_merged.insert(g_merged.end(), merged.begin(), merged.end());
        return;
    }
    bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
    ok = fclose(f) == 0 && ok;
    if (!ok || !MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        Log("Hollow Halls Progression: could not replace progress.txt");
        std::lock_guard guard(g_lock);
        g_dirty = true;
        g_merged.insert(g_merged.end(), merged.begin(), merged.end());
        return;
    }
    // Saved in the game folder: a stray copy is renamed so it is added only once (a hall reset stays reset)
    for (const auto& stray : merged) {
        const std::wstring done = stray.substr(0, stray.size() - 4) + L".merged.txt";
        MoveFileExW(stray.c_str(), done.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
}

}  // namespace hhp::progress
