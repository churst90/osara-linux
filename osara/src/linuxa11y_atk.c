/*
 * OSARA: Open Source Accessibility for the REAPER Application
 * Linux ATK / AT-SPI bridge — implementation.
 *
 * Validated standalone via the atk-probe/ directory at the root of this repo,
 * which is kept around as the minimal "publish ATK objects from a non-GTK
 * process" reference. Key design choices that survived that experiment:
 *
 *   - We patch AtkUtilClass->get_root directly via g_type_class_ref instead
 *     of subclassing AtkUtil. Subclassing only takes effect if something
 *     instantiates the subclass, and atk_get_root() looks up the AtkUtil
 *     class vtable, not any subclass.
 *
 *   - Root object is a plain AtkObject subclass with ATK_ROLE_APPLICATION
 *     and a single child: the currently-focused control. We don't expose
 *     the full SWELL HWND tree — Orca only needs to know what the current
 *     focus is, not every sibling.
 *
 *   - We create a *fresh* OsaraControl on every focus change rather than
 *     mutating one instance. Screen readers cache role and interfaces per
 *     AT-SPI object path; mutating role-in-place left Orca stuck on the
 *     first role it saw and never announcing "button" / "combo box" / etc.
 *     A new object path forces a re-read.
 *
 *   - OsaraControl implements AtkText and AtkValue so Orca can read edit
 *     contents and slider positions on focus. Data is snapshotted at
 *     focus time via OsaraControlInfo — the ATK side never talks to SWELL
 *     directly (keeps this file free of C++/Win32-shim concerns).
 *
 * This file is plain C: GObject's G_DEFINE_TYPE macro family produces code
 * that doesn't compile cleanly in C++ across all toolchains.
 */

#include "linuxa11y_atk.h"

#include <atk/atk.h>
#include <atk-bridge.h>
#include <glib.h>
#include <string.h>
#include <stdio.h>

/* ---- OsaraRoot: the application root ---- */

#define OSARA_TYPE_ROOT (osara_root_get_type())
G_DECLARE_FINAL_TYPE(OsaraRoot, osara_root, OSARA, ROOT, AtkObject)

struct _OsaraRoot {
	AtkObject parent_instance;
	AtkObject *focusedChild;
};

G_DEFINE_TYPE(OsaraRoot, osara_root, ATK_TYPE_OBJECT)

static AtkRole osara_root_get_role(AtkObject *obj) {
	(void)obj;
	return ATK_ROLE_APPLICATION;
}

static gint osara_root_get_n_children(AtkObject *obj) {
	OsaraRoot *self = OSARA_ROOT(obj);
	return self->focusedChild ? 1 : 0;
}

static AtkObject *osara_root_ref_child(AtkObject *obj, gint i) {
	if (i != 0) return NULL;
	OsaraRoot *self = OSARA_ROOT(obj);
	if (self->focusedChild) {
		g_object_ref(self->focusedChild);
		return self->focusedChild;
	}
	return NULL;
}

static AtkObject *osara_root_get_parent(AtkObject *obj) {
	(void)obj;
	return NULL;
}

static AtkStateSet *osara_root_ref_state_set(AtkObject *obj) {
	(void)obj;
	AtkStateSet *set = atk_state_set_new();
	atk_state_set_add_state(set, ATK_STATE_ENABLED);
	atk_state_set_add_state(set, ATK_STATE_SENSITIVE);
	atk_state_set_add_state(set, ATK_STATE_SHOWING);
	atk_state_set_add_state(set, ATK_STATE_VISIBLE);
	return set;
}

static void osara_root_class_init(OsaraRootClass *klass) {
	AtkObjectClass *aoc = ATK_OBJECT_CLASS(klass);
	aoc->get_role = osara_root_get_role;
	aoc->get_n_children = osara_root_get_n_children;
	aoc->ref_child = osara_root_ref_child;
	aoc->get_parent = osara_root_get_parent;
	aoc->ref_state_set = osara_root_ref_state_set;
}

static void osara_root_init(OsaraRoot *self) {
	self->focusedChild = NULL;
}

/* ---- OsaraControl: per-focus AtkObject with AtkText + AtkValue ---- */

#define OSARA_TYPE_CONTROL (osara_control_get_type())
G_DECLARE_FINAL_TYPE(OsaraControl, osara_control, OSARA, CONTROL, AtkObject)

struct _OsaraControl {
	AtkObject parent_instance;
	AtkRole role;
	gboolean focused;
	AtkObject *parent_obj;

	/* AtkValue snapshot (sliders/progress/spin buttons). */
	gboolean has_value;
	gdouble value_min;
	gdouble value_max;
	gdouble value_cur;

	/* AtkText snapshot (edit fields). NULL when no text content. */
	gchar *text;

	/* Check-state snapshot for check boxes / radio buttons. */
	gboolean has_check;
	int check_state;
};

static void osara_control_atk_text_init(AtkTextIface *iface);
static void osara_control_atk_value_init(AtkValueIface *iface);

G_DEFINE_TYPE_WITH_CODE(OsaraControl, osara_control, ATK_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(ATK_TYPE_TEXT, osara_control_atk_text_init)
	G_IMPLEMENT_INTERFACE(ATK_TYPE_VALUE, osara_control_atk_value_init))

static AtkRole osara_control_get_role(AtkObject *obj) {
	return OSARA_CONTROL(obj)->role;
}

static AtkObject *osara_control_get_parent(AtkObject *obj) {
	return OSARA_CONTROL(obj)->parent_obj;
}

static gint osara_control_get_n_children(AtkObject *obj) {
	(void)obj;
	return 0;
}

static AtkObject *osara_control_ref_child(AtkObject *obj, gint i) {
	(void)obj; (void)i;
	return NULL;
}

static AtkStateSet *osara_control_ref_state_set(AtkObject *obj) {
	OsaraControl *self = OSARA_CONTROL(obj);
	AtkStateSet *set = atk_state_set_new();
	atk_state_set_add_state(set, ATK_STATE_ENABLED);
	atk_state_set_add_state(set, ATK_STATE_SENSITIVE);
	atk_state_set_add_state(set, ATK_STATE_SHOWING);
	atk_state_set_add_state(set, ATK_STATE_VISIBLE);
	atk_state_set_add_state(set, ATK_STATE_FOCUSABLE);
	if (self->focused) {
		atk_state_set_add_state(set, ATK_STATE_FOCUSED);
	}
	/* Editable text controls should report EDITABLE so Orca treats them as
	 * input rather than read-only labels. */
	if (self->role == ATK_ROLE_ENTRY || self->role == ATK_ROLE_PASSWORD_TEXT) {
		atk_state_set_add_state(set, ATK_STATE_EDITABLE);
	}
	/* Check / radio state — Orca relies on ATK_STATE_CHECKABLE to know that
	 * "checked" vs "unchecked" is a meaningful axis for this control. */
	if (self->has_check) {
		atk_state_set_add_state(set, ATK_STATE_CHECKABLE);
		if (self->check_state == 1) {
			atk_state_set_add_state(set, ATK_STATE_CHECKED);
		} else if (self->check_state == 2) {
			atk_state_set_add_state(set, ATK_STATE_INDETERMINATE);
		}
	}
	return set;
}

static void osara_control_finalize(GObject *gobj) {
	OsaraControl *self = OSARA_CONTROL(gobj);
	g_free(self->text);
	self->text = NULL;
	G_OBJECT_CLASS(osara_control_parent_class)->finalize(gobj);
}

static void osara_control_class_init(OsaraControlClass *klass) {
	GObjectClass *goc = G_OBJECT_CLASS(klass);
	AtkObjectClass *aoc = ATK_OBJECT_CLASS(klass);
	goc->finalize = osara_control_finalize;
	aoc->get_role = osara_control_get_role;
	aoc->get_parent = osara_control_get_parent;
	aoc->get_n_children = osara_control_get_n_children;
	aoc->ref_child = osara_control_ref_child;
	aoc->ref_state_set = osara_control_ref_state_set;
}

static void osara_control_init(OsaraControl *self) {
	self->role = ATK_ROLE_UNKNOWN;
	self->focused = FALSE;
	self->parent_obj = NULL;
	self->has_value = FALSE;
	self->value_min = 0.0;
	self->value_max = 0.0;
	self->value_cur = 0.0;
	self->text = NULL;
	self->has_check = FALSE;
	self->check_state = 0;
}

/* ---- AtkText interface ---- */

static gchar *osara_control_text_get_text(AtkText *text, gint start, gint end) {
	OsaraControl *self = OSARA_CONTROL(text);
	if (!self->text) return g_strdup("");
	glong char_count = g_utf8_strlen(self->text, -1);
	if (start < 0) start = 0;
	if (end < 0 || end > char_count) end = (gint)char_count;
	if (start >= end) return g_strdup("");
	const gchar *p = g_utf8_offset_to_pointer(self->text, start);
	const gchar *q = g_utf8_offset_to_pointer(self->text, end);
	return g_strndup(p, q - p);
}

static gint osara_control_text_get_character_count(AtkText *text) {
	OsaraControl *self = OSARA_CONTROL(text);
	return self->text ? (gint)g_utf8_strlen(self->text, -1) : 0;
}

static gunichar osara_control_text_get_character_at_offset(AtkText *text, gint offset) {
	OsaraControl *self = OSARA_CONTROL(text);
	if (!self->text || offset < 0) return 0;
	glong char_count = g_utf8_strlen(self->text, -1);
	if (offset >= char_count) return 0;
	const gchar *p = g_utf8_offset_to_pointer(self->text, offset);
	return g_utf8_get_char(p);
}

static gint osara_control_text_get_caret_offset(AtkText *text) {
	(void)text;
	/* Unknown — SWELL doesn't expose caret position uniformly. Returning -1
	 * tells Orca "no caret info" rather than lying with 0. */
	return -1;
}

static gint osara_control_text_get_n_selections(AtkText *text) {
	(void)text;
	return 0;
}

static gchar *osara_control_text_get_selection(AtkText *text,
		gint selection_num, gint *start_offset, gint *end_offset) {
	(void)text; (void)selection_num;
	if (start_offset) *start_offset = 0;
	if (end_offset) *end_offset = 0;
	return NULL;
}

static void osara_control_atk_text_init(AtkTextIface *iface) {
	iface->get_text = osara_control_text_get_text;
	iface->get_character_count = osara_control_text_get_character_count;
	iface->get_character_at_offset = osara_control_text_get_character_at_offset;
	iface->get_caret_offset = osara_control_text_get_caret_offset;
	iface->get_n_selections = osara_control_text_get_n_selections;
	iface->get_selection = osara_control_text_get_selection;
}

/* ---- AtkValue interface ---- */

static void osara_control_value_get_value_and_text(AtkValue *obj,
		gdouble *value, gchar **text) {
	OsaraControl *self = OSARA_CONTROL(obj);
	if (value) *value = self->has_value ? self->value_cur : 0.0;
	if (text) *text = NULL;
}

static AtkRange *osara_control_value_get_range(AtkValue *obj) {
	OsaraControl *self = OSARA_CONTROL(obj);
	if (!self->has_value) return NULL;
	/* SWELL's generic trackbar doesn't expose TBM_GETRANGEMIN/MAX, so the
	 * caller signals "unknown range" by setting min == max. Returning NULL
	 * here makes Orca skip the percentage-of-range announcement (which
	 * would be 0% / infinity / NaN). */
	if (self->value_min >= self->value_max) return NULL;
	return atk_range_new(self->value_min, self->value_max, NULL);
}

static gdouble osara_control_value_get_increment(AtkValue *obj) {
	(void)obj;
	return 1.0;
}

/* Deprecated AtkValue API — older Orca builds still call these, so we
 * implement them in parallel with the newer get_value_and_text path. */
static void osara_control_value_get_current_value(AtkValue *obj, GValue *value) {
	OsaraControl *self = OSARA_CONTROL(obj);
	memset(value, 0, sizeof(*value));
	g_value_init(value, G_TYPE_DOUBLE);
	g_value_set_double(value, self->has_value ? self->value_cur : 0.0);
}

static void osara_control_value_get_minimum_value(AtkValue *obj, GValue *value) {
	OsaraControl *self = OSARA_CONTROL(obj);
	memset(value, 0, sizeof(*value));
	g_value_init(value, G_TYPE_DOUBLE);
	g_value_set_double(value, self->has_value ? self->value_min : 0.0);
}

static void osara_control_value_get_maximum_value(AtkValue *obj, GValue *value) {
	OsaraControl *self = OSARA_CONTROL(obj);
	memset(value, 0, sizeof(*value));
	g_value_init(value, G_TYPE_DOUBLE);
	g_value_set_double(value, self->has_value ? self->value_max : 0.0);
}

static void osara_control_value_get_minimum_increment(AtkValue *obj, GValue *value) {
	(void)obj;
	memset(value, 0, sizeof(*value));
	g_value_init(value, G_TYPE_DOUBLE);
	g_value_set_double(value, 1.0);
}

static void osara_control_atk_value_init(AtkValueIface *iface) {
	iface->get_value_and_text = osara_control_value_get_value_and_text;
	iface->get_range = osara_control_value_get_range;
	iface->get_increment = osara_control_value_get_increment;
	iface->get_current_value = osara_control_value_get_current_value;
	iface->get_minimum_value = osara_control_value_get_minimum_value;
	iface->get_maximum_value = osara_control_value_get_maximum_value;
	iface->get_minimum_increment = osara_control_value_get_minimum_increment;
}

/* ---- SWELL window-class name → ATK role ---- */

static AtkRole role_from_class(const char *cls) {
	if (!cls || !*cls) return ATK_ROLE_UNKNOWN;
	if (!g_ascii_strcasecmp(cls, "Button"))          return ATK_ROLE_PUSH_BUTTON;
	/* Refined button subtypes — the C++ side derives these from GWL_STYLE
	 * because Win32 / SWELL use the bare "Button" class for all four. */
	if (!g_ascii_strcasecmp(cls, "Button-Check"))    return ATK_ROLE_CHECK_BOX;
	if (!g_ascii_strcasecmp(cls, "Button-Radio"))    return ATK_ROLE_RADIO_BUTTON;
	if (!g_ascii_strcasecmp(cls, "Button-Group"))    return ATK_ROLE_PANEL;
	if (!g_ascii_strcasecmp(cls, "Edit"))            return ATK_ROLE_ENTRY;
	if (!g_ascii_strcasecmp(cls, "ComboBox"))        return ATK_ROLE_COMBO_BOX;
	if (!g_ascii_strcasecmp(cls, "ListBox"))         return ATK_ROLE_LIST_BOX;
	if (!g_ascii_strcasecmp(cls, "Static"))          return ATK_ROLE_LABEL;
	if (!g_ascii_strcasecmp(cls, "SysListView32"))   return ATK_ROLE_LIST;
	if (!g_ascii_strcasecmp(cls, "SysTreeView32"))   return ATK_ROLE_TREE;
	if (!g_ascii_strcasecmp(cls, "SysTabControl32")) return ATK_ROLE_PAGE_TAB_LIST;
	if (!g_ascii_strcasecmp(cls, "msctls_trackbar32")) return ATK_ROLE_SLIDER;
	if (!g_ascii_strcasecmp(cls, "msctls_progress32")) return ATK_ROLE_PROGRESS_BAR;
	if (!g_ascii_strcasecmp(cls, "msctls_updown32"))   return ATK_ROLE_SPIN_BUTTON;
	if (!g_ascii_strcasecmp(cls, "#32770"))          return ATK_ROLE_DIALOG;
	return ATK_ROLE_UNKNOWN;
}

/* ---- AtkUtilClass overrides so atk_get_root() returns OUR root ---- */

static OsaraRoot *g_osara_root = NULL;
static const char *g_atk_app_name = "REAPER";

static AtkObject *osara_util_get_root(void) {
	if (!g_osara_root) {
		g_osara_root = g_object_new(OSARA_TYPE_ROOT, NULL);
		atk_object_set_name(ATK_OBJECT(g_osara_root), g_atk_app_name);
	}
	return ATK_OBJECT(g_osara_root);
}
static const gchar *osara_util_get_toolkit_name(void) { return "OSARA"; }
static const gchar *osara_util_get_toolkit_version(void) { return "1.0"; }

static void install_atk_util_overrides(void) {
	AtkUtilClass *au = g_type_class_ref(ATK_TYPE_UTIL);
	au->get_root = osara_util_get_root;
	au->get_toolkit_name = osara_util_get_toolkit_name;
	au->get_toolkit_version = osara_util_get_toolkit_version;
}

/* ---- announcement signals ---- */

/* The "speak this now" path. atk-bridge subscribes to two AtkObject signals
 * and turns both into the org.a11y.atspi.Event.Object.Announcement D-Bus
 * signal that Orca listens for:
 *
 *   notification(text, AtkLive)  -> Announcement carrying a politeness value
 *   announcement(text)           -> Announcement with politeness NONE
 *
 * We prefer "notification": Orca reads the politeness out of event.detail1 to
 * decide whether a message interrupts current speech (ASSERTIVE) or queues
 * behind it (POLITE), which is exactly what OSARA's `interrupt` flag means.
 *
 * Neither signal is declared in atk's public headers — they're registered at
 * class-init time and only reachable by name — so we look them up once and
 * degrade gracefully if a future ATK renames or drops them. */
static guint g_notificationSignal = 0;
static guint g_announcementSignal = 0;

static void lookup_announcement_signals(void) {
	/* The signals live on AtkObject, so referencing the class is enough to
	 * get them registered before we look them up. */
	g_type_class_ref(ATK_TYPE_OBJECT);
	g_notificationSignal = g_signal_lookup("notification", ATK_TYPE_OBJECT);
	g_announcementSignal = g_signal_lookup("announcement", ATK_TYPE_OBJECT);
}

/* ---- public API ---- */

static gboolean g_atk_initialized = FALSE;

int linuxa11y_atk_init(const char *appName) {
	if (g_atk_initialized) return 0;
	if (appName && *appName) g_atk_app_name = appName;

	install_atk_util_overrides();

	/* Force the root to materialize before atk-bridge asks for it. */
	(void)atk_get_root();

	int rc = atk_bridge_adaptor_init(NULL, NULL);
	if (rc != 0) {
		fprintf(stderr,
			"OSARA: atk_bridge_adaptor_init returned %d (AT-SPI bus down?)\n",
			rc);
		return rc;
	}

	lookup_announcement_signals();
	if (!g_notificationSignal && !g_announcementSignal) {
		fprintf(stderr,
			"OSARA: ATK has neither the notification nor the announcement "
			"signal; falling back to focus-event announcements\n");
	}

	g_atk_initialized = TRUE;
	return 0;
}

int linuxa11y_atk_is_ready(void) {
	return g_atk_initialized ? 1 : 0;
}

void linuxa11y_atk_shutdown(void) {
	if (!g_atk_initialized) return;
	atk_bridge_adaptor_cleanup();
	if (g_osara_root && g_osara_root->focusedChild) {
		g_object_unref(g_osara_root->focusedChild);
		g_osara_root->focusedChild = NULL;
	}
	if (g_osara_root) {
		g_object_unref(g_osara_root);
		g_osara_root = NULL;
	}
	g_atk_initialized = FALSE;
}

void linuxa11y_atk_set_focus(const char *classHint, const char *name,
		const OsaraControlInfo *info) {
	if (!g_atk_initialized || !g_osara_root) return;

	/* Build the replacement object first so we never have a window where
	 * the root has no child. */
	OsaraControl *fc = g_object_new(OSARA_TYPE_CONTROL, NULL);
	fc->parent_obj = ATK_OBJECT(g_osara_root);
	fc->role = role_from_class(classHint);
	fc->focused = TRUE;
	atk_object_set_name(ATK_OBJECT(fc), name ? name : "");
	atk_object_set_role(ATK_OBJECT(fc), fc->role);
	if (info) {
		if (info->has_value) {
			fc->has_value = TRUE;
			fc->value_min = info->value_min;
			fc->value_max = info->value_max;
			fc->value_cur = info->value_cur;
		}
		if (info->text) {
			fc->text = g_strdup(info->text);
		}
		if (info->has_check) {
			fc->has_check = TRUE;
			fc->check_state = info->check_state;
		}
	}

	AtkObject *old = g_osara_root->focusedChild;
	g_osara_root->focusedChild = ATK_OBJECT(fc);

	/* Tell AT-SPI clients the old object is gone and the new one is here.
	 * Order matters: drop focused state on the old object before signaling
	 * its removal, then announce the new child, then raise its focused
	 * state. Orca uses the focus-event + state-change pair to decide when
	 * to speak. */
	if (old) {
		OSARA_CONTROL(old)->focused = FALSE;
		atk_object_notify_state_change(old, ATK_STATE_FOCUSED, FALSE);
		g_signal_emit_by_name(g_osara_root, "children-changed::remove", 0, old);
		g_object_unref(old);
	}
	g_signal_emit_by_name(g_osara_root, "children-changed::add", 0, fc);
	atk_object_notify_state_change(ATK_OBJECT(fc), ATK_STATE_FOCUSED, TRUE);
	g_signal_emit_by_name(fc, "focus-event", TRUE);
}

/* Legacy announcement path, used only when ATK exposes neither announcement
 * signal: rename the focused-control object and re-fire focus-event, which
 * Orca treats as something to speak.
 *
 * Two known costs, which is why it is the fallback and not the default:
 *   - It overwrites the control's real name, so a subsequent "where am I"
 *     reports the last announcement instead of the control.
 *   - It needs a focused child to exist at all.
 * The second one used to silently drop every announcement made while focus
 * sat on REAPER's main window (i.e. all of track/item/cursor navigation, the
 * bulk of what OSARA says), so we now materialise a placeholder child rather
 * than returning early. */
static void announce_via_focus_event(const char *text) {
	if (!g_osara_root->focusedChild) {
		OsaraControl *fc = g_object_new(OSARA_TYPE_CONTROL, NULL);
		fc->parent_obj = ATK_OBJECT(g_osara_root);
		fc->role = ATK_ROLE_NOTIFICATION;
		fc->focused = TRUE;
		atk_object_set_role(ATK_OBJECT(fc), fc->role);
		g_osara_root->focusedChild = ATK_OBJECT(fc);
		g_signal_emit_by_name(g_osara_root, "children-changed::add", 0, fc);
		atk_object_notify_state_change(ATK_OBJECT(fc), ATK_STATE_FOCUSED, TRUE);
	}
	AtkObject *fc = g_osara_root->focusedChild;
	atk_object_set_name(fc, text);
	g_signal_emit_by_name(fc, "focus-event", TRUE);
}

void linuxa11y_atk_announce(const char *text, int interrupt) {
	if (!g_atk_initialized || !text || !*text) return;
	if (!g_osara_root) return;

	/* Emit from the focused control when there is one so the event is
	 * attributed to the active window; otherwise the application root, which
	 * is always present. Either way the announcement no longer depends on a
	 * control having been focused first. */
	AtkObject *src = g_osara_root->focusedChild
		? g_osara_root->focusedChild
		: ATK_OBJECT(g_osara_root);

	if (g_notificationSignal) {
		g_signal_emit(src, g_notificationSignal, 0, text,
			interrupt ? ATK_LIVE_ASSERTIVE : ATK_LIVE_POLITE);
		return;
	}
	if (g_announcementSignal) {
		g_signal_emit(src, g_announcementSignal, 0, text);
		return;
	}
	announce_via_focus_event(text);
}
