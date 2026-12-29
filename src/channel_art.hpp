#pragma once

#include "loader_bridge.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace ubpod {

// Encodes a 256x256 image (path, or embedded PODCAST_CHANNEL_ART RCDATA when path is empty)
// into the base title's 65536-byte Gfx10 S4K tiled BC7 format.
std::vector<uint8_t> channel_art_encode(const std::wstring& image_path, std::string& error);

// Installs the ttdb_ui.ttpf pack-open hook early (call from vise_plugin_start_early when available).
void channel_art_install_pack_hook_early(uint8_t* game_base);

// Starts background encoding and DirectStorage/ttdb_ui.ttpf single-texture runtime injection.
// Calls on_ready(texture_code) if the new texture code is registered in the UI pool.
bool channel_art_start(LogFn log, const std::wstring& image_path, void (*on_ready)(uint64_t code));
// Must be called on the game script thread under VISE; uploads decoded RGBA art via VISE gameui picture_rgba.
void channel_art_tick_vise(LogFn log);
void channel_art_stop();

} // namespace ubpod
