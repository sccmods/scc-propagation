# SOUND PROPAGATION

Uses SUBTLE by default: walls 6 dB, wall muffling 50%, air 50%, speed-of-sound delay on.

Sounds from places in the level travel like sound in air. A wall, floor or door between you and a sound
makes it quieter and muffled, distance takes away its highs, and far sounds arrive late, at 343 m/s.
Wall loss, wall muffling, air and speed of sound are settings, with SUBTLE, REALISTIC and STRONG presets.

The mod maps the game's sound positions onto the level from your first few metres of walking in a level,
so the effects start then.

Only your own sound changes: safe in co-op, each player can set it differently.

## Install

In [SCC Mod Manager](https://github.com/sccmods/modmanager), press **+** and pick **SOUND PROPAGATION**.

## Notes

- [sound-propagation](https://github.com/sccmods/notes/blob/main/sound-propagation.md)

## Build

Clone [sccmods/modmanager](https://github.com/sccmods/modmanager), run `clone.bat` (puts this repo in
`mods\Propagation\`), then `build.bat Propagation`. Needs Visual Studio 2022+ with the x86 C++ tools.
