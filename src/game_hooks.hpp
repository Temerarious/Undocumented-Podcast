#pragma once

#include "loader_bridge.hpp"
#include "playlist.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace ubpod {

// Optionally supplies the matched game image base from VISE (avoids full memory scan).
void game_hooks_set_base(uint8_t* base);

// Scans committed executable memory for the base title 1.0.2.1 anchor.
uint8_t* find_game_base();

// Installs early hooks (before script 0x5B5EEFFE loads) to inject the On Demand podcast.
void game_hooks_install_early(uint8_t* base);

// Installs runtime text, track-list unlock/select, and Now Playing metadata hooks.
bool game_hooks_install(LogFn log);
void game_hooks_shutdown();

// Keeps On Demand episode metadata synchronized (does NOT inject into the FM RADIO wheel).
bool game_hooks_inject_station(LogFn log);

// Updates the episode list exposed in the On Demand podcast menu.
void game_hooks_set_channel_name(const std::string& name);
void game_hooks_set_episodes(const std::vector<Episode>& episodes);

// Sets the custom UI texture code registered by channel_art.cpp.
void game_hooks_set_logo_code(uint64_t code);

// Updates the live episode title and artist shown on the native On Demand UI.
void game_hooks_set_now_playing(const std::string& episode_title, const std::string& artist);

// Returns true if the user selected a new episode from the On Demand menu since the last check.
bool game_hooks_consume_selected_episode(size_t& out_zero_based_idx);

// True from the moment one of our episodes is picked until the On Demand queue is cleared or a built-in one is picked.
bool game_hooks_episode_active();

// The radios the game's scripts asked about lately, newest first: cars, and the portable radio's own object.
std::vector<EntityHandle> game_hooks_radios();

// Reports what is playing, so the game's own menu shows the right episode, length and progress.
void game_hooks_set_playback(int zero_based_idx, double position_sec, int duration_sec);

// A move the game's own menu asked for: to a time, or by a number of seconds.
struct SeekRequest {
    bool pending = false;
    bool absolute = false;
    float seconds = 0.0f;
};
bool game_hooks_consume_seek(SeekRequest& out);

// Called when the game loads its On Demand script, to get the newest episodes and playlist name.
// For the offline test: the answers the On Demand script gets, with the game's own functions replaced by stand-ins.
struct OnDemandTestApi {
    uint8_t (*locked)(uint32_t station, uint32_t track);
    void (*clear)(uint32_t station);
    void (*add)(uint32_t station, uint32_t track, uint8_t b1, uint8_t picked);
    uint32_t* (*current)(uint32_t* out, uint32_t station);
    float (*duration)(uint32_t station);
    float (*position)(uint32_t station);
    uint8_t (*skip)(uint32_t station, float seconds);
    uint8_t (*seek)(uint32_t station, float seconds);
    void (*post_load)(void* prog);
};
OnDemandTestApi game_hooks_test_api();

using EpisodeProvider = void (*)(std::vector<Episode>& episodes, std::string& channel);
void game_hooks_set_episode_provider(EpisodeProvider provider);

} // namespace ubpod
