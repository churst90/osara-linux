/*
 * OSARA: Open Source Accessibility for the REAPER Application
 * Linux ATK / AT-SPI bridge — C interface.
 *
 * Implemented in linuxa11y_atk.c (plain C — GObject macros are painful in
 * C++). Callers should treat the API below as the only entry points.
 */

#ifndef linuxa11y_atk_h
#define linuxa11y_atk_h

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Snapshot of the focused control's value/text state, captured by the C++
 * side (which can talk to SWELL) and handed to the ATK code (which only
 * needs the data, not the widget). Zero-init this struct and set the flags
 * for fields you populate. */
typedef struct {
	/* AtkValue: set has_value=1 and fill min/max/cur for sliders, progress
	 * bars, spin buttons, etc. */
	int has_value;
	double value_min;
	double value_max;
	double value_cur;

	/* AtkText: set text to a NUL-terminated UTF-8 string for editable text
	 * controls. The ATK side copies it; the caller can free its own copy
	 * after the call returns. NULL means "no text content". */
	const char* text;

	/* Check state for check boxes and radio buttons. Set has_check=1 to opt
	 * in; check_state is BST_UNCHECKED(0), BST_CHECKED(1), or
	 * BST_INDETERMINATE(2). The ATK side adds ATK_STATE_CHECKABLE plus
	 * ATK_STATE_CHECKED / ATK_STATE_INDETERMINATE to the state set so Orca
	 * announces "checked"/"not checked"/"partially checked". */
	int has_check;
	int check_state;

	/* Text for the value, such as a parameter's "C" or "-6.0 dB", read by
	 * screen readers in place of the number. NULL when there is none; copied
	 * like text. */
	const char* value_text;

	/* Edit fields: read-only and multi-line styles, and the selection in
	 * characters (sel_start == sel_end == -1 for none). SWELL reports the
	 * selection but not the caret. */
	int read_only;
	int multi_line;
	int sel_start;
	int sel_end;
} OsaraControlInfo;

/* One control of the window that holds the focus, as the C++ side saw it.
 * Strings are copied; the caller's may go once the call returns. */
typedef struct {
	/* Identifies the control from one sync to the next: its HWND. */
	uintptr_t key;
	/* SWELL window class, refined for buttons ("Button-Check" etc.). */
	const char* classHint;
	/* The accessible name: the control's own text, or its label's. */
	const char* name;
	/* Key of the static label that names this control, 0 for none. It is
	 * exposed as a labelled-by relation. */
	uintptr_t labelKey;
	int enabled;
	/* The "valuetext" object attribute: a combo box's current choice, the
	 * way GTK 4 gives it. NULL for none. */
	const char* valueAttr;
	OsaraControlInfo info;

	/* Key of the control this one is inside, 0 for the window itself. An
	 * item of a list or tree is inside its list or tree, and comes after it
	 * in the array. */
	uintptr_t parentKey;
	/* Further text, such as a list row's other columns. NULL for none. */
	const char* description;
	/* Items: place among their siblings, from 1, and how many there are (0
	 * for unknown), the level in a tree (from 1, 0 outside trees), whether
	 * the item is selected, and 0 for no children, 1 collapsed, 2 expanded. */
	int posInSet;
	int setSize;
	int level;
	int selected;
	int expandState;
} OsaraControlSnapshot;

/* Every function below is called on REAPER's main thread. The ATK work they
 * ask for runs on a thread of the bridge's own, in the order asked, so that
 * screen readers' calls are answered at once rather than at REAPER's frame
 * rate; the arguments are copied, and nothing is returned from that thread.
 *
 * Initialize ATK, install our root, and call atk_bridge_adaptor_init.
 * appName is exposed to AT-SPI clients as the application name (Orca will
 * announce it on app focus). Returns 0 on success, nonzero on failure. */
int linuxa11y_atk_init(const char *appName);

/* Returns 1 once a successful linuxa11y_atk_init() has run, 0 otherwise.
 * The C++ side uses this to decide whether to fall back to
 * speech-dispatcher. */
int linuxa11y_atk_is_ready(void);

/* Tear down the bridge and drop the root object. */
void linuxa11y_atk_shutdown(void);

/* Indicate that the focus has entered a top-level window: a dialog, or
 * REAPER's main window when isMainWindow is nonzero. title is the window's
 * title, which screen readers speak as the window activates. The window
 * replaces the previous one and is activated by the next
 * linuxa11y_atk_sync_window(), so that its controls and its focus are
 * already inside it when it activates. Call this again after
 * linuxa11y_atk_leave_app() when the application gets the keyboard back,
 * even for the same window. */
void linuxa11y_atk_enter_window(const char *title, int isMainWindow);

/* Bring the current window's controls up to date: controls, in reading
 * order, is every control the window shows, and focusKey the one with the
 * focus (0 when the window itself has it). Controls keep their accessible
 * object from one sync to the next, by key; ones that are new are added,
 * ones that are gone are removed, and changed names, enabled and checked
 * states are reported as changes. When the focus has moved, the old
 * control loses its focused state and the new one gets it, with a focus
 * event. A window entered since the last sync is installed and activated
 * here, with its controls and focus already inside it. */
void linuxa11y_atk_sync_window(const OsaraControlSnapshot *controls, int count,
	uintptr_t focusKey);

/* Indicate that the application has lost the keyboard to another one: the
 * current window stops being the active one. */
void linuxa11y_atk_leave_app(void);

/* Fire a notification-style announcement for content not tied to a focus
 * change ("play started", "track muted"). This is OSARA's main output path
 * on Linux — everything _outputMessage says arrives here.
 *
 * Emitted as an AT-SPI Announcement event, which Orca speaks with its own
 * voice and rate. interrupt selects the politeness Orca reads out of the
 * event: nonzero -> ASSERTIVE (cut off whatever is being spoken), zero ->
 * POLITE (queue behind it). Works whether or not a control is focused. */
void linuxa11y_atk_announce(const char *text, int interrupt);

/* Set the focused control's value text (see OsaraControlInfo.value_text).
 * With report nonzero, raise a change of its accessible value, which screen
 * readers speak for the focus. Does nothing when the focused control has no
 * value. */
void linuxa11y_atk_set_value_text(const char *text, int report);

#ifdef __cplusplus
}
#endif

#endif
