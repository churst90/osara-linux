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
#include <vector>
#include <functional>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#include <swell.h>
#pragma clang diagnostic pop

#include "linuxa11y_wrapper.h"
#include "linuxa11y_atk.h"
#include <glib.h>
#include <libspeechd.h>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <map>

bool isTrackViewWindow(HWND hwnd); // reaper_osara.cpp

namespace LinuxA11yWrapper {

// speech-dispatcher only fires when the ATK bridge isn't usable (e.g. no
// AT-SPI bus, headless test session). When Orca is running we go silent
// here so the user doesn't hear two voices.
static SPDConnection* conn = nullptr;
static HWND focusHookOwner = nullptr;
static UINT_PTR focusTimerId = 0;
static HWND lastFocus = nullptr;
static void (*focusCallback)(HWND, long) = nullptr;
// Identifier of the focused/selected child *within* the current focused
// widget — list view row index for SysListView32, HTREEITEM (cast through
// uintptr_t) for SysTreeView32. Lets the poller detect "user arrowed to a
// different item without focus leaving the control."
static uintptr_t lastInnerSelection = 0;
// The refined class of lastFocus, so focusSource can ask for its inner
// selection without looking the class up on every main loop iteration.
static char lastFocusClass[64] = "";
// Top-level window that owned the last focused control, so we can announce a
// dialog's title once when focus first enters it rather than on every tab.
static HWND lastDialog = nullptr;
// Per-popup mirror of SWELL's private HMENU__::sel_vis. SWELL doesn't
// expose the highlighted item index, so we replay its key-handling logic in
// parallel and look up item text via GetMenuItemInfo. Entries are keyed by
// the __SWELL_MENU HWND — stale entries are harmless (each popup gets a
// fresh HWND).
static std::map<HWND, int> g_menuSel;
// What menuSignature gave at the last poll.
static uintptr_t lastMenuSignature = 0;
// Value texts set by OSARA for controls whose window text says nothing (the
// Parameters dialog's slider), by control; see setValueText.
static std::map<HWND, std::string> g_valueTexts;
// Descriptions set by OSARA for controls, such as a Preferences control's
// help text, by control; see setDescription.
static std::map<HWND, std::string> g_descriptions;

static bool debugLogEnabled() {
	static int cached = -1;
	if (cached < 0) {
		const char* env = std::getenv("OSARA_DEBUG");
		cached = (env && env[0] && env[0] != '0') ? 1 : 0;
	}
	return cached != 0;
}

// Polling interval for the timer half of focus tracking. A focus or selection
// change is normally caught sooner, by focusSource below, as soon as SWELL has
// handled the event that made it; the timer remains as a backstop.
static constexpr UINT FOCUS_POLL_MS = 100;
// The GSource that reports focus changes as they happen; see attachFocusSource.
static GSource* focusSource = nullptr;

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

// The static label immediately before hwnd among its siblings, as Win32's
// accessibility names a control that has no text of its own; NULL when the
// previous sibling is not a label with text.
static HWND labelBefore(HWND hwnd) {
	HWND prev = GetWindow(hwnd, GW_HWNDPREV);
	if (!prev) return nullptr;
	char cls[64];
	cls[0] = '\0';
	GetClassName(prev, cls, (int)sizeof(cls));
	if (strcasecmp(cls, "Static") != 0) return nullptr;
	char text[512];
	text[0] = '\0';
	GetWindowText(prev, text, (int)sizeof(text));
	return text[0] ? prev : nullptr;
}

static std::string labelText(HWND label) {
	if (!label) return "";
	char text[512];
	text[0] = '\0';
	GetWindowText(label, text, (int)sizeof(text));
	return stripMnemonics(text);
}

// One control of the window, as the ATK side gets it (OsaraControlSnapshot),
// with its strings kept here.
struct ControlRecord {
	HWND hwnd = nullptr;
	std::string cls;
	// The accessible name.
	std::string name;
	// The static label naming the control, if any.
	HWND label = nullptr;
	bool enabled = true;
	// AtkText contents (edits).
	std::string text;
	bool hasText = false;
	// AtkValue text (the Parameters dialog's slider).
	std::string valueText;
	bool hasValueText = false;
	// The "valuetext" attribute (a combo box's choice).
	std::string valueAttr;
	bool hasValueAttr = false;
	OsaraControlInfo info{};
	// Items of lists and trees are not windows: their own key, and their
	// list's or tree's. 0 for a control, whose key is its HWND.
	uintptr_t key = 0;
	uintptr_t parentKey = 0;
	std::string description;
	int posInSet = 0;
	int setSize = 0;
	int level = 0;
	bool selected = false;
	int expandState = 0;

	uintptr_t keyForAtk() const { return key ? key : (uintptr_t)hwnd; }

	// What changing this control's selection should say: a combo box's
	// choice, or a tab control's position.
	const std::string& selectionText() const {
		return hasValueAttr ? valueAttr : name;
	}
};

// An edit's selection in characters; -1 and -1 when there is none. SWELL's
// EM_GETSEL reports the selection only, not the caret.
static void editSelection(HWND hwnd, int& start, int& end) {
	start = end = -1;
	int a = -1, b = -1;
	SendMessage(hwnd, EM_GETSEL, (WPARAM)&a, (LPARAM)&b);
	if (a >= 0 && b >= 0 && a != b) {
		start = a < b ? a : b;
		end = a < b ? b : a;
	}
}

// Describe one control for ATK: its name, label, state, value and text.
// Reads SWELL messages directly — kept in C++ so linuxa11y_atk.c stays free of
// SWELL dependencies. cls is the refined class (refineButtonClass).
static void describeControl(HWND hwnd, const char* cls, ControlRecord& rec) {
	rec.hwnd = hwnd;
	rec.cls = cls ? cls : "";
	rec.enabled = IsWindowEnabled(hwnd);
	auto description = g_descriptions.find(hwnd);
	if (description != g_descriptions.end()) {
		rec.description = description->second;
	}
	OsaraControlInfo& info = rec.info;
	std::memset(&info, 0, sizeof(info));
	char textBuf[1024];
	textBuf[0] = '\0';
	GetWindowText(hwnd, textBuf, (int)sizeof(textBuf));
	std::string spokenName = textBuf;

	if (!cls || !*cls) {
		rec.name = spokenName;
		return;
	}

	// A button's or label's text carries its mnemonic ("&Yes"), which a
	// screen reader would read as "and Yes".
	if (strncasecmp(cls, "Button", 6) == 0 || strcasecmp(cls, "Static") == 0) {
		spokenName = stripMnemonics(spokenName.c_str());
	}

	if (strcasecmp(cls, "msctls_trackbar32") == 0) {
		// SWELL's generic trackbar exposes TBM_GETPOS but not GETRANGEMIN/MAX,
		// so we can report the current value but not the range. Setting
		// value_min == value_max signals "unknown range" to the ATK side.
		info.has_value = 1;
		info.value_cur = (double)SendMessage(hwnd, TBM_GETPOS, 0, 0);
		info.value_min = 0.0;
		info.value_max = 0.0;
		auto valueText = g_valueTexts.find(hwnd);
		if (valueText != g_valueTexts.end()) {
			rec.valueText = valueText->second;
			rec.hasValueText = true;
		}
		// A slider has no text of its own. Win32 names it, as other controls
		// without text, after the label just before it in the dialog: the
		// "Value:" before the Parameters dialog's slider.
		rec.label = labelBefore(hwnd);
		if (spokenName.empty()) {
			spokenName = labelText(rec.label);
		}
		rec.name = spokenName;
		return;
	}

	if (strcasecmp(cls, "SysListView32") == 0 ||
			strcasecmp(cls, "SysTreeView32") == 0) {
		// Named by its label; the current row or node is an item inside it
		// (describeCurrentItem).
		rec.label = labelBefore(hwnd);
		rec.name = labelText(rec.label);
		return;
	}

	if (strcasecmp(cls, "Button-Check") == 0 ||
			strcasecmp(cls, "Button-Radio") == 0) {
		// fallbackText is the button's window text — that's the spoken
		// label. The check state is what tells Orca to say "checked" /
		// "not checked" / "partially checked".
		info.has_check = 1;
		info.check_state = (int)SendMessage(hwnd, BM_GETCHECK, 0, 0);
		rec.name = spokenName;
		return;
	}

	if (strcasecmp(cls, "Edit") == 0) {
		// The window text is the edit's contents, which AtkText gives; the
		// name is its label, as a native edit field's is.
		rec.text = spokenName;
		rec.hasText = true;
		rec.label = labelBefore(hwnd);
		rec.name = labelText(rec.label);
		const LONG style = GetWindowLong(hwnd, GWL_STYLE);
		info.read_only = (style & ES_READONLY) ? 1 : 0;
		info.multi_line = (style & ES_MULTILINE) ? 1 : 0;
		editSelection(hwnd, info.sel_start, info.sel_end);
		return;
	}

	if (strcasecmp(cls, "ComboBox") == 0) {
		// GetWindowText returns the currently selected item for dropdown-
		// style combos. Falling back to CB_GETCURSEL+CB_GETLBTEXT covers
		// the cases where the editbox of an editable combo is empty. The
		// choice goes in the "valuetext" attribute and the name is the
		// combo's label, as GTK 4 gives them, so a screen reader says the
		// label, the role, then the choice.
		if (spokenName.empty()) {
			std::string item;
			if (comboItemText(hwnd, (int)SendMessage(hwnd, CB_GETCURSEL, 0, 0),
					item)) {
				spokenName = item;
			}
		}
		rec.valueAttr = spokenName;
		rec.hasValueAttr = true;
		rec.label = labelBefore(hwnd);
		rec.name = labelText(rec.label);
		return;
	}

	if (strcasecmp(cls, "ListBox") == 0) {
		rec.label = labelBefore(hwnd);
		rec.name = labelText(rec.label);
		return;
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
		rec.name = spokenName;
		return;
	}

	// Deliberately not handled: msctls_progress32. SWELL's generic progress
	// bar implements PBM_SETRANGE/SETPOS/DELTAPOS but no PBM_GETPOS, so
	// there is no way to read the current value back. The role alone still
	// gets announced via role_from_class().

	// REAPER draws the track view, so it has no text.
	rec.name = spokenName.empty() && isTrackViewWindow(hwnd) ? "track view" : spokenName;
}

static bool isListLike(const char* cls) {
	return strcasecmp(cls, "SysListView32") == 0 || strcasecmp(cls, "SysTreeView32") == 0 ||
		strcasecmp(cls, "ListBox") == 0;
}

// Keys for items, which have no HWND: a list row by its index, a tree node
// by its HTREEITEM. Tag bits above any user-space address keep them apart
// from HWND keys and from each other.
static uintptr_t listItemKey(HWND list, int index) {
	return (uintptr_t)list ^ ((uintptr_t)(index + 1) << 48);
}

static uintptr_t treeItemKey(HTREEITEM item) {
	return (uintptr_t)item | ((uintptr_t)1 << 62);
}

// The row or node of a list, list box or tree that has its focus (or, failing
// that, its selection), as an item: name, other columns, place among its
// siblings, tree level and expansion. False when there is none.
static bool describeCurrentItem(HWND list, const char* cls, ControlRecord& item) {
	item.hwnd = list;
	item.parentKey = (uintptr_t)list;
	item.enabled = IsWindowEnabled(list);
	std::memset(&item.info, 0, sizeof(item.info));
	auto description = g_descriptions.find(list);
	if (description != g_descriptions.end()) {
		item.description = description->second;
	}
	if (strcasecmp(cls, "SysListView32") == 0) {
		int index = ListView_GetNextItem(list, -1, LVNI_FOCUSED);
		if (index < 0) index = ListView_GetNextItem(list, -1, LVNI_SELECTED);
		if (index < 0) return false;
		item.cls = "ListItem";
		item.key = listItemKey(list, index);
		char buf[512];
		buf[0] = '\0';
		ListView_GetItemText(list, index, 0, buf, (int)sizeof(buf));
		item.name = buf;
		// The other columns, with their headers, as Windows reads a report
		// view's row.
		HWND header = ListView_GetHeader(list);
		const int columns = header ? Header_GetItemCount(header) : 1;
		for (int col = 1; col < columns; ++col) {
			buf[0] = '\0';
			ListView_GetItemText(list, index, col, buf, (int)sizeof(buf));
			if (!buf[0]) continue;
			char headerBuf[256];
			headerBuf[0] = '\0';
			LVCOLUMN column;
			std::memset(&column, 0, sizeof(column));
			column.mask = LVCF_TEXT;
			column.pszText = headerBuf;
			column.cchTextMax = (int)sizeof(headerBuf);
			ListView_GetColumn(list, col, &column);
			if (!item.description.empty()) item.description += "; ";
			if (headerBuf[0]) {
				item.description += headerBuf;
				item.description += ": ";
			}
			item.description += buf;
		}
		item.posInSet = index + 1;
		item.setSize = ListView_GetItemCount(list);
		item.selected = (ListView_GetItemState(list, index, LVIS_SELECTED) & LVIS_SELECTED) != 0;
		return true;
	}
	if (strcasecmp(cls, "ListBox") == 0) {
		int index = (int)SendMessage(list, LB_GETCURSEL, 0, 0);
		if (index < 0) return false;
		item.cls = "ListItem";
		item.key = listItemKey(list, index);
		int len = (int)SendMessage(list, LB_GETTEXTLEN, index, 0);
		if (len > 0) {
			// LB_GETTEXT has no length argument — the caller is expected to
			// have sized the buffer from LB_GETTEXTLEN first.
			std::string buf((size_t)len + 1, '\0');
			int got = (int)SendMessage(list, LB_GETTEXT, index, (LPARAM)&buf[0]);
			if (got > 0) {
				buf.resize((size_t)got);
				item.name = buf;
			}
		}
		item.posInSet = index + 1;
		item.setSize = (int)SendMessage(list, LB_GETCOUNT, 0, 0);
		item.selected = true;
		return true;
	}
	if (strcasecmp(cls, "SysTreeView32") == 0) {
		HTREEITEM sel = TreeView_GetSelection(list);
		if (!sel) return false;
		item.cls = "TreeItem";
		item.key = treeItemKey(sel);
		char buf[512];
		buf[0] = '\0';
		TVITEM tvi;
		std::memset(&tvi, 0, sizeof(tvi));
		// SWELL's TreeView_GetItem returns FALSE unless TVIF_HANDLE is in the
		// mask (it checks both the flag and hItem before touching any other
		// fields). Win32's commctrl is more forgiving — this is a genuine
		// SWELL-only quirk.
		tvi.mask = TVIF_TEXT | TVIF_HANDLE | TVIF_STATE;
		tvi.hItem = sel;
		tvi.stateMask = TVIS_EXPANDED;
		tvi.pszText = buf;
		tvi.cchTextMax = (int)sizeof(buf);
		if (TreeView_GetItem(list, &tvi)) {
			item.name = buf;
		}
		HTREEITEM parent = TreeView_GetParent(list, sel);
		int level = 1;
		for (HTREEITEM p = parent; p; p = TreeView_GetParent(list, p)) ++level;
		item.level = level;
		int index = 0, count = 0;
		for (HTREEITEM sib = parent ? TreeView_GetChild(list, parent) : TreeView_GetRoot(list);
				sib; sib = TreeView_GetNextSibling(list, sib)) {
			++count;
			if (sib == sel) index = count;
		}
		item.posInSet = index;
		item.setSize = count;
		if (TreeView_GetChild(list, sel)) {
			item.expandState = (tvi.state & TVIS_EXPANDED) ? 2 : 1;
		}
		item.selected = true;
		return true;
	}
	return false;
}

// Window classes exposed as accessible controls; others (REAPER's own drawn
// windows, containers) are walked through but not exposed unless focused.
static bool isExposedClass(const char* cls) {
	static const char* const exposed[] = {
		"Button", "Button-Check", "Button-Radio", "Button-Group", "Edit",
		"ComboBox", "ListBox", "Static", "SysListView32", "SysTreeView32",
		"SysTabControl32", "msctls_trackbar32", "msctls_progress32",
		"msctls_updown32",
	};
	for (const char* name : exposed) {
		if (strcasecmp(cls, name) == 0) return true;
	}
	return false;
}

static void refineButtonClass(HWND hwnd, char* classBuf, size_t bufLen);

// Every visible control under parent, in the order SWELL keeps them (the
// dialog's order, which Tab follows), descending into child windows such as a
// Preferences page. A label with no text says nothing and is left out.
static void collectControls(HWND parent, HWND focus, std::vector<ControlRecord>& out) {
	for (HWND child = GetWindow(parent, GW_CHILD); child;
			child = GetWindow(child, GW_HWNDNEXT)) {
		if (!IsWindowVisible(child)) continue;
		char cls[64];
		cls[0] = '\0';
		GetClassName(child, cls, (int)sizeof(cls));
		refineButtonClass(child, cls, sizeof(cls));
		if (child == focus || isExposedClass(cls)) {
			ControlRecord rec;
			describeControl(child, cls, rec);
			if (child == focus || strcasecmp(cls, "Static") != 0 || !rec.name.empty()) {
				out.push_back(std::move(rec));
				if (isListLike(cls)) {
					ControlRecord item;
					if (describeCurrentItem(child, cls, item)) {
						out.push_back(std::move(item));
					}
				}
			}
		}
		collectControls(child, focus, out);
	}
}

static std::vector<HWND> openMenus();
static uintptr_t collectMenus(const std::vector<HWND>& menus, std::vector<ControlRecord>& out);
static uintptr_t menuSignature(const std::vector<HWND>& menus);

// Hand the window that holds the focus to ATK: all its controls, and which
// one has the focus (none when focus is the window itself).
static void syncWindow(HWND root, HWND focus) {
	std::vector<ControlRecord> records;
	collectControls(root, focus, records);
	if (focus && focus != root &&
			std::none_of(records.begin(), records.end(),
				[focus](const ControlRecord& r) { return r.hwnd == focus && !r.key; })) {
		// Focus on a control hidden or outside the walk: still expose it.
		char cls[64];
		cls[0] = '\0';
		GetClassName(focus, cls, (int)sizeof(cls));
		refineButtonClass(focus, cls, sizeof(cls));
		records.emplace_back();
		describeControl(focus, cls, records.back());
	}
	const uintptr_t menuFocus = collectMenus(openMenus(), records);
	std::vector<OsaraControlSnapshot> snapshots(records.size());
	for (size_t i = 0; i < records.size(); ++i) {
		const ControlRecord& rec = records[i];
		OsaraControlSnapshot& snap = snapshots[i];
		std::memset(&snap, 0, sizeof(snap));
		snap.key = rec.keyForAtk();
		snap.parentKey = rec.parentKey;
		snap.description = rec.description.empty() ? nullptr : rec.description.c_str();
		snap.posInSet = rec.posInSet;
		snap.setSize = rec.setSize;
		snap.level = rec.level;
		snap.selected = rec.selected ? 1 : 0;
		snap.expandState = rec.expandState;
		snap.classHint = rec.cls.c_str();
		snap.name = rec.name.c_str();
		snap.labelKey = (uintptr_t)rec.label;
		snap.enabled = rec.enabled ? 1 : 0;
		snap.valueAttr = rec.hasValueAttr ? rec.valueAttr.c_str() : nullptr;
		snap.info = rec.info;
		snap.info.text = rec.hasText ? rec.text.c_str() : nullptr;
		snap.info.value_text = rec.hasValueText ? rec.valueText.c_str() : nullptr;
	}
	// In a list or tree, the focus is on its current item, as in a native
	// toolkit: that is what a screen reader reads, with its place in the list.
	uintptr_t focusKey = focus == root ? 0 : (uintptr_t)focus;
	for (const ControlRecord& rec : records) {
		if (rec.key && rec.hwnd == focus) {
			focusKey = rec.key;
			break;
		}
	}
	// An open menu, or the item it highlights, has the focus.
	if (menuFocus) focusKey = menuFocus;
	linuxa11y_atk_sync_window(snapshots.data(), (int)snapshots.size(), focusKey);
}

// Identifier of whichever child is "selected" within hwnd, so the poller can
// notice arrow-key navigation that doesn't move focus off the container.
// Returns 0 when not applicable.
static uintptr_t innerSelectionId(HWND hwnd, const char* cls) {
	if (!cls || !*cls) return 0;
	if (strcasecmp(cls, "SysListView32") == 0) {
		int sel = ListView_GetNextItem(hwnd, -1, LVNI_FOCUSED);
		if (sel < 0) sel = ListView_GetNextItem(hwnd, -1, LVNI_SELECTED);
		if (sel < 0) return 0;
		// +1 so 0 stays reserved for "no selection / unknown"; whether the row
		// is selected too, which Control+Space toggles.
		const bool selected = ListView_GetItemState(hwnd, sel, LVIS_SELECTED) & LVIS_SELECTED;
		return ((uintptr_t)(sel + 1) << 1) | (selected ? 1 : 0);
	}
	if (strcasecmp(cls, "SysTreeView32") == 0) {
		// The node, and whether it is expanded (Right and Left change that).
		HTREEITEM sel = TreeView_GetSelection(hwnd);
		if (!sel) return 0;
		TVITEM tvi;
		std::memset(&tvi, 0, sizeof(tvi));
		tvi.mask = TVIF_HANDLE | TVIF_STATE;
		tvi.hItem = sel;
		tvi.stateMask = TVIS_EXPANDED;
		TreeView_GetItem(hwnd, &tvi);
		return (uintptr_t)sel ^ ((tvi.state & TVIS_EXPANDED) ? 1 : 0);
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
	if (strcasecmp(cls, "Button-Check") == 0 || strcasecmp(cls, "Button-Radio") == 0) {
		// Space toggles a check box without moving the focus.
		return (uintptr_t)SendMessage(hwnd, BM_GETCHECK, 0, 0) + 1;
	}
	if (strcasecmp(cls, "Edit") == 0) {
		// Typing changes the text, and selecting the selection.
		char text[4096];
		text[0] = '\0';
		GetWindowText(hwnd, text, (int)sizeof(text));
		int a, b;
		editSelection(hwnd, a, b);
		return (uintptr_t)std::hash<std::string>{}(text) ^
			((uintptr_t)(a + 1) << 40) ^ ((uintptr_t)(b + 1) << 20) ^ 1;
	}
	return 0;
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

// Mirror SWELL's Page Up / Page Down (swell-menu-generic.cpp, the VK_PRIOR and
// VK_NEXT halves of the VK_UP and VK_DOWN branches): ten steps over items that
// are neither separators nor grayed, stopping at the ends instead of wrapping.
// Returns from when no step was possible.
static int pageMenuItem(HMENU menu, int from, int dir) {
	int count = GetMenuItemCount(menu);
	int l = from;
	for (int step = 0; step < 10; step++) {
		int next = -1;
		for (int i = l + dir; i >= 0 && i < count; i += dir) {
			std::string itemText;
			unsigned int fType = 0, fState = 0;
			if (!readMenuItem(menu, i, itemText, fType, fState)) continue;
			if ((fType & MFT_SEPARATOR) || (fState & MF_GRAYED)) continue;
			next = i;
			break;
		}
		if (next < 0) break;
		l = next;
	}
	return l;
}

// Where SWELL starts a popup's highlight. TrackPopupMenu leaves sel_vis at
// -1 (nothing) except for a combo box's list, which opens on the combo's
// current item: the combo passes its selection in (swell-wnd-generic.cpp,
// popupMenu; swell-menu-generic.cpp, TrackPopupMenu). Starting at -1 there
// put every announcement a few items away from the real highlight, so Enter
// chose an item other than the one spoken.
static int initialMenuSel(HWND menuWnd) {
	HWND owner = (HWND)GetProp(menuWnd, "SWELL_MenuOwner");
	if (!owner) return -1;
	char ownerClass[64];
	ownerClass[0] = '\0';
	GetClassName(owner, ownerClass, (int)sizeof(ownerClass));
	if (strcasecmp(ownerClass, "ComboBox") != 0) return -1;
	return (int)SendMessage(owner, CB_GETCURSEL, 0, 0);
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
// parent chain by hand. As on Win32, SWELL's GetParent() of a top-level
// window returns its owner (swell-wnd-generic.cpp: m_parent, else m_owner),
// so stop at a window whose parent is only its owner: otherwise every owned
// dialog resolves to REAPER's main window.
static HWND rootWindow(HWND hwnd) {
	if (!hwnd) return nullptr;
	HWND cur = hwnd;
	while (HWND p = GetParent(cur)) {
		if (p == GetWindow(cur, GW_OWNER)) {
			break;
		}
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
	const std::vector<HWND> menus = openMenus();
	const uintptr_t menuSig = menuSignature(menus);
	bool menusChanged = (menuSig != lastMenuSignature);
	if (!focusChanged && !selectionChanged && !menusChanged) {
		return;
	}
	const uintptr_t prevInnerSel = lastInnerSelection;
	lastMenuSignature = menuSig;
	lastFocus = cur;
	lastInnerSelection = innerSel;
	std::strncpy(lastFocusClass, classBuf, sizeof(lastFocusClass) - 1);
	lastFocusClass[sizeof(lastFocusClass) - 1] = '\0';
	if (!cur) {
		// SWELL reports no focus while another application has the keyboard.
		// REAPER's window stops being the active one, and the next focus
		// enters it afresh, so screen readers hear it activate again.
		if (focusChanged && linuxa11y_atk_is_ready()) {
			linuxa11y_atk_leave_app();
			lastDialog = nullptr;
		}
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

	// A popup menu reports its owner as the focus (SWELL's GetFocus); one
	// that does not have an owner is followed through openMenus below.
	if (strcmp(classBuf, "__SWELL_MENU") == 0) {
		return;
	}

	// What Win32 would report as a focus event, for OSARA's own handling. In a
	// list view, Win32 focuses the focused item rather than the list, and
	// moving to another item focuses that; selecting the same item again
	// (Control+Space) is not a focus change.
	if (focusCallback && menus.empty()) {
		const bool isList = strcasecmp(classBuf, "SysListView32") == 0;
		if (focusChanged || (isList && (innerSel >> 1) != (prevInnerSel >> 1))) {
			const long childId = isList ?
				ListView_GetNextItem(cur, -1, LVNI_FOCUSED) + 1 : 0;
			focusCallback(cur, childId);
		}
	}

	// A dialog opening moves focus to its first control, which we'd otherwise
	// announce with no indication of what dialog it belongs to. When focus
	// enters a different top-level, expose it as the active window: screen
	// readers speak its title as it activates, as Win32 and the Mac
	// accessibility API make them do, and NVDA-style screen readers accept
	// focus events only from the application that owns the active window.
	// Without AT-SPI, the speech-dispatcher fallback speaks a dialog's title.
	// Only fires when the top-level ancestor actually changes, so tabbing
	// within a dialog stays quiet.
	//
	// Deliberately below the __SWELL_MENU check: menu popups are top-level
	// windows too, and letting them through would set lastDialog to the popup
	// and re-announce the dialog title every time a context menu closed.
	HWND root = rootWindow(cur);
	if (focusChanged) {
		if (root && root != lastDialog) {
			char titleBuf[512];
			titleBuf[0] = '\0';
			GetWindowText(root, titleBuf, (int)sizeof(titleBuf));
			std::string title = stripMnemonics(titleBuf);
			if (debugLogEnabled()) {
				fprintf(stderr, "OSARA: window hwnd=%p main=%d title='%.80s'\n",
					(void*)root, root == focusHookOwner ? 1 : 0, title.c_str());
				fflush(stderr);
			}
			if (linuxa11y_atk_is_ready()) {
				linuxa11y_atk_enter_window(title.c_str(), root == focusHookOwner);
			} else if (root != focusHookOwner && !title.empty()) {
				announce(title, true);
			}
		}
		lastDialog = root;
	}

	if (linuxa11y_atk_is_ready()) {
		if (focusChanged || menusChanged) {
			// A menu opening, closing or moving its highlight moves the focus
			// to its highlighted item, or back to the control it belongs to.
			syncWindow(root, cur);
			return;
		}
		// The selection inside the focused control changed, not the focus.
		const bool isCheck = strcasecmp(classBuf, "Button-Check") == 0 ||
			strcasecmp(classBuf, "Button-Radio") == 0;
		const bool isEdit = strcasecmp(classBuf, "Edit") == 0;
		const bool isList = isListLike(classBuf);
		if (isCheck || isEdit || isList || strcasecmp(classBuf, "ComboBox") == 0) {
			// Bring the control's state up to date: a check box reports its
			// checked state as a change, an edit its text and selection, a list
			// or tree moves the focus to its new item, a combo box takes its
			// new choice.
			syncWindow(root, cur);
		}
		if (!isCheck && !isEdit && !isList) {
			// A tab control's or combo box's new choice, which is a value, not
			// an object of its own, so it is announced; interrupting, because
			// the user is arrowing and wants the current item now, not after
			// the previous one finishes.
			ControlRecord rec;
			describeControl(cur, classBuf, rec);
			if (!rec.selectionText().empty()) {
				linuxa11y_atk_announce(rec.selectionText().c_str(), 1);
			}
		}
		return;
	}

	// Fallback path: no AT-SPI bus. Speech-dispatcher only.
	if (cur == root || !conn) {
		return;
	}
	ControlRecord rec;
	describeControl(cur, classBuf, rec);
	std::string spoken = rec.name;
	ControlRecord item;
	if (isListLike(classBuf) && describeCurrentItem(cur, classBuf, item)) {
		spoken = item.name;
	}
	if (rec.hasValueAttr && !rec.valueAttr.empty()) {
		spoken += spoken.empty() ? rec.valueAttr : " " + rec.valueAttr;
	}
	if (spoken.empty()) {
		return;
	}
	spd_cancel(conn);
	spd_say(conn, SPD_IMPORTANT, spoken.c_str());
}

// Follow a key a popup menu window is about to handle in our mirror of its
// highlight (g_menuSel), replaying SWELL's own handling (swell-menu-generic.cpp,
// submenuWndProc's WM_KEYDOWN).
static void mirrorMenuKey(HWND menuWnd, WPARAM key, LPARAM flags) {
	// SWELL on Linux uses GetWindowLong (LONG_PTR-wide) for the userdata
	// slot; there's no GetWindowLongPtr alias here.
	HMENU menu = (HMENU)(uintptr_t)GetWindowLong(menuWnd, GWL_USERDATA);
	if (!menu) return;
	auto it = g_menuSel.find(menuWnd);
	int cur = (it != g_menuSel.end()) ? it->second : initialMenuSel(menuWnd);
	int count = GetMenuItemCount(menu);
	int next = -1;
	switch (key) {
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
		case VK_PRIOR:
			next = pageMenuItem(menu, cur, -1);
			break;
		case VK_NEXT:
			next = pageMenuItem(menu, cur, +1);
			break;
		default:
			// Type-to-jump, which SWELL does for letters and digits sent as
			// virtual keys.
			if ((flags & FVIRTKEY) && ((key >= 'A' && key <= 'Z') || (key >= '0' && key <= '9'))) {
				next = findMenuItemByChar(menu, cur, (char)key);
			}
			break;
	}
	if (next >= 0) {
		g_menuSel[menuWnd] = next;
	}
}

// Original window procedures of the popup menus we subclassed, by window.
static std::map<HWND, WNDPROC> g_menuProcs;

// Subclass of a popup menu window. A subclass sees the keys a popup gets
// wherever it was opened, in a modal dialog too, where REAPER's accelerator
// hook is not called.
static LRESULT CALLBACK menuWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
	auto it = g_menuProcs.find(hwnd);
	if (it == g_menuProcs.end()) return 0;
	WNDPROC original = it->second;
	if (msg == WM_KEYDOWN) {
		mirrorMenuKey(hwnd, wParam, lParam);
	} else if (msg == WM_DESTROY) {
		g_menuProcs.erase(it);
		g_menuSel.erase(hwnd);
		SetWindowLong(hwnd, GWL_WNDPROC, (LONG_PTR)original);
	}
	return CallWindowProc(original, hwnd, msg, wParam, lParam);
}

// The popup menus open now, outermost first; each is subclassed the first time
// it is seen. SWELL keeps popups among its top-level windows, the newest
// first.
static std::vector<HWND> openMenus() {
	std::vector<HWND> menus;
	for (HWND m = FindWindowEx(nullptr, nullptr, "__SWELL_MENU", nullptr); m;
			m = FindWindowEx(nullptr, m, "__SWELL_MENU", nullptr)) {
		menus.insert(menus.begin(), m);
		if (!g_menuProcs.count(m)) {
			g_menuProcs[m] = (WNDPROC)GetWindowLong(m, GWL_WNDPROC);
			SetWindowLong(m, GWL_WNDPROC, (LONG_PTR)menuWndProc);
			g_menuSel[m] = initialMenuSel(m);
		}
	}
	return menus;
}

// Which menus are open and what each highlights, as one number, so the
// focus source notices a menu opening, closing or moving its highlight.
static uintptr_t menuSignature(const std::vector<HWND>& menus) {
	uintptr_t sig = menus.size();
	for (HWND m : menus) {
		auto sel = g_menuSel.find(m);
		sig = sig * 31 + (uintptr_t)m + (uintptr_t)((sel != g_menuSel.end() ? sel->second : -1) + 1);
	}
	return sig;
}

static uintptr_t menuItemKey(HWND menuWnd, int index) {
	return (uintptr_t)menuWnd ^ ((uintptr_t)(index + 1) << 48);
}

// The open popup menus as accessibles, each with its items, and what has the
// focus: the item the innermost menu highlights, or that menu itself when it
// highlights nothing, as when a menu has just opened from the keyboard; 0 when
// no menu is open.
static uintptr_t collectMenus(const std::vector<HWND>& menus, std::vector<ControlRecord>& out) {
	uintptr_t focusKey = 0;
	for (HWND m : menus) {
		HMENU menu = (HMENU)(uintptr_t)GetWindowLong(m, GWL_USERDATA);
		if (!menu) continue;
		ControlRecord rec;
		rec.hwnd = m;
		rec.cls = "Menu";
		rec.key = (uintptr_t)m;
		out.push_back(rec);
		focusKey = rec.key;
		const int count = GetMenuItemCount(menu);
		int items = 0;
		for (int i = 0; i < count; ++i) {
			std::string text;
			unsigned int fType = 0, fState = 0;
			if (readMenuItem(menu, i, text, fType, fState) && !(fType & MFT_SEPARATOR)) ++items;
		}
		const int sel = g_menuSel.count(m) ? g_menuSel[m] : -1;
		int pos = 0;
		for (int i = 0; i < count; ++i) {
			std::string text;
			unsigned int fType = 0, fState = 0;
			HMENU subMenu = nullptr;
			if (!readMenuItem(menu, i, text, fType, fState, &subMenu) || (fType & MFT_SEPARATOR)) {
				continue;
			}
			ControlRecord item;
			item.hwnd = m;
			item.key = menuItemKey(m, i);
			item.parentKey = (uintptr_t)m;
			// A menu item's label ends with its shortcut after a tab.
			const size_t tab = text.find('\t');
			item.name = text.substr(0, tab);
			if (tab != std::string::npos) item.description = text.substr(tab + 1);
			item.enabled = !(fState & MF_GRAYED);
			if (subMenu) {
				item.cls = "SubMenu";
			} else if (fState & MF_CHECKED) {
				item.cls = (fType & MFT_RADIOCHECK) ? "RadioMenuItem" : "CheckMenuItem";
				item.info.has_check = 1;
				item.info.check_state = 1;
			} else {
				item.cls = "MenuItem";
			}
			item.posInSet = ++pos;
			item.setSize = items;
			if (i == sel) focusKey = item.key;
			out.push_back(std::move(item));
		}
	}
	return focusKey;
}

void setValueText(HWND control, const std::string& text, bool report) {
	if (!control) return;
	for (auto it = g_valueTexts.begin(); it != g_valueTexts.end(); ) {
		it = IsWindow(it->first) ? std::next(it) : g_valueTexts.erase(it);
	}
	g_valueTexts[control] = text;
	if (GetFocus() == control && lastFocus == control && linuxa11y_atk_is_ready()) {
		linuxa11y_atk_set_value_text(text.c_str(), report ? 1 : 0);
	}
}

void setDescription(HWND control, const std::string& text) {
	if (!control) return;
	for (auto it = g_descriptions.begin(); it != g_descriptions.end(); ) {
		it = IsWindow(it->first) ? std::next(it) : g_descriptions.erase(it);
	}
	g_descriptions[control] = text;
	if (GetFocus() == control && lastFocus == control && linuxa11y_atk_is_ready()) {
		// A sync applies the new description and reports its change.
		HWND root = rootWindow(control);
		if (root) syncWindow(root, control);
	}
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

// focusSource: a GLib source on the default main context, which SWELL iterates
// to handle every GDK event, in REAPER's main loop and in modal dialog loops
// alike (swell-generic-gdk.cpp, SWELL_RunEvents). GLib asks a source whether
// it is ready on every iteration, so the question "has the focus, or the
// selection inside the focused list, tree, combo box or tab control,
// changed?" is asked right after each event SWELL dispatches, and the focus
// poll then runs in the same pass of SWELL's event loop. Waiting for the 100 ms timer instead
// delayed speech after Tab by about 60 ms on average and up to 110 ms.
// Lower priority than GDK's events, so a burst of key presses is handled
// before the focus is reported.
static gboolean focusSourceReady() {
	HWND cur = GetFocus();
	if (cur != lastFocus) return TRUE;
	if (menuSignature(openMenus()) != lastMenuSignature) return TRUE;
	// Arrowing inside a list, tree, combo box or tab control moves its
	// selection, not the focus.
	return cur && innerSelectionId(cur, lastFocusClass) != lastInnerSelection;
}

static gboolean focusSourcePrepare(GSource*, gint* timeout) {
	*timeout = -1;
	return focusSourceReady();
}

static gboolean focusSourceCheck(GSource*) {
	return focusSourceReady();
}

static gboolean focusSourceDispatch(GSource*, GSourceFunc, gpointer) {
	// focusPollProc records the new focus in lastFocus, so the source is not
	// ready again until the focus moves again.
	focusPollProc(focusHookOwner, WM_TIMER, 0, 0);
	return G_SOURCE_CONTINUE;
}

static GSourceFuncs focusSourceFuncs = {
	focusSourcePrepare,
	focusSourceCheck,
	focusSourceDispatch,
	nullptr,
	nullptr,
	nullptr,
};

static void attachFocusSource() {
	focusSource = g_source_new(&focusSourceFuncs, sizeof(GSource));
	g_source_set_priority(focusSource, G_PRIORITY_DEFAULT_IDLE);
	g_source_set_name(focusSource, "OSARA focus");
	g_source_attach(focusSource, nullptr);
}

static void detachFocusSource() {
	if (!focusSource) return;
	g_source_destroy(focusSource);
	g_source_unref(focusSource);
	focusSource = nullptr;
}

void setFocusCallback(void (*callback)(HWND focus, long childId)) {
	focusCallback = callback;
}

void startFocusHook(HWND mainHwnd) {
	if (focusTimerId) {
		return;
	}
	focusHookOwner = mainHwnd;
	focusTimerId = SetTimer(mainHwnd, (UINT_PTR)&focusPollProc,
		FOCUS_POLL_MS, focusPollProc);
	attachFocusSource();
}

void stopFocusHook() {
	if (focusTimerId && focusHookOwner) {
		KillTimer(focusHookOwner, focusTimerId);
	}
	detachFocusSource();
	focusTimerId = 0;
	focusHookOwner = nullptr;
	lastFocus = nullptr;
	focusCallback = nullptr;
	lastInnerSelection = 0;
	lastFocusClass[0] = '\0';
	lastDialog = nullptr;
	g_menuSel.clear();
	lastMenuSignature = 0;
}

} // namespace LinuxA11yWrapper
