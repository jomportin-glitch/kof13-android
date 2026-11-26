// The King of Fighters XIII Global Match (0100DC701A388000):
// what the shared runtime needs to know about the game, and what only KOF XIII needs.
// SNK / Safari Games engine on NVN (RomFS shader/*.pso & *.vso BNSH + embedded BNSH in main); Wwise audio (AudioOut /
// hwopus); films through nn::movie (subsdk1 multimedia.nss, replaced by hle_movie.cpp).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <nx/game.h>
#include <nx/runtime.h>

#include "platform.h"
#include "roguelike.h"

#if defined(__ANDROID__)
namespace nx::plat {
void notify_custom_ui(int what);
}
#endif

namespace nx {

const game::Info game::kInfo = {"kof13", "The King of Fighters XIII Global Match", 0x0100DC701A388000ull,
                                "io.github.kof13recomp", "private/kof13", 0 /* main.npdm: system_resource_size = 0 */};

namespace {

void glslc_fail(CPU& c) {
    log("kof13: %s called: run-time shader compilation is not supported", hle_current_name());
    c.x[0] = 0;
}

void glslc_nop(CPU& c) { c.x[0] = 0; }

// Copy every fputs line into the log (assertion / diagnostic messages), then forward to the real one.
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

// Disable nn::mem::StandardAllocator's thread-local heap cache if the 3-arg variant is ever linked;
// 2-arg Initialize(void*, size_t) has no TLS cache flag.
void std_alloc_init(CPU& c) {
    static const uint64_t real = find_symbol("_ZN2nn3mem17StandardAllocator10InitializeEPvmb");
    c.x[3] = 0;
    if (real) call(c, real);
}

}  // namespace

NX_HLE("fputs", fputs_logged);
NX_HLE("_ZN2nn3mem17StandardAllocator10InitializeEPvmb", std_alloc_init);

NX_HLE("glslcInitialize", glslc_fail);
NX_HLE("glslcCompile", glslc_fail);
NX_HLE("glslcCompilePreSpecialized", glslc_fail);
NX_HLE("glslcCompileSpecialized", glslc_fail);
NX_HLE("glslcFinalize", glslc_nop);
NX_HLE("glslcSetAllocator", glslc_nop);
NX_HLE("glslcGetDefaultOptions", glslc_nop);
NX_HLE("glslcGetVersion", glslc_nop);

static uint64_t find_main_fn(const LoadedModule* m, uint64_t hint_off, const uint8_t* sig, size_t len) {
    if (!m || !m->info || m->info->text_size < len) return 0;
    const uint64_t text_end = m->base + m->info->text + m->info->text_size;
    const uint64_t hinted = m->base + hint_off;
    if (hint_off >= m->info->text && hinted + len <= text_end &&
        std::memcmp(reinterpret_cast<const void*>(hinted), sig, len) == 0) {
        return hinted;
    }
    const uint8_t* begin = reinterpret_cast<const uint8_t*>(m->base + m->info->text);
    const uint8_t* end = reinterpret_cast<const uint8_t*>(text_end);
    for (const uint8_t* p = begin; p + len <= end; p += 4) {
        if (std::memcmp(p, sig, len) == 0) return reinterpret_cast<uint64_t>(p);
    }
    return 0;
}

static void install_movie_wrapper_hooks() {
    // VideoDecoderWrapper (0x308 bytes, allocated via operator new) leaves +0x10..+0x1f (has_frame/type/format) and
    // +0x60..+0x77 (width/height/NV12 layout) uninitialized in main+1d9ddc. With non-zero-filled recycled heap
    // blocks, the first GetDecodedFrame poll reads garbage has_frame/dimensions and bricks the player's persistent NVN
    // textures before frame 0 arrives. Re-opening on the same wrapper (main+1d9f84) also leaves stale +0x10.
    static constexpr uint8_t kCtorSig[] = {
        0xfd, 0x7b, 0xbd, 0xa9, 0xf6, 0x57, 0x01, 0xa9, 0xfd, 0x03, 0x00, 0x91, 0xf4, 0x4f, 0x02, 0xa9,
        0x13, 0x80, 0x00, 0x91, 0xf4, 0x03, 0x00, 0xaa, 0xf5, 0x03, 0x02, 0x2a, 0x1f, 0x7c, 0x00, 0xa9,
        0xe0, 0x03, 0x13, 0xaa, 0xf6, 0x03, 0x01, 0x2a,
    };
    static constexpr uint8_t kOpenSig[] = {
        0xfd, 0x7b, 0xbc, 0xa9, 0xf8, 0x5f, 0x01, 0xa9, 0xfd, 0x03, 0x00, 0x91, 0xf6, 0x57, 0x02, 0xa9,
        0xf4, 0x4f, 0x03, 0xa9, 0x28, 0x00, 0x80, 0x52, 0x14, 0x38, 0x41, 0xf9, 0xe9, 0xf3, 0x01, 0xb2,
        0x08, 0x70, 0x0b, 0x39, 0x08, 0x40, 0x41, 0xf9, 0x69, 0x55, 0x95, 0xf2, 0xf3, 0x03, 0x00, 0xaa,
        0x02, 0x3c, 0x00, 0xf9, 0x1f, 0x20, 0x01, 0x79, 0x1f, 0x4c, 0x00, 0xf9, 0x08, 0x01, 0x14, 0xcb,
        0x1f, 0x48, 0x02, 0x39, 0x01, 0x60, 0x01, 0xf9,
    };

    const LoadedModule* m = module_at(kModuleBase);
    static uint64_t orig_ctor = 0;
    static uint64_t orig_open = 0;
    if (uint64_t addr = find_main_fn(m, 0x1d9ddcu, kCtorSig, sizeof kCtorSig)) {
        orig_ctor = hook_function(addr, [](CPU& c) {
            if (c.x[0]) std::memset(reinterpret_cast<void*>(c.x[0]), 0, 0x308);
            if (orig_ctor) call(c, orig_ctor);
        });
        log("kof13: hooked VideoDecoderWrapper ctor at %llx (orig=%llx)", (unsigned long long)addr,
            (unsigned long long)orig_ctor);
    }
    if (uint64_t addr = find_main_fn(m, 0x1d9f84u, kOpenSig, sizeof kOpenSig)) {
        orig_open = hook_function(addr, [](CPU& c) {
            if (c.x[0]) st<uint8_t>(c.x[0] + 0x10, 0);
            if (orig_open) call(c, orig_open);
        });
        log("kof13: hooked VideoDecoderWrapper open at %llx (orig=%llx)", (unsigned long long)addr,
            (unsigned long long)orig_open);
    }
}

void game::after_init() {
    // KOF XIII calls nvnDeviceSetWindowOriginMode(0) (lower-left) during startup; keep nvn's default until set.
    // Buffer Cache, NX_IMAGE_STORAGE=0 (keeps Adreno UBWC active), dedicated replay thread, frameskip, and staging ring
    // stay active by default.
    install_movie_wrapper_hooks();
#if defined(__ANDROID__)
    kof13::roguelike::set_ui_wake_cb(nx::plat::notify_custom_ui);
#endif
    if (const nx::LoadedModule* m = nx::module_at(kModuleBase)) {
        kof13::roguelike::install_hooks(m->base);
    }
#if defined(_WIN32)
    if (!std::getenv("NX_BUFFER_CACHE")) _putenv_s("NX_BUFFER_CACHE", "1");
    if (!std::getenv("NX_IMAGE_STORAGE")) _putenv_s("NX_IMAGE_STORAGE", "0");
    if (!std::getenv("NX_REPLAY_THREAD")) _putenv_s("NX_REPLAY_THREAD", "1");
    if (!std::getenv("NX_FRAMESKIP")) _putenv_s("NX_FRAMESKIP", "1");
    if (!std::getenv("NX_STAGING_RING")) _putenv_s("NX_STAGING_RING", "1");
    if (!std::getenv("NX_UPLOAD_RING_MB")) _putenv_s("NX_UPLOAD_RING_MB", "128");
#else
    setenv("NX_BUFFER_CACHE", "1", 0);
    setenv("NX_IMAGE_STORAGE", "0", 0);
    setenv("NX_REPLAY_THREAD", "1", 0);
    setenv("NX_FRAMESKIP", "1", 0);
    setenv("NX_STAGING_RING", "1", 0);
    setenv("NX_UPLOAD_RING_MB", "128", 0);
#endif
}

void game::renderer_start() {}
void game::first_frame() {}

}  // namespace nx
