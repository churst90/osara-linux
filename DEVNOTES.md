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

## Announcements (`src/linuxa11y_atk.c::linuxa11y_atk_announce`)

This is OSARA's main output path on Linux. Everything `_outputMessage`
produces — every track name, item, cursor position, toggle report — arrives
here. It matters more than the focus tracking does.

atk-bridge subscribes to two `AtkObject` signals and turns both into the
`org.a11y.atspi.Event.Object.Announcement` D-Bus signal that Orca listens
for:

| ATK signal | Params | Becomes |
|---|---|---|
| `notification` | `(text, AtkLive)` | Announcement with a politeness value |
| `announcement` | `(text)` | Announcement, politeness `NONE` |

We prefer `notification`, because Orca reads the politeness out of
`event.detail1` (see `event_manager.py`) to decide whether a message
interrupts current speech (`ASSERTIVE`) or queues behind it (`POLITE`) —
which is exactly what OSARA's `interrupt` flag means. Neither signal is
declared in atk's public headers; they're registered at class-init time and
only reachable via `g_signal_lookup`, which is what we do at init.

**This replaced a rename-the-focused-object hack**, and the reason matters.
The old path set the focused control's accessible name to the message and
re-fired `focus-event`. That had two problems:

- It needed a focused child to exist. The poller never creates one while
  focus is on REAPER's main window, so every announcement made during
  ordinary track/item/cursor navigation — the bulk of what OSARA says — was
  dropped on the floor.
- It overwrote the control's real name, so Orca's "where am I" reported the
  last announcement instead of the control.

The rename path is still there as `announce_via_focus_event()` for ATK
builds that expose neither signal, but it now materialises a placeholder
child rather than returning early.

## The focus poller (`src/linuxa11y.cpp::focusPollProc`)

Runs every 100 ms on REAPER's main thread:

1. Read `GetFocus()`. Compare against `lastFocus`.
2. Query the "inner selection" for containers whose arrow keys move a cursor
   without moving focus — list view, tree view, list box, combo box, tab
   control — so arrowing inside them still announces. Combo boxes matter
   most here: they're everywhere in REAPER's dialogs, and changing a closed
   combo's value never moves focus.
3. On a focus change, if the top-level ancestor window changed, announce its
   title first. A dialog opening puts focus on its first control, and
   without this you'd hear the control with no idea what dialog it belongs
   to. Win32 and Cocoa both announce window titles on activation; SWELL
   doesn't.
4. Call `snapshotControlState()` to refine the class name (Button →
   Button-Check / Button-Radio / …) and read role-specific state (slider
   position, edit text, check-state, tree-item label, tab position).
5. Hand the snapshot to `linuxa11y_atk_set_focus()` for focus changes, or
   `linuxa11y_atk_announce()` for inner-selection changes (announcing
   doesn't churn the AT-SPI tree).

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
- On a plain alphanumeric key, mirror SWELL's type-to-jump: search forward
  from `sel_vis+1`, wrapping, first over mnemonic characters (the letter
  after a lone `&`), then over the first character of each label. **This is
  not optional** — without it the mirror desynchronises the moment the user
  types a letter in a menu, and every subsequent arrow key announces the
  wrong item.
- Announce the item, including state Orca can't infer: `MF_CHECKED` becomes
  "checked" ("selected" for `MFT_RADIOCHECK`), and a non-null `hSubMenu`
  becomes "submenu". Because we push a plain string through the
  announcement channel rather than exposing each item as an AtkObject with
  its own role and state, anything the screen reader would normally derive
  from the accessible has to be spelled out.
- Return 0 (don't consume) so SWELL still does the actual nav.

Entries for closed popups are pruned (via `IsWindow`) when the next popup
opens; each popup gets a fresh HWND, so nothing else would ever remove them.

Hook chain: `reaper_osara.cpp::translateAccel` → `handleEnterKey` (Linux
only) → `handleMenuNav` (Linux only) → `midiStepTranslateAccel`.

## Enter-key activation (`src/linuxa11y.cpp::handleEnterKey`)

Careful: SWELL *does* handle Enter in dialogs. Near the end of its dialog
wndproc (`swell-wnd-generic.cpp`) it walks the children for a
`BS_DEFPUSHBUTTON` and sends `WM_COMMAND` for it, and it handles Escape as
`IDCANCEL` the same way.

What it doesn't do is Win32's rule that a *focused* button wins over the
default one. So without our handler, Enter on a focused Cancel fires OK.
That — not "Enter does nothing" — is the bug this fixes. Our handler:

1. Only acts on plain Enter (no Ctrl / Alt / Shift modifier — those are
   reserved for keymap actions).
2. Only when the focused HWND is class `Button` **and** its style's low
   nibble is 0, i.e. a plain push button. `Button` also covers check boxes,
   radio buttons and group boxes; on Win32 a focused check box ignores Enter
   and lets the default button fire, with Space doing the toggling. SWELL's
   own button wndproc uses the same `!(m_style & 0xf)` test.
3. Sends `WM_COMMAND(MAKEWPARAM(id, 0), focus)` to the parent dialog —
   this is what SWELL synthesizes when a button is mouse-clicked.
4. Returns -1 to consume the key, so SWELL doesn't then also fire the
   default button.

Everything that isn't a focused push button falls through to SWELL, which
already does the right thing. We deliberately do **not** intercept Escape:
SWELL already maps it to `IDCANCEL` for top-level dialogs, and grabbing it
in `translateAccel` would override REAPER's own Escape bindings globally.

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

- **Tab controls have no label getter.** SWELL stores tab labels in
  `tabControlState::m_tabs` inside the window's private data;
  `TabCtrl_InsertItem` writes them in and *nothing reads them back out*.
  There are no `TCM_*` messages either — the public surface is only
  `TabCtrl_GetCurSel` / `TabCtrl_GetItemCount` / `TabCtrl_SetCurSel` /
  `TabCtrl_InsertItem` / `TabCtrl_DeleteItem` / `TabCtrl_AdjustRect`.
  Digging into the struct isn't safe either: REAPER supplies `libSwell.so`
  at runtime (`SWELL_PROVIDED_BY_APP`), so its layout is whatever REAPER
  was built with, not what's in our WDL checkout. We therefore announce
  tab *position* ("2 of 5") rather than tab name.

- **`PBM_GETPOS` doesn't exist.** SWELL's progress bar implements
  `PBM_SETRANGE` / `PBM_SETPOS` / `PBM_DELTAPOS` only, so a progress bar's
  value cannot be read back. `msctls_progress32` gets a role and nothing
  else.

- **`CB_GETLBTEXT` / `LB_GETTEXT` take no buffer length.** Win32 semantics:
  the caller is expected to size the buffer from `CB_GETLBTEXTLEN` /
  `LB_GETTEXTLEN` first. A fixed stack buffer here is an overflow waiting
  for a long item, so always query the length.

- **SWELL uses `GWL_USERDATA`, not `GWLP_USERDATA`**, and
  `GetWindowLong`, not `GetWindowLongPtr` — the long is already wide
  enough to hold a pointer. Only the `GWL_` names are defined.
  Note also that `GWL_STYLE` works for *every* window, despite the
  "only supported for BS_ for now I think" comment beside its `#define`:
  `GetWindowLong` returns `hwnd->m_style` for anything.

- **`BS_GROUPBOX` is at bit 0x20000000**, not in the low nibble like the
  other BS_ constants. The standard Win32 value for `BS_GROUPBOX` is 7
  (in the nibble) but SWELL diverges here.

- **SWELL menu popups have class `__SWELL_MENU`**, not `#32768` like
  Win32. The HMENU is in `GWL_USERDATA`. Its `sel_vis` is private.

- **SWELL's `swell-types.h` defines bare `min(x,y)` / `max(x,y)`
  macros** that collide with STL. `src/osara.h` pre-includes the full
  STL set before swell.h to avoid the collision; new STL headers used
  by OSARA may require expanding that list. This applies to header-only
  template libraries too, not just `<...>` STL headers — upstream's
  `fmt/format.h` has to sit in that same pre-include block. Symptom is a
  pile of errors inside the library's own headers about `min`/`max`.

- **WDL master is ahead of OSARA's pinned commit.** OSARA expects
  `GetAncestor` / `GA_*` from the pinned WDL revision; current master
  doesn't have them. `osara.h` has a shim in the Linux branch. If we
  ever pin WDL to OSARA's expected revision, the shim can go.

- **Submodule directories may be root-owned.** If `setup.sh` was run
  with sudo, `osara/include/*` ends up root-owned. The build still works
  because `archBuild_sconscript` routes object files into `build/`
  rather than next to source. To fix: `sudo chown -R $USER:$USER
  osara/include/`.

## Syncing with upstream

`osara/` is a vendored copy of upstream OSARA, not a fork with history, so
"update to latest upstream" is a rebase. The port is deliberately small and
well-contained to keep it that way: **five modified files, four new ones, and
`config/linux/`**. `UPSTREAM` records the base commit and the file list; keep
both accurate, because the sync script derives the patch from them.

```
./sync-upstream.sh              # rebase the Linux patch onto upstream master
./sync-upstream.sh --continue   # after resolving conflicts by hand
```

It clones upstream into `.upstream-sync/`, reconstructs the Linux patch as a
commit on the recorded base, rebases that onto master, copies the result back
into `osara/`, and rewrites the `base=` lines in `UPSTREAM`.

Keeping the patch small is the whole strategy. Resist putting Linux logic in
shared files: prefer a new `linuxa11y_*` file plus a three-line hook in
`reaper_osara.cpp` over a block of `#ifdef`s spread across the tree. The
August 2026 sync crossed ~4400 lines of upstream change, including a refactor
of every command hook, and only `src/osara.h` conflicted.

Things that reliably conflict, and why:

- **`src/osara.h`** — everyone edits the include block. Ours has to stay
  above the platform switch (STL and `fmt` before SWELL's `min`/`max`).
- **`src/archBuild_sconscript`** — upstream adds sources to the shared list.
- **`src/updateCheck.cpp`** — we change `httpGet.h` to `httpget.h`. WDL names
  the file lowercase; Windows and macOS don't care because their filesystems
  are case-insensitive, but Linux does. Upstream has no reason to take this,
  so expect to re-apply it every time the file changes.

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
