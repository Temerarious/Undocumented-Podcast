#include "podcast_player.hpp"

#include <windows.h>
#include <mmsystem.h>
#include <winhttp.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>

namespace ubpod {
namespace {

constexpr int kSampleRate = 48000;
constexpr int kChannels   = 2;
constexpr int kBytesPerFrame = kChannels * sizeof(int16_t);
constexpr size_t kChunkFrames = 4800; // 100 ms chunks

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

bool file_exists(const std::wstring& p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring quote(const std::wstring& s) {
    return L"\"" + s + L"\"";
}

HANDLE open_nul() {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    const HANDLE h = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    return h == INVALID_HANDLE_VALUE ? nullptr : h;
}

HANDLE spawn_hidden(const std::wstring& cmdline, HANDLE h_in, HANDLE h_out, HANDLE h_err, HANDLE job) {
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = h_in;
    si.hStdOutput = h_out;
    si.hStdError = h_err;

    std::wstring cmd = cmdline;
    PROCESS_INFORMATION pi{};
    const DWORD flags = CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS | (job ? CREATE_SUSPENDED : 0);
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, flags, nullptr, nullptr, &si, &pi)) {
        return nullptr;
    }
    if (job) {
        AssignProcessToJobObject(job, pi.hProcess);
        ResumeThread(pi.hThread);
    }
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

bool download_file(const wchar_t* url, const std::wstring& dest) {
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {};
    wchar_t path[2048] = {};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(url, 0, 0, &uc)) return false;

    HINTERNET ses = WinHttpOpen(L"UndocumentedBehaviorPodcast", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return false;
    HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
    if (!con) { WinHttpCloseHandle(ses); return false; }

    const DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET req = WinHttpOpenRequest(con, L"GET", path, nullptr, WINHTTP_NO_REFERER,
                                       WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    bool ok = false;
    if (req) {
        DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
        WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));
        if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(req, nullptr)) {
            DWORD status = 0, sz = sizeof(status);
            WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
            // How much is coming, so that a connection that drops half way is not taken for the whole file
            unsigned long long want = 0, have = 0;
            wchar_t len[32] = {};
            DWORD len_sz = sizeof(len);
            if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                                    len, &len_sz, WINHTTP_NO_HEADER_INDEX)) {
                want = _wcstoui64(len, nullptr, 10);
            }
            if (status >= 200 && status < 300) {
                const std::wstring tmp = dest + L".part";
                HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (f != INVALID_HANDLE_VALUE) {
                    char buf[65536];
                    DWORD avail = 0;
                    ok = true;
                    for (;;) {
                        if (!WinHttpQueryDataAvailable(req, &avail)) {
                            ok = false;
                            break;
                        }
                        if (avail == 0) break;
                        DWORD got = 0;
                        if (!WinHttpReadData(req, buf, std::min<DWORD>(avail, sizeof(buf)), &got) || got == 0) {
                            ok = false;
                            break;
                        }
                        DWORD written = 0;
                        if (!WriteFile(f, buf, got, &written, nullptr) || written != got) {
                            ok = false;
                            break;
                        }
                        have += got;
                    }
                    if (have == 0 || (want != 0 && have != want)) ok = false;
                    CloseHandle(f);
                    if (ok) {
                        ok = MoveFileExW(tmp.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
                    } else {
                        DeleteFileW(tmp.c_str());
                    }
                }
            }
        }
        WinHttpCloseHandle(req);
    }
    WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return ok;
}

// Text inside a single-quoted PowerShell string
std::wstring ps_text(const std::wstring& s) {
    std::wstring out;
    for (const wchar_t c : s) {
        out += c;
        if (c == L'\'') out += c;
    }
    return out;
}

bool extract_zip_member(const std::wstring& zip_file, const std::wstring& dest, const std::wstring& file_name) {
    // Windows' own zip reader, through PowerShell. The file gets its real name only once it is whole.
    const std::wstring out = ps_text(dest + L"\\" + file_name);
    HANDLE nul = open_nul();
    std::wstring cmd = L"powershell.exe -NoProfile -WindowStyle Hidden -Command \""
                       L"$ErrorActionPreference = 'Stop'; "
                       L"Add-Type -AssemblyName System.IO.Compression.FileSystem; "
                       L"$z = [IO.Compression.ZipFile]::OpenRead('" + ps_text(zip_file) + L"'); "
                       L"try { $e = $z.Entries | Where-Object { $_.Name -eq '" + ps_text(file_name) + L"' } | Select-Object -First 1; "
                       L"[IO.Compression.ZipFileExtensions]::ExtractToFile($e, '" + out + L".part', $true) } "
                       L"finally { $z.Dispose() }; "
                       L"[IO.File]::Delete('" + out + L"'); "
                       L"[IO.File]::Move('" + out + L".part', '" + out + L"')\"";
    HANDLE p = spawn_hidden(cmd, nul, nul, nul, nullptr);
    if (nul) CloseHandle(nul);
    if (!p) return false;
    WaitForSingleObject(p, 180000);
    CloseHandle(p);
    return file_exists(dest + L"\\" + file_name);
}

// Reads a single pipe stream until EOF into a string.
std::string run_capture_stdout(const std::wstring& cmdline, DWORD timeout_ms) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE r_pipe = nullptr, w_pipe = nullptr;
    if (!CreatePipe(&r_pipe, &w_pipe, &sa, 0)) return {};
    SetHandleInformation(r_pipe, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = open_nul();

    HANDLE proc = spawn_hidden(cmdline, nul, w_pipe, nul, nullptr);
    CloseHandle(w_pipe);
    if (nul) CloseHandle(nul);
    if (!proc) {
        CloseHandle(r_pipe);
        return {};
    }

    std::string out;
    char buf[4096];
    DWORD got = 0;
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    while (ReadFile(r_pipe, buf, sizeof(buf), &got, nullptr) && got > 0) {
        out.append(buf, got);
        if (GetTickCount64() > deadline) break;
    }
    CloseHandle(r_pipe);
    WaitForSingleObject(proc, 5000);
    CloseHandle(proc);
    return out;
}

} // namespace

PodcastPlayer::~PodcastPlayer() {
    stop();
}

void PodcastPlayer::start(LogFn log, const PlayerConfig& cfg) {
    log_ = log;
    cfg_ = cfg;
    volume_.store(std::clamp(cfg.volume, 0, 100), std::memory_order_relaxed);

    tools_dir_ = cfg.data_dir + L"\\tools";
    cache_dir_ = cfg.data_dir + L"\\cache";
    state_file_ = cfg.data_dir + L"\\state.ini";
    playlist_file_ = cfg.data_dir + L"\\playlist.tsv";
    CreateDirectoryW(cfg.data_dir.c_str(), nullptr);
    CreateDirectoryW(tools_dir_.c_str(), nullptr);
    CreateDirectoryW(cache_dir_.c_str(), nullptr);

    {
        std::lock_guard<std::mutex> lk(mu_);
        episodes_ = embedded_playlist();
    }
    // The titles from the last sync, for when YouTube cannot be reached.
    {
        std::ifstream in(playlist_file_, std::ios::binary);
        std::stringstream saved;
        if (in && saved << in.rdbuf()) use_playlist(saved.str());
    }
    load_state();

    quit_.store(false, std::memory_order_release);
    setup_thr_ = std::thread(&PodcastPlayer::setup_thread, this);
    play_thr_ = std::thread(&PodcastPlayer::playback_thread, this);
}

void PodcastPlayer::stop() {
    quit_.store(true, std::memory_order_release);
    gen_.fetch_add(1, std::memory_order_acq_rel);
    if (play_thr_.joinable()) play_thr_.join();
    if (setup_thr_.joinable()) setup_thr_.join();
    save_state();
}

void PodcastPlayer::set_active(bool active) {
    const bool prev = active_.exchange(active, std::memory_order_acq_rel);
    if (prev && !active) {
        save_state();
    }
}

void PodcastPlayer::set_paused(bool paused) {
    paused_.store(paused, std::memory_order_release);
}

void PodcastPlayer::toggle_pause() {
    paused_.store(!paused_.load(std::memory_order_relaxed), std::memory_order_release);
}

void PodcastPlayer::next_episode() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (episodes_.empty()) return;
        gen_.fetch_add(1, std::memory_order_acq_rel);
        current_idx_ = (current_idx_ + 1) % episodes_.size();
        current_pos_sec_ = 0.0;
    }
    save_state();
    gen_.fetch_add(1, std::memory_order_acq_rel);
}

void PodcastPlayer::prev_episode() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (episodes_.empty()) return;
        gen_.fetch_add(1, std::memory_order_acq_rel);
        if (current_pos_sec_ > 10.0) {
            current_pos_sec_ = 0.0;
        } else {
            current_idx_ = (current_idx_ == 0) ? (episodes_.size() - 1) : (current_idx_ - 1);
            current_pos_sec_ = 0.0;
        }
    }
    save_state();
    gen_.fetch_add(1, std::memory_order_acq_rel);
}

void PodcastPlayer::select_episode(size_t zero_based_idx) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (episodes_.empty()) return;
        const size_t idx = std::min(zero_based_idx, episodes_.size() - 1);
        if (idx == current_idx_) {
            // Picked again: it goes on where it is. Starting over would also restart its loading.
            paused_.store(false, std::memory_order_release);
            return;
        }
        gen_.fetch_add(1, std::memory_order_acq_rel); // the old one stops counting from here on
        current_idx_ = idx;
        current_pos_sec_ = 0.0;
    }
    paused_.store(false, std::memory_order_release);
    save_state();
    gen_.fetch_add(1, std::memory_order_acq_rel);
}

std::vector<Episode> PodcastPlayer::episodes_snapshot() const {
    std::lock_guard<std::mutex> lk(mu_);
    return episodes_;
}

void PodcastPlayer::seek_relative(double delta_sec) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (episodes_.empty()) return;
        gen_.fetch_add(1, std::memory_order_acq_rel);
        double next_pos = current_pos_sec_ + delta_sec;
        if (next_pos < 0.0) next_pos = 0.0;
        const int dur = episodes_[current_idx_].duration_sec;
        if (dur > 0 && next_pos >= dur - 2.0) {
            current_idx_ = (current_idx_ + 1) % episodes_.size();
            current_pos_sec_ = 0.0;
        } else {
            current_pos_sec_ = next_pos;
        }
    }
    save_state();
    gen_.fetch_add(1, std::memory_order_acq_rel);
}

void PodcastPlayer::seek_to(double position_sec) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (episodes_.empty()) return;
        gen_.fetch_add(1, std::memory_order_acq_rel);
        const int dur = episodes_[current_idx_].duration_sec;
        current_pos_sec_ = std::max(0.0, dur > 0 ? std::min(position_sec, dur - 2.0) : position_sec);
    }
    save_state();
    gen_.fetch_add(1, std::memory_order_acq_rel);
}

void PodcastPlayer::set_volume(int percent) {
    volume_.store(std::clamp(percent, 0, 100), std::memory_order_relaxed);
}

NowPlaying PodcastPlayer::now_playing() const {
    std::lock_guard<std::mutex> lk(mu_);
    NowPlaying np{};
    np.artist = kArtistName;
    np.total_episodes = static_cast<int>(episodes_.size());
    np.playing = active_.load(std::memory_order_relaxed);
    np.paused = paused_.load(std::memory_order_relaxed);
    if (!episodes_.empty() && current_idx_ < episodes_.size()) {
        const auto& ep = episodes_[current_idx_];
        np.episode_index = ep.index;
        np.episode_id = ep.id;
        np.display_title = episode_display_title(ep);
        np.duration_sec = ep.duration_sec;
        np.position_sec = current_pos_sec_;
    } else {
        np.display_title = channel_name_;
    }
    return np;
}

void PodcastPlayer::load_state() {
    std::ifstream in(state_file_);
    if (!in) return;
    std::string line;
    int saved_idx = 0;
    double saved_pos = 0.0;
    while (std::getline(in, line)) {
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq);
        const std::string v = line.substr(eq + 1);
        if (k == "episode_index") saved_idx = std::atoi(v.c_str());
        else if (k == "position_sec") saved_pos = std::atof(v.c_str());
    }
    std::lock_guard<std::mutex> lk(mu_);
    if (saved_idx >= 1 && static_cast<size_t>(saved_idx) <= episodes_.size()) {
        current_idx_ = static_cast<size_t>(saved_idx - 1);
        current_pos_sec_ = std::max(0.0, saved_pos);
    }
}

void PodcastPlayer::save_state() {
    int idx = 1;
    double pos = 0.0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (current_idx_ < episodes_.size()) {
            idx = episodes_[current_idx_].index;
            pos = current_pos_sec_;
        }
    }
    std::ofstream out(state_file_, std::ios::trunc);
    if (!out) return;
    out << "episode_index=" << idx << "\n";
    out << "position_sec=" << static_cast<int>(pos) << "\n";
}

bool PodcastPlayer::ensure_tools() {
    const std::wstring ytdlp  = tools_dir_ + L"\\yt-dlp.exe";
    const std::wstring ffmpeg = tools_dir_ + L"\\ffmpeg.exe";
    const std::wstring deno   = tools_dir_ + L"\\deno.exe";

    if (file_exists(ytdlp) && file_exists(ffmpeg) && (file_exists(deno) || !cfg_.auto_download_tools)) {
        tools_ready_.store(true, std::memory_order_release);
        return true;
    }
    if (!cfg_.auto_download_tools) {
        if (log_) log_("podcast: tools missing in tools\\ and auto_download_tools=0");
        return false;
    }

    if (!file_exists(ytdlp)) {
        if (log_) log_("podcast: downloading yt-dlp.exe...");
        download_file(L"https://github.com/yt-dlp/yt-dlp/releases/latest/download/yt-dlp.exe", ytdlp);
    }
    if (!file_exists(deno)) {
        if (log_) log_("podcast: downloading deno.exe...");
        const std::wstring zip = tools_dir_ + L"\\deno.zip";
        if (download_file(L"https://github.com/denoland/deno/releases/latest/download/deno-x86_64-pc-windows-msvc.zip", zip)) {
            extract_zip_member(zip, tools_dir_, L"deno.exe");
            DeleteFileW(zip.c_str());
        }
    }
    if (!file_exists(ffmpeg)) {
        if (log_) log_("podcast: downloading ffmpeg.exe...");
        const std::wstring zip = tools_dir_ + L"\\ffmpeg.zip";
        if (download_file(L"https://github.com/yt-dlp/FFmpeg-Builds/releases/download/latest/ffmpeg-master-latest-win64-gpl.zip", zip)) {
            extract_zip_member(zip, tools_dir_, L"ffmpeg.exe");
            DeleteFileW(zip.c_str());
        }
    }

    const bool ready = file_exists(ytdlp) && file_exists(ffmpeg);
    tools_ready_.store(ready, std::memory_order_release);
    if (log_) log_("podcast: playback tools %s", ready ? "ready" : "incomplete (check internet or tools\\ folder)");
    return ready;
}

void PodcastPlayer::refresh_playlist_from_youtube() {
    if (!cfg_.refresh_playlist_online || !tools_ready_.load(std::memory_order_acquire)) return;
    const std::wstring ytdlp = tools_dir_ + L"\\yt-dlp.exe";
    // One line per video, in exact playlist order
    const std::wstring cmd = quote(ytdlp) +
                             L" --flat-playlist --no-warnings --ignore-errors --encoding utf-8 "
                             L"--print \"" + std::wstring(kPlaylistFormat) + L"\" " +
                             quote(widen(kPlaylistUrl));
    const std::string out = run_capture_stdout(cmd, 45000);
    if (out.empty()) return;

    if (!use_playlist(out)) return;
    if (log_) log_("podcast: synced %zu episodes in release order from YouTube playlist %s", episodes_snapshot().size(), kPlaylistId);
    std::ofstream(playlist_file_, std::ios::trunc | std::ios::binary) << out;
}

// Takes the episodes and names from yt-dlp's list, keeping the current episode.
bool PodcastPlayer::use_playlist(const std::string& text) {
    std::string channel;
    std::vector<Episode> fresh = parse_playlist(text, channel);
    if (fresh.size() < 10) return false;
    std::lock_guard<std::mutex> lk(mu_);
    const std::string cur_id = (current_idx_ < episodes_.size()) ? episodes_[current_idx_].id : "";
    episodes_ = std::move(fresh);
    if (!channel.empty()) channel_name_ = channel;
    for (size_t i = 0; !cur_id.empty() && i < episodes_.size(); ++i) {
        if (episodes_[i].id == cur_id) {
            current_idx_ = i;
            break;
        }
    }
    if (current_idx_ >= episodes_.size()) current_idx_ = 0;
    playlist_version_.fetch_add(1, std::memory_order_acq_rel);
    return true;
}

std::string PodcastPlayer::channel_name() const {
    std::lock_guard<std::mutex> lk(mu_);
    return channel_name_;
}

void PodcastPlayer::setup_thread() {
    if (ensure_tools() && !quit_.load(std::memory_order_acquire)) {
        refresh_playlist_from_youtube();
        load_addresses();
        // The current episode first, then the rest in order: a pick then starts at once.
        std::vector<std::string> ids;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (size_t i = 0; i < episodes_.size(); ++i) {
                ids.push_back(episodes_[(current_idx_ + i) % episodes_.size()].id);
            }
        }
        ids.erase(std::remove_if(ids.begin(), ids.end(), [&](const std::string& id) { return !address_of(id).empty(); }), ids.end());
        const size_t want = ids.size();
        const size_t got = find_addresses(ids, [this] { return quit_.load(std::memory_order_acquire); });
        if (log_ && want) log_("podcast: %zu of %zu episodes are ready to start at once", got, want);
    }
}

// Where an episode's audio is, or "" when that is not known or about to run out (they last some hours).
std::string PodcastPlayer::address_of(const std::string& video_id) const {
    std::lock_guard<std::mutex> lk(addr_mu_);
    const auto it = addresses_.find(video_id);
    if (it == addresses_.end()) return {};
    const size_t p = it->second.find("expire=");
    const long long until = p == std::string::npos ? 0 : std::atoll(it->second.c_str() + p + 7);
    return until > static_cast<long long>(std::time(nullptr)) + 1800 ? it->second : std::string{};
}

void PodcastPlayer::forget_address(const std::string& video_id) {
    std::lock_guard<std::mutex> lk(addr_mu_);
    addresses_.erase(video_id);
}

void PodcastPlayer::load_addresses() {
    std::ifstream in(cache_dir_ + L"\\addresses.tsv", std::ios::binary);
    std::string line;
    std::lock_guard<std::mutex> lk(addr_mu_);
    while (std::getline(in, line)) {
        const size_t tab = line.find('\t');
        if (tab != std::string::npos) addresses_[line.substr(0, tab)] = line.substr(tab + 1);
    }
}

// Asks yt-dlp where these episodes' audio is, keeping each answer as it comes. Returns how many came.
size_t PodcastPlayer::find_addresses(const std::vector<std::string>& ids, const std::function<bool()>& cancelled) {
    if (ids.empty()) return 0;
    std::wstring cmd = quote(tools_dir_ + L"\\yt-dlp.exe") +
                       L" --no-warnings --ignore-errors -f \"bestaudio[ext=m4a]/bestaudio/best\" --print \"%(id)s\t%(url)s\"";
    for (const std::string& id : ids) cmd += L" " + quote(widen(episode_watch_url(id)));

    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info));
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE r = nullptr, w = nullptr;
    if (!CreatePipe(&r, &w, &sa, 0)) {
        if (job) CloseHandle(job);
        return 0;
    }
    SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = open_nul();
    HANDLE proc = spawn_hidden(cmd, nul, w, nul, job);
    CloseHandle(w);
    if (nul) CloseHandle(nul);

    size_t found = 0;
    std::string text;
    while (proc && !cancelled()) {
        DWORD avail = 0;
        if (!PeekNamedPipe(r, nullptr, 0, nullptr, &avail, nullptr)) break; // it is done
        if (!avail) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }
        char buf[4096];
        DWORD got = 0;
        if (!ReadFile(r, buf, std::min<DWORD>(avail, sizeof(buf)), &got, nullptr) || !got) break;
        text.append(buf, got);
        for (size_t nl; (nl = text.find('\n')) != std::string::npos; text.erase(0, nl + 1)) {
            std::string line = text.substr(0, nl);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const size_t tab = line.find('\t');
            if (tab == std::string::npos || line.compare(tab + 1, 8, "https://") != 0) continue;
            std::lock_guard<std::mutex> lk(addr_mu_);
            addresses_[line.substr(0, tab)] = line.substr(tab + 1);
            ++found;
        }
    }
    CloseHandle(r);
    if (proc) CloseHandle(proc);
    if (job) CloseHandle(job); // ends yt-dlp when this was cancelled
    if (found) {
        std::lock_guard<std::mutex> lk(addr_mu_);
        std::ofstream out(cache_dir_ + L"\\addresses.tsv", std::ios::trunc | std::ios::binary);
        for (const auto& [id, url] : addresses_) out << id << '\t' << url << '\n';
    }
    return found;
}

std::wstring PodcastPlayer::cached_audio_path(const std::string& video_id) const {
    return cache_dir_ + L"\\" + widen(video_id) + L".m4a";
}

bool PodcastPlayer::stream_episode(const Episode& ep, double start_sec, uint64_t expected_gen) {
    const std::wstring ytdlp  = tools_dir_ + L"\\yt-dlp.exe";
    const std::wstring ffmpeg = tools_dir_ + L"\\ffmpeg.exe";
    if (!file_exists(ffmpeg)) return false;
    const ULONGLONG asked_at = GetTickCount64();

    const std::wstring cached = cached_audio_path(ep.id);
    const bool use_cache = file_exists(cached);

    std::string address;
    if (!use_cache) {
        address = address_of(ep.id);
        if (address.empty()) {
            find_addresses({ep.id}, [&] {
                return quit_.load(std::memory_order_acquire) || gen_.load(std::memory_order_acquire) != expected_gen;
            });
            if (quit_.load(std::memory_order_acquire) || gen_.load(std::memory_order_acquire) != expected_gen) return false;
            address = address_of(ep.id);
        }
    }

    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info));
    }

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE pcm_r = nullptr, pcm_w = nullptr;
    if (!CreatePipe(&pcm_r, &pcm_w, &sa, 1 << 18)) {
        if (job) CloseHandle(job);
        return false;
    }
    SetHandleInformation(pcm_r, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = open_nul();

    HANDLE ytdlp_proc = nullptr;
    HANDLE ffmpeg_proc = nullptr;

    wchar_t ss_buf[64];
    std::swprintf(ss_buf, 64, L"%.2f", std::max(0.0, start_sec));

    if (use_cache) {
        const std::wstring cmd = quote(ffmpeg) + L" -nostdin -loglevel error -ss " + ss_buf +
                                 L" -i " + quote(cached) +
                                 L" -f s16le -acodec pcm_s16le -ac 2 -ar 48000 pipe:1";
        ffmpeg_proc = spawn_hidden(cmd, nul, pcm_w, nul, job);
    } else if (!address.empty()) {
        const std::wstring cmd = quote(ffmpeg) + L" -nostdin -loglevel error -reconnect 1 -reconnect_streamed 1 -reconnect_delay_max 5 -ss " +
                                 ss_buf + L" -i " + quote(widen(address)) +
                                 L" -f s16le -acodec pcm_s16le -ac 2 -ar 48000 pipe:1";
        ffmpeg_proc = spawn_hidden(cmd, nul, pcm_w, nul, job);
    } else if (file_exists(ytdlp)) {
        HANDLE mid_r = nullptr, mid_w = nullptr;
        if (CreatePipe(&mid_r, &mid_w, &sa, 1 << 18)) {
            const std::wstring yt_cmd = quote(ytdlp) +
                                        L" --no-warnings -f \"bestaudio[ext=m4a]/bestaudio/best\" -o - " +
                                        quote(widen(episode_watch_url(ep.id)));
            const std::wstring ff_cmd = quote(ffmpeg) + L" -nostdin -loglevel error -ss " + ss_buf +
                                        L" -i pipe:0 -f s16le -acodec pcm_s16le -ac 2 -ar 48000 pipe:1";
            ytdlp_proc = spawn_hidden(yt_cmd, nul, mid_w, nul, job);
            ffmpeg_proc = spawn_hidden(ff_cmd, mid_r, pcm_w, nul, job);
            CloseHandle(mid_r);
            CloseHandle(mid_w);
        }
    }

    CloseHandle(pcm_w);
    if (nul) CloseHandle(nul);
    if (!ffmpeg_proc) {
        CloseHandle(pcm_r);
        if (ytdlp_proc) CloseHandle(ytdlp_proc);
        if (job) CloseHandle(job);
        return false;
    }

    WAVEFORMATEX wfx{};
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = kChannels;
    wfx.nSamplesPerSec = kSampleRate;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = kBytesPerFrame;
    wfx.nAvgBytesPerSec = kSampleRate * kBytesPerFrame;

    HWAVEOUT wo = nullptr;
    if (waveOutOpen(&wo, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
        CloseHandle(pcm_r);
        if (ffmpeg_proc) CloseHandle(ffmpeg_proc);
        if (ytdlp_proc) CloseHandle(ytdlp_proc);
        if (job) CloseHandle(job);
        return false;
    }

    constexpr int kBufs = 4;
    std::vector<int16_t> bufs[kBufs];
    WAVEHDR hdrs[kBufs]{};
    for (int i = 0; i < kBufs; ++i) {
        bufs[i].resize(kChunkFrames * kChannels);
        hdrs[i].lpData = reinterpret_cast<LPSTR>(bufs[i].data());
        hdrs[i].dwBufferLength = static_cast<DWORD>(bufs[i].size() * sizeof(int16_t));
        waveOutPrepareHeader(wo, &hdrs[i], sizeof(WAVEHDR));
    }

    int cur_buf = 0;
    bool finished_naturally = false;
    bool heard = false;
    double played_sec = start_sec;

    while (!quit_.load(std::memory_order_acquire) &&
           gen_.load(std::memory_order_acquire) == expected_gen) {
        if (!active_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire)) {
            waveOutPause(wo);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        waveOutRestart(wo);

        WAVEHDR& h = hdrs[cur_buf];
        while ((h.dwFlags & WHDR_INQUEUE) &&
               !quit_.load(std::memory_order_acquire) &&
               gen_.load(std::memory_order_acquire) == expected_gen) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        if (quit_.load(std::memory_order_acquire) || gen_.load(std::memory_order_acquire) != expected_gen) {
            break;
        }

        const DWORD want = static_cast<DWORD>(bufs[cur_buf].size() * sizeof(int16_t));
        DWORD total_got = 0;
        auto* dst = reinterpret_cast<uint8_t*>(bufs[cur_buf].data());
        while (total_got < want) {
            DWORD got = 0;
            if (!ReadFile(pcm_r, dst + total_got, want - total_got, &got, nullptr) || got == 0) {
                break;
            }
            total_got += got;
        }
        if (total_got == 0) {
            finished_naturally = heard;
            if (!heard) {
                forget_address(ep.id);
                if (log_) log_("podcast: Ep. %d gave no audio, trying again", ep.index);
                std::this_thread::sleep_for(std::chrono::seconds(2));
            }
            break;
        }
        if (!heard && log_) log_("podcast: Ep. %d is heard after %.1f s", ep.index, (GetTickCount64() - asked_at) / 1000.0);
        heard = true;

        // Apply software volume scaling
        const float gain = static_cast<float>(volume_.load(std::memory_order_relaxed)) / 100.0f;
        const size_t samples = total_got / sizeof(int16_t);
        for (size_t i = 0; i < samples; ++i) {
            const float s = static_cast<float>(bufs[cur_buf][i]) * gain;
            bufs[cur_buf][i] = static_cast<int16_t>(std::clamp(s, -32768.0f, 32767.0f));
        }

        h.dwBufferLength = total_got;
        waveOutWrite(wo, &h, sizeof(WAVEHDR));
        cur_buf = (cur_buf + 1) % kBufs;

        played_sec += static_cast<double>(total_got) / static_cast<double>(kSampleRate * kBytesPerFrame);
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (gen_.load(std::memory_order_acquire) == expected_gen) current_pos_sec_ = played_sec;
        }
    }

    waveOutReset(wo);
    for (int i = 0; i < kBufs; ++i) {
        waveOutUnprepareHeader(wo, &hdrs[i], sizeof(WAVEHDR));
    }
    waveOutClose(wo);

    CloseHandle(pcm_r);
    if (ffmpeg_proc) CloseHandle(ffmpeg_proc);
    if (ytdlp_proc) CloseHandle(ytdlp_proc);
    if (job) CloseHandle(job); // kills yt-dlp + ffmpeg cleanly
    return finished_naturally;
}

void PodcastPlayer::playback_thread() {
    while (!quit_.load(std::memory_order_acquire)) {
        if (!active_.load(std::memory_order_acquire) || !tools_ready_.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }

        Episode ep{};
        double start_sec = 0.0;
        uint64_t g = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (episodes_.empty()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            if (current_idx_ >= episodes_.size()) current_idx_ = 0;
            ep = episodes_[current_idx_];
            start_sec = current_pos_sec_;
            g = gen_.load(std::memory_order_acquire);
        }

        if (log_) log_("podcast: playing Ep. %d - %s (from %.0fs)", ep.index, ep.title.c_str(), start_sec);
        const bool finished = stream_episode(ep, start_sec, g);
        if (finished && !quit_.load(std::memory_order_acquire) && gen_.load(std::memory_order_acquire) == g) {
            // Advance strictly in chronological release order
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (!episodes_.empty()) {
                    current_idx_ = (current_idx_ + 1) % episodes_.size();
                    current_pos_sec_ = 0.0;
                }
            }
            save_state();
        } else if (!quit_.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
    }
}

} // namespace ubpod
