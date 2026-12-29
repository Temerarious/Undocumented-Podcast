#include "channel_art.hpp"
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

    std::printf("ALL CHECKS PASSED (episodes=%zu, station_hash=0x%08X, bc7_bytes=%zu)\n",
                eps.size(), ubpod::kPodcastStationHash, bc7.size());
    return 0;
}
