<p align="center">
  <img src="logo.png" alt="Undocumented Podcast logo" width="320">
</p>

# Undocumented Behavior — In-Game Podcast Mod

Listen to **[Undocumented Behavior](https://www.youtube.com/@UndocumentedBehavior)**'s podcast series inside a newer title: the mod adds it to the **On Demand** podcast menu, with every episode in release order, and streams it from YouTube. No base files are changed.

> **Made with permission from Undocumented Behavior.** The podcast, its episodes, their titles and the channel art are his work and belong to him.
>
> **Support the creator:** [subscribe on YouTube](https://www.youtube.com/@UndocumentedBehavior) and watch the [full series playlist](https://www.youtube.com/playlist?list=PLbS_hEVlntvw).

You need your own copy of the base title. This repository contains none of its files, and no audio or video from the podcast.

## What it does

- **On Demand menu:** adds one podcast next to the built-in ones, in memory only.
- **Every episode, in order:** the series name and episode titles are read from YouTube and shown exactly as the creator wrote them. New episodes appear by themselves.
- **Creator's channel art:** shown as the podcast's picture.
- **Streaming and resume:** plays the audio from YouTube and remembers your episode and position.
- **Two loaders:** works with VISE (ABI 1.1 or newer) and ViceHook.

**Status: v1.4.4**, for title build 1.0.2.1. The podcast is in the game's own On Demand menu, and an episode starts within a second once its address is known (looked up in the background after the game starts).

## Installation

You need Windows x64, an internet connection, and the VISE or ViceHook mod loader already working.

1. Download this repository: **Code → Download ZIP** at the top of the page, then unpack it.
2. Open `package/plugins`. It holds the finished plugin and its folder.
3. Copy both into your loader's plugin folder (`plugins` for VISE, `mods` for ViceHook), so you have:

   ```text
   plugins/
     undocumented-behavior-podcast.asi
     undocumented-behavior-podcast/
       podcast.ini
       channel_art.png
   ```

4. Start the title.

## First start

The mod downloads three helper programs into `undocumented-behavior-podcast/tools`: `yt-dlp`, `deno` and `ffmpeg`. They take about 300 MB, and playback begins to work once they are there. Until the playlist has been read for the first time, episodes show only their numbers ("Ep. 1").

To supply them yourself, put `yt-dlp.exe`, `deno.exe` and `ffmpeg.exe` in that folder and set `auto_download_tools=0` in `podcast.ini`.

Then open the **On Demand** podcast menu, choose **Undocumented Behavior**'s series and pick an episode.

## Controls while it plays

| Action | Keyboard | Controller |
| --- | --- | --- |
| Play / pause | `Pause` | — |
| Next episode | `End` | the game's menu |
| Restart / previous episode | `Home` | the game's menu |
| Forward 15 s | `O` | — |
| Back 15 s | `U` | — |
| Volume up / down | `=` / `-` | — |

## Settings

In `undocumented-behavior-podcast/podcast.ini`:

| Setting | Default | Meaning |
| --- | --- | --- |
| `volume` | `90` | Volume, 0 to 100 |
| `scrub_seconds` | `15` | How far `O` and `U` jump |
| `cache_mb` | `2048` | Reserved for an audio cache; does nothing yet |
| `auto_download_tools` | `1` | Download the helper programs on first start |
| `refresh_playlist_online` | `1` | Look for new episodes at every start |
| `mute_game_radio` | `1` | Silence the vehicle's own radio while the podcast plays |

## If something is wrong

- **Nothing plays, or only episode numbers show:** check that you are online and that `tools` holds the three programs. A download that failed is tried again at the next start.
- **The podcast is not in the menu:** check that the `.asi` is in the right folder and that your loader reports it as loaded.
- `undocumented-behavior-podcast/podcast.log` records what the mod did.

To update, copy the new `.asi` over the old one; your settings and position are kept.

To uninstall, delete the `.asi` and the `undocumented-behavior-podcast` folder.

## Building from source

You need Visual Studio 2022 or newer with the C++ desktop workload, and CMake 3.20 or newer.

```powershell
cmake -S . -B build
cmake --build build --config Release
.\build\Release\podcast_mod_test.exe
```

The plugin is written to `build\out\Release\undocumented-behavior-podcast.asi`.

## Credits

- **Podcast, episodes, titles and channel art:** [Undocumented Behavior](https://www.youtube.com/@UndocumentedBehavior), used with his permission. All rights to them stay with him; the mod's license does not cover them.
- **Channel art code:** based on `custom_logo.cpp` from the custom radio station mod by [kunaiss](https://github.com/kunaiss) (GPL-3.0).
- **[MinHook](https://github.com/TsudaKageyu/minhook):** Tsuda Kageyu ([license](https://github.com/Temerarious/Undocumented-Podcast/blob/main/third_party/minhook/LICENSE.txt)).
- **VISE SDK headers:** letilav0, MIT ([license](https://github.com/Temerarious/Undocumented-Podcast/blob/main/third_party/vise/LICENSE)). Only the headers used here are included, with some comments reworded.
- **Downloaded at first start, not included:** [yt-dlp](https://github.com/yt-dlp/yt-dlp), [Deno](https://github.com/denoland/deno), [FFmpeg](https://ffmpeg.org/).

The mod's code is licensed under the [GNU General Public License v3.0](LICENSE). This is a fan project, not affiliated with or endorsed by the makers of the base title.
