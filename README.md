<p align="center">
  <img src="resources/img/app_logo.jpg" width="220" alt="SwitchIPTV logo">
</p>

<h1 align="center">SwitchIPTV</h1>

<p align="center">
  A controller-first IPTV player for Nintendo Switch with a clean, TV-friendly interface.
</p>

SwitchIPTV makes it easy to browse and watch Live TV, Movies (VOD), and Series from your own M3U/M3U8 playlist or Xtream Codes account in handheld mode or on a docked TV.

> SwitchIPTV does not provide channels, playlists, subscriptions, or copyrighted content. Use only streams that you are authorized to access.

## What's new in 0.3.0

- Added full **Xtream Codes** account support: Live TV, Movies (VOD), and Series with seasons and episodes.
- Added in-app guided **Xtream** account setup (Server URL, Username, Password) and automatic XMLTV EPG detection (`xmltv.php`).
- Added asynchronous library loading so large playlists and Xtream catalogs do not freeze the UI.
- Added VOD playback seeking (`-15s/+15s`, `-60s/+60s`) with progress bar and elapsed/total duration.
- Rendered subtitles, playback status/error banners, and working aspect-ratio modes (`Auto`, `16:9`, `4:3`, `Fill`) in the Borealis player.
- Improved playback sync after pause/resume, thread-safe HTTP client initialization, O(1) EPG lookups, and logo caching.

## Screenshots

<p align="center">
  <img src="screenshots/2026101819593100_s.jpg" width="49%" alt="SwitchIPTV channel library">
  <img src="screenshots/2026101820010000_s.jpg" width="49%" alt="SwitchIPTV channel logos and categories">
</p>

## Features

- **Xtream Codes accounts** with Live TV, Movies (VOD), and Series (seasons & episodes)
- Remote and local M3U/M3U8 playlists (including multi-source setups)
- Live TV, Movies, Series, Categories, and unified Favorites
- Case-insensitive search and A-Z / Z-A sorting
- Channel logos and movie/series posters with in-memory caching
- XMLTV programme guide support, including compressed `.xml.gz` guides and automatic Xtream EPG
- Current and next programme information
- Full-screen video playback with stereo audio
- VOD seeking (`±15s` / `±60s`) and progress bar for Movies and Series episodes
- Fast channel / episode switching without leaving the player
- Multiple audio-track and subtitle selection with on-screen subtitle rendering
- Auto, 16:9, 4:3, and Fill aspect modes
- Nintendo Switch software keyboard support
- Controller and touch-screen navigation
- Responsive handheld and docked-TV layouts
- Persistent playlist, Xtream account, EPG, and favorite settings

## Installation

1. Download `SwitchIPTV.nro` from the latest release.
2. Create `/switch/SwitchIPTV/` on the SD card.
3. Copy `SwitchIPTV.nro` into that directory.
4. Start SwitchIPTV from the Homebrew Menu.
5. Select **Xtream** or **M3U** (or press **X**) to configure your source.

The final layout should be:

```text
/switch/SwitchIPTV/SwitchIPTV.nro
```

## Playlist, Xtream Codes, and EPG setup

### Xtream Codes account

Select **Xtream** (or press **X** and choose **Xtream Account**), then enter:

1. Server URL (for example `http://provider.example:8080`, or paste a full `xtream://host:port/user/pass`, `get.php?...`, or `player_api.php?...` URL)
2. Username
3. Password

SwitchIPTV automatically loads Live TV, Movies, Series (with seasons and episodes), category names, and the server's XMLTV guide (`xmltv.php`) unless you specify a custom EPG URL.

### M3U / M3U8 playlist

Select **M3U** (or press **X** and choose **M3U Playlist**) and enter an HTTP(S) URL or a local `sdmc:/` path:

```text
https://provider.example/channels.m3u
sdmc:/playlists/channels.m3u
```

### Manual configuration (`settings.ini`)

Advanced users may create `/switch/SwitchIPTV/config/settings.ini`:

```ini
# M3U mode
playlist_source=https://provider.example/channels.m3u
playlist_name=My IPTV
epg_source=https://provider.example/guide.xml.gz
hidden_groups=Adult,Radio

# Or Xtream Codes mode
xtream_server=http://provider.example:8080
xtream_username=your_username
xtream_password=your_password
```

Do not publish playlist URLs or configuration files containing account credentials.

## Controls

### Library browser

| Control | Action |
| --- | --- |
| D-pad / Left Stick | Navigate the interface |
| A | Play channel/movie or open series episodes |
| B | Go back |
| X | Choose source (Xtream Account or M3U Playlist) |
| Y | Add or remove a favorite |
| Minus | Search current section |
| + | Refresh library |
| L / R | Change category (or change season inside a series) |

### Player

| Control | Action |
| --- | --- |
| A | Pause or resume |
| B | Return to the browser |
| D-pad Up / Down | Previous or next channel / episode |
| L / R | Previous or next channel / episode |
| D-pad Left / Right | Seek `-15s` / `+15s` (VOD) · Cycle aspect ratio on Right (Live TV) |
| ZL / ZR | Seek `-60s` / `+60s` (VOD) |
| Minus | Change aspect ratio (`Auto`, `16:9`, `4:3`, `Fill`) |
| X | Change audio track |
| Y | Change subtitle track |
| + | Show playback controls |

Playback controls disappear automatically after a few seconds.

## Building from source

### Requirements

- devkitPro with devkitA64 and libnx
- Switch portlibs for SDL2, FFmpeg, curl, mbedTLS, zlib, bzip2, FreeType, HarfBuzz, and libpng
- CMake and a Make-compatible build tool
- Git submodules

Initialize dependencies:

```sh
git submodule update --init --recursive
```

Configure and build the Borealis frontend:

```sh
cmake -G "Unix Makefiles" -B cmake-build-switch \
  -DPLATFORM_SWITCH=ON \
  -DUSE_SDL2=ON \
  -DBRLS_UNITY_BUILD=OFF \
  -DCMAKE_DEPENDS_USE_COMPILER=OFF
cmake --build cmake-build-switch --target SwitchIPTV.nro -j 2
```

The resulting file is `cmake-build-switch/SwitchIPTV.nro`.

### Running host tests

On macOS / Linux:

```sh
./scripts/test-host.sh
```

On Windows (PowerShell):

```powershell
.\scripts\test-host.ps1
```

## Privacy

SwitchIPTV stores its settings and favorites locally on the SD card. Playlist, Xtream API, guide, logo, and stream requests are sent directly to the URLs configured by the user.

## Credits

SwitchIPTV is built with [Borealis](https://github.com/xfangfang/borealis), SDL2, FFmpeg, and libnx.
