// plugin.cpp -- Undocumented Behavior Podcast Channel Mod (title build 1.0.2.1)
//
// Adds a single sequential podcast station (Undocumented Behavior's playlist) using his YouTube profile picture as channel art, extending
// the game's UI in memory without modifying any base game assets.
//
// Dual-compatible with both VISE (ABI 1.1+) and ViceHook (.asi script fiber).

#include "channel_art.hpp"
#include "game_hooks.hpp"
#include "loader_bridge.hpp"
#include "playlist.hpp"
#include "podcast_player.hpp"

#include <vise.hpp>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace {

using namespace ubpod;

std::mutex g_log_mx;
FILE* g_log_file = nullptr;
std::wstring g_data_dir;
PodcastPlayer g_player;
std::atomic<bool> g_initialized{false};
std::atomic<bool> g_stopping{false};
std::atomic<bool> g_vise_active{false};
HMODULE g_self_module = nullptr;
vise_handle_t g_vise_tick_handle{};

struct ModConfig {
    int volume = 90;
    int scrub_seconds = 15;
    int cache_mb = 2048;
    bool auto_download_tools = true;
    bool refresh_playlist_online = true;
    bool mute_game_radio = true;
    int key_pause = VK_PAUSE;
    int key_next  = VK_END;
    int key_prev  = VK_HOME;
    int key_fwd   = 'O';
    int key_back  = 'U';
    int key_vol_up   = VK_OEM_PLUS;
    int key_vol_down = VK_OEM_MINUS;
};
ModConfig g_cfg{};

// Key edge tracking
bool g_prev_key[256] = {};
std::string g_last_ui_title;
bool g_last_selected = false;
EntityHandle g_muted{}; // the radio we turned down

void logf(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    std::lock_guard<std::mutex> lk(g_log_mx);
    if (g_log_file) {
        SYSTEMTIME t{};
        GetLocalTime(&t);
        std::fprintf(g_log_file, "[%02d:%02d:%02d] %s\n", t.wHour, t.wMinute, t.wSecond, buf);
        std::fflush(g_log_file);
    }
    loader_log(buf);
}

std::wstring module_dir(HMODULE mod) {
    wchar_t buf[4096]{};
    const DWORD n = GetModuleFileNameW(mod, buf, static_cast<DWORD>(std::size(buf)));
    if (!n) return L".";
    std::wstring p(buf, n);
    const auto sep = p.find_last_of(L"\\/");
    return sep == std::wstring::npos ? L"." : p.substr(0, sep);
}

void load_ini(const std::wstring& path) {
    std::ifstream in(path);
    if (!in) return;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == ';' || line[0] == '#' || line[0] == '[') continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);
        while (!k.empty() && k.back() == ' ') k.pop_back();
        while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();
        if (k == "volume") g_cfg.volume = std::clamp(std::atoi(v.c_str()), 0, 100);
        else if (k == "scrub_seconds") g_cfg.scrub_seconds = std::clamp(std::atoi(v.c_str()), 5, 120);
        else if (k == "cache_mb") g_cfg.cache_mb = std::max(0, std::atoi(v.c_str()));
        else if (k == "auto_download_tools") g_cfg.auto_download_tools = std::atoi(v.c_str()) != 0;
        else if (k == "refresh_playlist_online") g_cfg.refresh_playlist_online = std::atoi(v.c_str()) != 0;
        else if (k == "mute_game_radio") g_cfg.mute_game_radio = std::atoi(v.c_str()) != 0;
    }
}

void write_default_ini_if_missing(const std::wstring& path) {
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    std::ofstream out(path);
    if (!out) return;
    out << "; Undocumented Behavior Podcast Channel Mod\n"
        << "; Artist  : " << kArtistName << "\n"
        << "; Source  : " << kPlaylistUrl << "\n"
        << "\n"
        << "volume=90\n"
        << "scrub_seconds=15\n"
        << "cache_mb=2048\n"
        << "auto_download_tools=1\n"
        << "refresh_playlist_online=1\n"
        << "mute_game_radio=1\n";
}

bool game_has_focus() {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

bool key_just_pressed(int vk) {
    if (vk <= 0 || vk >= 256) return false;
    const bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    const bool fired = down && !g_prev_key[vk];
    g_prev_key[vk] = down;
    return fired;
}

void newest_episodes(std::vector<Episode>& episodes, std::string& channel) {
    episodes = g_player.episodes_snapshot();
    channel = g_player.channel_name();
}

void on_logo_texture_ready(uint64_t code) {
    game_hooks_set_logo_code(code);
}

void startup_mod(HMODULE mod) {
    if (g_initialized.exchange(true)) return;
    g_stopping.store(false, std::memory_order_release);

    const std::wstring mdir = module_dir(mod);
    g_data_dir = mdir + L"\\undocumented-behavior-podcast";
    CreateDirectoryW(g_data_dir.c_str(), nullptr);

    const std::wstring ini_path = g_data_dir + L"\\podcast.ini";
    write_default_ini_if_missing(ini_path);
    load_ini(ini_path);

    {
        std::lock_guard<std::mutex> lk(g_log_mx);
        g_log_file = _wfopen((g_data_dir + L"\\podcast.log").c_str(), L"a");
    }

    game_hooks_set_episode_provider(&newest_episodes);
    logf("podcast: starting %s (v%s, loader=%s)", kArtistName, kModVersion, loader_name());

    // Start channel art encoder + DirectStorage UI pack hook early (before ttdb_ui.ttpf opens)
    channel_art_start(logf, g_data_dir + L"\\channel_art.png", &on_logo_texture_ready);

    // Start sequential podcast player
    PlayerConfig pcfg{};
    pcfg.data_dir = g_data_dir;
    pcfg.auto_download_tools = g_cfg.auto_download_tools;
    pcfg.refresh_playlist_online = g_cfg.refresh_playlist_online;
    pcfg.cache_mb = g_cfg.cache_mb;
    pcfg.volume = g_cfg.volume;
    pcfg.scrub_seconds = g_cfg.scrub_seconds;
    g_player.start(logf, pcfg);
}

void shutdown_mod() {
    if (!g_initialized.exchange(false)) return;
    g_stopping.store(true, std::memory_order_release);
    g_player.stop();
    channel_art_stop();
    game_hooks_shutdown();
    game_hooks_set_episode_provider(nullptr);
    std::lock_guard<std::mutex> lk(g_log_mx);
    if (g_log_file) {
        std::fclose(g_log_file);
        g_log_file = nullptr;
    }
}

void tick_mod() {
    if (g_stopping.load(std::memory_order_acquire)) return;

    // Install text/On Demand hooks once game memory is ready
    game_hooks_install(logf);
    if (g_vise_active.load(std::memory_order_acquire)) {
        channel_art_tick_vise(logf);
    }
    game_hooks_inject_station(logf);

    // Sync any newly fetched YouTube episodes into On Demand text objects
    static uint64_t s_last_version = 0;
    const uint64_t version = g_player.playlist_version();
    if (version != s_last_version) {
        s_last_version = version;
        game_hooks_set_channel_name(g_player.channel_name());
        game_hooks_set_episodes(g_player.episodes_snapshot());
    }

    // An episode picked in the game's own On Demand menu, then any move along it
    size_t picked_ep = 0;
    if (game_hooks_consume_selected_episode(picked_ep)) {
        g_player.select_episode(picked_ep);
        logf("podcast: playing On Demand Ep. %zu", picked_ep + 1);
    }
    SeekRequest seek;
    if (game_hooks_consume_seek(seek)) {
        if (seek.absolute) g_player.seek_to(seek.seconds);
        else g_player.seek_relative(seek.seconds);
    }

    // Whichever radio is on and tuned to On Demand: the car's, or the portable one, which is its own object
    EntityHandle radio{};
    if (game_hooks_episode_active()) {
        std::vector<EntityHandle> radios = game_hooks_radios();
        radios.insert(radios.begin(), native_get_vehicle_ped_is_using(native_player_ped_id()));
        for (const EntityHandle& e : radios) {
            if (native_entity_radio_is_on(e) && native_entity_radio_station(e) == kOnDemandStationHash) {
                radio = e;
                break;
            }
        }
    }
    const bool selected = radio.valid() ||
        (game_hooks_episode_active() && native_player_radio_plays(kOnDemandStationHash));

    if (selected != g_last_selected) {
        g_last_selected = selected;
        logf("podcast: channel %s", selected ? "selected" : "deselected");
    }
    g_player.set_active(selected);

    // The station under our episode has nothing queued; keep it quiet, and give the volume back afterwards.
    if (g_muted.valid() && (g_muted.lo != radio.lo || g_muted.hi != radio.hi)) {
        native_set_entity_radio_volume(g_muted, 1.0f, false);
        g_muted = {};
    }
    if (selected && g_cfg.mute_game_radio) {
        native_set_entity_radio_volume(radio, 0.0f, true);
        g_muted = radio;
    }

    // Keep native UI episode title & artist in sync
    const NowPlaying np = g_player.now_playing();
    game_hooks_set_playback(np.episode_index - 1, np.position_sec, np.duration_sec);
    if (np.display_title != g_last_ui_title) {
        g_last_ui_title = np.display_title;
        game_hooks_set_now_playing(np.display_title, kArtistName);
    }

    // Keyboard shortcuts, only while the game has the keyboard. On a controller the game's own menu does this.
    if (selected && game_has_focus()) {
        if (key_just_pressed(g_cfg.key_pause)) g_player.toggle_pause();
        if (key_just_pressed(g_cfg.key_next))  g_player.next_episode();
        if (key_just_pressed(g_cfg.key_prev))  g_player.prev_episode();
        if (key_just_pressed(g_cfg.key_fwd))   g_player.seek_relative(static_cast<double>(g_cfg.scrub_seconds));
        if (key_just_pressed(g_cfg.key_back))  g_player.seek_relative(-static_cast<double>(g_cfg.scrub_seconds));
        if (key_just_pressed(g_cfg.key_vol_up))   g_player.set_volume(g_player.volume() + 5);
        if (key_just_pressed(g_cfg.key_vol_down)) g_player.set_volume(g_player.volume() - 5);
    }
}

void VISE_CALL vise_tick_cb(void*, double) {
    tick_mod();
}

void vicehook_fiber_main() {
    startup_mod(g_self_module);
    while (!g_stopping.load(std::memory_order_acquire)) {
        tick_mod();
        loader_vicehook_wait(0);
    }
}

void vicehook_unload_cb() {
    shutdown_mod();
}

} // namespace

// ---- VISE Plugin Exports (ABI 1.1+, also supported by ViceHook's VISE bridge) ----------------
VISE_PLUGIN_START_EARLY(const vise_target_image_info_v1* image) {
    if (image && image->base_address) {
        auto* base = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(image->base_address));
        game_hooks_set_base(base);
        game_hooks_set_episode_provider(&newest_episodes);
        game_hooks_install_early(base);
        channel_art_install_pack_hook_early(base);
    }
}

VISE_PLUGIN_ENTRY(const vise_host_api_v1* host, vise_plugin_info_v1* info) {
    constexpr uint32_t kAbi11TableSize = 88;
    if (!host || !info) return VISE_ERR_INVALID_ARG;
    if (host->abi_major != VISE_ABI_MAJOR || host->abi_minor < 1 || host->size < kAbi11TableSize) {
        return VISE_ERR_ABI_MISMATCH;
    }
    const vise_status_t st = vise::fill_info(info, kModName, kModVersion, kArtistName);
    if (st != VISE_OK) return st;
    if (info->abi_minor > host->abi_minor) info->abi_minor = host->abi_minor;

    g_vise_active.store(true, std::memory_order_release);
    if (loader_kind() == LoaderKind::ViceHook) {
        loader_detach_vicehook(g_self_module);
    }
    loader_attach_vise(host);

    if (host->abi_minor >= 2 && host->target_image) {
        vise_target_image_info_v1 img{};
        img.size = sizeof(img);
        if (host->target_image(host->ctx, &img) == VISE_OK && img.base_address) {
            game_hooks_set_base(reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(img.base_address)));
        }
    }

    startup_mod(g_self_module);

    if (host->register_tick) {
        host->register_tick(host->ctx, &vise_tick_cb, nullptr, &g_vise_tick_handle);
    }
    return VISE_OK;
}

VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1* host) {
    if (host && host->unregister_tick && g_vise_tick_handle.id != 0) {
        host->unregister_tick(host->ctx, g_vise_tick_handle);
        g_vise_tick_handle = {};
    }
    shutdown_mod();
    loader_detach_vise();
}

// ---- Standard Windows DLL Entry Point (enables direct ViceHook .asi loading) -----------------
BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        g_self_module = module;
        // If loaded directly by ViceHook (without VISE), register our script fiber dynamically.
        if (!g_vise_active.load(std::memory_order_acquire)) {
            loader_attach_vicehook(module, &vicehook_fiber_main, &vicehook_unload_cb);
        }
    } else if (reason == DLL_PROCESS_DETACH) {
        shutdown_mod();
        loader_detach_vicehook(module);
    }
    return TRUE;
}
