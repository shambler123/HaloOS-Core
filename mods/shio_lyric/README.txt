SPDX-License-Identifier: MIT
Shio-Lyric v1.0.0 by Jellyfish-shio - HaloOS Mod
================================================

Floating music & lyric card mod for DJI Goggles 2 (HaloOS 0.9.203+,
tested on 0.9.206). Install a single .halomod file to see real-time
lyrics, album cover art, playback progress, and a clock in the top-right
corner of your goggles view — no companion phone app required.

BURN-IN WARNING (IMPORTANT)
---------------------------
While media playback is active, the floating lyric/clock card stays on
top and is NOT covered or moved away by DJI's scrolling burn-in
screensaver. (When idle or paused on the ground with no aircraft link
and no touch or menu activity for 15 minutes, the card hides itself
automatically.) If you cover or block the goggles' built-in Proximity
Sensor (wear-detection sensor) to keep the screen awake, leaving a
static bright card unattended can burn into the OLED display — please do
NOT leave music playing unattended with the sensor covered.

Features
--------
- Bluetooth Car-BT Lyrics (Primary, No Hotspot / No App):
  Pair your phone to DJI Goggles 2 Bluetooth audio and turn on
  "Bluetooth / Car Lyrics" in your music app (e.g. NetEase Cloud Music,
  QQ Music). Supports Simplified Chinese, Traditional Chinese, Japanese,
  and English lyrics.
- Offline SD-Card MP3 + Cover Art & Synced Lyrics:
  Automatically creates a Shio-Lyric folder at the microSD card root
  (isolated from DJI DCIM videos) once mounted. Put .mp3 files (with
  embedded Baseline JPEG cover or <song>.jpg / cover.jpg) and optional
  <song>.lrc (bilingual supported) or embedded USLT lyrics inside.
  Playlists are shared directly with HaloOS's built-in Music player.
- Built-In Wi-Fi Web Player (Supports FLAC):
  Open http://<goggles-ip>:8099/ in any browser on the same Wi-Fi to
  play local MP3 / FLAC / M4A / OGG / WAV + .lrc files and sync the
  goggles clock. (Plain HTTP on your local network — use on trusted
  Wi-Fi or your own hotspot.)
- 6 Themes & Flight-Safe Overlay:
  Gold (default), Mint, Frost Gold, Frost Mint, Float, Float Mint.
  In flight, switches automatically to Minimal (1-line stroked lyric +
  clock), Clock only, or Hide.
- Desktop Touchpad Gestures (disabled automatically in flight):
  - Single-finger double-tap: Play / Pause
  - Single-finger triple-tap: Next track
  - Swipe down: hide card for 8 s while DJI's pull-down menu is open
    (swipe up or short two-finger tap restores immediately)

How to Use
----------
1. Install:
   Connect DJI Goggles 2 over USB, open https://halo.racecopter.io/mods/
   in Chrome/Edge, drop shio_lyric-1.0.0.halomod to install, and switch
   "MusicPlayer - Shio-Lyric" On (More > Mods > MusicPlayer - Shio-Lyric).

2. Bluetooth Lyrics:
   Ensure Settings > HaloOS > Music player is On, connect phone audio to
   the goggles, enable Bluetooth/Car Lyrics in your music app, and play.

3. SD-Card Local MP3:
   Copy .mp3 (+ optional .lrc / .jpg) into the Shio-Lyric folder at the
   SD card root. Unplug USB, swipe in from the right edge of the goggles
   view to open the Music panel, and switch Source to Goggles.
   (Windows users with FLAC/WAV/M4A can drag files onto
   Shio-Lyric_to_MP3.bat in the repository to convert to 320k MP3 with
   compatible Baseline JPEG covers.)

4. Wi-Fi Web Player:
   Connect phone/PC and goggles to the same Wi-Fi, check the "Address"
   row in the mod menu, and open http://<Address> in a browser.

Menu Reference (More > Mods > MusicPlayer - Shio-Lyric)
-------------------------------------------------------
- Play / Pause, Next track, Previous track: playback controls
- Style: Gold (default), Mint, Frost Gold, Frost Mint, Float, Float Mint
- In flight: Minimal (default), Clock, Hide
- Motion: bottom-bar EQ animation & progress dot (on/off)
- Clock: top-right / standby HH:MM clock (on/off)
- Status / Address / Playback: live state, web URL, track summary
- Audio source: Auto (default), Bluetooth, Wi-Fi

Building from Source (Android NDK r25b)
---------------------------------------
  cd lyric_player
  aarch64-linux-android28-clang -O2 -Wall -Wextra -o lyric_player lyric_player.c

  python3 -m halo_adb mods check lyric_player
  python3 -m halo_adb mods sign  lyric_player
  python3 -m halo_adb mods pack  lyric_player -o shio_lyric-1.0.0.halomod

Licences & Credits
------------------
- Engineering & implementation: Gemini
- Mod source & scripts: MIT License (see LICENSE)
- Offline bitmap font (font_cjk.bin): rasterised from Noto Sans SC
  (Copyright (c) 2014-2021 Adobe, with Reserved Font Name 'Source')
  under the SIL Open Font License, Version 1.1 (see NOTICE.txt)
- HaloOS Mod SDK header (halo_mod.h): HaloOS Core (MIT, unmodified)
