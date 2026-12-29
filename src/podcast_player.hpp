#pragma once

#include "loader_bridge.hpp"
#include "playlist.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ubpod {

struct PlayerConfig {
    std::wstring data_dir;
    bool auto_download_tools = true;
    bool refresh_playlist_online = true;
    int cache_mb = 2048;
    int volume = 90;       // 0..100
    int scrub_seconds = 15;
};

struct NowPlaying {
    int episode_index = 1;
    int total_episodes = 0;
    std::string episode_id;
    std::string display_title;
    std::string artist;
    double position_sec = 0.0;
    int duration_sec = 0;
    bool playing = false;
    bool paused = false;
};

class PodcastPlayer {
public:
    PodcastPlayer() = default;
    ~PodcastPlayer();

    void start(LogFn log, const PlayerConfig& cfg);
    void stop();

    // Called from game tick when the player tunes into or out of the podcast channel.
    void set_active(bool active);
    void set_paused(bool paused);
    void toggle_pause();
    void next_episode();
    void prev_episode();
    void select_episode(size_t zero_based_idx);
    void seek_relative(double delta_sec);
    void seek_to(double position_sec);
    void set_volume(int percent);
    int volume() const { return volume_.load(std::memory_order_relaxed); }

    std::vector<Episode> episodes_snapshot() const;
    // The playlist's own name on YouTube, or the creator's until it is known.
    std::string channel_name() const;
    // Goes up when the episodes or their titles change.
    uint64_t playlist_version() const { return playlist_version_.load(std::memory_order_acquire); }
    NowPlaying now_playing() const;

private:
    void setup_thread();
    void playback_thread();
    void load_state();
    void save_state();
    bool ensure_tools();
    void refresh_playlist_from_youtube();
    bool use_playlist(const std::string& text);
    std::string address_of(const std::string& video_id) const;
    void forget_address(const std::string& video_id);
    void load_addresses();
    size_t find_addresses(const std::vector<std::string>& ids, const std::function<bool()>& cancelled);
    bool stream_episode(const Episode& ep, double start_sec, uint64_t expected_gen);
    std::wstring cached_audio_path(const std::string& video_id) const;
    void cache_episode_background(const std::string& video_id);

    LogFn log_ = nullptr;
    PlayerConfig cfg_{};
    std::wstring tools_dir_;
    std::wstring cache_dir_;
    std::wstring state_file_;
    std::wstring playlist_file_;

    mutable std::mutex mu_;
    std::vector<Episode> episodes_;
    std::string channel_name_ = kArtistName;
    std::atomic<uint64_t> playlist_version_{1};
    size_t current_idx_ = 0;
    double current_pos_sec_ = 0.0;

    std::atomic<bool> quit_{false};
    std::atomic<bool> tools_ready_{false};
    std::atomic<bool> active_{false};
    std::atomic<bool> paused_{false};
    std::atomic<int>  volume_{90};
    std::atomic<uint64_t> gen_{1}; // bumped on episode change or seek

    std::thread setup_thr_;
    std::thread play_thr_;

    mutable std::mutex addr_mu_;
    std::map<std::string, std::string> addresses_; // video id -> where its audio is
};

} // namespace ubpod
