/*
 * OSARA: Open Source Accessibility for the REAPER Application
 * Linux accessibility glue between SWELL/REAPER and our ATK bridge.
 * License: GNU General Public License version 2.0
 */

// We need the full SWELL Win32 surface here for SetTimer/GetFocus/GetWindowText
// when implementing the focus hook. Pre-include STL the same way osara.h does,
// then include swell.h. (We can't just include osara.h because that drags in
// the REAPER plugin API requirements which aren't relevant here.)
#include <algorithm>
#include <cstring>
#include <string>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#include <swell.h>
#pragma clang diagnostic pop

#include "linuxa11y_wrapper.h"
#include "linuxa11y_atk.h"
#include <libspeechd.h>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <map>

namespace LinuxA11yWrapper {

// speech-dispatcher only fires when the ATK bridge isn't usable (e.g. no
// AT-SPI bus, headless test session). When Orca is running we go silent
// here so the user doesn't hear two voices.
static SPDConnection* conn = nullptr;
static HWND focusHookOwner = nullptr;
static UINT_PTR focusTimerId = 0;
static HWND lastFocus = nullptr;
// Identifier of the focused/selected child *within* the current focused
// widget — list view row index for SysListView32, HTREEITEM (cast through
// uintptr_t) for SysTreeView32. Lets the poller detect "user arrowed to a
// different item without focus leaving the control."
static uintptr_t lastInnerSelection = 0;
// Top-level window that owned the last focused control, so we can announce a
// dialog's title once when focus first enters it rather than on every tab.
static HWND lastDialog = nullptr;
// Per-popup mirror of SWELL's private HMENU__::sel_vis. SWELL doesn't
// expose the highlighted item index, so we replay its key-handling logic in
// parallel and look up item text via GetMenuItemInfo. Entries are keyed by
// the __SWELL_MENU HWND — stale entries are harmless (each popup gets a
// fresh HWND).
static std::map<HWND, int> g_menuSel;

static bool debugLogEnabled() {
	static int cached = -1;
	if (cached < 0) {
		const char* env = std::getenv("OSARA_DEBUG");
		cached = (env && env[0] && env[0] != '0') ? 1 : 0;
	}
	return cached != 0;
}

// Polling interval for focus tracking. 100 ms feels responsive when tabbing
// through dialog controls without burning CPU on idle.
static constexpr UINT FOCUS_POLL_MS = 100;

void init() {
	int rc = linuxa11y_atk_init("REAPER");
	if (rc != 0) {
		fprintf(stderr, "OSARA: ATK init failed (rc=%d); using speech-dispatcher fallback\n", rc);
		conn = spd_open("osara", "main", nullptr, SPD_MODE_THREADED);
		if (!conn) {
			fprintf(stderr, "OSARA: failed to open speech-dispatcher connection\n");
		} else {
			spd_set_punctuation(conn, SPD_PUNCT_SOME);
		}
	}
}

void announce(const std::string& message, bool interrupt) {
	if (message.empty()) return;
	if (linuxa11y_atk_is_ready()) {
		linuxa11y_atk_announce(message.c_str(), interrupt ? 1 : 0);
		return;
	}
	if (!conn) return;
	if (interrupt) {
		spd_cancel(conn);
		spd_say(conn, SPD_IMPORTANT, message.c_str());
	} else {
		spd_say(conn, SPD_MESSAGE, message.c_str());
	}
}

void destroy() {
	stopFocusHook();
	if (conn) {
		spd_close(conn);
		conn = nullptr;
	}
	linuxa11y_atk_shutdown();
}

// Read item `idx` out of a combo box. CB_GETLBTEXT takes no buffer length —
// the caller is required to size the buffer from CB_GETLBTEXTLEN first, so a
// fixed stack buffer here would be an overflow waiting for a long item.
static bool comboItemText(HWND hwnd, int idx, std::string& out) {
	if (idx < 0) return false;
	int len = (int)SendMessage(hwnd, CB_GETLBTEXTLEN, idx, 0);
	if (len <= 0) return false;
	std::string buf((size_t)len + 1, '\0');
	int got = (int)SendMessage(hwnd, CB_GETLBTEXT, idx, (LPARAM)&buf[0]);
	if (got <= 0) return false;
	buf.resize((size_t)got);
	out = buf;
	return true;
}

// Snapshot the focused widget's value/text state for ATK. Reads SWELL
// messages directly — kept in C++ so linuxa11y_atk.c stays free of SWELL
// dependencies. Returns the text the user should hear; populates info for
// AtkValue/AtkText.
static std::string snapshotControlState(HWND hwnd, const char* cls,
		const char* fallbackText, OsaraControlInfo& info) {
	std::memset(&info, 0, sizeof(info));
	std::string spokenName = fallbackText ? fallbackText : "";

	if (!cls || !*cls) {
		return spokenName;
	}

	if (strcasecmp(cls, "msctls_trackbar32") == 0) {
		// SWELL's generic trackbar exposes TBM_GETPOS but not GETRANGEMIN/MAX,
		// so we can report the current value but not the range. Setting
		// value_min == value_max signals "unknown range" to the ATK side,
		// which then declines to report a range to Orca.
		info.has_value = 1;
		info.value_cur = (double)SendMessage(hwnd, TBM_GETPOS, 0, 0);
		info.value_min = 0.0;
		info.value_max = 0.0;
		return spokenName;
	}

	if (strcasecmp(cls, "SysListView32") == 0) {
		// GetWindowText on a list view returns nothing useful; pull the
		// focused row's first-column text so the user hears the selection
		// instead of silence.
		int focused = ListView_GetNextItem(hwnd, -1, LVNI_FOCUSED);
		if (focused < 0) {
			focused = ListView_GetNextItem(hwnd, -1, LVNI_SELECTED);
		}
		if (focused >= 0) {
			char itemBuf[512];
			itemBuf[0] = '\0';
			ListView_GetItemText(hwnd, focused, 0, itemBuf, (int)sizeof(itemBuf));
			if (itemBuf[0]) {
				spokenName = itemBuf;
			}
		}
		return spokenName;
	}

	if (strcasecmp(cls, "SysTreeView32") == 0) {
		// REAPER's Preferences uses a tree view for the category list. The
		// tree itself has no useful window text; we need the currently
		// selected node's label.
		HTREEITEM sel = TreeView_GetSelection(hwnd);
		if (sel) {
			char itemBuf[512];
			itemBuf[0] = '\0';
			TVITEM tvi;
			std::memset(&tvi, 0, sizeof(tvi));
			// SWELL's TreeView_GetItem returns FALSE unless TVIF_HANDLE is in
			// the mask (it checks both the flag and hItem before touching any
			// other fields). Win32's commctrl is more forgiving — this is a
			// genuine SWELL-only quirk.
			tvi.mask = TVIF_TEXT | TVIF_HANDLE;
			tvi.hItem = sel;
			tvi.pszText = itemBuf;
			tvi.cchTextMax = (int)sizeof(itemBuf);
			if (TreeView_GetItem(hwnd, &tvi) && itemBuf[0]) {
				spokenName = itemBuf;
			}
		}
		return spokenName;
	}

	if (strcasecmp(cls, "Button-Check") == 0 ||
			strcasecmp(cls, "Button-Radio") == 0) {
		// fallbackText is the button's window text — that's the spoken
		// label. The check state is what tells Orca to say "checked" /
		// "not checked" / "partially checked".
		info.has_check = 1;
		info.check_state = (int)SendMessage(hwnd, BM_GETCHECK, 0, 0);
		return spokenName;
	}

	if (strcasecmp(cls, "Edit") == 0) {
		// The window text is the edit's current contents; expose it through
		// AtkText so Orca can navigate it character-by-character if asked.
		if (!spokenName.empty()) {
			info.text = spokenName.c_str();
		}
		return spokenName;
	}

	if (strcasecmp(cls, "ComboBox") == 0) {
		// GetWindowText returns the currently selected item for dropdown-
		// style combos. Falling back to CB_GETCURSEL+CB_GETLBTEXT covers
		// the cases where the editbox of an editable combo is empty.
		if (spokenName.empty()) {
			std::string item;
			if (comboItemText(hwnd, (int)SendMessage(hwnd, CB_GETCURSEL, 0, 0),
					item)) {
				spokenName = item;
			}
		}
		return spokenName;
	}

	if (strcasecmp(cls, "ListBox") == 0) {
		// Same story as the list view: the window text is useless, what the
		// user needs is the currently selected row.
		int sel = (int)SendMessage(hwnd, LB_GETCURSEL, 0, 0);
		if (sel >= 0) {
			int len = (int)SendMessage(hwnd, LB_GETTEXTLEN, sel, 0);
			if (len > 0) {
				std::string buf((size_t)len + 1, '\0');
				// LB_GETTEXT has no length argument — the caller is expected
				// to have sized the buffer from LB_GETTEXTLEN first.
				int got = (int)SendMessage(hwnd, LB_GETTEXT, sel,
					(LPARAM)&buf[0]);
				if (got > 0) {
					buf.resize((size_t)got);
					spokenName = buf;
				}
			}
		}
		return spokenName;
	}

	if (strcasecmp(cls, "SysTabControl32") == 0) {
		// SWELL keeps tab labels in tabControlState::m_tabs inside the
		// window's private data, and exposes no getter for them —
		// TabCtrl_InsertItem writes labels in, nothing reads them back out.
		// Since REAPER supplies libSwell.so at runtime (SWELL_PROVIDED_BY_APP),
		// we can't safely assume that struct's layout to dig them out either.
		//
		// So report position instead of label: "2 of 5" plus the
		// PAGE_TAB_LIST role is still enough to navigate by, where silence
		// isn't. If SWELL ever grows TabCtrl_GetItem, read the label here.
		int sel = TabCtrl_GetCurSel(hwnd);
		int count = TabCtrl_GetItemCount(hwnd);
		if (sel >= 0 && count > 0) {
			info.has_value = 1;
			info.value_cur = (double)(sel + 1);
			info.value_min = 1.0;
			info.value_max = (double)count;
			if (spokenName.empty()) {
				char posBuf[64];
				snprintf(posBuf, sizeof(posBuf), "%d of %d", sel + 1, count);
				spokenName = posBuf;
			}
		}
		return spokenName;
	}

	// Deliberately not handled: msctls_progress32. SWELL's generic progress
	// bar implements PBM_SETRANGE/SETPOS/DELTAPOS but no PBM_GETPOS, so
	// there is no way to read the current value back. The role alone still
	// gets announced via role_from_class().

	return spokenName;
}

// Identifier of whichever child is "selected" within hwnd, so the poller can
// notice arrow-key navigation that doesn't move focus off the container.
// Returns 0 when not applicable.
static uintptr_t innerSelectionId(HWND hwnd, const char* cls) {
	if (!cls || !*cls) return 0;
	if (strcasecmp(cls, "SysListView32") == 0) {
		int sel = ListView_GetNextItem(hwnd, -1, LVNI_FOCUSED);
		if (sel < 0) sel = ListView_GetNextItem(hwnd, -1, LVNI_SELECTED);
		// +1 so 0 stays reserved for "no selection / unknown."
		return sel < 0 ? 0 : (uintptr_t)(sel + 1);
	}
	if (strcasecmp(cls, "SysTreeView32") == 0) {
		return (uintptr_t)TreeView_GetSelection(hwnd);
	}
	if (strcasecmp(cls, "ListBox") == 0) {
		int sel = (int)SendMessage(hwnd, LB_GETCURSEL, 0, 0);
		return sel < 0 ? 0 : (uintptr_t)(sel + 1);
	}
	if (strcasecmp(cls, "ComboBox") == 0) {
		// Changing a closed combo's selection with the arrow keys never moves
		// focus, so without this the new value is never spoken. Combos are
		// everywhere in REAPER's dialogs, so this matters more than the
		// list/tree cases it was originally written for.
		int sel = (int)SendMessage(hwnd, CB_GETCURSEL, 0, 0);
		return sel < 0 ? 0 : (uintptr_t)(sel + 1);
	}
	if (strcasecmp(cls, "SysTabControl32") == 0) {
		int sel = TabCtrl_GetCurSel(hwnd);
		return sel < 0 ? 0 : (uintptr_t)(sel + 1);
	}
	return 0;
}

// Strip Windows-style mnemonic ampersands ("&File" → "File") so the screen
// reader doesn't say "and-file". A literal "&&" stays as a single "&".
static std::string stripMnemonics(const char* s) {
	std::string out;
	if (!s) return out;
	for (size_t i = 0; s[i]; i++) {
		if (s[i] == '&') {
			if (s[i + 1] == '&') {
				out += '&';
				i++;
			}
			continue;
		}
		out += s[i];
	}
	return out;
}

// Read item text + state from a SWELL menu. byPos index.
static bool readMenuItem(HMENU menu, int idx, std::string& text,
		unsigned int& fType, unsigned int& fState, HMENU* subMenu = nullptr,
		std::string* raw = nullptr) {
	char buf[256];
	buf[0] = '\0';
	MENUITEMINFO mi{};
	mi.cbSize = sizeof(mi);
	mi.fMask = MIIM_TYPE | MIIM_STATE | MIIM_SUBMENU;
	mi.dwTypeData = buf;
	mi.cch = sizeof(buf);
	if (!GetMenuItemInfo(menu, idx, TRUE, &mi)) return false;
	fType = mi.fType;
	fState = mi.fState;
	if (subMenu) *subMenu = mi.hSubMenu;
	// The raw label still carries its '&' mnemonic marker, which the
	// type-to-jump mirror below needs; the spoken text must not.
	if (raw) *raw = buf;
	text = stripMnemonics(buf);
	return true;
}

// Build what the user should actually hear for a menu item. We're pushing a
// plain string through the announcement channel rather than exposing each item
// as an AtkObject with its own role and state, so anything Orca would normally
// infer from the accessible (toggled, has-submenu) has to be spelled out here.
//
// These strings are English-only for now; OSARA's translate() lives behind
// osara.h, which this file deliberately doesn't include (see the header
// comment). Worth wiring up if the port ever gets localised.
static std::string describeMenuItem(const std::string& text,
		unsigned int fType, unsigned int fState, HMENU subMenu) {
	std::string out = text;
	if (fState & MF_CHECKED) {
		// MFT_RADIOCHECK marks a mutually-exclusive group, which reads better
		// as "selected" than "checked" — same distinction as radio vs check.
		out += (fType & MFT_RADIOCHECK) ? " selected" : " checked";
	}
	if (subMenu) {
		out += " submenu";
	}
	return out;
}

// Mirror SWELL's "walk forward / backward skipping separators and grayed
// items" logic. `from` may be -1 (before first) or count (after last) to
// search from one end. Returns new index, or -1 if no valid item.
static int findNextMenuItem(HMENU menu, int from, int dir) {
	int count = GetMenuItemCount(menu);
	if (count <= 0) return -1;
	int l = from;
	for (int tries = 0; tries < count + 1; tries++) {
		l += dir;
		if (l < 0) l = count - 1;
		else if (l >= count) l = 0;
		std::string itemText;
		unsigned int fType = 0, fState = 0;
		if (!readMenuItem(menu, l, itemText, fType, fState)) continue;
		if (fType & MFT_SEPARATOR) continue;
		if (fState & MF_GRAYED) continue;
		return l;
	}
	return -1;
}

// Mirror SWELL's type-to-jump (swell-menu-generic.cpp, the WM_KEYDOWN
// alphanumeric branch). It searches forward from sel_vis+1, wrapping: first
// over the mnemonic characters (the letter after '&'), then, if nothing
// matched, over the first character of each label.
//
// Without this our sel_vis mirror desynchronises the moment the user types a
// letter in a menu, and every subsequent arrow key announces the wrong item.
static int findMenuItemByChar(HMENU menu, int from, char ch) {
	int count = GetMenuItemCount(menu);
	if (count <= 0) return -1;
	const char want = (char)toupper((unsigned char)ch);

	for (int pass = 0; pass < 2; pass++) {
		const bool prefixMode = (pass == 0);
		int offs = from + 1;
		if (offs < 0 || offs >= count) offs = 0;
		for (int i = 0; i < count; i++) {
			std::string text, raw;
			unsigned int fType = 0, fState = 0;
			if (readMenuItem(menu, offs, text, fType, fState, nullptr, &raw) &&
					!(fType & MFT_SEPARATOR) && !(fState & MF_GRAYED) &&
					!raw.empty()) {
				const char* p = raw.c_str();
				if (prefixMode) {
					// Advance to the mnemonic character: the one after a lone
					// '&'. A doubled '&&' is a literal ampersand, not a marker.
					while (*p) {
						if (*p++ == '&') {
							if (*p != '&') break;
							p++;
						}
					}
				}
				if (*p && (char)toupper((unsigned char)*p) == want) {
					return offs;
				}
			}
			if (++offs >= count) offs = 0;
		}
	}
	return -1;
}

// Win32 / SWELL use the single "Button" class for push buttons, check boxes,
// radio buttons, and group boxes; the low nibble of GWL_STYLE picks which.
// Translate that into a pseudo-class string so the ATK side can pick the
// right role (CHECK_BOX vs RADIO_BUTTON vs PUSH_BUTTON vs PANEL).
static void refineButtonClass(HWND hwnd, char* classBuf, size_t bufLen) {
	if (!hwnd || strcasecmp(classBuf, "Button") != 0) return;
	LONG style = GetWindowLong(hwnd, GWL_STYLE);
	int t = style & 0x0F;
	// SWELL only #defines the AUTO variants (3, 6, 9), but Win32 dialog
	// resources can still encode BS_CHECKBOX(2), BS_RADIOBUTTON(4), and
	// BS_3STATE(5). Handle both forms.
	const char* repl = nullptr;
	if (t == 2 || t == 3 || t == 5 || t == 6) {
		repl = "Button-Check";
	} else if (t == 4 || t == 9) {
		repl = "Button-Radio";
	} else if (style & BS_GROUPBOX) {
		repl = "Button-Group";
	}
	if (repl) {
		strncpy(classBuf, repl, bufLen - 1);
		classBuf[bufLen - 1] = '\0';
	}
}

// Top-level ancestor of hwnd. SWELL has no GetAncestor(GA_ROOT), so walk the
// parent chain by hand.
static HWND rootWindow(HWND hwnd) {
	if (!hwnd) return nullptr;
	HWND cur = hwnd;
	while (HWND p = GetParent(cur)) {
		cur = p;
	}
	return cur;
}

static void CALLBACK focusPollProc(HWND, UINT, UINT_PTR, DWORD) {
	HWND cur = GetFocus();
	char classBuf[64];
	classBuf[0] = '\0';
	if (cur) {
		GetClassName(cur, classBuf, (int)sizeof(classBuf));
		refineButtonClass(cur, classBuf, sizeof(classBuf));
	}

	uintptr_t innerSel = cur ? innerSelectionId(cur, classBuf) : 0;
	bool focusChanged = (cur != lastFocus);
	bool selectionChanged = (innerSel != lastInnerSelection);
	if (!focusChanged && !selectionChanged) {
		return;
	}
	lastFocus = cur;
	lastInnerSelection = innerSel;
	if (!cur || cur == focusHookOwner) {
		// No focus, or focus is on REAPER's own top-level frame.
		return;
	}

	char textBuf[1024];
	textBuf[0] = '\0';
	GetWindowText(cur, textBuf, (int)sizeof(textBuf));

	if (debugLogEnabled()) {
		fprintf(stderr,
			"OSARA: focus hwnd=%p class='%s' text='%.80s' innerSel=%lu changed=%s\n",
			(void*)cur, classBuf, textBuf, (unsigned long)innerSel,
			focusChanged ? "focus" : "selection");
		fflush(stderr);
	}

	// SWELL menu popups are first-class HWNDs; their HMENU is stashed in
	// GWLP_USERDATA. Seed our parallel sel_vis tracker so handleMenuNav can
	// announce items as the user arrows through. We deliberately don't
	// announce anything yet — SWELL initializes sel_vis to -1, so the first
	// Down arrow is the natural moment to speak the first item.
	if (strcmp(classBuf, "__SWELL_MENU") == 0) {
		// Each popup gets a fresh HWND, so entries for closed menus are dead
		// weight. Harmless per-entry, but a long session opens a lot of menus
		// and nothing else ever removes them — drop them as we go.
		for (auto it = g_menuSel.begin(); it != g_menuSel.end(); ) {
			it = IsWindow(it->first) ? std::next(it) : g_menuSel.erase(it);
		}
		g_menuSel[cur] = -1;
		return;
	}

	// A dialog opening moves focus to its first control, which we'd otherwise
	// announce with no indication of what dialog it belongs to. Win32's dialog
	// manager and the Mac accessibility API both announce the window title on
	// activation; SWELL does not, so do it here. Only fires when the top-level
	// ancestor actually changes, so tabbing within a dialog stays quiet.
	//
	// Deliberately below the __SWELL_MENU check: menu popups are top-level
	// windows too, and letting them through would set lastDialog to the popup
	// and re-announce the dialog title every time a context menu closed.
	if (focusChanged) {
		HWND root = rootWindow(cur);
		if (root && root != focusHookOwner && root != lastDialog) {
			char titleBuf[512];
			titleBuf[0] = '\0';
			GetWindowText(root, titleBuf, (int)sizeof(titleBuf));
			std::string title = stripMnemonics(titleBuf);
			if (!title.empty()) {
				announce(title, true);
			}
		}
		lastDialog = root;
	}

	OsaraControlInfo info{};
	std::string spoken = snapshotControlState(cur, classBuf, textBuf, info);

	if (linuxa11y_atk_is_ready()) {
		if (focusChanged) {
			linuxa11y_atk_set_focus(classBuf, spoken.c_str(), &info);
		} else {
			// Inner selection changed but the container HWND is the same.
			// Re-announcing via set_focus would churn the AT-SPI tree; just
			// fire an announcement with the new item's text. Interrupting,
			// because the user is arrowing and wants the current item now,
			// not after the previous one finishes.
			if (!spoken.empty()) {
				linuxa11y_atk_announce(spoken.c_str(), 1);
			}
		}
		return;
	}

	// Fallback path: no AT-SPI bus. Speech-dispatcher only.
	if (!conn || spoken.empty()) {
		return;
	}
	spd_cancel(conn);
	spd_say(conn, SPD_IMPORTANT, spoken.c_str());
}

int handleMenuNav(void* msgPtr) {
	MSG* msg = static_cast<MSG*>(msgPtr);
	if (!msg || msg->message != WM_KEYDOWN) return 0;
	HWND hwnd = msg->hwnd;
	if (!hwnd) return 0;
	char cls[64];
	cls[0] = '\0';
	GetClassName(hwnd, cls, (int)sizeof(cls));
	if (strcmp(cls, "__SWELL_MENU") != 0) return 0;

	// SWELL on Linux uses GetWindowLong (LONG_PTR-wide) for the userdata
	// slot; there's no GetWindowLongPtr alias here.
	HMENU menu = (HMENU)(uintptr_t)GetWindowLong(hwnd, GWL_USERDATA);
	if (!menu) return 0;

	auto it = g_menuSel.find(hwnd);
	int cur = (it != g_menuSel.end()) ? it->second : -1;
	int count = GetMenuItemCount(menu);
	int next = -1;
	switch (msg->wParam) {
		case VK_DOWN:
			next = findNextMenuItem(menu, cur, +1);
			break;
		case VK_UP:
			next = findNextMenuItem(menu, cur < 0 ? count : cur, -1);
			break;
		case VK_HOME:
			next = findNextMenuItem(menu, -1, +1);
			break;
		case VK_END:
			next = findNextMenuItem(menu, count, -1);
			break;
		default:
			// Type-to-jump. SWELL moves the highlight on plain alphanumeric
			// keys, so we have to follow it or our mirror goes stale.
			if ((msg->wParam >= 'A' && msg->wParam <= 'Z') ||
					(msg->wParam >= '0' && msg->wParam <= '9')) {
				next = findMenuItemByChar(menu, cur, (char)msg->wParam);
				break;
			}
			return 0;
	}
	if (next < 0) return 0;
	g_menuSel[hwnd] = next;

	std::string itemText;
	unsigned int fType = 0, fState = 0;
	HMENU subMenu = nullptr;
	if (readMenuItem(menu, next, itemText, fType, fState, &subMenu) &&
			!itemText.empty()) {
		announce(describeMenuItem(itemText, fType, fState, subMenu), true);
	}
	// Don't consume the key — SWELL still needs to update its own sel_vis
	// and repaint the popup. Our hook just listens.
	return 0;
}

int handleEnterKey(void* msgPtr) {
	MSG* msg = static_cast<MSG*>(msgPtr);
	if (!msg || msg->message != WM_KEYDOWN || msg->wParam != VK_RETURN) {
		return 0;
	}
	// Modifier check: only plain Enter. Ctrl+Enter, Alt+Enter, Shift+Enter
	// are reserved for keymap actions.
	if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) ||
			(GetAsyncKeyState(VK_MENU) & 0x8000) ||
			(GetAsyncKeyState(VK_SHIFT) & 0x8000)) {
		return 0;
	}
	HWND focus = GetFocus();
	if (!focus) return 0;

	char cls[64];
	cls[0] = '\0';
	GetClassName(focus, cls, (int)sizeof(cls));
	if (strcasecmp(cls, "Button") != 0) {
		// Only handle focused buttons. Everything else keeps SWELL's own
		// Enter behaviour, which for a top-level dialog is "click the
		// BS_DEFPUSHBUTTON child" (swell-wnd-generic.cpp, the WM_KEYDOWN
		// branch near the end of the dialog wndproc). That's already the
		// right answer for edits, lists and trees.
		return 0;
	}

	// "Button" covers push buttons, check boxes, radio buttons and group
	// boxes; only a plain push button should activate on Enter. On Win32 a
	// focused check box ignores Enter and the dialog's default button fires
	// instead — Space is what toggles it. Matching SWELL's own test here
	// (swell-wnd-generic.cpp: `if (!(hwnd->m_style & 0xf))`), a low style
	// nibble of 0 means plain push button.
	if (GetWindowLong(focus, GWL_STYLE) & 0x0F) {
		return 0;
	}

	HWND parent = GetParent(focus);
	if (!parent) return 0;
	int id = GetWindowLong(focus, GWL_ID);
	// BN_CLICKED == 0; high word is the notification code, low word is the
	// control id. This matches what SWELL synthesizes when a button is
	// actually clicked.
	//
	// Consuming the key (-1) is the point: left alone, SWELL would activate
	// the dialog's *default* button rather than the focused one, so Enter on
	// a focused Cancel would fire OK.
	SendMessage(parent, WM_COMMAND, MAKEWPARAM(id, 0), (LPARAM)focus);
	return -1;
}

void startFocusHook(HWND mainHwnd) {
	if (focusTimerId) {
		return;
	}
	focusHookOwner = mainHwnd;
	focusTimerId = SetTimer(mainHwnd, (UINT_PTR)&focusPollProc,
		FOCUS_POLL_MS, focusPollProc);
}

void stopFocusHook() {
	if (focusTimerId && focusHookOwner) {
		KillTimer(focusHookOwner, focusTimerId);
	}
	focusTimerId = 0;
	focusHookOwner = nullptr;
	lastFocus = nullptr;
	lastInnerSelection = 0;
	lastDialog = nullptr;
	g_menuSel.clear();
}

} // namespace LinuxA11yWrapper
