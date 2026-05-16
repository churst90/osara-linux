# OSARA on Linux

A Linux port of [OSARA](https://github.com/jcsteh/osara) — accessibility for the
REAPER digital audio workstation. Upstream OSARA targets Windows and macOS;
this project adds the platform pieces needed to make REAPER usable for blind
musicians on Linux.

The work attacks an issue [open on the OSARA repo since
2018](https://github.com/jcsteh/osara/issues/176). The platform-abstraction
surface for accessibility is actually small (~40 lines on macOS), so most of
upstream's 16K lines of code is reusable. The bottleneck was social, not
technical.

## Status

| Phase | What | State |
|-------|------|-------|
| 1 | speech-dispatcher backend (minimum viable speaker) | done |
| 2 | timer-based focus poller (read window text on focus change) | done |
| 3a | standalone ATK / AT-SPI probe — prove a non-GTK process can publish accessible objects to Orca | done |
| 3b | integrate ATK bridge into the plugin (fresh AtkObject per focus, role + name + state) | done |
| 3c | AtkText + AtkValue + check / radio state via OsaraControlInfo | done |
| 3d | SWELL tree-view + list-view inner-selection tracking; menu-popup navigation; Linux keymap; Enter→default-button | done |
| 4 | REAPER custom widgets (track list, FX chain, etc.) — out of scope for the platform layer; needs OSARA-side scrapers | open |

What works today:
- Orca speaks REAPER through the AT-SPI bridge — no speech-dispatcher duplicate.
- Controls announce with proper roles: push button, check box ("checked" / "not
  checked"), radio button, edit, combo box, slider, list, tree.
- Preferences category tree announces each row as you arrow through it.
- Menus (File / Edit / View / submenus) announce highlighted items on
  Up / Down / Home / End.
- Plain Enter activates the focused dialog button (SWELL doesn't do this
  itself on Linux).
- OSARA's keymap is shipped in `osara/config/linux/` and is installed via the
  setup script — R = Record, Ctrl+R = Toggle repeat, arrow keys read tracks.

What does not work yet:
- REAPER's native track view, FX chain list, MIDI editor — these are
  custom-drawn widgets that AT-SPI can't see, and upstream OSARA scrapes
  them on Windows via MSAA. Porting those scrapers to Linux is Phase 4.
- Modal dialogs with bad WM transient hints (e.g., the audio-device-failed
  popup) can be invisible to the window manager. That's a SWELL bug, not an
  OSARA one.

## Building

You need clang/clang++, scons, and the Linux a11y + audio dev libraries:

```
sudo apt install build-essential clang scons \
    libspeechd-dev libatk1.0-dev libatk-bridge2.0-dev \
    libglib2.0-dev libdbus-1-dev php-cli
```

Then, from this directory:

```
./setup.sh                  # downloads the upstream OSARA zipball if missing
./fetch-submodules.sh       # clones WDL, tinygettext, fmt, simpleson into osara/include
cd osara && scons           # builds osara/build/reaper_osara.so
```

## Installing

```
./install-reaper-and-plugin.sh
```

- Downloads REAPER (if not already installed at `~/opt/REAPER`).
- Copies `reaper_osara.so` to `~/.config/REAPER/UserPlugins/`.
- Copies the OSARA keymap to `~/.config/REAPER/KeyMaps/OSARA.ReaperKeyMap` —
  import via REAPER's Preferences → Keyboard/Multitouch → Keyboard shortcuts →
  Import.

## Debugging

`./run-reaper-debug.sh` launches REAPER with `OSARA_DEBUG=1` and tees stderr to
`/tmp/osara-debug.log`. Every focus and inner-selection change is logged with
the class name, window text, and inner-selection id — useful for figuring out
why a particular control isn't speaking.

## Layout

- `osara/` — fork of upstream OSARA with Linux additions
  (`src/linuxa11y*.{c,cpp,h}`, `config/linux/reaper-kb.ini`, Linux branches in
  `sconstruct` / `archBuild_sconscript`, STL pre-includes in `osara.h`).
- `atk-probe/` — the standalone Phase 3a probe; useful as a minimal reference
  for "how to publish ATK objects from a non-GTK process".
- `setup.sh`, `fetch-submodules.sh`, `install-reaper-and-plugin.sh` — build
  / install scaffolding.
- `run-reaper-debug.sh` — debug launcher.

## License

The OSARA source under `osara/` is GPLv2 (see `osara/copying.txt`); the Linux
additions are GPLv2 too.

## Credits

Upstream OSARA by James Teh / NV Access — https://github.com/jcsteh/osara.
Linux port by Cody Thurst, with [Claude Code](https://claude.com/claude-code)
as a pair-programming collaborator.
