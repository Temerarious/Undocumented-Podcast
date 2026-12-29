// game_hooks.cpp -- Native On Demand Podcast extension for the base title 1.0.2.1.
//
// Injects Undocumented Behavior's playlist with all episodes
// (named, numbered, and in chronological release order) directly into the base title's ON DEMAND podcast
// menu purely in memory without modifying any base game files or adding anything to the FM RADIO row.

#include "game_hooks.hpp"
#include "playlist.hpp"

#include <MinHook.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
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
constexpr uintptr_t kTrackListUnlockedRva = 0x4C06480; // AUDIO::_IS_RADIO_STATION_TRACK_LIST_UNLOCKED impl
constexpr uintptr_t kAddTrackListRva      = 0x4C10370; // AUDIO::_ADD_RADIO_STATION_TRACK_LIST impl

constexpr uint8_t kSongPrologue[17] = {
    0x56, 0x48, 0x83, 0xEC, 0x50, 0x48, 0x8B, 0x01, 0x48,
    0x8B, 0x49, 0x08, 0x48, 0x89, 0x44, 0x24, 0x28
};
constexpr uint8_t kStationOfPrologue[8] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x58, 0x48, 0x89};
constexpr uint8_t kTrackListUnlockedPrologue[9] = {0x56, 0x48, 0x83, 0xEC, 0x20, 0x89, 0xD6, 0x89, 0xCA};
constexpr uint8_t kAddTrackListPrologue[10] = {0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x30};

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

// VM operand affine cipher constants (verified from VIbe.exe 0x143DE264B):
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
using TrackListUnlockedFn = uint8_t(__fastcall*)(uint32_t station, uint32_t track_hash);
using AddTrackListFn      = void(__fastcall*)(uint32_t station, uint32_t track_hash, uint8_t b1, uint8_t b2);
using ProgPostLoadFn      = void(__fastcall*)(void* prog);

DictLookupFn        g_orig_dict = nullptr;
TextImplFn          g_orig_song = nullptr;
TextImplFn          g_orig_artist = nullptr;
StationOfFn         g_station_of = nullptr;
TrackListUnlockedFn g_orig_track_unlocked = nullptr;
AddTrackListFn      g_orig_add_track_list = nullptr;
ProgPostLoadFn      g_orig_prog_post_load = nullptr;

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
std::atomic<int>  g_unlock_hits_ours{0};
std::atomic<int>  g_patch_err{0}; // 0=none, 1=site_mismatch, 2=rd_tpl, 3=alloc_fail, 4=vprot_fail
std::atomic<uintptr_t> g_patch_buf_addr{0};

// ---- SEH-safe memory helpers -----------------------------------------------------------------
bool rd(uintptr_t a, void* out, size_t n) {
    if (a < 0x10000) return false;
    __try { std::memcpy(out, reinterpret_cast<const void*>(a), n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool wr(uintptr_t a, const void* in, size_t n) {
    if (a < 0x10000) return false;
    __try { std::memcpy(reinterpret_cast<void*>(a), in, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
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

uint8_t* scan_region(const uint8_t* base, size_t size) {
    __try {
        if (size < sizeof(kAnchorBytes)) return nullptr;
        const size_t last = size - sizeof(kAnchorBytes);
        for (size_t i = 0; i <= last; ++i) {
            if (base[i] == kAnchorBytes[0] && match_anchor(base + i))
                return const_cast<uint8_t*>(base) + i;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return nullptr;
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

uint8_t __fastcall detour_track_list_unlocked(uint32_t station, uint32_t track_hash) {
    if (station == kOnDemandStationHash) {
        const int idx = find_episode_by_track_hash(track_hash);
        if (idx >= 0) {
            const int n = g_unlock_hits_ours.fetch_add(1, std::memory_order_relaxed) + 1;
            if ((n == 1 || n == 41) && g_log) {
                g_log("podcast: On Demand unlocked our Ep. %d (total_unlocked=%d, hash=%08X)", idx + 1, n, track_hash);
            }
            return 1;
        }
        const uint8_t orig = g_orig_track_unlocked(station, track_hash);
        static std::atomic<int> base_logs{0};
        if (base_logs.fetch_add(1, std::memory_order_relaxed) < 5 && g_log) {
            g_log("podcast: On Demand base unlock check track=%08X -> %u", track_hash, orig);
        }
        return orig;
    }
    return g_orig_track_unlocked(station, track_hash);
}

void __fastcall detour_add_track_list(uint32_t station, uint32_t track_hash, uint8_t b1, uint8_t b2) {
    if (station == kOnDemandStationHash) {
        const int idx = find_episode_by_track_hash(track_hash);
        if (idx >= 0) {
            g_active_ondemand_ep.store(idx, std::memory_order_release);
            g_pending_select_ep.store(idx, std::memory_order_release);
            if (g_log) g_log("podcast: On Demand selected episode %d (hash=%08X)", idx + 1, track_hash);
            return; // Keep base On Demand station silent while PodcastPlayer streams this episode
        }
        // User selected a built-in On Demand podcast (e.g. Drunk Kings / The Safe Trap)
        g_active_ondemand_ep.store(-1, std::memory_order_release);
    }
    g_orig_add_track_list(station, track_hash, b1, b2);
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

    // 3. AUDIO::_IS_RADIO_STATION_TRACK_LIST_UNLOCKED hook (unlocks all our On Demand episodes)
    if (!g_orig_track_unlocked &&
        rd(reinterpret_cast<uintptr_t>(base + kTrackListUnlockedRva), head, sizeof(kTrackListUnlockedPrologue)) &&
        std::memcmp(head, kTrackListUnlockedPrologue, sizeof(kTrackListUnlockedPrologue)) == 0) {
        void* t = base + kTrackListUnlockedRva;
        if (MH_CreateHook(t, reinterpret_cast<void*>(&detour_track_list_unlocked),
                          reinterpret_cast<void**>(&g_orig_track_unlocked)) == MH_OK &&
            MH_EnableHook(t) == MH_OK) {
            if (log) log("podcast: On Demand track-unlock hook installed");
        }
    }

    // 4. AUDIO::_ADD_RADIO_STATION_TRACK_LIST hook (triggers PodcastPlayer when user picks an episode)
    if (!g_orig_add_track_list &&
        rd(reinterpret_cast<uintptr_t>(base + kAddTrackListRva), head, sizeof(kAddTrackListPrologue)) &&
        std::memcmp(head, kAddTrackListPrologue, sizeof(kAddTrackListPrologue)) == 0) {
        void* t = base + kAddTrackListRva;
        if (MH_CreateHook(t, reinterpret_cast<void*>(&detour_add_track_list),
                          reinterpret_cast<void**>(&g_orig_add_track_list)) == MH_OK &&
            MH_EnableHook(t) == MH_OK) {
            if (log) log("podcast: On Demand episode-select hook installed");
        }
    }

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
        log("podcast: On Demand hooks status (prog=%d dict=%d unlock=%d add=%d song=%d | loads=%d patched=%d err=%d buf=%llX text=%d unlocks=%d)",
            g_orig_prog_post_load ? 1 : 0,
            g_orig_dict ? 1 : 0,
            g_orig_track_unlocked ? 1 : 0,
            g_orig_add_track_list ? 1 : 0,
            g_orig_song ? 1 : 0,
            g_prog_loads_seen.load(std::memory_order_relaxed),
            g_script_patched.load(std::memory_order_acquire) ? 1 : 0,
            g_patch_err.load(std::memory_order_acquire),
            static_cast<unsigned long long>(g_patch_buf_addr.load(std::memory_order_acquire)),
            g_text_ready.load(std::memory_order_acquire) ? 1 : 0,
            g_unlock_hits_ours.load(std::memory_order_relaxed));
    }
    return true;
}

void game_hooks_shutdown() {
    if (!g_hooks_installed && !g_early_hooks_installed) return;
    if (g_base) {
        if (g_orig_prog_post_load) MH_DisableHook(g_base + kProgPostLoadRva);
        if (g_orig_dict)           MH_DisableHook(g_base + kDictLookupRva);
        if (g_orig_track_unlocked) MH_DisableHook(g_base + kTrackListUnlockedRva);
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

bool game_hooks_is_station_selected() {
    if (g_active_ondemand_ep.load(std::memory_order_acquire) < 0) return false;
    if (native_get_player_radio_station_hash() == kOnDemandStationHash) return true;
    if (!g_base) return false;
    const uintptr_t radio_obj = static_cast<uintptr_t>(rq(reinterpret_cast<uintptr_t>(g_base) + kRadioPtrRva));
    if (!radio_obj) return false;
    const uintptr_t cur = static_cast<uintptr_t>(rq(radio_obj + O_CUR));
    return cur && station_hash_of(cur) == kOnDemandStationHash;
}

} // namespace ubpod
