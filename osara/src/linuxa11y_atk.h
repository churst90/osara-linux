/*
 * OSARA: Open Source Accessibility for the REAPER Application
 * Linux ATK / AT-SPI bridge — C interface.
 *
 * Implemented in linuxa11y_atk.c (plain C — GObject macros are painful in
 * C++). Callers should treat the API below as the only entry points.
 */

#ifndef linuxa11y_atk_h
#define linuxa11y_atk_h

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
} OsaraControlInfo;

/* Initialize ATK, install our root, and call atk_bridge_adaptor_init.
 * appName is exposed to AT-SPI clients as the application name (Orca will
 * announce it on app focus). Returns 0 on success, nonzero on failure. */
int linuxa11y_atk_init(const char *appName);

/* Returns 1 once a successful linuxa11y_atk_init() has run, 0 otherwise.
 * The C++ side uses this to decide whether to fall back to
 * speech-dispatcher. */
int linuxa11y_atk_is_ready(void);

/* Tear down the bridge and drop the root object. */
void linuxa11y_atk_shutdown(void);

/* Indicate that focus has moved to a control. classHint should be a SWELL
 * window class name ("Button", "Edit", "ComboBox", "SysListView32", etc.)
 * or NULL/"" if unknown. name is what the user should hear (window text,
 * label, currently-selected item). info (may be NULL) supplies optional
 * value/text snapshots so AtkValue/AtkText answer correctly when Orca
 * queries them. A fresh AtkObject is created per call so screen readers
 * see a new accessible and re-read its role + interfaces — this is the
 * difference between "edit" being announced and just hearing the text. */
void linuxa11y_atk_set_focus(const char *classHint, const char *name,
	const OsaraControlInfo *info);

/* Fire a notification-style announcement for content not tied to a focus
 * change ("play started", "track muted"). This is OSARA's main output path
 * on Linux — everything _outputMessage says arrives here.
 *
 * Emitted as an AT-SPI Announcement event, which Orca speaks with its own
 * voice and rate. interrupt selects the politeness Orca reads out of the
 * event: nonzero -> ASSERTIVE (cut off whatever is being spoken), zero ->
 * POLITE (queue behind it). Works whether or not a control is focused. */
void linuxa11y_atk_announce(const char *text, int interrupt);

#ifdef __cplusplus
}
#endif

#endif
