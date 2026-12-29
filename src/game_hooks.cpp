// game_hooks.cpp -- Native On Demand Podcast extension for the base title 1.0.2.1.
//
// Injects Undocumented Behavior's playlist with all episodes
// (named, numbered, and in chronological release order) directly into the base title's ON DEMAND podcast
// menu purely in memory without modifying any base game files or adding anything to the FM RADIO row.

#include "safe_copy.hpp"
#include "game_hooks.hpp"
#include "playlist.hpp"

#include <MinHook.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

namespace ubpod {
namespace {

// ---- Game image anchor (build 1.0.2.1) -------------------------------------------
constexpr uintptr_t kAnchorRva = 0x496AAF;
constexpr uint8_t kAnchorBytes[] = {
    0x80, 0x3D, 0, 0, 0, 0, 0x01, 0x75, 0x27, 0x48, 0x8D,
    0x0D, 0,    0, 0, 0, 0xBA, 0x90, 0xBD, 0x91, 0x17
};
constexpr char kAnchorMask[] = "xx????xxxxxx????xxxxx";

// ---- audRadioAudioEntity (1.0.2.1, read-only station monitoring) -----------------------------
constexpr uintptr_t kRadioPtrRva = 0x0AB5CDF8;
constexpr uint32_t  O_CUR        = 0xF60;
constexpr uint32_t  ST_ASSET     = 0x360;

// ---- Text dictionary lookup hook (1.0.2.1) ---------------------------------------------------
constexpr uintptr_t kDictLookupRva = 0x4FFE10;
constexpr uint8_t kDictPrologue[14] = {
    0x56, 0x48, 0x83, 0xEC, 0x20, 0x89, 0xC8, 0xF7, 0xD0, 0xA9, 0xFF, 0xFF, 0x3F, 0x00
};

// ---- Song / Artist & On Demand TrackList hooks (1.0.2.1) -------------------------------------
constexpr uintptr_t kSongTextRva          = 0x4C0BBD0;
constexpr uintptr_t kArtistTextRva        = 0x4C0BD00;
constexpr uintptr_t kStationOfRva         = 0x4C08790;
// The native's published name says "unlocked", but it answers true when the track list is LOCKED: it tests
// bit 0 of the list's flags, which LOCK_RADIO_STATION_TRACK_LIST sets and UNLOCK_... clears. The On Demand
// script skips every episode it answers true for, and drops a podcast that has none left.
constexpr uintptr_t kTrackListLockedRva   = 0x4C06480;
constexpr uintptr_t kAddTrackListRva      = 0x4C10370; // AUDIO::_ADD_RADIO_STATION_TRACK_LIST impl
// What the On Demand script asks a station about, so that its own menu can follow and control playback
constexpr uintptr_t kClearTrackListsRva   = 0x4C0E150; // void (station)
constexpr uintptr_t kCurrentTrackRva      = 0x4C08F20; // uint32_t* (out, station)
constexpr uintptr_t kTrackDurationRva     = 0x4C08F70; // float (station)
constexpr uintptr_t kTrackPositionRva     = 0x4C08E80; // float (station)
constexpr uintptr_t kSkipSecondsRva       = 0x4C029F0; // bool (station, float seconds)
constexpr uintptr_t kSeekToRva            = 0x4C02A60; // bool (station, float seconds)
// Script native 0x2D6C7D8A73506B74, "is this entity's radio on". The On Demand script asks it about the radio in
// use: the car, or the portable radio, which is an object of its own.
constexpr uintptr_t kEntityRadioOnRva     = 0x4BF3FF0;
constexpr uint8_t kEntityRadioOnPrologue[10] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x38, 0x83, 0x79, 0x10, 0x00};

constexpr uint8_t kSongPrologue[17] = {
    0x56, 0x48, 0x83, 0xEC, 0x50, 0x48, 0x8B, 0x01, 0x48,
    0x8B, 0x49, 0x08, 0x48, 0x89, 0x44, 0x24, 0x28
};
constexpr uint8_t kStationOfPrologue[8] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x58, 0x48, 0x89};
constexpr uint8_t kTrackListLockedPrologue[9] = {0x56, 0x48, 0x83, 0xEC, 0x20, 0x89, 0xD6, 0x89, 0xCA};
constexpr uint8_t kAddTrackListPrologue[10] = {0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x30};
constexpr uint8_t kClearTrackListsPrologue[13] = {0x48, 0x83, 0xEC, 0x28, 0x89, 0xCA, 0x48, 0x8B, 0x0D, 0x9B, 0xEC, 0xF4, 0x05};
constexpr uint8_t kCurrentTrackPrologue[16] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x48, 0x89, 0xCE, 0x48, 0x8B, 0x0D, 0xC8, 0x3E, 0xF5, 0x05};
constexpr uint8_t kTrackDurationPrologue[18] = {0x48, 0x83, 0xEC, 0x38, 0xC5, 0xF8, 0x29, 0x74, 0x24, 0x20, 0x89, 0xCA, 0x48, 0x8B, 0x0D, 0x75, 0x3E, 0xF5};
constexpr uint8_t kTrackPositionPrologue[18] = {0x48, 0x83, 0xEC, 0x38, 0xC5, 0xF8, 0x29, 0x74, 0x24, 0x20, 0x89, 0xCA, 0x48, 0x8B, 0x0D, 0x65, 0x3F, 0xF5};
constexpr uint8_t kSkipSecondsPrologue[18] = {0x48, 0x83, 0xEC, 0x38, 0xC5, 0xF8, 0x29, 0x74, 0x24, 0x20, 0x89, 0xCA, 0x48, 0x8B, 0x0D, 0xF5, 0xA3, 0xF5};
constexpr uint8_t kSeekToPrologue[18] = {0x48, 0x83, 0xEC, 0x38, 0xC5, 0xF8, 0x29, 0x74, 0x24, 0x20, 0x89, 0xCA, 0x48, 0x8B, 0x0D, 0x85, 0xA3, 0xF5};

// ---- scrProgram v0x6F On Demand bytecode hook (script 0x5B5EEFFE, 1.0.2.1) -------------
constexpr uintptr_t kProgPostLoadRva = 0x3E09470;
constexpr uint8_t kProgPostLoadPrologue[12] = {
    0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x66, 0x83, 0x79, 0x18, 0x6F
};
constexpr uint32_t kOnDemandScriptCodeSize = 0x2EDE2Du;
constexpr uint32_t kNewEpListOff           = 0x21996Cu; // 16 bytes
constexpr uint32_t kNewEpListLen           = 16u;
constexpr uint32_t kAddEpTemplateOff       = 0x21997Cu; // 65 bytes
constexpr uint32_t kAddEpTemplateLen       = 65u;
constexpr uint32_t kAddPodTemplateOff      = 0x2199FEu; // 66 bytes
constexpr uint32_t kAddPodTemplateLen      = 66u;
constexpr uint32_t kPatchSiteOff           = 0x219A39u; // 7-byte CALL_EXT 0x1121E2 (AddPodcast for VCTS)
constexpr uint32_t kPatchSiteLen           = 7u;
constexpr uint32_t kReturnOff              = 0x219A40u;
constexpr uint8_t  kPatchSiteExpected[7]   = {0xB1, 0xB3, 0x85, 0xBE, 0xA2, 0x03, 0xC1};

// VM operand affine cipher constants (verified in the title's program at 0x143DE264B):
// decrypt: ((b ^ kEncXor[i]) * 0x6D) & 0xFF
// encrypt: ((p * 0x65) & 0xFF) ^ kEncXor[i]  (0x6D * 0x65 == 1 mod 256)
constexpr uint8_t  kEncXor[8]   = {0x85, 0x94, 0xA7, 0xB6, 0xC1, 0xD0, 0xE3, 0xF2};
constexpr uint8_t  kEncInvMul   = 0x65u;
// Unconditional JMP rel32 (op 0x009C -> encrypted u16 = 0x952C, verified (0x952C * 0x3315) & 0xFFFF == 0x009C)
constexpr uint16_t kEncJmpOp    = 0x952Cu;

// Deterministic VISE gameui texture key for "ub_podcast_channel_art" (verified across runs)
constexpr uint64_t kDefaultArtKey64 = 0xEE9C2B7FA00904ABull;

// Maximum episodes pre-allocated in g_text_mem
constexpr size_t kMaxEpisodes = 128;

// ---- State -----------------------------------------------------------------------------------
uint8_t* g_base = nullptr;
LogFn g_log = nullptr;
std::atomic<uint64_t> g_logo_code{kDefaultArtKey64};

// Episode list state (protected by g_ep_mx)
std::mutex g_ep_mx;
std::vector<Episode> g_episodes;
struct EpisodeHashes {
    uint32_t title_hash = 0;
    uint32_t sub_hash   = 0;
    uint32_t track_hash = 0;
};
EpisodeHashes g_ep_hashes[kMaxEpisodes] = {};
std::atomic<size_t> g_ep_count{0};

// Active On Demand episode selection
std::atomic<int>  g_active_ondemand_ep{-1};
std::atomic<int>  g_pending_select_ep{-1};
std::atomic<bool> g_pick_open{false};        // the queue was cleared and nothing of ours was picked since

// Playback, as the player last reported it; and what the game's menu asked of it
std::atomic<float> g_play_pos{0.0f};
std::atomic<float> g_play_dur{0.0f};
std::mutex g_seek_mx;
SeekRequest g_seek;                          // guarded by g_seek_mx

EpisodeProvider g_episode_provider = nullptr;

// The last radios the game's scripts asked about, newest first
std::mutex g_radio_mx;
EntityHandle g_radios[8];

// A script native's call: its arguments, its results, and a count that is negative when only its hash is wanted
struct ScriptCall {
    const uint64_t* args;
    uint64_t* results;
    int32_t count;
};

// Text hook state
// Layout in g_text_mem (512 KB):
//   +0x0000: channel name obj (16B)
//   +0x0010: artist name obj (16B)
//   +0x0020: now-playing title obj (16B)
//   +0x0030: now-playing artist obj (16B)
//   +0x0100: ep[0..127] title objs (128 * 16B = 0x800)
//   +0x0900: ep[0..127] sub objs   (128 * 16B = 0x800)
//   +0x1200: channel name string (0x400)
//   +0x1600: artist name string (0x400)
//   +0x1A00: now-playing title ping-pong (0x400 * 2)
//   +0x2200: now-playing artist ping-pong (0x400 * 2)
//   +0x3000: ep[0..127] title strings (128 * 0x400 = 0x20000)
//   +0x23000: ep[0..127] sub strings  (128 * 0x400 = 0x20000)
constexpr size_t kTextMemSize       = 0x48000;
constexpr size_t kOffChanObj        = 0x0000;
constexpr size_t kOffArtistObj      = 0x0010;
constexpr size_t kOffNpTitleObj     = 0x0020;
constexpr size_t kOffNpArtistObj    = 0x0030;
constexpr size_t kOffEpTitleObjs    = 0x0100;
constexpr size_t kOffEpSubObjs      = 0x0900;
constexpr size_t kOffChanStr        = 0x1200;
constexpr size_t kOffArtistStr      = 0x1600;
constexpr size_t kOffNpTitleStr0    = 0x1A00;
constexpr size_t kOffNpTitleStr1    = 0x1E00;
constexpr size_t kOffNpArtistStr0   = 0x2200;
constexpr size_t kOffNpArtistStr1   = 0x2600;
constexpr size_t kOffEpTitleStrs    = 0x3000;
constexpr size_t kOffEpSubStrs      = 0x23000;

using DictLookupFn        = void*(__fastcall*)(uint32_t dict, uint32_t hash);
using TextImplFn          = uint32_t(__fastcall*)(const uint64_t* entity);
using StationOfFn         = uintptr_t(__fastcall*)(uint32_t* station, const uint64_t* entity);
using TrackListLockedFn   = uint8_t(__fastcall*)(uint32_t station, uint32_t track_hash);
using AddTrackListFn      = void(__fastcall*)(uint32_t station, uint32_t track_hash, uint8_t b1, uint8_t b2);
using ProgPostLoadFn      = void(__fastcall*)(void* prog);
using ClearTrackListsFn   = void(__fastcall*)(uint32_t station);
using CurrentTrackFn      = uint32_t*(__fastcall*)(uint32_t* out, uint32_t station);
using TrackTimeFn         = float(__fastcall*)(uint32_t station);
using TrackMoveFn         = uint8_t(__fastcall*)(uint32_t station, float seconds);
using ScriptNativeFn      = void(__fastcall*)(ScriptCall* call);

DictLookupFn        g_orig_dict = nullptr;
TextImplFn          g_orig_song = nullptr;
TextImplFn          g_orig_artist = nullptr;
StationOfFn         g_station_of = nullptr;
TrackListLockedFn   g_orig_track_locked = nullptr;
AddTrackListFn      g_orig_add_track_list = nullptr;
ProgPostLoadFn      g_orig_prog_post_load = nullptr;
ClearTrackListsFn   g_orig_clear_track_lists = nullptr;
CurrentTrackFn      g_orig_current_track = nullptr;
TrackTimeFn         g_orig_track_duration = nullptr;
TrackTimeFn         g_orig_track_position = nullptr;
TrackMoveFn         g_orig_skip_seconds = nullptr;
TrackMoveFn         g_orig_seek_to = nullptr;
ScriptNativeFn      g_orig_entity_radio_on = nullptr;

std::atomic<void*> g_text_template{nullptr};
uint8_t* g_text_mem = nullptr;
int g_text_kind = 0; // 1 = UTF-8, 2 = UTF-16
int g_title_active = 0;
int g_artist_active = 0;
std::atomic<uint32_t> g_title_label{0};
std::atomic<uint32_t> g_artist_label{0};
uint32_t g_song_seq = 0;
std::string g_pending_title;
std::string g_pending_artist = kArtistName;
std::atomic<bool> g_text_ready{false};

bool g_early_hooks_installed = false;
bool g_hooks_installed = false;
std::atomic<bool> g_script_patched{false};
std::atomic<int>  g_prog_loads_seen{0};
std::atomic<int>  g_lock_checks_ours{0};
std::atomic<int>  g_patch_err{0}; // 0=none, 1=site_mismatch, 2=rd_tpl, 3=alloc_fail, 4=vprot_fail
std::atomic<uintptr_t> g_patch_buf_addr{0};

// ---- SEH-safe memory helpers -----------------------------------------------------------------
bool rd(uintptr_t a, void* out, size_t n) {
    if (a < 0x10000) return false;
    return safe_copy(out, reinterpret_cast<const void*>(a), n);
}
bool wr(uintptr_t a, const void* in, size_t n) {
    if (a < 0x10000) return false;
    return safe_copy(reinterpret_cast<void*>(a), in, n);
}
uint64_t rq(uintptr_t a) { uint64_t v = 0; rd(a, &v, 8); return v; }
uint32_t rd32(uintptr_t a) { uint32_t v = 0; rd(a, &v, 4); return v; }

bool match_anchor(const uint8_t* p) {
    for (size_t i = 0; i < sizeof(kAnchorBytes); ++i) {
        if (i == 7 && (p[i] == 0x75 || p[i] == 0xEB)) continue;
        if (kAnchorMask[i] == 'x' && p[i] != kAnchorBytes[i]) return false;
    }
    return true;
}

__declspec(noinline) uint8_t* scan_raw(const uint8_t* base, size_t size) {
    if (size < sizeof(kAnchorBytes)) return nullptr;
    const size_t last = size - sizeof(kAnchorBytes);
    for (size_t i = 0; i <= last; ++i) {
        if (base[i] == kAnchorBytes[0] && match_anchor(base + i)) return const_cast<uint8_t*>(base) + i;
    }
    return nullptr;
}

// Only calls are guarded inside __try, so the scan itself is one (see safe_copy.hpp).
uint8_t* scan_region(const uint8_t* base, size_t size) {
    __try { return scan_raw(base, size); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

uint32_t station_hash_of(uintptr_t st) {
    const uint64_t a = rq(st + ST_ASSET);
    return a ? rd32(a + 8) : 0;
}

// ---- VM operand encryption helpers -----------------------------------------------------
void encrypt_u32_operand(uint8_t* dst, uint32_t val) {
    for (int i = 0; i < 4; ++i) {
        const uint8_t b = static_cast<uint8_t>((val >> (i * 8)) & 0xFFu);
        dst[i] = static_cast<uint8_t>((static_cast<uint32_t>(b) * kEncInvMul) & 0xFFu) ^ kEncXor[i];
    }
}

void encrypt_u64_operand(uint8_t* dst, uint64_t val) {
    for (int i = 0; i < 8; ++i) {
        const uint8_t b = static_cast<uint8_t>((val >> (i * 8)) & 0xFFu);
        dst[i] = static_cast<uint8_t>((static_cast<uint32_t>(b) * kEncInvMul) & 0xFFu) ^ kEncXor[i];
    }
}

void emit_vm_jmp_rel32(uint8_t* dst, uintptr_t instr_addr, uintptr_t target_addr) {
    const int64_t diff = static_cast<int64_t>(target_addr) - static_cast<int64_t>(instr_addr + 2);
    const auto rel32 = static_cast<uint32_t>(static_cast<int32_t>(diff));
    std::memcpy(dst, &kEncJmpOp, 2);
    encrypt_u32_operand(dst + 2, rel32);
}

// ---- Text object helpers ---------------------------------------------------------------------
int detect_text_kind(void* tpl) {
    if (!tpl) return 0;
    uint64_t pair[2] = {};
    if (!rd(reinterpret_cast<uintptr_t>(tpl), pair, sizeof(pair))) return 0;
    if (pair[0] < 0x10000 || pair[1] < 0x10000) return 0;
    uint8_t sample[16] = {};
    if (!rd(static_cast<uintptr_t>(pair[1]), sample, sizeof(sample))) return 0;
    if (sample[0] >= 0x20 && sample[0] < 0x7F && sample[1] == 0 &&
        sample[2] >= 0x20 && sample[2] < 0x7F && sample[3] == 0) {
        return 2; // UTF-16LE
    }
    if (sample[0] >= 0x20 && sample[0] < 0x7F &&
        sample[1] >= 0x20 && sample[1] < 0x7F) {
        return 1; // UTF-8
    }
    return 0;
}

void write_text_buf(uint8_t* dst, const std::string& text) {
    std::memset(dst, 0, 0x400);
    if (g_text_kind == 1) {
        size_t n = std::min<size_t>(text.size(), 0x3FF);
        while (n > 0 && n < text.size() && ((static_cast<unsigned char>(text[n]) & 0xC0) == 0x80)) --n;
        std::memcpy(dst, text.data(), n);
    } else {
        const int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, reinterpret_cast<wchar_t*>(dst), 0x1FF);
        if (n <= 0) {
            dst[0] = 0;
            dst[1] = 0;
        }
    }
}

void populate_episode_text_objects_locked(uint64_t vtbl) {
    if (!g_text_mem || g_text_kind == 0) return;
    const size_t total = std::min(g_episodes.size(), kMaxEpisodes);
    for (size_t i = 0; i < total; ++i) {
        const Episode& ep = g_episodes[i];
        const std::string title = episode_display_title(ep);
        const std::string sub = std::string(kArtistName) + " - Episode " + std::to_string(ep.index) +
                                " of " + std::to_string(total);

        uint8_t* t_buf = g_text_mem + kOffEpTitleStrs + i * 0x400u;
        uint8_t* s_buf = g_text_mem + kOffEpSubStrs   + i * 0x400u;
        write_text_buf(t_buf, title);
        write_text_buf(s_buf, sub);

        uint64_t t_obj[2] = {vtbl, reinterpret_cast<uintptr_t>(t_buf)};
        uint64_t s_obj[2] = {vtbl, reinterpret_cast<uintptr_t>(s_buf)};
        std::memcpy(g_text_mem + kOffEpTitleObjs + i * 16u, t_obj, 16);
        std::memcpy(g_text_mem + kOffEpSubObjs   + i * 16u, s_obj, 16);

        g_ep_hashes[i].title_hash = episode_title_hash(ep.index);
        g_ep_hashes[i].sub_hash   = episode_sub_hash(ep.index);
        g_ep_hashes[i].track_hash = episode_track_hash(ep.index);
    }
    g_ep_count.store(total, std::memory_order_release);
}

std::string g_channel_name = kArtistName; // guarded by g_ep_mx

std::string channel_name_copy() {
    std::lock_guard<std::mutex> lk(g_ep_mx);
    return g_channel_name;
}

void ensure_episodes_seeded() {
    std::lock_guard<std::mutex> lk(g_ep_mx);
    if (g_episodes.empty()) {
        g_episodes = embedded_playlist();
        const size_t total = std::min(g_episodes.size(), kMaxEpisodes);
        for (size_t i = 0; i < total; ++i) {
            g_ep_hashes[i].title_hash = episode_title_hash(g_episodes[i].index);
            g_ep_hashes[i].sub_hash   = episode_sub_hash(g_episodes[i].index);
            g_ep_hashes[i].track_hash = episode_track_hash(g_episodes[i].index);
        }
        g_ep_count.store(total, std::memory_order_release);
    }
}

void init_text_objects(void* tpl, int kind) {
    if (!tpl || !g_text_mem || g_text_ready.load(std::memory_order_acquire) || kind == 0) return;
    uint64_t pair[2] = {};
    if (!rd(reinterpret_cast<uintptr_t>(tpl), pair, sizeof(pair)) || !pair[0] || !pair[1]) return;

    g_text_kind = kind;

    // Channel name object
    const std::string channel = channel_name_copy();
    write_text_buf(g_text_mem + kOffChanStr, channel);
    uint64_t name_obj[2] = {pair[0], reinterpret_cast<uintptr_t>(g_text_mem + kOffChanStr)};
    std::memcpy(g_text_mem + kOffChanObj, name_obj, 16);

    // Artist name object
    write_text_buf(g_text_mem + kOffArtistStr, kArtistName);
    uint64_t art_obj[2] = {pair[0], reinterpret_cast<uintptr_t>(g_text_mem + kOffArtistStr)};
    std::memcpy(g_text_mem + kOffArtistObj, art_obj, 16);

    // Now-playing title & artist objects
    write_text_buf(g_text_mem + kOffNpTitleStr0, g_pending_title.empty() ? channel : g_pending_title);
    uint64_t np_t[2] = {pair[0], reinterpret_cast<uintptr_t>(g_text_mem + kOffNpTitleStr0)};
    std::memcpy(g_text_mem + kOffNpTitleObj, np_t, 16);

    write_text_buf(g_text_mem + kOffNpArtistStr0, g_pending_artist.empty() ? kArtistName : g_pending_artist);
    uint64_t np_a[2] = {pair[0], reinterpret_cast<uintptr_t>(g_text_mem + kOffNpArtistStr0)};
    std::memcpy(g_text_mem + kOffNpArtistObj, np_a, 16);

    ensure_episodes_seeded();
    {
        std::lock_guard<std::mutex> lk(g_ep_mx);
        populate_episode_text_objects_locked(pair[0]);
    }

    g_text_ready.store(true, std::memory_order_release);
    game_hooks_set_now_playing(g_pending_title.empty() ? channel : g_pending_title, kArtistName);
    if (g_log) g_log("podcast: text objects ready (encoding=%s, episodes=%zu)",
                     g_text_kind == 2 ? "UTF-16" : "UTF-8",
                     g_ep_count.load(std::memory_order_relaxed));
}

void* __fastcall detour_dict_lookup(uint32_t dict, uint32_t hash) {
    if (g_text_ready.load(std::memory_order_acquire) && g_text_mem) {
        if (hash == kPodcastNameLabel) {
            static std::atomic<bool> logged_name{false};
            if (!logged_name.exchange(true) && g_log) {
                g_log("podcast: On Demand UI resolved podcast channel title!");
            }
            return g_text_mem + kOffChanObj;
        }
        if (hash == kPodcastArtistLabel) return g_text_mem + kOffArtistObj;
        if (hash && hash == g_title_label.load(std::memory_order_acquire))  return g_text_mem + kOffNpTitleObj;
        if (hash && hash == g_artist_label.load(std::memory_order_acquire)) return g_text_mem + kOffNpArtistObj;

        const size_t n = g_ep_count.load(std::memory_order_acquire);
        for (size_t i = 0; i < n; ++i) {
            if (hash == g_ep_hashes[i].title_hash || hash == g_ep_hashes[i].track_hash) {
                return g_text_mem + kOffEpTitleObjs + i * 16u;
            }
            if (hash == g_ep_hashes[i].sub_hash) {
                return g_text_mem + kOffEpSubObjs + i * 16u;
            }
        }
    }
    void* res = g_orig_dict(dict, hash);
    if (res && !g_text_template.load(std::memory_order_relaxed)) {
        const int kind = detect_text_kind(res);
        if (kind != 0) {
            void* expected = nullptr;
            if (g_text_template.compare_exchange_strong(expected, res)) {
                init_text_objects(res, kind);
            }
        }
    }
    return res;
}

int find_episode_by_track_hash(uint32_t track_hash) {
    if (!track_hash) return -1;
    const size_t n = g_ep_count.load(std::memory_order_acquire);
    for (size_t i = 0; i < n; ++i) {
        if (g_ep_hashes[i].track_hash == track_hash ||
            g_ep_hashes[i].title_hash == track_hash ||
            g_ep_hashes[i].sub_hash   == track_hash) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

uint8_t __fastcall detour_track_list_locked(uint32_t station, uint32_t track_hash) {
    if (station == kOnDemandStationHash && find_episode_by_track_hash(track_hash) >= 0) {
        if (g_lock_checks_ours.fetch_add(1, std::memory_order_relaxed) == 0 && g_log) {
            g_log("podcast: On Demand is reading our episodes");
        }
        return 0; // not locked
    }
    return g_orig_track_locked(station, track_hash);
}

void __fastcall detour_entity_radio_on(ScriptCall* call) {
    if (call && call->count >= 0 && call->args) {
        const EntityHandle e{call->args[0], call->args[1]};
        if (e.valid()) {
            std::lock_guard<std::mutex> lk(g_radio_mx);
            size_t i = 0;
            while (i + 1 < std::size(g_radios) && !(g_radios[i].lo == e.lo && g_radios[i].hi == e.hi)) ++i;
            for (; i > 0; --i) g_radios[i] = g_radios[i - 1];
            g_radios[0] = e;
        }
    }
    g_orig_entity_radio_on(call);
}

// Our episode is what the On Demand station plays right now.
bool ours_on(uint32_t station) {
    return station == kOnDemandStationHash && g_active_ondemand_ep.load(std::memory_order_acquire) >= 0;
}

// Picking an episode clears the station's queue, then adds the picked episode and every later one,
// with the last argument set on the picked one only.
void __fastcall detour_clear_track_lists(uint32_t station) {
    if (station == kOnDemandStationHash) {
        g_active_ondemand_ep.store(-1, std::memory_order_release);
        g_pick_open.store(true, std::memory_order_release);
    }
    g_orig_clear_track_lists(station);
}

void __fastcall detour_add_track_list(uint32_t station, uint32_t track_hash, uint8_t b1, uint8_t picked) {
    if (station == kOnDemandStationHash) {
        const int idx = find_episode_by_track_hash(track_hash);
        if (idx >= 0) {
            const bool first = g_pick_open.exchange(false, std::memory_order_acq_rel);
            if (picked || first) {
                g_play_pos.store(0.0f, std::memory_order_release);
                g_play_dur.store(0.0f, std::memory_order_release);
                g_active_ondemand_ep.store(idx, std::memory_order_release);
                g_pending_select_ep.store(idx, std::memory_order_release);
                if (g_log) g_log("podcast: On Demand selected episode %d (hash=%08X)", idx + 1, track_hash);
            }
            return; // the station stays silent; PodcastPlayer plays the episode and goes on to the next
        }
        // A built-in podcast
        g_pick_open.store(false, std::memory_order_release);
        g_active_ondemand_ep.store(-1, std::memory_order_release);
    }
    g_orig_add_track_list(station, track_hash, b1, picked);
}

uint32_t* __fastcall detour_current_track(uint32_t* out, uint32_t station) {
    uint32_t* res = g_orig_current_track(out, station);
    const int ep = g_active_ondemand_ep.load(std::memory_order_acquire);
    if (out && station == kOnDemandStationHash && ep >= 0 &&
        static_cast<size_t>(ep) < g_ep_count.load(std::memory_order_acquire)) {
        *out = g_ep_hashes[ep].track_hash;
    }
    return res;
}

float __fastcall detour_track_duration(uint32_t station) {
    return ours_on(station) ? g_play_dur.load(std::memory_order_acquire) : g_orig_track_duration(station);
}

float __fastcall detour_track_position(uint32_t station) {
    return ours_on(station) ? g_play_pos.load(std::memory_order_acquire) : g_orig_track_position(station);
}

uint8_t __fastcall detour_skip_seconds(uint32_t station, float seconds) {
    if (!ours_on(station)) return g_orig_skip_seconds(station, seconds);
    std::lock_guard<std::mutex> lk(g_seek_mx);
    g_seek.seconds = g_seek.pending ? g_seek.seconds + seconds : seconds;
    if (!g_seek.pending) g_seek.absolute = false;
    g_seek.pending = true;
    return 1;
}

uint8_t __fastcall detour_seek_to(uint32_t station, float seconds) {
    if (!ours_on(station)) return g_orig_seek_to(station, seconds);
    std::lock_guard<std::mutex> lk(g_seek_mx);
    g_seek = SeekRequest{true, true, seconds};
    return 1;
}

uint32_t entity_station_hash(const uint64_t* entity) {
    if (!g_station_of || !entity) return 0;
    uint32_t h = 0;
    __try { g_station_of(&h, entity); } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    return h;
}

uint32_t __fastcall detour_song_text(const uint64_t* entity) {
    const uint32_t orig = g_orig_song(entity);
    if (entity && g_active_ondemand_ep.load(std::memory_order_acquire) >= 0 &&
        entity_station_hash(entity) == kOnDemandStationHash &&
        g_text_ready.load(std::memory_order_acquire)) {
        const uint32_t lbl = g_title_label.load(std::memory_order_acquire);
        if (lbl) return lbl;
    }
    return orig;
}

uint32_t __fastcall detour_artist_text(const uint64_t* entity) {
    const uint32_t orig = g_orig_artist(entity);
    if (entity && g_active_ondemand_ep.load(std::memory_order_acquire) >= 0 &&
        entity_station_hash(entity) == kOnDemandStationHash &&
        g_text_ready.load(std::memory_order_acquire)) {
        const uint32_t lbl = g_artist_label.load(std::memory_order_acquire);
        if (lbl) return lbl;
    }
    return orig;
}

// ---- On Demand script bytecode patcher -------------------------------------------------
void patch_ondemand_script(void* prog) {
    if (!prog || g_script_patched.load(std::memory_order_acquire)) return;

    const uintptr_t p = reinterpret_cast<uintptr_t>(prog);
    const uint32_t code_sz = rd32(p + 0xF8);
    if (code_sz != kOnDemandScriptCodeSize) return;

    const uintptr_t code_ptr = static_cast<uintptr_t>(rq(p + 0xE8));
    if (code_ptr < 0x10000) return;

    // Verify exact 7-byte patch site (CALL_EXT 0x1121E2 for the last built-in podcast)
    uint8_t site_bytes[kPatchSiteLen] = {};
    if (!rd(code_ptr + kPatchSiteOff, site_bytes, kPatchSiteLen) ||
        std::memcmp(site_bytes, kPatchSiteExpected, kPatchSiteLen) != 0) {
        g_patch_err.store(1, std::memory_order_release);
        return;
    }

    // The script loads before our first tick, so take the player's synced list here rather than the built-in one.
    if (g_episode_provider) {
        std::string channel;
        std::vector<Episode> synced;
        g_episode_provider(synced, channel);
        game_hooks_set_channel_name(channel);
        game_hooks_set_episodes(synced);
    }
    ensure_episodes_seeded();
    std::vector<Episode> eps;
    {
        std::lock_guard<std::mutex> lk(g_ep_mx);
        eps = g_episodes;
    }
    if (eps.empty()) return;
    if (eps.size() > kMaxEpisodes) eps.resize(kMaxEpisodes);

    // Read exact templates from the live script bytecode
    uint8_t tpl_new_list[kNewEpListLen] = {};
    uint8_t tpl_add_ep[kAddEpTemplateLen] = {};
    uint8_t tpl_add_pod[kAddPodTemplateLen] = {};
    if (!rd(code_ptr + kNewEpListOff, tpl_new_list, kNewEpListLen) ||
        !rd(code_ptr + kAddEpTemplateOff, tpl_add_ep, kAddEpTemplateLen) ||
        !rd(code_ptr + kAddPodTemplateOff, tpl_add_pod, kAddPodTemplateLen)) {
        g_patch_err.store(2, std::memory_order_release);
        return;
    }

    // Allocate a contiguous copy of prog_code + appended On Demand podcast block anywhere in 64-bit space.
    // All VM CALL_EXT and JMP instructions are position-independent relative to prog->code_ptr (+0xE8),
    // so appending right after code_sz guarantees a tiny signed rel32 (~870 KB) with zero arena constraints.
    const uint32_t patch_off = (code_sz + 15u) & ~15u;
    const size_t patch_bytes = kPatchSiteLen + kNewEpListLen +
                               eps.size() * kAddEpTemplateLen +
                               kAddPodTemplateLen + 16u;
    const size_t new_total_sz = static_cast<size_t>(patch_off) + patch_bytes + 0x1000u;
    uint8_t* new_code = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, new_total_sz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!new_code) {
        g_patch_err.store(3, std::memory_order_release);
        return;
    }

    if (!rd(code_ptr, new_code, code_sz)) {
        g_patch_err.store(4, std::memory_order_release);
        VirtualFree(new_code, 0, MEM_RELEASE);
        return;
    }

    uint8_t* buf = new_code + patch_off;
    size_t cur = 0;

    // 1. Original CALL_EXT 0x1121E2 (finishes adding the last built-in podcast untouched)
    std::memcpy(buf + cur, site_bytes, kPatchSiteLen);
    cur += kPatchSiteLen;

    // 2. Initialize a fresh EpisodeList for Undocumented Behavior
    std::memcpy(buf + cur, tpl_new_list, kNewEpListLen);
    cur += kNewEpListLen;

    // 3. Emit AddEpisode for every episode in chronological release order
    // Verified arg order in AddEpisode (0x112124):
    //   +0x05 (args[1]) = trackListHash (checked by _IS_RADIO_STATION_TRACK_LIST_UNLOCKED)
    //   +0x16 (args[2]) = episode title text hash ("Ep. 1: ...")
    //   +0x29 (args[4]) = episode subtitle/description text hash
    for (size_t i = 0; i < eps.size(); ++i) {
        uint8_t ep_code[kAddEpTemplateLen];
        std::memcpy(ep_code, tpl_add_ep, kAddEpTemplateLen);
        encrypt_u32_operand(ep_code + 0x05, episode_track_hash(eps[i].index));
        encrypt_u32_operand(ep_code + 0x16, episode_title_hash(eps[i].index));
        encrypt_u32_operand(ep_code + 0x29, episode_sub_hash(eps[i].index));
        std::memcpy(buf + cur, ep_code, kAddEpTemplateLen);
        cur += kAddEpTemplateLen;
    }

    // 4. Emit AddPodcast for Undocumented Behavior's playlist
    // All built-in On Demand podcasts pass the same title hash for both +0x05 and +0x16.
    uint8_t pod_code[kAddPodTemplateLen];
    std::memcpy(pod_code, tpl_add_pod, kAddPodTemplateLen);
    encrypt_u32_operand(pod_code + 0x05, kPodcastNameLabel);
    encrypt_u32_operand(pod_code + 0x16, kPodcastNameLabel);
    encrypt_u64_operand(pod_code + 0x27, g_logo_code.load(std::memory_order_acquire));
    std::memcpy(buf + cur, pod_code, kAddPodTemplateLen);
    cur += kAddPodTemplateLen;

    // 5. Jump straight back to new_code + kReturnOff (0x219A40)
    const uintptr_t new_base = reinterpret_cast<uintptr_t>(new_code);
    emit_vm_jmp_rel32(buf + cur, new_base + patch_off + cur, new_base + kReturnOff);
    cur += 6;

    // 6. Patch 6-byte JMP rel32 at new_code + kPatchSiteOff -> new_code + patch_off
    emit_vm_jmp_rel32(new_code + kPatchSiteOff, new_base + kPatchSiteOff, new_base + patch_off);

    // 7. Atomically redirect prog->code_ptr (+0xE8) and prog->code_sz (+0xF8) to new_code
    const uint64_t new_code_u64 = static_cast<uint64_t>(new_base);
    const uint32_t new_code_sz  = static_cast<uint32_t>(patch_off + cur);
    if (!wr(p + 0xE8, &new_code_u64, 8) || !wr(p + 0xF8, &new_code_sz, 4)) {
        g_patch_err.store(5, std::memory_order_release);
        VirtualFree(new_code, 0, MEM_RELEASE);
        return;
    }

    g_patch_buf_addr.store(new_base + patch_off, std::memory_order_release);
    g_script_patched.store(true, std::memory_order_release);
    if (g_log) {
        g_log("podcast: injected On Demand podcast '%s' with %zu episodes into script 0x5B5EEFFE (buf=%llX)",
              channel_name_copy().c_str(), eps.size(), static_cast<unsigned long long>(new_base + patch_off));
    }
}

void __fastcall detour_prog_post_load(void* prog) {
    g_prog_loads_seen.fetch_add(1, std::memory_order_relaxed);
    if (prog && !g_script_patched.load(std::memory_order_acquire)) {
        patch_ondemand_script(prog);
    }
    g_orig_prog_post_load(prog);
}

bool ensure_text_mem() {
    if (g_text_mem) return true;
    g_text_mem = static_cast<uint8_t*>(VirtualAlloc(nullptr, kTextMemSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    return g_text_mem != nullptr;
}

// Hooks a function once, if its first bytes are the ones this build has. True when it is hooked.
template <typename Fn, size_t N>
bool hook(uint8_t* base, uintptr_t rva, const uint8_t (&prologue)[N], Fn detour, Fn& orig, LogFn log) {
    if (orig) return true;
    uint8_t head[N] = {};
    void* t = base + rva;
    if (rd(reinterpret_cast<uintptr_t>(t), head, N) && std::memcmp(head, prologue, N) == 0 &&
        MH_CreateHook(t, reinterpret_cast<void*>(detour), reinterpret_cast<void**>(&orig)) == MH_OK &&
        MH_EnableHook(t) == MH_OK) {
        return true;
    }
    if (log) log("podcast: no hook at %llX (starts with %02X %02X %02X)", static_cast<unsigned long long>(rva), head[0], head[1], head[2]);
    return false;
}

void install_core_hooks(uint8_t* base, LogFn log) {
    if (!base) return;
    const MH_STATUS mh = MH_Initialize();
    if (mh != MH_OK && mh != MH_ERROR_ALREADY_INITIALIZED) return;

    ensure_episodes_seeded();
    ensure_text_mem();

    uint8_t head[17] = {};

    // 1. scrProgram post-load hook (patches 0x5B5EEFFE before its On Demand builder executes)
    if (!g_orig_prog_post_load &&
        rd(reinterpret_cast<uintptr_t>(base + kProgPostLoadRva), head, sizeof(kProgPostLoadPrologue)) &&
        std::memcmp(head, kProgPostLoadPrologue, sizeof(kProgPostLoadPrologue)) == 0) {
        void* t = base + kProgPostLoadRva;
        if (MH_CreateHook(t, reinterpret_cast<void*>(&detour_prog_post_load),
                          reinterpret_cast<void**>(&g_orig_prog_post_load)) == MH_OK &&
            MH_EnableHook(t) == MH_OK) {
            if (log) log("podcast: On Demand script loader hook installed");
        }
    }

    // 2. DictLookup hook (serves channel name, artist, and all numbered episode titles/subtitles)
    if (!g_orig_dict &&
        rd(reinterpret_cast<uintptr_t>(base + kDictLookupRva), head, sizeof(kDictPrologue)) &&
        std::memcmp(head, kDictPrologue, sizeof(kDictPrologue)) == 0) {
        void* t = base + kDictLookupRva;
        if (MH_CreateHook(t, reinterpret_cast<void*>(&detour_dict_lookup),
                          reinterpret_cast<void**>(&g_orig_dict)) == MH_OK &&
            MH_EnableHook(t) == MH_OK) {
            if (log) log("podcast: text hook installed");
        }
    }

    // 3. What the On Demand script asks about its station and episodes
    const bool od_ok =
        hook(base, kTrackListLockedRva, kTrackListLockedPrologue, &detour_track_list_locked, g_orig_track_locked, log) &
        hook(base, kClearTrackListsRva, kClearTrackListsPrologue, &detour_clear_track_lists, g_orig_clear_track_lists, log) &
        hook(base, kAddTrackListRva, kAddTrackListPrologue, &detour_add_track_list, g_orig_add_track_list, log) &
        hook(base, kCurrentTrackRva, kCurrentTrackPrologue, &detour_current_track, g_orig_current_track, log) &
        hook(base, kTrackDurationRva, kTrackDurationPrologue, &detour_track_duration, g_orig_track_duration, log) &
        hook(base, kTrackPositionRva, kTrackPositionPrologue, &detour_track_position, g_orig_track_position, log) &
        hook(base, kSkipSecondsRva, kSkipSecondsPrologue, &detour_skip_seconds, g_orig_skip_seconds, log) &
        hook(base, kSeekToRva, kSeekToPrologue, &detour_seek_to, g_orig_seek_to, log) &
        hook(base, kEntityRadioOnRva, kEntityRadioOnPrologue, &detour_entity_radio_on, g_orig_entity_radio_on, log);
    if (log) log("podcast: On Demand station hooks %s", od_ok ? "installed" : "INCOMPLETE");

    // 5. Station-of-entity + Song/Artist hooks (for Now Playing HUD display on On Demand station)
    if (!g_station_of &&
        rd(reinterpret_cast<uintptr_t>(base + kStationOfRva), head, sizeof(kStationOfPrologue)) &&
        std::memcmp(head, kStationOfPrologue, sizeof(kStationOfPrologue)) == 0) {
        g_station_of = reinterpret_cast<StationOfFn>(base + kStationOfRva);
    }
    if (!g_orig_song &&
        rd(reinterpret_cast<uintptr_t>(base + kSongTextRva), head, sizeof(kSongPrologue)) &&
        std::memcmp(head, kSongPrologue, sizeof(kSongPrologue)) == 0) {
        void* t1 = base + kSongTextRva;
        void* t2 = base + kArtistTextRva;
        if (MH_CreateHook(t1, reinterpret_cast<void*>(&detour_song_text), reinterpret_cast<void**>(&g_orig_song)) == MH_OK &&
            MH_CreateHook(t2, reinterpret_cast<void*>(&detour_artist_text), reinterpret_cast<void**>(&g_orig_artist)) == MH_OK) {
            MH_EnableHook(t1);
            MH_EnableHook(t2);
            if (log) log("podcast: episode title & artist hooks installed");
        }
    }
}

} // namespace

void game_hooks_set_base(uint8_t* base) {
    if (base && !g_base) g_base = base;
}

uint8_t* find_game_base() {
    if (g_base) return g_base;
    static ULONGLONG next_try = 0;
    static int misses = 0;
    const ULONGLONG now = GetTickCount64();
    if (now < next_try) return nullptr;

    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&find_game_base), &self);
    const uint8_t* self_lo = reinterpret_cast<const uint8_t*>(self);
    const uint8_t* self_hi = self_lo;
    if (self) {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(self);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(self_lo + dos->e_lfanew);
        self_hi = self_lo + nt->OptionalHeader.SizeOfImage;
    }

    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const uint8_t* addr = static_cast<const uint8_t*>(si.lpMinimumApplicationAddress);
    const uint8_t* end = static_cast<const uint8_t*>(si.lpMaximumApplicationAddress);
    MEMORY_BASIC_INFORMATION mbi{};
    while (addr < end && VirtualQuery(addr, &mbi, sizeof(mbi)) == sizeof(mbi)) {
        const uint8_t* b = static_cast<const uint8_t*>(mbi.BaseAddress);
        const size_t sz = mbi.RegionSize;
        const DWORD prot = mbi.Protect & 0xFF;
        const bool exec = prot == PAGE_EXECUTE_READ || prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY;
        const bool is_self = b < self_hi && b + sz > self_lo;
        if (mbi.State == MEM_COMMIT && exec && !(mbi.Protect & PAGE_GUARD) && !is_self) {
            if (uint8_t* hit = scan_region(b, sz)) {
                g_base = hit - kAnchorRva;
                return g_base;
            }
        }
        if (b + sz <= addr) break;
        addr = b + sz;
    }
    next_try = now + (++misses < 3 ? 5000 : 60000);
    return nullptr;
}

void game_hooks_install_early(uint8_t* base) {
    if (!base || g_early_hooks_installed) return;
    g_base = base;
    g_early_hooks_installed = true;
    install_core_hooks(base, nullptr);
}

bool game_hooks_install(LogFn log) {
    g_log = log;
    if (g_hooks_installed) return true;
    uint8_t* base = find_game_base();
    if (!base) return false;
    install_core_hooks(base, log);
    g_hooks_installed = true;
    if (log) {
        log("podcast: On Demand hooks status (prog=%d dict=%d lock=%d add=%d song=%d | loads=%d patched=%d err=%d buf=%llX text=%d episodes=%zu checks=%d)",
            g_orig_prog_post_load ? 1 : 0,
            g_orig_dict ? 1 : 0,
            g_orig_track_locked ? 1 : 0,
            g_orig_add_track_list ? 1 : 0,
            g_orig_song ? 1 : 0,
            g_prog_loads_seen.load(std::memory_order_relaxed),
            g_script_patched.load(std::memory_order_acquire) ? 1 : 0,
            g_patch_err.load(std::memory_order_acquire),
            static_cast<unsigned long long>(g_patch_buf_addr.load(std::memory_order_acquire)),
            g_text_ready.load(std::memory_order_acquire) ? 1 : 0,
            g_ep_count.load(std::memory_order_relaxed),
            g_lock_checks_ours.load(std::memory_order_relaxed));
    }
    return true;
}

void game_hooks_shutdown() {
    if (!g_hooks_installed && !g_early_hooks_installed) return;
    if (g_base) {
        if (g_orig_prog_post_load) MH_DisableHook(g_base + kProgPostLoadRva);
        if (g_orig_dict)           MH_DisableHook(g_base + kDictLookupRva);
        if (g_orig_track_locked)   MH_DisableHook(g_base + kTrackListLockedRva);
        if (g_orig_clear_track_lists) MH_DisableHook(g_base + kClearTrackListsRva);
        if (g_orig_current_track)  MH_DisableHook(g_base + kCurrentTrackRva);
        if (g_orig_track_duration) MH_DisableHook(g_base + kTrackDurationRva);
        if (g_orig_track_position) MH_DisableHook(g_base + kTrackPositionRva);
        if (g_orig_skip_seconds)   MH_DisableHook(g_base + kSkipSecondsRva);
        if (g_orig_seek_to)        MH_DisableHook(g_base + kSeekToRva);
        if (g_orig_entity_radio_on) MH_DisableHook(g_base + kEntityRadioOnRva);
        if (g_orig_add_track_list) MH_DisableHook(g_base + kAddTrackListRva);
        if (g_orig_song)           MH_DisableHook(g_base + kSongTextRva);
        if (g_orig_artist)         MH_DisableHook(g_base + kArtistTextRva);
    }
    g_hooks_installed = false;
    g_early_hooks_installed = false;
}

bool game_hooks_inject_station(LogFn) {
    // Podcast is injected exclusively into ON DEMAND (never into the FM RADIO wheel).
    return g_script_patched.load(std::memory_order_acquire);
}

void game_hooks_set_channel_name(const std::string& name) {
    if (name.empty()) return;
    std::lock_guard<std::mutex> lk(g_ep_mx);
    g_channel_name = name;
    if (g_text_ready.load(std::memory_order_acquire) && g_text_mem) {
        write_text_buf(g_text_mem + kOffChanStr, g_channel_name);
    }
}

void game_hooks_set_episodes(const std::vector<Episode>& episodes) {
    if (episodes.empty()) return;
    std::lock_guard<std::mutex> lk(g_ep_mx);
    g_episodes = episodes;
    if (g_text_ready.load(std::memory_order_acquire)) {
        void* tpl = g_text_template.load(std::memory_order_acquire);
        uint64_t pair[2] = {};
        if (tpl && rd(reinterpret_cast<uintptr_t>(tpl), pair, sizeof(pair)) && pair[0]) {
            populate_episode_text_objects_locked(pair[0]);
        }
    } else {
        const size_t total = std::min(g_episodes.size(), kMaxEpisodes);
        for (size_t i = 0; i < total; ++i) {
            g_ep_hashes[i].title_hash = episode_title_hash(g_episodes[i].index);
            g_ep_hashes[i].sub_hash   = episode_sub_hash(g_episodes[i].index);
            g_ep_hashes[i].track_hash = episode_track_hash(g_episodes[i].index);
        }
        g_ep_count.store(total, std::memory_order_release);
    }
}

void game_hooks_set_logo_code(uint64_t code) {
    if (code != 0) {
        g_logo_code.store(code, std::memory_order_release);
    }
}

void game_hooks_set_now_playing(const std::string& episode_title, const std::string& artist) {
    g_pending_title = episode_title;
    g_pending_artist = artist.empty() ? kArtistName : artist;
    if (!g_text_ready.load(std::memory_order_acquire) || !g_text_mem) return;

    ++g_song_seq;
    const int next_t = g_title_active ^ 1;
    const int next_a = g_artist_active ^ 1;
    const size_t t_off = next_t ? kOffNpTitleStr1 : kOffNpTitleStr0;
    const size_t a_off = next_a ? kOffNpArtistStr1 : kOffNpArtistStr0;

    write_text_buf(g_text_mem + t_off, g_pending_title);
    write_text_buf(g_text_mem + a_off, g_pending_artist);

    const uint64_t t_ptr = reinterpret_cast<uintptr_t>(g_text_mem + t_off);
    const uint64_t a_ptr = reinterpret_cast<uintptr_t>(g_text_mem + a_off);
    std::memcpy(g_text_mem + kOffNpTitleObj  + 8, &t_ptr, 8);
    std::memcpy(g_text_mem + kOffNpArtistObj + 8, &a_ptr, 8);
    g_title_active = next_t;
    g_artist_active = next_a;

    char s_key[32], a_key[32];
    std::snprintf(s_key, sizeof(s_key), "%uS", 9950000u + g_song_seq);
    std::snprintf(a_key, sizeof(a_key), "%uA", 9950000u + g_song_seq);
    g_title_label.store(joaat(s_key), std::memory_order_release);
    g_artist_label.store(joaat(a_key), std::memory_order_release);
}

bool game_hooks_consume_selected_episode(size_t& out_zero_based_idx) {
    const int ep = g_pending_select_ep.exchange(-1, std::memory_order_acq_rel);
    if (ep < 0) return false;
    out_zero_based_idx = static_cast<size_t>(ep);
    return true;
}

std::vector<EntityHandle> game_hooks_radios() {
    std::lock_guard<std::mutex> lk(g_radio_mx);
    std::vector<EntityHandle> out;
    for (const EntityHandle& e : g_radios) {
        if (e.valid()) out.push_back(e);
    }
    return out;
}

bool game_hooks_episode_active() {
    return g_active_ondemand_ep.load(std::memory_order_acquire) >= 0;
}

void game_hooks_set_playback(int zero_based_idx, double position_sec, int duration_sec) {
    if (!game_hooks_episode_active()) return;
    // A pick the player has not taken yet wins over what it was playing before.
    if (g_pending_select_ep.load(std::memory_order_acquire) >= 0) return;
    if (zero_based_idx >= 0) g_active_ondemand_ep.store(zero_based_idx, std::memory_order_release);
    g_play_pos.store(static_cast<float>(position_sec), std::memory_order_release);
    g_play_dur.store(static_cast<float>(duration_sec), std::memory_order_release);
}

bool game_hooks_consume_seek(SeekRequest& out) {
    std::lock_guard<std::mutex> lk(g_seek_mx);
    if (!g_seek.pending) return false;
    out = g_seek;
    g_seek = {};
    return true;
}

OnDemandTestApi game_hooks_test_api() {
    g_orig_track_locked = +[](uint32_t, uint32_t) -> uint8_t { return 1; };
    g_orig_clear_track_lists = +[](uint32_t) {};
    g_orig_add_track_list = +[](uint32_t, uint32_t, uint8_t, uint8_t) {};
    g_orig_current_track = +[](uint32_t* out, uint32_t) { *out = 0x11111111u; return out; };
    g_orig_track_duration = +[](uint32_t) { return 11.0f; };
    g_orig_track_position = +[](uint32_t) { return 1.0f; };
    g_orig_skip_seconds = +[](uint32_t, float) -> uint8_t { return 0; };
    g_orig_seek_to = +[](uint32_t, float) -> uint8_t { return 0; };
    g_orig_prog_post_load = +[](void*) {};
    ensure_episodes_seeded();
    return {&detour_track_list_locked, &detour_clear_track_lists, &detour_add_track_list, &detour_current_track,
            &detour_track_duration, &detour_track_position, &detour_skip_seconds, &detour_seek_to,
            &detour_prog_post_load};
}

void game_hooks_set_episode_provider(EpisodeProvider provider) {
    g_episode_provider = provider;
}

} // namespace ubpod
