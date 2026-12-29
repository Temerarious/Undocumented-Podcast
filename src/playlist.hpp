#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>

namespace ubpod {

// Channel metadata (derived directly from https://youtube.com/playlist?list=PLbS_hEVlntvw)
inline constexpr const char* kModName        = "undocumented-behavior-podcast";
inline constexpr const char* kModVersion     = "1.4.3";
inline constexpr const char* kArtistName     = "Undocumented Behavior";
inline constexpr const char* kPlaylistId     = "PLbS_hEVlntvw";
inline constexpr const char* kPlaylistUrl    = "https://www.youtube.com/playlist?list=PLbS_hEVlntvw";
inline constexpr const char* kChannelHandle  = "https://www.youtube.com/@UndocumentedBehavior";

// Jenkins one-at-a-time (case-insensitive ASCII, matching the base title's station hashes).
constexpr uint32_t joaat(const char* s) noexcept {
    uint32_t h = 0;
    if (!s) return 0;
    for (; *s; ++s) {
        char c = *s;
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        h += static_cast<uint8_t>(c);
        h += (h << 10);
        h ^= (h >> 6);
    }
    h += (h << 3);
    h ^= (h >> 11);
    h += (h << 15);
    return h;
}

// Unique station & label hashes for this podcast channel (never collides with base game stations or Custom Radio).
inline constexpr uint32_t kPodcastStationHash  = joaat("podcast_undocumented_behavior");
inline constexpr uint32_t kPodcastNameLabel    = joaat("PODCAST_UB_PORT_RACE_NAME");
inline constexpr uint32_t kPodcastArtistLabel  = joaat("PODCAST_UB_PORT_RACE_ARTIST");
inline constexpr uint32_t kOnDemandStationHash = 0x48548C26u; // the base title 1.0.2.1 On Demand podcast station

inline uint32_t joaat_str(const std::string& s) noexcept {
    return joaat(s.c_str());
}

inline uint32_t episode_title_hash(int index1) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), "UB_POD_EP_TITLE_%03d", index1);
    return joaat(buf);
}

inline uint32_t episode_sub_hash(int index1) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), "UB_POD_EP_SUB_%03d", index1);
    return joaat(buf);
}

inline uint32_t episode_track_hash(int index1) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), "UB_POD_EP_TRK_%03d", index1);
    return joaat(buf);
}

struct Episode {
    int index = 0;          // 1-based chronological release index
    std::string id;         // YouTube video ID
    std::string title;      // Exact video title; empty until synced from YouTube
    int duration_sec = 0;   // Duration in seconds
};

// The episodes in release order, by video ID. Their titles, and the playlist's own name, are the
// creator's: they are read from YouTube, shown exactly as he wrote them, and kept in playlist.tsv
// for playing offline. Until the first sync an episode shows its number.
inline std::vector<Episode> embedded_playlist() {
    return {
        { 1, "eISnF1-bT1Y", "", 11 * 60 + 49},
        { 2, "KELxk6xiHQw", "", 9 * 60 + 54},
        { 3, "SctVkyVR2IA", "", 10 * 60 + 33},
        { 4, "n3AZpaOCo7s", "", 10 * 60 + 53},
        { 5, "d9ORMi8pDRI", "", 12 * 60 +  2},
        { 6, "W3ikbV7U3j0", "", 11 * 60 + 33},
        { 7, "N7Rlo7CN2rw", "", 11 * 60 + 47},
        { 8, "HznjvLYw1pA", "", 10 * 60 + 43},
        { 9, "IZUm2jHY6FE", "", 10 * 60 + 32},
        {10, "DsXdC_SMwd0", "", 10 * 60 + 58},
        {11, "G9SH1hWMk0g", "", 10 * 60 + 23},
        {12, "ORrj-mIU-rs", "", 11 * 60 + 13},
        {13, "l1ODu7Js19k", "", 10 * 60 + 33},
        {14, "eD55NceoDQs", "", 10 * 60 + 46},
        {15, "bfdWej5DalM", "", 9 * 60 + 43},
        {16, "srWmRxAj7_o", "", 10 * 60 +  3},
        {17, "uetsGKEYPq0", "", 10 * 60 + 24},
        {18, "GMDA_iDo7pw", "", 10 * 60 + 47},
        {19, "vWWi0_U8DFI", "", 10 * 60 + 33},
        {20, "nBOLjPcB4RQ", "", 10 * 60 + 43},
        {21, "f1bXCXFulOw", "", 11 * 60 +  5},
        {22, "-Y-agwAZhsI", "", 9 * 60 + 35},
        {23, "FovGzUNNKxg", "", 10 * 60 + 54},
        {24, "yWbUUIjzQMU", "", 11 * 60 +  5},
        {25, "WwaZuLWrWAY", "", 11 * 60 + 37},
        {26, "rtYuJ_6Vjno", "", 10 * 60 + 40},
        {27, "b0kEJaL0Vbc", "", 10 * 60 + 41},
        {28, "RREZg3gRqrM", "", 10 * 60 + 34},
        {29, "USA9og6Ipp8", "", 11 * 60 +  1},
        {30, "iYRD82Zw7XE", "", 11 * 60 + 38},
        {31, "fj91o8QzO1Q", "", 10 * 60 + 34},
        {32, "EtWKCKKCibo", "", 11 * 60 +  7},
        {33, "yyUKFcJALA8", "", 11 * 60 + 47},
        {34, "io6Z2rGiEaY", "", 10 * 60 + 51},
        {35, "Q1WbBqLI2Uk", "", 11 * 60 +  2},
        {36, "A6F-lY4zbpc", "", 10 * 60 + 20},
        {37, "w_BptB_Q6xk", "", 11 * 60 +  2},
        {38, "pNjXU-KZykE", "", 10 * 60 + 56},
        {39, "f2kZ5JUyjZ0", "", 10 * 60 + 12},
        {40, "ydsjjQYpsWE", "", 10 * 60 + 36},
        {41, "cTEpM9hVsL0", "", 10 * 60 + 27},
    };
}

// What yt-dlp prints for each video, and what playlist.tsv holds.
inline constexpr const wchar_t* kPlaylistFormat = L"%(id)s\t%(duration)s\t%(playlist_title)s\t%(title)s";

// Reads that text. Returns the available episodes numbered in order; `channel` gets the playlist's
// name if it is there.
inline std::vector<Episode> parse_playlist(const std::string& text, std::string& channel) {
    std::vector<Episode> eps;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto t1 = line.find('\t');
        const auto t2 = t1 == std::string::npos ? t1 : line.find('\t', t1 + 1);
        const auto t3 = t2 == std::string::npos ? t2 : line.find('\t', t2 + 1);
        if (t3 == std::string::npos) continue;
        const std::string id = line.substr(0, t1);
        const std::string name = line.substr(t2 + 1, t3 - t2 - 1);
        const std::string title = line.substr(t3 + 1);
        if (id.empty() || title.empty() || title == "NA" || title == "[Deleted video]" || title == "[Private video]") continue;
        if (!name.empty() && name != "NA") channel = name;
        eps.push_back({static_cast<int>(eps.size()) + 1, id, title, std::atoi(line.substr(t1 + 1, t2 - t1 - 1).c_str())});
    }
    return eps;
}

inline std::string episode_display_title(const Episode& ep) {
    const std::string number = "Ep. " + std::to_string(ep.index);
    return ep.title.empty() ? number : number + ": " + ep.title;
}

inline std::string episode_watch_url(const std::string& id) {
    return "https://www.youtube.com/watch?v=" + id;
}

} // namespace ubpod
