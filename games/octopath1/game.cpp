// Octopath Traveler (010057D006492000): scaffold made from games/octopath2. UE4 on NVN.
// TODO: system_resource_size (main.npdm META +0x14), base game build ID, UE4 pak/shader-cache layout (see import/),
// and which of octopath2's runtime fixes (runtime/src/nvn, gated on game id) this game needs.
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <nx/game.h>
#include <nx/runtime.h>

#include "platform.h"

namespace nx {

const game::Info game::kInfo = {
    "octopath1",
    "Octopath Traveler",
    0x010057D006492000ull,
    "io.github.octopath1recomp",
    "private/octopath1",
    0 /* TODO main.npdm META +0x14 (system resource size): 0 until read from the game's main.npdm */,
    nullptr /* TODO build ID of the base game: null accepts any build until it is known */
};

static constexpr const char* kPerfBuildTag = "v0.1.0-beta";

namespace {

// Forward guest stderr assertion messages to nx.log before calling the real fputs.
void fputs_logged(CPU& c) {
    static const uint64_t real = find_symbol("fputs");
    const char* s = reinterpret_cast<const char*>(c.x[0]);
    if (s) {
        std::string line(s, strnlen(s, 1024));
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
        log("[guest fputs] %s", line.c_str());
    }
    if (real) call(c, real);
    else c.x[0] = 0;
}

// Log UE4 guest thread names (first 64) then forward to sdk.nso's real nn::os::SetThreadName.
void set_thread_name_logged(CPU& c) {
    static const uint64_t real = find_symbol("_ZN2nn2os13SetThreadNameEPNS0_10ThreadTypeEPKc");
    static std::atomic<uint32_t> n{0};
    const char* name = reinterpret_cast<const char*>(c.x[1]);
    if (name && n.fetch_add(1, std::memory_order_relaxed) < 64) {
        char buf[64] = {};
        std::strncpy(buf, name, sizeof(buf) - 1);
        log("[thread-name] type=%llx name=%s", (unsigned long long)c.x[0], buf);
    }
    if (real) call(c, real);
}

}  // namespace

NX_HLE("fputs", fputs_logged);
NX_HLE("_ZN2nn2os13SetThreadNameEPNS0_10ThreadTypeEPKc", set_thread_name_logged);

void game::after_init() {
    game::renderer_start();
#if defined(_WIN32)
    if (!std::getenv("NX_GAME_LANGUAGES")) _putenv_s("NX_GAME_LANGUAGES", "en-us ja fr de it es ko zh-hans zh-hant");
#else
    setenv("NX_GAME_LANGUAGES", "en-us ja fr de it es ko zh-hans zh-hant", 0);
#endif
}

void game::renderer_start() {
    static std::atomic<bool> started{false};
    if (started.exchange(true)) return;
    log("octopath1 build: %s (bring-up: conservative UE4 defaults, no per-game Mali tweaks yet)", kPerfBuildTag);
#if defined(__ANDROID__)
    // Generic UE4-on-NVN defaults carried over from octopath2. The octopath2-specific Mali optimisations
    // (SPIR-V rewrites, FP16 post-fx, early tests, write-back skipping, texture tricks) are NOT enabled here:
    // add them one by one once the game boots, testing each on its own.
    setenv("NX_CLEARS_V2", "1", 0);
    setenv("NX_LOAD_CLEAR", "0", 0);
    // Keep D32_SFLOAT_S8_UINT: UE4 uses reverse-Z depth.
    setenv("NX_D24S8", "0", 0);
    setenv("NX_WORKER_LITTLE", "0", 0);
    setenv("NX_BUFFER_CACHE_MB", "48", 0);
    setenv("NX_CMD_BUDGET_MB", "64", 0);
    setenv("NX_IMAGE_VRAM_MB", "300", 0);
#endif
}

void game::first_frame() {
    log("octopath1: first frame presented!");
}

}  // namespace nx
