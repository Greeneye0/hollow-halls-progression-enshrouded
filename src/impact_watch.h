#pragma once
// Early warning for a full impact pool. Every hit in the game, the player's and the enemies', is an
// "impact" from one fixed pool. On 2026-11-16 one impact (the generic attack graph,
// 0c3a7176-9336-47a3-ae98-d9433ac5ffbb) was started once a second and never finished; 18 minutes later
// the pool was full, and from then on no hit landed either way until the world was left. The game says
// so only in its own log (enshrouded.log next to the exe):
//   [I 00:16:36,142] [impact] Allocator Usage: 12.88 Peak: 2'161'696      (High: / Critical: later)
//   [W 00:16:36,142] [impact] Impact 0c3a7176-9336-47a3-ae98-d9433ac5ffbb runs     38 Times
//   [E 00:35:13,657] [impact] Impact System could not allocate impact (collisions)
// The usage line comes with each 1/16 step of the pool, followed by the live count of each impact.
// LogParser reads those lines; Poll (impact_watch.cpp) feeds it the log's new bytes and warns.
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <unordered_map>

namespace hhp::impact_watch {

struct LogParser {
    float usage = -1.f;         // the pool's last reported use, percent (-1: none seen)
    uint64_t failures = 0;      // "could not allocate impact" lines so far
    std::string grower;         // the impact whose live count grew most in the last report
    int growerRuns = 0, growerGrowth = 0;
    std::unordered_map<std::string, int> runs, before; // live counts: this report, the one before

    void Line(std::string_view line) {
        if (line.find("[impact]") == std::string_view::npos) return;
        if (line.find("could not allocate impact") != std::string_view::npos) {
            ++failures;
            return;
        }
        if (auto at = line.find("Allocator Usage"); at != std::string_view::npos) {
            auto colon = line.find(':', at);
            if (colon == std::string_view::npos) return;
            usage = std::strtof(std::string(line.substr(colon + 1, 16)).c_str(), nullptr);
            before.swap(runs);
            runs.clear();
            grower.clear();
            growerRuns = growerGrowth = 0;
            return;
        }
        // "Impact <guid> runs <n> Times"
        auto at = line.find("] Impact ");
        auto word = line.find(" runs ");
        if (at == std::string_view::npos || word == std::string_view::npos || word < at + 9) return;
        std::string id(line.substr(at + 9, word - at - 9));
        while (!id.empty() && id.back() == ' ') id.pop_back();
        const int n = std::atoi(std::string(line.substr(word + 6, 16)).c_str());
        runs[id] = n;
        auto old = before.find(id);
        const int growth = n - (old == before.end() ? 0 : old->second);
        if (growth > growerGrowth) {
            grower = id;
            growerRuns = n;
            growerGrowth = growth;
        }
    }
    void Feed(std::string_view text) {
        while (!text.empty()) {
            auto end = text.find('\n');
            Line(text.substr(0, end));
            if (end == std::string_view::npos) break;
            text.remove_prefix(end + 1);
        }
    }
};

// Once every few seconds from the client's game loop: reads what the game added to its log and shows
// a notice when the pool is half full and growing, and again (at most every 5 minutes) once hits fail.
void Poll();

}  // namespace hhp::impact_watch
