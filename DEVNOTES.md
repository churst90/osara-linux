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
                       OsaraWindow   ←─ replaced when focus enters another top-level
                       ├── role: FRAME (REAPER's main window) / DIALOG
                       ├── name: window title
                       ├── AtkWindow: activate / deactivate signals
                       └── state:    ACTIVE while REAPER has the keyboard
                              │  has one child per control the window shows:
                              ▼
                       OsaraControl  ←─ kept by HWND from one sync to the next
                       ├── name: own text, or the static label before it
                       ├── labelled-by relation to that label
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

- **One `OsaraControl` per control, kept by HWND.** The poller walks the
  window that holds the focus (`collectControls`: visible children in SWELL's
  order, descending into child dialogs such as Preferences pages) and hands
  the whole list to `linuxa11y_atk_sync_window`, which keeps each control's
  object while its HWND and role stay the same, adds and removes the rest
  with children-changed events, and reports name, enabled and checked
  changes. A screen reader can therefore read a whole dialog, and finds each
  control's label. Earlier versions made a fresh object per focus change
  because Orca cached the role per object path; a kept object's role never
  changes, since its HWND's class does not.
- **Labels, as Win32 gives them.** A control without text of its own (edit,
  combo box, slider, list, tree) is named after the static label just before
  it among its siblings (`labelBefore`), with a labelled-by relation. Edits
  give their contents through AtkText, not the name; combo boxes give their
  choice in the `valuetext` attribute, as GTK 4 does.
- **List, tree and list box items.** Each list-like control has one child,
  its current row or node (`describeCurrentItem`), with `posinset`,
  `setsize` and (trees) `level` attributes, selected and expanded or
  collapsed states, and a list view row's other columns as its description.
  Focus in a list is reported on that item, as GTK and Qt do, so a screen
  reader says "Paths 2 of 3 level 2"; arrowing moves the focus to the new
  item. Only the current item is materialised: lists can hold thousands of
  rows, and the AT-SPI side cannot ask SWELL for others from its thread.
- **Popup menus and combo box lists.** SWELL's popups are top-level
  windows of class `__SWELL_MENU`, newest first in its window list, found
  with `FindWindowEx(NULL, …)` on every poll (`openMenus`). Each is
  subclassed when first seen (`menuWndProc`): the subclass sees the
  popup's keys in modal dialogs too, where REAPER's accelerator hook is not
  called, and updates the highlight mirror (`mirrorMenuKey`; SWELL keeps
  the highlight private). Open menus are exposed inside the active window
  as menu objects with their items (menu item, check or radio menu item,
  submenu; shortcut after the tab as description; position in the menu),
  and the highlighted item gets the focus. A combo box's list opens on its
  current item, so that item is spoken as it opens; closing a menu returns
  the focus, and a focus event, to its owner.
- **Edit fields.** AtkText gives characters, words, sentences and lines
  (`get_string_at_offset`), the selection, and read-only and multi-line
  states; typing and deleting are reported as text-insert and text-remove
  from a diff of the old and new text. SWELL keeps an edit's caret private
  (`EM_GETSEL` reports only a selection, and -1 with none), so the caret is
  reported as the end of the selection, or the start of the text; screen
  readers cannot follow it through the text.

- **A window level above the control.** Screen readers built like NVDA
  (Linda) accept a focus event only from the application that owns the
  active window, and they find that window by a top-level carrying
  `ATK_STATE_ACTIVE` and by `window:activate` events. With the control as
  the application's only child, such a reader dropped every focus event and
  heard only announcements. Each `OsaraWindow` implements AtkWindow, so
  atk-bridge sends its `activate` / `deactivate` signals as AT-SPI window
  events; `g_type_ensure(OSARA_TYPE_WINDOW)` runs before
  `atk_bridge_adaptor_init`, which subscribes to them by type name and
  fails if no AtkWindow type is registered yet. A window entered by the
  poller is installed and activated only together with its first focus, so
  a reader handling `window:activate` finds the focused control inside it.

- **The bridge runs on a thread of its own.** REAPER's main thread runs
  GLib's default context only between frames of its UI loop, so with
  atk-bridge on that context every AT-SPI call a screen reader made waited
  for the next frame: about 17 ms a call, against 0.1 ms for a GTK
  application, measured in an isolated session. A reader makes several calls
  per focus change, and with Linda that came to 150 to 250 ms from Tab to
  speech, against about 6 ms in a GTK window. `linuxa11y_atk_init` starts the
  `osara-a11y` thread, which initializes atk-bridge and then moves it onto
  the thread's context with `atk_bridge_set_event_context()` (at-spi2-core
  `atk-adaptor/event.c`); REAPER's thread waits for that, so nothing runs on
  the default context in between. Every public function copies its
  arguments and posts them to the thread with `g_main_context_invoke_full()`
  at one priority, so they run in order; only that thread touches an ATK
  object. Measured with Linda afterwards: 5 to 17 ms, median 11 ms. One
  caveat: atk-bridge hooks AtkObject signals globally, so if GTK were ever
  initialized in REAPER (SWELL does so only on request) and emitted ATK
  signals on the main thread, the hooks would run there too.

- **Value text and labels for sliders.** A SWELL trackbar has no text and
  no known range. On Windows, OSARA's Parameters dialog gives its slider a
  UIA value provider whose value is the parameter's text ("C", "-6.0 dB"),
  and Windows names the slider after the "Value:" label before it. The port
  does the same: `LinuxA11yWrapper::setValueText` (called from
  `paramsUi.cpp`'s Linux branch) keeps the text per control and, while the
  slider has focus, sets it as the AtkValue text and notifies
  `accessible-value`, which screen readers speak as a value change; a
  trackbar is named after the static label just before it among its
  siblings (`labelBefore`). Before this the text was announced on every
  change, also while arrowing the parameter list, whose items already end
  with the value, so the value was heard twice. `OsaraControl` has no
  `get_range`: atk-bridge's value adaptor calls `atk_range_get_*_limit` on
  whatever it returns, so a NULL "unknown range" logged assertions.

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

Runs on REAPER's main thread, from two triggers: a GLib source on the
default main context (`focusSource`), which SWELL iterates for every GDK event
in REAPER's main loop and in modal dialog loops, and which is ready whenever
`GetFocus()` differs from the last focus seen, so a focus change is reported
in the same pass of the event loop that made it; and a 100 ms timer, which
also catches selection changes inside a focused container. With the timer
alone, speech after Tab lagged by about 60 ms on average and up to 110 ms;
with the source, about 20 ms (measured in an isolated session from the
synthesized key press to the AT-SPI focus event). REAPER's accelerator hook
is no substitute: it is not called while a modal dialog runs.


1. Read `GetFocus()`. Compare against `lastFocus`.
2. Query the "inner selection" for containers whose arrow keys move a cursor
   without moving focus — list view, tree view, list box, combo box, tab
   control — so arrowing inside them still announces. Combo boxes matter
   most here: they're everywhere in REAPER's dialogs, and changing a closed
   combo's value never moves focus.
3. On a focus change, if the top-level ancestor window changed, publish it
   as the active window with `linuxa11y_atk_enter_window()`; screen readers
   speak its title as it activates, before the control. A dialog opening
   puts focus on its first control, and without this you'd hear the control
   with no idea what dialog it belongs to. Win32 and Cocoa both announce
   window titles on activation; SWELL doesn't. The top-level is found by
   following `GetParent()` only while it returns a real parent: like Win32,
   SWELL's `GetParent()` of a top-level returns its owner, and following
   owners took every owned dialog to REAPER's main window. When `GetFocus()`
   returns NULL, which SWELL does while another application has the
   keyboard, the window is deactivated (`linuxa11y_atk_leave_app()`), and
   the next focus enters it afresh. Without AT-SPI, the speech-dispatcher
   fallback speaks a dialog's title instead.
4. On a focus, open-menu or inner-selection change, `syncWindow()` walks the
   window (`collectControls()`, `describeControl()`, `collectMenus()`) and
   hands every control to `linuxa11y_atk_sync_window()` with the key of the
   one that has the focus: a list's or tree's current item, an open menu's
   highlighted item, or the open menu itself when it highlights nothing.
   The ATK side reconciles that snapshot with the objects it has and emits
   only the changes. A combo box or tab control whose value changes without
   a focus change is also announced (`linuxa11y_atk_announce()`).

If `linuxa11y_atk_init` failed (no AT-SPI bus, e.g. headless test session),
the poller falls back to speech-dispatcher directly. Both paths are mutually
exclusive — Orca never hears two voices.

## Menu highlight mirror (`src/linuxa11y.cpp::mirrorMenuKey`)

SWELL menu popups are real HWNDs with class `__SWELL_MENU`. Their HMENU
lives in `GWL_USERDATA`. SWELL's internal `HMENU__::sel_vis` (the
highlighted item index) is a private field we can't read, so it is mirrored
from the popup's keys, seen through the popup's subclass (`menuWndProc`):

- `g_menuSel`, keyed by popup HWND, holds the mirror of `sel_vis`. A combo
  box's list starts at the combo's current selection (`initialMenuSel`);
  other menus start with nothing highlighted, as SWELL opens them.
- Down / Up / Home / End / Page Up / Page Down walk forward or backward
  skipping `MFT_SEPARATOR` and `MF_GRAYED` items, matching SWELL's
  `swell-menu-generic.cpp:WM_KEYDOWN` handler.
- A plain alphanumeric key mirrors SWELL's type-to-jump: search forward
  from `sel_vis+1`, wrapping, first over mnemonic characters (the letter
  after a lone `&`), then over the first character of each label. **This is
  not optional** — without it the mirror desynchronises the moment the user
  types a letter in a menu, and every following arrow key reports the
  wrong item.
- The subclass passes every key on, so SWELL still does the navigation.

The subclass removes its entries when the popup is destroyed.

## Keys from OSARA's Windows keyboard hook (`reaper_osara.cpp::linuxKeysTranslateAccel`)

On Windows, OSARA's low-level keyboard hook (`keyboardHookProc`) adds keys
REAPER lacks. Linux has no such hook; REAPER's accelerator hook
(`translateAccel`) sees the keys of the main window and of modeless windows
(the FX chain, the MIDI editor), and `linuxKeysTranslateAccel` handles the
same keys there first:

- Menu key or Shift+F10 (Control, Alt variants) in the track view:
  `showReaperContextMenu`. SWELL has no virtual key for the Menu key and
  passes GDK's key value (0xff67).
- Menu key or Shift+F10 in a list view: a posted `WM_CONTEXTMENU` at
  (-1, -1), Win32's keyboard form, which REAPER's lists answer at their
  selection. SWELL sends no `WM_CONTEXTMENU` for keys.
- Control+Enter in a list view: a posted double click on the focused item,
  with the pointer moved there as the Windows hook does. The click goes
  beside the item's image: SWELL's list view treats the first row height of
  a list with images as the image, which in the FX chain toggles bypass.
- F6, Control+B, Control+Tab, Alt+Down: the FX chain helpers in
  `fxChain.cpp`, enabled on Linux. SWELL dialogs have the class name
  "unknown" rather than "#32770", so a dialog is recognised by its dialog
  procedure (`DWL_DLGPROC`); `GetForegroundWindow` is `GetFocus` in SWELL,
  so the FX window is found by climbing to the top-level. SWELL's
  `TabCtrl_SetCurSel` sends no notification, so `TCN_SELCHANGE` is sent as
  a click sends it, and the tab is reported by position ("tab 2 of 5"):
  SWELL keeps tab labels private.
- Control+Up / Control+Down / Control+Space in multi-selection list views,
  Shift+Space in the MIDI editor's event list, and Control alone to stop a
  MIDI preview, with the Windows hook's exclusions.
- F10 alone (`openFirstMenuBarMenu`). This isn't from the Windows hook:
  Win32 itself moves F10 to the menu bar. SWELL's only keyboard way into
  the menu bar is Alt plus an access key, handled in `DefWindowProc`, so F10
  finds the first enabled menu's access key and sends that. SWELL has no
  "menu bar highlighted, no menu open" state, so a menu always opens. It is
  sent from a `CallLater`: a menu's loop started while SWELL is still
  dispatching the F10 gets no keys.

`isClassName` compares case-insensitively on Linux, as Win32 does: SWELL's
combo box class is "combobox".

Hook chain on Linux: `translateAccel` → `linuxKeysTranslateAccel` →
`vkbTranslateAccel` → `restoreDialogKeysTranslateAccel` → `handleEnterKey` →
`midiStepTranslateAccel`.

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
2. Add a case to `describeControl()` in `src/linuxa11y.cpp` to read
   the relevant state via SWELL messages, populate `OsaraControlInfo`
   (or override the spoken text).
3. If the role needs to be more specific, add a mapping to
   `role_from_class()` in `src/linuxa11y_atk.c`. For sub-types of an
   existing class (like Button → check box) prefer the
   `refineButtonClass()` pseudo-class pattern.
4. If the control has inner navigation (arrow keys change selection
   without changing focus), extend `innerSelectionId()` so the poller
   notices the change.

## Phase 4: the rest of Windows OSARA

An earlier version of this section said Windows OSARA reads the track view,
FX chain and MIDI editor with MSAA "scrapers" that Linux would need. It
doesn't. REAPER's track view and MIDI editor are custom-drawn on Windows too,
and OSARA reads them through its own commands (move to next track, next
chord, and so on), which build and run on Linux unchanged. The FX chain and
the MIDI event list are ordinary list views, which SWELL has.

What Windows OSARA has that Linux doesn't is code under `#ifdef _WIN32`.
Going through it:

- Ported: the keyboard hook keys (see "Keys from OSARA's Windows keyboard
  hook"), the parameter slider value text, the FX chain helpers, and the
  MIDI event list commands in `midiEditorCommands.cpp`
  (`cmdFocusNearestMidiEvent`, `cmdMidiFilterWindow`; the filter window is
  found by title, as SWELL dialogs aren't class "#32770").
- Not needed: UI Automation (`uia.cpp`, `resetUia`), Win32-only cosmetic
  fixes (`removeHasSetSelSubclassProc`, `EM_SETLIMITTEXT`).
- Ported: `handleWinEvent`'s focus-change work, in `handleFocusChange`.
  The poller (`focusPollProc`) calls it through
  `LinuxA11yWrapper::setFocusCallback` whenever Win32 would send a focus
  event: when focus moves, and when a list view's focused item moves
  (Control+Space selecting the same item doesn't count). The child id is
  MSAA's: 0 for the control, the focused item's index + 1 in a list view.
  It previews the event list's focused note, reports FX bypass, adds the
  Preferences help text as the control's description
  (`LinuxA11yWrapper::setDescription`) and refocuses the previous window
  when a dialog closes (Windows issue #747). Windows compares foreground
  windows; Linux compares the root window of each focus. The poller only
  samples focus, so it can miss a window entirely (the FX chain, when REAPER
  opens it together with Add FX). So Linux refocuses the closed window's
  owner first and only then the root before it, and when SWELL leaves focus
  on the window itself, focuses its last focused control or its first tab
  stop. `OSARA_DEBUG` logs each new focus root with its owner. On a track
  with no FX, REAPER on Linux shows Add FX alone (owned by the main window),
  so the track view is the right place to land.
- `GetAncestor(GA_ROOT)` (the shim in `osara.h`) stops at an owned window,
  as Win32 does. SWELL's `GetParent` returns a top-level window's owner, so
  walking parents alone climbs from any dialog to the main window.
- Still to port: the send-controls menu (`getSendContainer`, `sendMenu`),
  which walks the track's send controls through MSAA. On Linux it would
  walk the SWELL child windows instead.
- Not portable as is: `sendNameChangeEventToMidiEditorEventListItem`, which
  makes screen readers re-read an event list item after OSARA changes its
  value. Linux needs the AT-SPI bridge to re-announce the focused item.
