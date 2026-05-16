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

`./run-reaper-debug.sh` launches REAPER with `OSARA_DEBUG=1` and tees stderr
to `/tmp/osara-debug.log`. Every focus and inner-selection change is logged
with the class name, window text, and inner-selection id — useful for
figuring out why a particular control isn't speaking.

Sample line:

```
OSARA: focus hwnd=0x351425c0 class='SysTreeView32' text='' innerSel=903657168 changed=focus
```

Fields:
- `class` — SWELL window class name. If you see something we don't handle
  (no role announced), this tells you what to add to
  `osara/src/linuxa11y_atk.c::role_from_class()` and (if state-bearing)
  `osara/src/linuxa11y.cpp::snapshotControlState()`.
- `text` — what `GetWindowText` returned. Often empty for list-like
  widgets; the snapshot code then queries the appropriate SWELL message
  to fill it in.
- `innerSel` — opaque identifier of whichever child is "selected"
  within the focused container (HTREEITEM for trees, row+1 for list
  views). Changes drive announcements when focus stays put but arrow
  keys move the cursor inside the widget.
- `changed` — `focus` if the focused HWND changed; `selection` if only
  the inner selection changed.

## Troubleshooting

**Two voices, speech-dispatcher first then Orca.** ATK init didn't reach
the AT-SPI bus and we fell back to speech-dispatcher. Check
`echo $XDG_SESSION_TYPE` (Wayland vs X11) and that `at-spi-bus-launcher`
is running. Restart REAPER from a terminal and look for
`OSARA: ATK init failed` in stderr.

**Controls announce text but no role.** Class isn't in our role table.
Run `OSARA_DEBUG=1`, note the `class='...'` value, and either add a row
to `role_from_class()` or open an issue with the class name.

**Tabs work in a dialog but Enter doesn't activate the focused button.**
This was fixed in `linuxa11y.cpp::handleEnterKey`; if it regresses, check
that the translateAccel chain in `reaper_osara.cpp` still calls
`LinuxA11yWrapper::handleEnterKey` under the Linux `#if`.

**Submenu items don't speak when arrowing.** Confirm the popup class is
`__SWELL_MENU` (debug log). If a submenu uses a different class (some
plugins might), `handleMenuNav` skips it.

**R doesn't trigger record (it does something else, like Toggle Repeat).**
The OSARA keymap wasn't imported. Re-run `install-reaper-and-plugin.sh`
or import `~/.config/REAPER/KeyMaps/OSARA.ReaperKeyMap` manually via
Preferences → Keyboard/Multitouch → Keyboard shortcuts → Import.

For deeper architecture notes — how the AT-SPI bridge works, why fresh
AtkObject per focus, the SWELL sharp edges we hit, how to add a new
control type — see [DEVNOTES.md](DEVNOTES.md).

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
