Session timer: a program for HaloOS, and the example to copy for a mod without a compiler

Shows how long the goggles have been on, as text on the screen and as a row on its menu page.

    Show seconds    on or off
    Format          h:mm or Minutes
    This session    the time so far
    Start again     sets it to zero (tap twice)

After the mod is switched off and on, or after a restart, it counts from power-on again.

It reads the four things HaloOS gives every program (docs/MODS.md, section 5): settings, taps, and where to write the text
and the status. It opens no network connection, reads no other files and writes nothing to flash.
