AirDVR: a program for HaloOS on the Goggles 2

The recordings on the goggles' SD card in a browser on your phone or computer: watch them, or download them, without taking
the card out. Nothing has to be installed on the phone or the computer.

    1. Switch the goggles' Wi-Fi on (Settings > HaloOS) and take the drone's battery out.
    2. Mods > AirDVR > Start / stop sharing.
    3. On a phone or computer in the same Wi-Fi, open the address the goggles show, for example http://192.168.1.23:8080
    4. Type the six digits the goggles show.

    Start / stop sharing    a tap starts it, the next one ends it
    Sharing                 what it does, or why it does not
    Address, Code           also on the screen while no menu is open
    Stop when unused        10 min, 30 min or 1 hour after the last download

It never starts by itself. It stops when a drone links, when the Wi-Fi or the card goes, and after 25 wrong codes. While something
is written to the card it waits, and downloads that were running break off; the browser's own "resume" goes on from there.

A film that was never finished (the goggles were switched off while recording) is listed, but cannot be opened.

What to know: the connection is not encrypted, as with everything a browser opens under a plain address. Somebody else in the same
Wi-Fi with the right tools could read along. Use a network you trust.

What it reads, writes and connects to (for the review)
    reads      DCIM/<folder>/*.MOV and *.MP4 on the card, nothing else on it; its settings and taps; HALO_GUI; /proc/mounts;
               the address of wlan0
    writes     its status and its text, both in RAM. Nothing on the card, nothing in flash
    network    listens on wlan0's address, port 8080 (up to 8089 when 8080 is taken), only while sharing is on. It connects to nobody
    starts     nothing

dvr_wifi.c      the program: the server, and when it runs
films.h         reads the card: names, sizes, and each film's length and preview picture
page.html       what the browser shows; it loads nothing from anywhere else
art.png         the picture on its button in the goggles, made for this mod
mod.conf        what HaloOS needs to know
halo_mod.h      HaloOS' header for mods (MIT, the HaloOS team), a copy

The compiled program is not here: a maintainer makes it from this source when the mod is reviewed (docs/MODS_REVIEW.md).
With the Android NDK r25b, in this folder:

    aarch64-linux-android28-clang -O2 -Wall -s -o dvr_wifi dvr_wifi.c

The test, on an Android emulator: test/dvr_wifi_test.py in the mod's own repository
