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

// Returns true if the player is currently tuned to our On Demand podcast episode.
bool game_hooks_is_station_selected();

} // namespace ubpod
