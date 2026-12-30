#include "../src/safe_copy.hpp"
#include "channel_art.hpp"
#include "game_hooks.hpp"
#include "playlist.hpp"

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__);   \
            return 1;                                                              \
        }                                                                          \
    } while (0)

// Length, position, skip and seek of the On Demand station, beginning as build 1.0.2.1 has them and then giving a
// fixed answer: the hooks must go in, and what is under them must still work.
struct TimeFunction {
    uintptr_t rva;
    uint8_t rel[4]; // of its mov rcx, [rip+rel]
    float answer;
};
constexpr TimeFunction kTimeFunctions[] = {
    {0x4C08F70, {0x75, 0x3E, 0xF5, 0x00}, 11.0f},
    {0x4C08E80, {0x65, 0x3F, 0xF5, 0x00}, 1.0f},
    {0x4C029F0, {0xF5, 0xA3, 0xF5, 0x00}, 0.0f},
    {0x4C02A60, {0x85, 0xA3, 0xF5, 0x00}, 0.0f},
};

static uint8_t* make_time_functions() {
    auto* image = static_cast<uint8_t*>(VirtualAlloc(nullptr, 0x5C00000, MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!image) return nullptr;
    for (const TimeFunction& f : kTimeFunctions) {
        uint8_t code[] = {
            0x48, 0x83, 0xEC, 0x38,                   // sub rsp, 38h
            0xC5, 0xF8, 0x29, 0x74, 0x24, 0x20,       // vmovaps [rsp+20h], xmm6
            0x89, 0xCA,                               // mov edx, ecx
            0x48, 0x8B, 0x0D, 0, 0, 0, 0,             // mov rcx, [rip+rel]
            0xC5, 0xF8, 0x57, 0xF6,                   // vxorps xmm6, xmm0, xmm6: what was kept must come back
            0xB8, 0, 0, 0, 0,                         // mov eax, answer
            0xC5, 0xF9, 0x6E, 0xC0,                   // vmovd xmm0, eax
            0xC5, 0xF8, 0x28, 0x74, 0x24, 0x20,       // vmovaps xmm6, [rsp+20h]
            0x48, 0x83, 0xC4, 0x38, 0xC3,             // add rsp, 38h; ret
        };
        std::memcpy(code + 15, f.rel, 4);
        std::memcpy(code + 24, &f.answer, 4);
        int32_t rel = 0;
        std::memcpy(&rel, f.rel, 4);
        if (!VirtualAlloc(image + f.rva, sizeof(code), MEM_COMMIT, PAGE_EXECUTE_READWRITE) ||
            !VirtualAlloc(image + f.rva + 19 + rel, 8, MEM_COMMIT, PAGE_READWRITE)) {
            return nullptr;
        }
        std::memcpy(image + f.rva, code, sizeof(code));
    }
    return image;
}

int main(int argc, char** argv) {
    // 1. Verify channel & artist metadata
    CHECK(std::strcmp(ubpod::kArtistName, "Undocumented Behavior") == 0,
          "Artist name must be Undocumented Behavior");

    // 2. Verify station hash does not collide with base template (0xFD094486) or Custom Radio
    CHECK(ubpod::kPodcastStationHash != 0, "Station hash must be non-zero");
    CHECK(ubpod::kPodcastStationHash != 0xFD094486u, "Station hash must not collide with radio_mudclub");
    CHECK(ubpod::kPodcastStationHash != ubpod::joaat("radio_custom"), "Station hash must not collide with Custom Radio");
    CHECK(ubpod::kPodcastNameLabel != 0, "Name label hash must be non-zero");

    // 3. Verify embedded playlist chronological ordering (1..41)
    const auto eps = ubpod::embedded_playlist();
    CHECK(eps.size() == 41, "Embedded playlist must contain all 41 available episodes");
    for (size_t i = 0; i < eps.size(); ++i) {
        CHECK(eps[i].index == static_cast<int>(i + 1), "Episode index must be sequential 1..N");
        CHECK(!eps[i].id.empty(), "Episode video ID must not be empty");
        CHECK(eps[i].duration_sec > 0, "Episode duration must be positive");
        CHECK(ubpod::episode_title_hash(eps[i].index) != 0, "Episode title hash must be non-zero");
        CHECK(ubpod::episode_track_hash(eps[i].index) != 0, "Episode track hash must be non-zero");
    }
    CHECK(eps.front().id == "eISnF1-bT1Y", "First episode must be #1");
    CHECK(eps.back().id == "cTEpM9hVsL0", "Latest episode must be #41");

    CHECK(ubpod::episode_display_title(eps[2]) == "Ep. 3", "An episode shows its number until titles are synced");

    // 3b. Titles and the playlist name are taken from yt-dlp's list exactly as written
    std::string channel = "before";
    const auto synced = ubpod::parse_playlist(
        "aaaaaaaaaaa\t61\tThe Playlist: Name\tA \"quoted\" title...\r\n"
        "bbbbbbbbbbb\tNA\tThe Playlist: Name\t[Private video]\n"
        "ddddddddddd\tNA\tThe Playlist: Name\tNA\n"
        "not a video line\n"
        "ccccccccccc\t62\tNA\tSecond\n", channel);
    CHECK(synced.size() == 2, "Private videos and other lines are left out");
    CHECK(channel == "The Playlist: Name", "The playlist's own name is kept");
    CHECK(ubpod::episode_display_title(synced[0]) == "Ep. 1: A \"quoted\" title...", "Titles are shown exactly");
    CHECK(synced[1].index == 2 && synced[1].id == "ccccccccccc" && synced[1].duration_sec == 62, "Episodes stay in order");

    // 3c. The game asks "is it locked?": ours never is, and the game's own answer stands for the rest
    using namespace ubpod;
    using TimeFn = float (*)(uint32_t);
    using MoveFn = uint8_t (*)(uint32_t, float);
    uint8_t* image = make_time_functions();
    CHECK(image != nullptr, "The time functions could be made");
    const auto length = reinterpret_cast<TimeFn>(image + kTimeFunctions[0].rva);
    const auto place = reinterpret_cast<TimeFn>(image + kTimeFunctions[1].rva);
    const auto skip = reinterpret_cast<MoveFn>(image + kTimeFunctions[2].rva);
    const auto seek = reinterpret_cast<MoveFn>(image + kTimeFunctions[3].rva);
    game_hooks_install_early(image);
    for (const TimeFunction& f : kTimeFunctions) CHECK(image[f.rva] == 0xE9, "Length, position, skip and seek must be hooked");
    CHECK(length(1) == 11.0f && place(1) == 1.0f && skip(1, 15.0f) == 0 && seek(1, 60.0f) == 0,
          "Under the hooks the title's own functions still answer");

    const auto od = game_hooks_test_api();
    const uint32_t st = kOnDemandStationHash;
    for (const auto& ep : eps) CHECK(od.locked(st, episode_track_hash(ep.index)) == 0, "Our episodes must not be locked");
    CHECK(od.locked(st, 0x6478A208u) == 1, "A built-in episode keeps the game's answer");

    // 3d. Picking episode 5 queues 5..41 with the mark on 5 only: 5 is what plays
    od.clear(st);
    for (int i = 5; i <= 41; ++i) od.add(st, episode_track_hash(i), 1, i == 5);
    size_t pick = 99;
    CHECK(game_hooks_consume_selected_episode(pick) && pick == 4, "The picked episode plays, not the last one queued");
    uint32_t track = 0;
    od.current(&track, st);
    CHECK(track == episode_track_hash(5), "The menu sees the picked episode as the current one");
    game_hooks_set_playback(4, 30.0, 600);
    CHECK(od.duration(st) == 600.0f && od.position(st) == 30.0f, "The menu sees our length and position");
    CHECK(length(st) == 600.0f && place(st) == 30.0f && skip(st, 0.0f) == 1, "And so does the title, through the hooks");
    SeekRequest none;
    game_hooks_consume_seek(none);
    SeekRequest mv;
    CHECK(od.skip(st, 15.0f) == 1 && game_hooks_consume_seek(mv) && !mv.absolute && mv.seconds == 15.0f, "Skipping reaches the player");
    CHECK(od.seek(st, 90.0f) == 1 && game_hooks_consume_seek(mv) && mv.absolute && mv.seconds == 90.0f, "Seeking reaches the player");
    game_hooks_set_playback(5, 0.0, 700);
    od.current(&track, st);
    CHECK(track == episode_track_hash(6), "The menu follows on to the next episode");
    od.clear(st);
    od.add(st, 0x6478A208u, 1, 1);
    od.current(&track, st);
    CHECK(track == 0x11111111u && od.duration(st) == 11.0f && !game_hooks_episode_active(), "A built-in podcast is left alone");

    // 4. Verify embedded Undocumented Behavior profile picture encodes to 65536-byte Gfx10 S4K BC7 texture
    std::string err;
    const auto bc7 = ubpod::channel_art_encode(L"", err);
    CHECK(err.empty(), "Embedded channel art decode/encode must succeed without error");
    CHECK(bc7.size() == 65536, "Encoded BC7 texture must be exactly 65536 bytes (256x256)");
    bool non_zero = false;
    for (uint8_t b : bc7) {
        if (b != 0) { non_zero = true; break; }
    }
    CHECK(non_zero, "Encoded BC7 texture must contain non-zero pixel data");

    // 5. If .asi path was passed, verify VISE ABI exports exist without hard-linking ViceHook.dll
    if (argc > 1) {
        HMODULE asi = LoadLibraryExA(argv[1], nullptr, DONT_RESOLVE_DLL_REFERENCES);
        CHECK(asi != nullptr, "Built .asi must load cleanly as a PE image");
        CHECK(GetProcAddress(asi, "vise_plugin_init") != nullptr, "Must export vise_plugin_init");
        CHECK(GetProcAddress(asi, "vise_plugin_shutdown") != nullptr, "Must export vise_plugin_shutdown");
        CHECK(GetProcAddress(asi, "vise_plugin_start_early") != nullptr, "Must export vise_plugin_start_early");
        FreeLibrary(asi);
    }

    // Reading memory that is not there must fail, not crash.
    {
        void* gone = VirtualAlloc(nullptr, 0x1000, MEM_RESERVE, PAGE_NOACCESS);
        uint64_t v = 0;
        const uint64_t good = 42;
        CHECK(!safe_copy(&v, gone, sizeof(v)), "a bad read must fail");
        CHECK(!safe_copy(gone, &good, sizeof(good)), "a bad write must fail");
        CHECK(safe_copy(&v, &good, sizeof(v)) && v == 42, "a good read must work");
    }

    std::printf("ALL CHECKS PASSED (episodes=%zu, station_hash=0x%08X, bc7_bytes=%zu)\n",
                eps.size(), ubpod::kPodcastStationHash, bc7.size());
    return 0;
}
