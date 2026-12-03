#include "impact_watch.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include "greeneye.h"
#include "notice.h"

namespace hhp::impact_watch {
namespace {

constexpr uint64_t kPollMs = 10000;
constexpr uint64_t kFullRepeatMs = 5 * 60000;
constexpr int64_t kFirstTail = 1 << 20;   // on load: the log's last 1 MB holds the latest report
constexpr int64_t kMostNew = 2 << 20;     // more new bytes than this: read only the last part
constexpr int64_t kSkipTo = 512 << 10;

LogParser parser;
std::wstring path;
int64_t offset = -1; // -1: not read yet
std::string carry;   // a line the game has not finished writing
uint64_t polledAt = 0, fullShownAt = 0, failuresSeen = 0;
bool warnedFilling = false;

void Log(const char* s) {
    if (auto* h = greeneye::Host(); h && h->log) h->log(s);
}

std::wstring LogPath() {
    wchar_t exe[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring p(exe, n);
    auto slash = p.find_last_of(L"\\/");
    return (slash == std::wstring::npos ? std::wstring() : p.substr(0, slash + 1)) + L"enshrouded.log";
}

// The log's bytes from offset on (at most kMostNew of them); false when it cannot be read.
bool ReadNew(std::string& out) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(file, &size) != 0;
    if (ok) {
        int64_t from = offset;
        bool partial = false;
        if (from < 0 || size.QuadPart < from) { // first read, or a new game started a new log
            if (from >= 0) {
                parser = LogParser{};
                warnedFilling = false;
                failuresSeen = 0;
            }
            from = size.QuadPart > kFirstTail ? size.QuadPart - kFirstTail : 0;
            partial = from > 0;
            carry.clear();
        } else if (size.QuadPart - from > kMostNew) {
            from = size.QuadPart - kSkipTo;
            partial = true;
            carry.clear();
        }
        const int64_t count = size.QuadPart - from;
        out.assign(size_t(count), '\0');
        LARGE_INTEGER at{};
        at.QuadPart = from;
        DWORD got = 0;
        ok = count == 0 || (SetFilePointerEx(file, at, nullptr, FILE_BEGIN) && ReadFile(file, out.data(), DWORD(count), &got, nullptr));
        out.resize(got);
        offset = from + got;
        if (ok && partial) { // starts mid-line
            auto nl = out.find('\n');
            out.erase(0, nl == std::string::npos ? out.size() : nl + 1);
        }
    }
    CloseHandle(file);
    return ok;
}

void Check(uint64_t now) {
    const float usage = parser.usage;
    if (usage >= 0 && usage < 40.f) warnedFilling = false;
    if (usage >= 50.f && !warnedFilling) {
        warnedFilling = true;
        char line[256];
        sprintf_s(line, "Hollow Halls Progression: the game's impact pool (every hit) is %.0f%% full%s%s%s", usage,
                  parser.grower.empty() ? "" : "; fastest growing impact ", parser.grower.c_str(),
                  parser.grower.empty() ? "" : " (see enshrouded.log)");
        Log(line);
        if (!parser.grower.empty()) {
            sprintf_s(line, "Hollow Halls Progression: that impact has %d running, %d more than in the report before", parser.growerRuns,
                      parser.growerGrowth);
            Log(line);
        }
        char message[512];
        sprintf_s(message, notice::Say(text::ImpactFilling), int(usage + .5f));
        notice::Show(notice::Say(text::Title), message, 15000);
    }
    if (parser.failures > failuresSeen) {
        const uint64_t added = parser.failures - failuresSeen;
        failuresSeen = parser.failures;
        if (!fullShownAt || now - fullShownAt >= kFullRepeatMs) {
            fullShownAt = now;
            char line[200];
            sprintf_s(line, "Hollow Halls Progression: the game's impact pool is full (%llu failed hits in its log just now); hits no longer land until the world is rejoined",
                      static_cast<unsigned long long>(added));
            Log(line);
            notice::Show(notice::Say(text::Title), notice::Say(text::ImpactFull), 20000);
        }
    }
}

}  // namespace

void Poll() {
    const uint64_t now = GetTickCount64();
    if (polledAt && now - polledAt < kPollMs) return;
    polledAt = now;
    if (path.empty()) path = LogPath();
    std::string text;
    if (!ReadNew(text) || text.empty()) return;
    // Whole lines only; the rest waits for the next poll.
    text.insert(0, carry);
    carry.clear();
    auto last = text.rfind('\n');
    if (last == std::string::npos) {
        carry = std::move(text);
        return;
    }
    carry.assign(text, last + 1, std::string::npos);
    text.resize(last + 1);
    parser.Feed(text);
    static bool announced = false;
    if (!announced) {
        announced = true;
        char line[160];
        if (parser.usage >= 0)
            sprintf_s(line, "Hollow Halls Progression: watching the game's impact pool in enshrouded.log (%.1f%% in use)", parser.usage);
        else
            sprintf_s(line, "Hollow Halls Progression: watching the game's impact pool in enshrouded.log (no report yet)");
        Log(line);
    }
    Check(now);
}

}  // namespace hhp::impact_watch
