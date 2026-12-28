# Bloodify

A Spotify player for macOS and Linux. It plays your Spotify library and your local music folders, and turns into a full-window visualizer.

It is written in [Blood](https://blood-lang.org), including the Spotify connection and the Ogg Vorbis decoder. The platform layers are C and Objective-C on macOS (Core Audio, Keychain, Metal, AppKit) and C on Linux (PulseAudio/PipeWire, FFmpeg, libcurl, Wayland/X11 + Vulkan via `wgpu-native`).

![Home](docs/home.jpg)

> **Unofficial.** Bloodify is not made by, for or with Spotify. It talks to Spotify the way its own apps do, not through a public interface for players. That may break Spotify's terms, it can stop working any day, and what Spotify does with an account that uses it is up to them. Use it at your own risk.

## What you need

- **macOS:** Apple silicon Mac (M1 or later; Intel Macs are not supported) running macOS 15 or later (tested on macOS 27).
- **Linux:** x86-64 with glibc 2.27+, Wayland or X11, a Vulkan-capable GPU, PipeWire or PulseAudio, FFmpeg, and `libcurl` (built from source).
- Spotify Premium for Spotify's songs. Local music folders play without an account.

### Some accounts cannot play

Spotify is closing the way Bloodify gets songs, account by account. Every player built on librespot has [the same problem](https://github.com/librespot-org/librespot/issues/1649). On an account it has reached, you can sign in and see your library, but Spotify's songs don't play, even with Premium. It isn't a ban, and Spotify's own apps keep working.

Bloodify finds out as you sign in, says so, and offers another way: **Settings › Spotify's player**. Songs then play through [Spotify Soloist](https://developer.spotify.com/documentation/soloist), Spotify's own small player, beside Bloodify. You set it up once:

1. Make a free key on [Spotify's page](https://developer.spotify.com/dashboard/soloist) and copy it. Bloodify takes it from the clipboard as you come back, or you paste it. It stays in your Keychain (macOS) or local vault (Linux).
2. Bloodify downloads Soloist from Spotify.
3. Choose "Bloodify" once among the devices in Spotify's app, on the same network.
4. On macOS, allow System Audio Recording if you want the visualizers and the equalizer. Only Soloist is heard, and nothing is recorded.

It needs Premium, takes some more memory, and Spotify may refuse single accounts there too.

## Install

### macOS

1. Download [`Bloodify-0.2.1-arm64.dmg`](https://github.com/awesamarth/bloodify/releases/latest), open it and drag Bloodify to Applications. (There is a zip too.)
2. Open it. macOS says that it could not verify the app: it is not notarized by Apple. Click **Done**.
3. Open **System Settings › Privacy & Security**, scroll down to Security, and click **Open Anyway** next to Bloodify. Confirm with your password or Touch ID.
4. Open Bloodify again and click **Sign in with Spotify**. The sign-in happens in your browser, on Spotify's own page.

From then on it opens like any other app. After an update, macOS will ask for step 3 again, and once whether Bloodify may use its entry in your Keychain. Choose **Always Allow**.

To check the download: `shasum -a 256 -c Bloodify-0.2.1-arm64.dmg.sha256`

### Linux

Linux currently builds from source; see [Build it](#build-it) below.

## What it does

![A playlist](docs/playlist.jpg)

- Your playlists and folders, Liked Songs, albums, artists and podcasts; Made for you
- Search from every page
- Make, rename, reorder and delete playlists; add and remove songs; drag and drop; undo with ⌘Z
- Sort a list by its column titles, and find in it
- A queue you can reorder, shuffle, repeat, song radio
- Lyrics that follow the song, when Spotify has them; scroll through them, click a line to go there
- A ten-band equalizer with presets
- Songs from local folders: MP3, AAC, ALAC, FLAC, WAV, AIFF
- Media keys and Now Playing in Control Center *(macOS)*
- Five visuals that follow the music, and your own: each is one small text file. They contain fast, flashing light *(macOS; Vulkan port pending on Linux)*

It does not control or play on other devices, and it has no offline downloads. Songs you heard are kept on the disk as Spotify sent them, at most 500 MB, but playing them still needs a connection.

### Linux port status

- **Working:** Spotify authentication & streaming (`librespot` over `libcurl` + RFC 6455 WebSocket), Ogg Vorbis decoding, local file decoding & resampling (FFmpeg), audio output & equalizer (PulseAudio/PipeWire), Soloist process runner (PTY), native Wayland/X11 + Vulkan UI (`pkg/ui`), XDG storage, clipboard (`wl-copy`/`xclip`/`xsel`), folder picker (`zenity`/`kdialog`), and `xdg-open` integration.
- **Not yet implemented on Linux:** GPU visualizer (`visuals.metal` Vulkan port), MPRIS2 media keys / Now Playing, and PipeWire process audio capture tap for Soloist.

![The visualizer](docs/visualizer.jpg)

![Lyrics](docs/lyrics.jpg)

The library in these pictures is made up.

## Keys

| | |
| --- | --- |
| Space | play and pause |
| ⌘ ← ⌘ → | the song before, the next song |
| ← → | 5 seconds back, 5 on |
| ⌘ ↑ ⌘ ↓ | louder, quieter |
| ⌘ K | every command, every playlist |
| ⌘ L or / | search |
| ⌘ F | find in this list |
| V | the visualizer, and back |
| L Q E P | lyrics, queue, equalizer, now playing |
| S R M | shuffle, repeat, mute |
| A | add the song to a playlist |
| ⌘ N | new playlist |
| ⌘ [ ⌘ ] | back, forward; the side buttons of a mouse too |
| ⌘ Z ⇧ ⌘ Z | undo, redo |
| ⌘ 1 ⌘ 3 ⌘ 4 | Home, Liked Songs, Local files |
| ⌘ + ⌘ − ⌘ 0 | larger, smaller, as it was |
| ⌃ ⌘ F | full screen |
| ? | all keys |

## What is kept, and where

### macOS
- The sign-in is in your Keychain, as "Bloodify". Your password never reaches the app.
- Settings and your library's last state: `~/Library/Application Support/Bloodify`
- Covers and heard songs: `~/Library/Caches/Bloodify`

### Linux
- Sign-in credentials: `$XDG_DATA_HOME/bloodify/vault` (default `~/.local/share/bloodify/vault`, `0600` permissions). Your password never reaches the app.
- Settings and your library's last state: `$XDG_DATA_HOME/bloodify` (default `~/.local/share/bloodify`)
- Covers and heard songs: `$XDG_CACHE_HOME/bloodify` (default `~/.cache/bloodify`)

There are no statistics and no trackers. The app talks to Spotify's servers only.

To remove everything: sign out in Settings, delete the app and those folders.

## Numbers

Measured on a MacBook Air with an M4 and macOS 27, in a real window that lay hidden behind the desktop, against a pretended Spotify on the same Mac.

| | |
| --- | --- |
| Start until the window is there | 0.1 to 0.2 s |
| Processor while playing, without the visualizer | about 1 % of one core |
| Scrolling 10,000 songs at 120 pictures a second | about a third of one core |
| Sorting 10,000 songs | under 5 ms |
| Memory, window of 1662 × 961 on a screen with one pixel to a point | 83 to 93 MB with up to 800 songs seen |
| Memory on a Retina screen, window of 1470 × 860 | about 175 MB |
| Size of the app | 7 MB |

The visualizer needs more of everything; how much depends on the visual and the size of the window.

## Build it

### macOS

You need Xcode and Blood 0.0.23 ([how to install Blood](https://blood-lang.org)).

```sh
app/bloodify/build.sh          # makes out/Bloodify.app
app/bloodify/release.sh        # packs it into out/release
```

### Linux (Debian / Ubuntu)

1. Install Clang, audio/network libraries, and desktop headers:

```sh
sudo apt install -y \
  clang libavformat-dev libavcodec-dev libswresample-dev libavutil-dev \
  libpulse-dev libcurl4-openssl-dev \
  libwayland-dev libxkbcommon-dev libxcb1-dev libxcb-randr0-dev \
  libfreetype-dev libharfbuzz-dev libfontconfig1-dev libdbus-1-dev
```

2. Install `wgpu-native` v29 into `/usr/local`:

```sh
tmp=$(mktemp -d)
curl -fL "https://github.com/gfx-rs/wgpu-native/releases/download/v29.0.1.1/wgpu-linux-x86_64-release.zip" -o "$tmp/wgpu.zip"
unzip -q "$tmp/wgpu.zip" -d "$tmp/wgpu"
sudo mkdir -p /usr/local/include/webgpu /usr/local/lib
sudo cp -r "$tmp/wgpu/include/webgpu/." /usr/local/include/webgpu/
sudo cp "$tmp/wgpu/lib/libwgpu_native.so" /usr/local/lib/
sudo ldconfig
rm -rf "$tmp"
```

3. Install Blood, fetch locked packages, and build with Blood 0.0.23:

```sh
export BLOOD_TOOLCHAIN=0.0.23
blood pkg fetch

# Blood 0.0.23 passes -fno-gnu-inline-asm to clang, which blocks pkg/ui's ELF .deplibs macro.
mkdir -p out
cat <<'EOF' > out/blood-cc.sh
#!/usr/bin/env bash
args=()
for a in "$@"; do
  [[ "$a" == "-fno-gnu-inline-asm" ]] && continue
  args+=("$a")
done
exec clang "${args[@]}"
EOF
chmod +x out/blood-cc.sh

BLOOD_CC="$PWD/out/blood-cc.sh" blood build bloodify.main -o out/bloodify
./out/bloodify
```

To run the test suites on Linux:

```sh
export BLOOD_TOOLCHAIN=0.0.23
blood test vorbis sound librespot soloist
```

[app/bloodify](app/bloodify/README.md) tells how the app is put together. The parts are packages of their own: [librespot](librespot/README.md) (Spotify), [vorbis](vorbis/README.md) (the decoder), [sound](sound/README.md) (speaker, equalizer, local files) and [visuals](visuals/README.md).

## Licence and thanks

MIT, see [LICENSE](LICENSE). The Spotify part is a rewrite of [librespot](https://github.com/librespot-org/librespot) and learned from [Spotifast](https://github.com/crmne/spotifast), [Psst](https://github.com/jpochyla/psst) and [SpotifyScraper](https://github.com/AliAkhtari78/SpotifyScraper). [NOTICE](NOTICE) names everything it is built from.

Spotify is a trademark of Spotify AB.