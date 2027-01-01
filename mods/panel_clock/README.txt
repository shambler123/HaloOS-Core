Panel clock: a program for HaloOS, and the example to copy for a mod written in C

A small clock on the screen, with hands or digits, in the colours of the theme.

    Face            Hands or Digits (24 hours)
    Show seconds    on or off
    Date            the goggles' date

It shows the goggles' own clock and does not set it. While that clock has no valid time it shows --:--.

panel_clock.c   the whole program
art.png         the picture on its button in the goggles, made for this mod
mod.conf        what HaloOS needs to know
halo_mod.h      HaloOS' header for mods (MIT, the HaloOS team), a copy

The compiled program is not here: a maintainer makes it from this source when the mod is reviewed (docs/MODS_REVIEW.md).
With the Android NDK r25b, in this folder:

    aarch64-linux-android28-clang -O2 -Wall -o panel_clock panel_clock.c

It opens no network connection, reads only its settings and the theme's colours, and writes nothing to flash.
