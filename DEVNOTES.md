# Developer notes

How the Linux port hangs together, plus the SWELL / glib / GObject quirks that
ate the most time so the next person doesn't re-discover them.

## High-level architecture

REAPER → SWELL widgets → OSARA plugin → AT-SPI bridge → Orca

OSARA is a REAPER plug-in (`reaper_osara.so`). REAPER's UI on Linux is drawn
with SWELL, Cockos' Win32-emulation layer. SWELL widgets are GdkWindow-based
and **invisible to AT-SPI by default** — there is no GTK toolkit underneath
them, so Orca has nothing to read. The Linux port fixes this by:

1. Publishing a synthetic AT-SPI application that Orca *can* see.
2. Polling SWELL's `GetFocus()` on a timer and reflecting whatever's focused
   into the synthetic AT-SPI tree.

The translation table from SWELL window classes to ATK roles lives in
`src/linuxa11y_atk.c::role_from_class()`. Add a row there to support a new
control type.

## The AT-SPI bridge (`src/linuxa11y_atk.c`)

```
                        atk_get_root()
                              │
                              ▼
                       OsaraRoot (ATK_ROLE_APPLICATION)
                              │  has 1 child:
                              ▼
                       OsaraControl  ←─ replaced on every focus change
                       ├── role: PUSH_BUTTON / CHECK_BOX / SLIDER / …
                       ├── name: spoken label
                       ├── AtkText:  text content (for edits)
                       ├── AtkValue: range + current (for sliders / progress)
                       └── state:    FOCUSED, CHECKABLE, CHECKED, EDITABLE, …
```

Design choices worth knowing:

- **`atk_bridge_adaptor_init`** wants a real `atk_get_root` to return *our*
  AtkObject. The canonical trick (subclassing AtkUtil) doesn't work because
  no code path instantiates the subclass; instead we patch
  `AtkUtilClass->get_root` directly via `g_type_class_ref(ATK_TYPE_UTIL)`.
  This was validated in `atk-probe/` before being added to the plugin —
  keep that probe around as the minimal reference.

- **Fresh `OsaraControl` per focus change** rather than mutating one
  long-lived instance. Orca caches role and interfaces per AT-SPI object
  path; when we mutated one instance, Orca stuck with whatever role it saw
  first and refused to re-announce "button" / "combo box" / etc. A new
  object path forces a re-read every time.

- **Snapshot-based interface data.** `OsaraControlInfo` is a plain struct
  filled on the C++ side (which can talk to SWELL) and handed to the ATK
  side (which only needs the data). This keeps `linuxa11y_atk.c` free of
  C++ and SWELL dependencies — it's pure GObject C.

- **Mnemonic stripping.** Menu and dialog labels often contain `&`
  accelerator markers ("&File"). They're stripped before announcing so
  Orca doesn't say "and-file". A literal `&&` collapses to one `&`.

## The focus poller (`src/linuxa11y.cpp::focusPollProc`)

Runs every 100 ms on REAPER's main thread:

1. Read `GetFocus()`. Compare against `lastFocus`.
2. If the focused HWND is a list or tree, also query the "inner selection"
   (focused row / `TreeView_GetSelection`) so arrowing through items
   without focus leaving the container triggers a new announcement.
3. If anything changed, call `snapshotControlState()` to refine the class
   name (Button → Button-Check / Button-Radio / …) and read role-specific
   state (slider position, edit text, check-state, tree-item label).
4. Hand the snapshot to `linuxa11y_atk_set_focus()` for focus changes, or
   `linuxa11y_atk_announce()` for inner-selection changes (announcing
   doesn't churn the AT-SPI tree — just renames the focused object).

If `linuxa11y_atk_init` failed (no AT-SPI bus, e.g. headless test session),
the poller falls back to speech-dispatcher directly. Both paths are mutually
exclusive — Orca never hears two voices.

## Menu navigation (`src/linuxa11y.cpp::handleMenuNav`)

SWELL menu popups are real HWNDs with class `__SWELL_MENU`. Their HMENU
lives in `GWL_USERDATA`. SWELL's internal `HMENU__::sel_vis` (the
highlighted item index) is a private field we can't read.

We replay SWELL's selection logic in parallel using `GetMenuItemInfo`:

- Map keyed by popup HWND (`g_menuSel`) holds our mirror of `sel_vis`.
- On VK_DOWN / VK_UP / VK_HOME / VK_END to a `__SWELL_MENU`, walk forward
  or backward skipping `MFT_SEPARATOR` and `MF_GRAYED` items, exactly
  matching SWELL's `swell-menu-generic.cpp:WM_KEYDOWN` handler.
- Announce the new item's label.
- Return 0 (don't consume) so SWELL still does the actual nav.

Hook chain: `reaper_osara.cpp::translateAccel` → `handleEnterKey` (Linux
only) → `handleMenuNav` (Linux only) → `midiStepTranslateAccel`.

## Enter-key activation (`src/linuxa11y.cpp::handleEnterKey`)

Win32's dialog manager translates Enter into a click on the default
button. SWELL on Linux doesn't, which is why pre-port REAPER dialogs
could be tabbed through but not "OK"ed. Our handler:

1. Only acts on plain Enter (no Ctrl / Alt / Shift modifier — those are
   reserved for keymap actions).
2. Only when the focused HWND is class `Button` — we don't intrude on
   list views / tree views / multi-line edits, which have their own
   Enter semantics.
3. Sends `WM_COMMAND(MAKEWPARAM(id, 0), focus)` to the parent dialog —
   this is what SWELL synthesizes when a button is mouse-clicked.

Linux-only via `#if !defined(_WIN32) && !defined(__APPLE__)`.

## SWELL sharp edges

These all wasted noticeable time during the port; document any new ones
you find here.

- **`TreeView_GetItem` requires `TVIF_HANDLE`** in the mask field. Win32's
  commctrl treats `hItem` as implicit; SWELL hard-fails the call without
  the flag at `swell-wnd-generic.cpp:8123`. Always set
  `TVIF_TEXT | TVIF_HANDLE`.

- **`Button` class is overloaded.** Push button, check box, radio button,
  and group box all use class `Button`. Discriminate via `GWL_STYLE`:
  low nibble == 2/3/5/6 → check box (with auto and 3-state variants),
  4/9 → radio button, `BS_GROUPBOX` (0x20000000) → group box. SWELL only
  `#define`s the AUTO variants but Win32 dialog templates can still use
  the others.

- **`TBM_GETRANGEMIN` / `TBM_GETRANGEMAX` aren't implemented** in SWELL's
  generic trackbar. `TBM_GETPOS` works. We expose the current value via
  AtkValue but skip the range — when min == max the ATK side returns
  NULL from `get_range` so Orca doesn't announce an undefined percentage.

- **SWELL uses `GWL_USERDATA`, not `GWLP_USERDATA`**, and
  `GetWindowLong`, not `GetWindowLongPtr` — the long is already wide
  enough to hold a pointer.

- **`BS_GROUPBOX` is at bit 0x20000000**, not in the low nibble like the
  other BS_ constants. The standard Win32 value for `BS_GROUPBOX` is 7
  (in the nibble) but SWELL diverges here.

- **SWELL menu popups have class `__SWELL_MENU`**, not `#32768` like
  Win32. The HMENU is in `GWL_USERDATA`. Its `sel_vis` is private.

- **SWELL's `swell-types.h` defines bare `min(x,y)` / `max(x,y)`
  macros** that collide with STL. `src/osara.h` pre-includes the full
  STL set before swell.h to avoid the collision; new STL headers used
  by OSARA may require expanding that list.

- **WDL master is ahead of OSARA's pinned commit.** OSARA expects
  `GetAncestor` / `GA_*` from the pinned WDL revision; current master
  doesn't have them. `osara.h` has a shim in the Linux branch. If we
  ever pin WDL to OSARA's expected revision, the shim can go.

- **Submodule directories may be root-owned.** If `setup.sh` was run
  with sudo, `osara/include/*` ends up root-owned. The build still works
  because `archBuild_sconscript` routes object files into `build/`
  rather than next to source. To fix: `sudo chown -R $USER:$USER
  osara/include/`.

## Build system

`osara/sconstruct` has the cross-platform dispatch; `osara/src/archBuild_sconscript`
has the per-arch flags. Linux additions:

- `Environment(CC='clang', CXX='clang++')` and `LINKFLAGS=['-shared', ...]`.
- pkg-config for `libatk-1.0`, `atk-bridge-2.0`, `glib-2.0`, `speech-dispatcher`.
- `src/linuxa11y_atk.c` is built as C (not C++) — GObject macros don't
  cleanly compile in C++.

To produce the .so:

```
cd osara
scons          # → build/reaper_osara.so
```

To deploy:

```
cp osara/build/reaper_osara.so ~/.config/REAPER/UserPlugins/
```

`install-reaper-and-plugin.sh` does this plus drops the keymap into
`~/.config/REAPER/KeyMaps/OSARA.ReaperKeyMap`.

## Adding support for a new control type

If `OSARA_DEBUG=1` shows a control class we don't handle (`text=''`,
unhelpful role), the workflow is:

1. Look up the SWELL widget for that class in `include/WDL/WDL/swell/`.
   Find the messages or helper functions that report its state.
2. Add a case to `snapshotControlState()` in `src/linuxa11y.cpp` to read
   the relevant state via SWELL messages, populate `OsaraControlInfo`
   (or override the spoken text).
3. If the role needs to be more specific, add a mapping to
   `role_from_class()` in `src/linuxa11y_atk.c`. For sub-types of an
   existing class (like Button → check box) prefer the
   `refineButtonClass()` pseudo-class pattern.
4. If the control has inner navigation (arrow keys change selection
   without changing focus), extend `innerSelectionId()` so the poller
   notices the change.

## Phase 4: REAPER's native widgets

The big remaining gap is REAPER's custom-drawn widgets that bypass
SWELL entirely: the track list (`REAPERTrackListWindow`), FX chain,
MIDI editor, etc. Upstream OSARA on Windows handles these via custom
scrapers wired into MSAA. The same scrapers will work on Linux, but
they need to route their output through `linuxa11y_atk_announce()`
instead of MSAA. That's a separate workstream from the platform layer
this port establishes.
