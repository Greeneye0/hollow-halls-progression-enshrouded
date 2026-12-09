// Offline test of progress.txt placement (tools/progress_test.bat): run from a mock game folder.
#include "../src/progress.h"
#include "../src/greeneye.h"
#include <cstdio>
#include <cwchar>

static void LogStub(const char* s) { std::printf("log: %s\n", s); }

int wmain(int argc, wchar_t** argv) {
    static GreeneyeHost host{};
    host.log = LogStub;
    greeneye::Host() = &host;
    if (argc < 2) return 2;
    hhp::progress::Init(argv[1]);
    if (argc > 2) hhp::progress::Unlock(hhp::progress::kLocalPlayer, 0, 0);
    hhp::progress::Save();
    const auto m = hhp::progress::Get(hhp::progress::kLocalPlayer);
    std::printf("masks: %u,%u,%u,%u,%u,%u\n", m.hall[0], m.hall[1], m.hall[2], m.hall[3], m.hall[4], m.hall[5]);
    std::printf("ini: %ls\n", hhp::progress::SettingsIni().c_str());
    return 0;
}
