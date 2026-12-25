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
 *     and a single child: the top-level window that holds the focus, whose
 *     single child is the focused control. We don't expose the full SWELL
 *     HWND tree — a screen reader only needs the active window and the
 *     focus in it, not every sibling. The window level is not optional:
 *     NVDA-style screen readers (Linda) accept a focus event only from the
 *     application that owns the active window, which they find by a
 *     top-level carrying ATK_STATE_ACTIVE and by window:activate events.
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
	/* The OsaraWindow for the top-level that holds the focus, or NULL. */
	AtkObject *window;
};

G_DEFINE_TYPE(OsaraRoot, osara_root, ATK_TYPE_OBJECT)

static AtkRole osara_root_get_role(AtkObject *obj) {
	(void)obj;
	return ATK_ROLE_APPLICATION;
}

static gint osara_root_get_n_children(AtkObject *obj) {
	OsaraRoot *self = OSARA_ROOT(obj);
	return self->window ? 1 : 0;
}

static AtkObject *osara_root_ref_child(AtkObject *obj, gint i) {
	if (i != 0) return NULL;
	OsaraRoot *self = OSARA_ROOT(obj);
	if (self->window) {
		g_object_ref(self->window);
		return self->window;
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
	self->window = NULL;
}

/* ---- OsaraWindow: the top-level window that holds the focus ---- */

/* Implements AtkWindow so atk-bridge turns its activate/deactivate signals
 * into AT-SPI window:activate / window:deactivate events. A fresh object is
 * made each time focus enters a top-level (or the application gets the
 * keyboard back), so screen readers see a new window rather than a cached
 * one with a stale title. Its children are the controls the window shows,
 * in reading order, each kept from one sync to the next by its key (the
 * control's HWND), so a screen reader can read the whole dialog and finds
 * every control's label, as with a native toolkit. */

#define OSARA_TYPE_WINDOW (osara_window_get_type())
G_DECLARE_FINAL_TYPE(OsaraWindow, osara_window, OSARA, WINDOW, AtkObject)

struct _OsaraWindow {
	AtkObject parent_instance;
	AtkRole role;
	gboolean active;
	AtkObject *parent_obj;
	/* The OsaraControls, in reading order; owns a reference to each. */
	GPtrArray *children;
	/* The same controls by key (not owning). */
	GHashTable *byKey;
	/* The child that has the focus, or NULL when the window itself has it. */
	AtkObject *focusedChild;
};

static void osara_window_atk_window_init(AtkWindowIface *iface) {
	/* AtkWindow has no methods to implement; it only carries the signals. */
	(void)iface;
}

G_DEFINE_TYPE_WITH_CODE(OsaraWindow, osara_window, ATK_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(ATK_TYPE_WINDOW, osara_window_atk_window_init))

static AtkRole osara_window_get_role(AtkObject *obj) {
	return OSARA_WINDOW(obj)->role;
}

static AtkObject *osara_window_get_parent(AtkObject *obj) {
	return OSARA_WINDOW(obj)->parent_obj;
}

static gint osara_window_get_n_children(AtkObject *obj) {
	return (gint)OSARA_WINDOW(obj)->children->len;
}

static AtkObject *osara_window_ref_child(AtkObject *obj, gint i) {
	OsaraWindow *self = OSARA_WINDOW(obj);
	if (i < 0 || (guint)i >= self->children->len) return NULL;
	return g_object_ref(g_ptr_array_index(self->children, i));
}

static AtkStateSet *osara_window_ref_state_set(AtkObject *obj) {
	OsaraWindow *self = OSARA_WINDOW(obj);
	AtkStateSet *set = atk_state_set_new();
	atk_state_set_add_state(set, ATK_STATE_ENABLED);
	atk_state_set_add_state(set, ATK_STATE_SENSITIVE);
	atk_state_set_add_state(set, ATK_STATE_SHOWING);
	atk_state_set_add_state(set, ATK_STATE_VISIBLE);
	if (self->active) {
		atk_state_set_add_state(set, ATK_STATE_ACTIVE);
	}
	return set;
}

static void osara_window_finalize(GObject *gobj) {
	OsaraWindow *self = OSARA_WINDOW(gobj);
	g_hash_table_destroy(self->byKey);
	g_ptr_array_unref(self->children);
	G_OBJECT_CLASS(osara_window_parent_class)->finalize(gobj);
}

static void osara_window_class_init(OsaraWindowClass *klass) {
	GObjectClass *goc = G_OBJECT_CLASS(klass);
	AtkObjectClass *aoc = ATK_OBJECT_CLASS(klass);
	goc->finalize = osara_window_finalize;
	aoc->get_role = osara_window_get_role;
	aoc->get_parent = osara_window_get_parent;
	aoc->get_n_children = osara_window_get_n_children;
	aoc->ref_child = osara_window_ref_child;
	aoc->ref_state_set = osara_window_ref_state_set;
}

static void osara_window_init(OsaraWindow *self) {
	self->role = ATK_ROLE_FRAME;
	self->active = FALSE;
	self->parent_obj = NULL;
	self->children = g_ptr_array_new_with_free_func(g_object_unref);
	self->byKey = g_hash_table_new(g_direct_hash, g_direct_equal);
	self->focusedChild = NULL;
}

/* ---- OsaraControl: one control of the window, with AtkText + AtkValue ---- */

#define OSARA_TYPE_CONTROL (osara_control_get_type())
G_DECLARE_FINAL_TYPE(OsaraControl, osara_control, OSARA, CONTROL, AtkObject)

struct _OsaraControl {
	AtkObject parent_instance;
	/* The control's HWND, identifying it from one sync to the next. */
	guintptr key;
	AtkRole role;
	gboolean focused;
	gboolean enabled;
	AtkObject *parent_obj;
	/* Key of the label naming this control, 0 for none. */
	guintptr label_key;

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

	/* AtkValue text: what screen readers read as the value. NULL for none. */
	gchar *value_text;

	/* The "valuetext" attribute (a combo box's choice). NULL for none. */
	gchar *value_attr;

	/* Edit fields: see OsaraControlInfo. */
	gboolean read_only;
	gboolean multi_line;
	gint sel_start;
	gint sel_end;

	/* Controls inside this one (a list's or tree's current item); owns a
	 * reference to each. */
	GPtrArray *children;
	/* Items: see OsaraControlSnapshot. */
	gint pos_in_set;
	gint set_size;
	gint level;
	gboolean selected;
	gint expand_state;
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
	return (gint)OSARA_CONTROL(obj)->children->len;
}

static AtkObject *osara_control_ref_child(AtkObject *obj, gint i) {
	OsaraControl *self = OSARA_CONTROL(obj);
	if (i < 0 || (guint)i >= self->children->len) return NULL;
	return g_object_ref(g_ptr_array_index(self->children, i));
}

/* The children of a window or a control. */
static GPtrArray *children_of(AtkObject *container) {
	if (OSARA_IS_WINDOW(container)) return OSARA_WINDOW(container)->children;
	if (OSARA_IS_CONTROL(container)) return OSARA_CONTROL(container)->children;
	return NULL;
}

/* The window a control is in, however deep. */
static OsaraWindow *window_of(AtkObject *obj) {
	while (obj && OSARA_IS_CONTROL(obj)) obj = OSARA_CONTROL(obj)->parent_obj;
	return obj && OSARA_IS_WINDOW(obj) ? OSARA_WINDOW(obj) : NULL;
}

static gint osara_control_get_index_in_parent(AtkObject *obj) {
	OsaraControl *self = OSARA_CONTROL(obj);
	GPtrArray *siblings = self->parent_obj ? children_of(self->parent_obj) : NULL;
	guint index;
	if (siblings && g_ptr_array_find(siblings, obj, &index)) {
		return (gint)index;
	}
	return -1;
}

static AtkRelationSet *osara_control_ref_relation_set(AtkObject *obj) {
	OsaraControl *self = OSARA_CONTROL(obj);
	AtkRelationSet *set = atk_relation_set_new();
	OsaraWindow *win = window_of(obj);
	if (self->label_key && win) {
		AtkObject *label = g_hash_table_lookup(win->byKey, (gpointer)self->label_key);
		if (label) {
			atk_relation_set_add_relation_by_type(set, ATK_RELATION_LABELLED_BY, label);
		}
	}
	return set;
}

static AtkAttributeSet *add_attribute(AtkAttributeSet *set, const char *name, gchar *value) {
	AtkAttribute *attr = g_new(AtkAttribute, 1);
	attr->name = g_strdup(name);
	attr->value = value;
	return g_slist_prepend(set, attr);
}

static AtkAttributeSet *osara_control_get_attributes(AtkObject *obj) {
	OsaraControl *self = OSARA_CONTROL(obj);
	AtkAttributeSet *set = NULL;
	if (self->value_attr) {
		set = add_attribute(set, "valuetext", g_strdup(self->value_attr));
	}
	/* An item's place, as IAccessible2 and toolkits give it: screen readers
	 * say "3 of 12" from these. */
	if (self->pos_in_set > 0) {
		set = add_attribute(set, "posinset", g_strdup_printf("%d", self->pos_in_set));
	}
	if (self->set_size > 0) {
		set = add_attribute(set, "setsize", g_strdup_printf("%d", self->set_size));
	}
	if (self->level > 0) {
		set = add_attribute(set, "level", g_strdup_printf("%d", self->level));
	}
	return set;
}

static gboolean role_is_item(AtkRole role) {
	return role == ATK_ROLE_LIST_ITEM || role == ATK_ROLE_TREE_ITEM;
}

static gboolean role_is_focusable(AtkRole role) {
	return role != ATK_ROLE_LABEL && role != ATK_ROLE_PROGRESS_BAR &&
		role != ATK_ROLE_PANEL && role != ATK_ROLE_NOTIFICATION;
}

static AtkStateSet *osara_control_ref_state_set(AtkObject *obj) {
	OsaraControl *self = OSARA_CONTROL(obj);
	AtkStateSet *set = atk_state_set_new();
	if (self->enabled) {
		atk_state_set_add_state(set, ATK_STATE_ENABLED);
		atk_state_set_add_state(set, ATK_STATE_SENSITIVE);
	}
	atk_state_set_add_state(set, ATK_STATE_SHOWING);
	atk_state_set_add_state(set, ATK_STATE_VISIBLE);
	if (role_is_focusable(self->role)) {
		atk_state_set_add_state(set, ATK_STATE_FOCUSABLE);
	}
	if (self->focused) {
		atk_state_set_add_state(set, ATK_STATE_FOCUSED);
	}
	if (role_is_item(self->role)) {
		atk_state_set_add_state(set, ATK_STATE_SELECTABLE);
		if (self->selected) atk_state_set_add_state(set, ATK_STATE_SELECTED);
	}
	if (self->expand_state) {
		atk_state_set_add_state(set, ATK_STATE_EXPANDABLE);
		atk_state_set_add_state(set,
			self->expand_state == 2 ? ATK_STATE_EXPANDED : ATK_STATE_COLLAPSED);
	}
	/* Editable text controls should report EDITABLE so Orca treats them as
	 * input rather than read-only labels. */
	if (self->role == ATK_ROLE_ENTRY || self->role == ATK_ROLE_PASSWORD_TEXT) {
		atk_state_set_add_state(set, self->read_only ? ATK_STATE_READ_ONLY : ATK_STATE_EDITABLE);
		atk_state_set_add_state(set,
			self->multi_line ? ATK_STATE_MULTI_LINE : ATK_STATE_SINGLE_LINE);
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
	g_free(self->value_text);
	self->value_text = NULL;
	g_free(self->value_attr);
	self->value_attr = NULL;
	g_ptr_array_unref(self->children);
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
	aoc->get_index_in_parent = osara_control_get_index_in_parent;
	aoc->ref_relation_set = osara_control_ref_relation_set;
	aoc->get_attributes = osara_control_get_attributes;
	aoc->ref_state_set = osara_control_ref_state_set;
}

static void osara_control_init(OsaraControl *self) {
	self->key = 0;
	self->role = ATK_ROLE_UNKNOWN;
	self->focused = FALSE;
	self->enabled = TRUE;
	self->parent_obj = NULL;
	self->label_key = 0;
	self->has_value = FALSE;
	self->value_min = 0.0;
	self->value_max = 0.0;
	self->value_cur = 0.0;
	self->text = NULL;
	self->has_check = FALSE;
	self->check_state = 0;
	self->value_text = NULL;
	self->value_attr = NULL;
	self->read_only = FALSE;
	self->multi_line = FALSE;
	self->sel_start = -1;
	self->sel_end = -1;
	self->children = g_ptr_array_new_with_free_func(g_object_unref);
	self->pos_in_set = 0;
	self->set_size = 0;
	self->level = 0;
	self->selected = FALSE;
	self->expand_state = 0;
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
	OsaraControl *self = OSARA_CONTROL(text);
	/* SWELL's edit keeps its caret private: EM_GETSEL gives the selection
	 * only, and -1 when there is none. The end of a selection is where the
	 * caret is after selecting; with no selection, the start of the text. */
	return self->sel_end >= 0 ? self->sel_end : 0;
}

static gint osara_control_text_get_n_selections(AtkText *text) {
	OsaraControl *self = OSARA_CONTROL(text);
	return self->sel_start >= 0 && self->sel_end > self->sel_start ? 1 : 0;
}

static gchar *osara_control_text_get_selection(AtkText *text,
		gint selection_num, gint *start_offset, gint *end_offset) {
	OsaraControl *self = OSARA_CONTROL(text);
	if (selection_num != 0 || osara_control_text_get_n_selections(text) == 0) {
		if (start_offset) *start_offset = 0;
		if (end_offset) *end_offset = 0;
		return NULL;
	}
	if (start_offset) *start_offset = self->sel_start;
	if (end_offset) *end_offset = self->sel_end;
	return osara_control_text_get_text(text, self->sel_start, self->sel_end);
}

/* The character at index i of the n characters u, 0 outside them. */
static gunichar char_at(const gunichar *u, glong n, glong i) {
	return i >= 0 && i < n ? u[i] : 0;
}

static gboolean is_line_break(gunichar c) {
	return c == '\n' || c == '\r';
}

/* Text units for AtkText, with the boundaries ATK documents for each
 * granularity (atk/atktext.h): a word or sentence runs from its start to the
 * next one's start, a line or paragraph to just after its line break. */
static gchar *osara_control_text_get_string_at_offset(AtkText *text, gint offset,
		AtkTextGranularity granularity, gint *start_offset, gint *end_offset) {
	OsaraControl *self = OSARA_CONTROL(text);
	glong n = 0;
	gunichar *s = g_utf8_to_ucs4_fast(self->text ? self->text : "", -1, &n);
	glong i = offset < 0 ? 0 : (offset > n ? n : offset);
	glong start = i, end = i;
	switch (granularity) {
		case ATK_TEXT_GRANULARITY_CHAR:
			end = i < n ? i + 1 : n;
			break;
		case ATK_TEXT_GRANULARITY_WORD: {
			/* Back to the start of the word i is in (or the space after it),
			 * then on past the word and the spaces that follow it. */
			while (start > 0 && !g_unichar_isspace(char_at(s, n, start - 1))) start--;
			end = i;
			while (end < n && !g_unichar_isspace(char_at(s, n, end))) end++;
			while (end < n && g_unichar_isspace(char_at(s, n, end)) &&
					!is_line_break(char_at(s, n, end))) end++;
			break;
		}
		case ATK_TEXT_GRANULARITY_SENTENCE: {
			while (start > 0) {
				gunichar prev = char_at(s, n, start - 1);
				gunichar before = char_at(s, n, start - 2);
				if (is_line_break(prev) ||
						(g_unichar_isspace(prev) && (before == '.' || before == '!' || before == '?'))) {
					break;
				}
				start--;
			}
			end = i;
			while (end < n) {
				gunichar c = char_at(s, n, end);
				end++;
				if (is_line_break(c)) break;
				if ((c == '.' || c == '!' || c == '?') &&
						(end >= n || g_unichar_isspace(char_at(s, n, end)))) {
					while (end < n && g_unichar_isspace(char_at(s, n, end)) &&
							!is_line_break(char_at(s, n, end))) end++;
					break;
				}
			}
			break;
		}
		case ATK_TEXT_GRANULARITY_LINE:
		case ATK_TEXT_GRANULARITY_PARAGRAPH:
		default:
			/* Lines are split at line breaks; how SWELL wraps a long line on
			 * screen is not visible from here. */
			while (start > 0 && !is_line_break(char_at(s, n, start - 1))) start--;
			end = i;
			while (end < n && !is_line_break(char_at(s, n, end))) end++;
			if (end < n && char_at(s, n, end) == '\r' && char_at(s, n, end + 1) == '\n') end++;
			if (end < n) end++;
			break;
	}
	g_free(s);
	if (start_offset) *start_offset = (gint)start;
	if (end_offset) *end_offset = (gint)end;
	return osara_control_text_get_text(text, (gint)start, (gint)end);
}

static void osara_control_atk_text_init(AtkTextIface *iface) {
	iface->get_text = osara_control_text_get_text;
	iface->get_character_count = osara_control_text_get_character_count;
	iface->get_character_at_offset = osara_control_text_get_character_at_offset;
	iface->get_caret_offset = osara_control_text_get_caret_offset;
	iface->get_n_selections = osara_control_text_get_n_selections;
	iface->get_selection = osara_control_text_get_selection;
	iface->get_string_at_offset = osara_control_text_get_string_at_offset;
}

/* ---- AtkValue interface ---- */

static void osara_control_value_get_value_and_text(AtkValue *obj,
		gdouble *value, gchar **text) {
	OsaraControl *self = OSARA_CONTROL(obj);
	if (value) *value = self->has_value ? self->value_cur : 0.0;
	if (text) *text = self->value_text ? g_strdup(self->value_text) : NULL;
}

static gdouble osara_control_value_get_increment(AtkValue *obj) {
	(void)obj;
	return 1.0;
}

/* Deprecated AtkValue API — older Orca builds still call these, so we
 * implement them in parallel with the newer get_value_and_text path.
 *
 * There is deliberately no get_range. SWELL's generic trackbar exposes
 * TBM_GETPOS but not GETRANGEMIN/MAX, so the range is usually unknown, and
 * atk-bridge's value adaptor (at-spi2-core atk-adaptor/adaptors/
 * value-adaptor.c) calls atk_range_get_lower_limit and _upper_limit on
 * whatever get_range returns: a NULL range for "unknown" logged an assertion
 * for every query and answered 0 anyway. Without get_range the adaptor reads
 * the minimum and maximum below, which give the same 0 for an unknown range,
 * without the warnings. */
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
	/* The track view. REAPER draws it, so it has no role of its own, and a
	 * screen reader says "unknown" whenever the focus returns to it. */
	if (!g_ascii_strcasecmp(cls, "REAPERTrackListWindow") ||
			!g_ascii_strcasecmp(cls, "REAPERtrackvu") ||
			!g_ascii_strcasecmp(cls, "REAPERTCPDisplay")) return ATK_ROLE_PANEL;
	/* Not window classes: the items the C++ side gives for lists and trees. */
	if (!g_ascii_strcasecmp(cls, "ListItem"))        return ATK_ROLE_LIST_ITEM;
	if (!g_ascii_strcasecmp(cls, "TreeItem"))        return ATK_ROLE_TREE_ITEM;
	if (!g_ascii_strcasecmp(cls, "Menu"))            return ATK_ROLE_MENU;
	if (!g_ascii_strcasecmp(cls, "SubMenu"))         return ATK_ROLE_MENU;
	if (!g_ascii_strcasecmp(cls, "MenuItem"))        return ATK_ROLE_MENU_ITEM;
	if (!g_ascii_strcasecmp(cls, "CheckMenuItem"))   return ATK_ROLE_CHECK_MENU_ITEM;
	if (!g_ascii_strcasecmp(cls, "RadioMenuItem"))   return ATK_ROLE_RADIO_MENU_ITEM;
	return ATK_ROLE_UNKNOWN;
}

/* ---- AtkUtilClass overrides so atk_get_root() returns OUR root ---- */

static OsaraRoot *g_osara_root = NULL;
static const char *g_atk_app_name = "REAPER";
/* A window entered but not yet given its focus; see linuxa11y_atk_enter_window. */
static OsaraWindow *g_pendingWindow = NULL;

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

/* ---- the accessibility thread ----
 *
 * Everything ATK and atk-bridge do runs on a thread of our own, with a main
 * context of its own: building and replacing the accessible objects, emitting
 * their signals, and answering screen readers' AT-SPI calls. REAPER's main
 * thread runs GLib's default context only between frames of its UI loop, so
 * with the bridge on that context each call a screen reader made waited for
 * the next frame: about 17 ms per call against 0.1 ms for a GTK application,
 * measured in an isolated session, and a reader makes several calls for
 * every focus change. The ATK side never touches SWELL (see the top of this
 * file), so the poller on REAPER's thread hands each change over as a copy
 * (post_call) and this thread is the only one that touches an ATK object.
 *
 * atk-bridge supports this: atk_bridge_set_event_context() moves its D-Bus
 * connections, its idle and timeout sources and libatspi onto the given
 * context (at-spi2-core atk-adaptor/event.c). Calls posted with
 * g_main_context_invoke_full() at one priority run in the order posted. */

static GMainContext *g_a11yContext = NULL;
static GMainLoop *g_a11yLoop = NULL;
static GThread *g_a11yThread = NULL;
static GMutex g_initLock;
static GCond g_initCond;
static gboolean g_initDone = FALSE;
static int g_initResult = 0;
/* Read and written on REAPER's thread only. */
static gboolean g_atk_initialized = FALSE;

/* On the accessibility thread, with its context the thread default. */
static int init_on_a11y_thread(void) {
	install_atk_util_overrides();

	/* atk-bridge subscribes to window events by type name
	 * ("Atk:AtkWindow:activate") while it initializes, and the subscription
	 * fails if no type implementing AtkWindow has been registered yet. */
	g_type_ensure(OSARA_TYPE_WINDOW);

	/* Force the root to materialize before atk-bridge asks for it. */
	(void)atk_get_root();

	/* atk_bridge_adaptor_init attaches its bus connection to the default
	 * context, and atk_bridge_set_event_context needs the bridge initialized,
	 * so the move happens just after; REAPER's thread is waiting for this
	 * function to return in linuxa11y_atk_init, so it runs nothing on the
	 * default context in between. */
	int rc = atk_bridge_adaptor_init(NULL, NULL);
	if (rc != 0) {
		fprintf(stderr,
			"OSARA: atk_bridge_adaptor_init returned %d (AT-SPI bus down?)\n",
			rc);
		return rc;
	}
	atk_bridge_set_event_context(g_a11yContext);

	lookup_announcement_signals();
	if (!g_notificationSignal && !g_announcementSignal) {
		fprintf(stderr,
			"OSARA: ATK has neither the notification nor the announcement "
			"signal; falling back to focus-event announcements\n");
	}
	return 0;
}

/* On the accessibility thread: the last call posted, from linuxa11y_atk_shutdown. */
static void shutdown_on_a11y_thread(void) {
	atk_bridge_adaptor_cleanup();
	g_clear_object(&g_pendingWindow);
	if (g_osara_root) {
		g_clear_object(&g_osara_root->window);
		g_object_unref(g_osara_root);
		g_osara_root = NULL;
	}
	g_main_loop_quit(g_a11yLoop);
}

static gpointer a11y_thread_main(gpointer data) {
	(void)data;
	g_main_context_push_thread_default(g_a11yContext);
	int rc = init_on_a11y_thread();
	g_mutex_lock(&g_initLock);
	g_initResult = rc;
	g_initDone = TRUE;
	g_cond_signal(&g_initCond);
	g_mutex_unlock(&g_initLock);
	if (rc == 0) {
		g_main_loop_run(g_a11yLoop);
	}
	g_main_context_pop_thread_default(g_a11yContext);
	return NULL;
}

/* Raise or drop the window's active state, with the AtkWindow signal that
 * atk-bridge sends as window:activate / window:deactivate. */
static void set_window_active(OsaraWindow *win, gboolean active) {
	if (win->active == active) return;
	win->active = active;
	atk_object_notify_state_change(ATK_OBJECT(win), ATK_STATE_ACTIVE, active);
	g_signal_emit_by_name(win, active ? "activate" : "deactivate");
}

/* Make win the root's child in place of the previous window, which is
 * deactivated and removed. win is not activated here. */
static void install_window(OsaraWindow *win) {
	AtkObject *old = g_osara_root->window;
	win->parent_obj = ATK_OBJECT(g_osara_root);
	g_osara_root->window = ATK_OBJECT(win);
	if (old) {
		set_window_active(OSARA_WINDOW(old), FALSE);
		g_signal_emit_by_name(g_osara_root, "children-changed::remove", 0, old);
		g_object_unref(old);
	}
	g_signal_emit_by_name(g_osara_root, "children-changed::add", 0, win);
}

/* The current window; an untitled frame is made if there is none, so a
 * control always has a window above it. */
static OsaraWindow *ensure_window(void) {
	if (!g_osara_root->window) {
		OsaraWindow *win = g_object_new(OSARA_TYPE_WINDOW, NULL);
		atk_object_set_name(ATK_OBJECT(win), g_atk_app_name);
		atk_object_set_role(ATK_OBJECT(win), win->role);
		install_window(win);
	}
	return OSARA_WINDOW(g_osara_root->window);
}

static void do_enter_window(const char *title, int isMainWindow) {
	if (!g_osara_root) return;
	OsaraWindow *win = g_object_new(OSARA_TYPE_WINDOW, NULL);
	win->role = isMainWindow ? ATK_ROLE_FRAME : ATK_ROLE_DIALOG;
	atk_object_set_name(ATK_OBJECT(win), title ? title : "");
	atk_object_set_role(ATK_OBJECT(win), win->role);
	g_clear_object(&g_pendingWindow);
	g_pendingWindow = win;
}

static void do_leave_app(void) {
	if (!g_osara_root || !g_osara_root->window) return;
	set_window_active(OSARA_WINDOW(g_osara_root->window), FALSE);
}

/* Fill control from a snapshot: everything but focus. With notify, report
 * what changed (name, enabled, checked) as AT-SPI events. */
static void apply_snapshot(OsaraControl *control, const OsaraControlSnapshot *snap,
		gboolean notify) {
	const char *name = snap->name ? snap->name : "";
	if (g_strcmp0(atk_object_get_name(ATK_OBJECT(control)), name) != 0) {
		/* atk_object_set_name notifies accessible-name, a name change. */
		atk_object_set_name(ATK_OBJECT(control), name);
	}
	control->label_key = (guintptr)snap->labelKey;
	const char *description = snap->description ? snap->description : "";
	if (g_strcmp0(atk_object_get_description(ATK_OBJECT(control)), description) != 0) {
		atk_object_set_description(ATK_OBJECT(control), description);
	}
	control->pos_in_set = snap->posInSet;
	control->set_size = snap->setSize;
	control->level = snap->level;
	gboolean selected = snap->selected ? TRUE : FALSE;
	if (control->selected != selected) {
		control->selected = selected;
		if (notify) atk_object_notify_state_change(ATK_OBJECT(control), ATK_STATE_SELECTED, selected);
	}
	if (control->expand_state != snap->expandState) {
		gint old = control->expand_state;
		control->expand_state = snap->expandState;
		if (notify && old && snap->expandState) {
			atk_object_notify_state_change(ATK_OBJECT(control), ATK_STATE_EXPANDED,
				snap->expandState == 2);
			atk_object_notify_state_change(ATK_OBJECT(control), ATK_STATE_COLLAPSED,
				snap->expandState == 1);
		}
	}
	gboolean enabled = snap->enabled ? TRUE : FALSE;
	if (control->enabled != enabled) {
		control->enabled = enabled;
		if (notify) {
			atk_object_notify_state_change(ATK_OBJECT(control), ATK_STATE_ENABLED, enabled);
			atk_object_notify_state_change(ATK_OBJECT(control), ATK_STATE_SENSITIVE, enabled);
		}
	}
	const OsaraControlInfo *info = &snap->info;
	control->has_value = info->has_value ? TRUE : FALSE;
	control->value_min = info->value_min;
	control->value_max = info->value_max;
	control->value_cur = info->value_cur;
	if (notify && control->text && info->text && strcmp(control->text, info->text) != 0) {
		/* Report the edit as a removal and an insertion around the common
		 * start and end, as a toolkit reports typing or deleting: screen
		 * readers echo the inserted text. */
		glong la = 0, lb = 0;
		gunichar *a = g_utf8_to_ucs4_fast(control->text, -1, &la);
		gunichar *b = g_utf8_to_ucs4_fast(info->text, -1, &lb);
		glong prefix = 0;
		while (prefix < la && prefix < lb && a[prefix] == b[prefix]) prefix++;
		glong suffix = 0;
		while (suffix < la - prefix && suffix < lb - prefix &&
				a[la - 1 - suffix] == b[lb - 1 - suffix]) suffix++;
		g_free(a);
		g_free(b);
		gchar *removed = g_utf8_substring(control->text, prefix, la - suffix);
		gchar *inserted = g_utf8_substring(info->text, prefix, lb - suffix);
		g_free(control->text);
		control->text = g_strdup(info->text);
		if (*removed) {
			g_signal_emit_by_name(control, "text-remove", (gint)prefix,
				(gint)g_utf8_strlen(removed, -1), removed);
		}
		if (*inserted) {
			g_signal_emit_by_name(control, "text-insert", (gint)prefix,
				(gint)g_utf8_strlen(inserted, -1), inserted);
		}
		g_free(removed);
		g_free(inserted);
	} else {
		g_free(control->text);
		control->text = g_strdup(info->text);
	}
	control->read_only = info->read_only ? TRUE : FALSE;
	control->multi_line = info->multi_line ? TRUE : FALSE;
	gint oldSelStart = control->sel_start, oldSelEnd = control->sel_end;
	control->sel_start = info->sel_start;
	control->sel_end = info->sel_end;
	if (notify && (oldSelStart != control->sel_start || oldSelEnd != control->sel_end)) {
		g_signal_emit_by_name(control, "text-selection-changed");
		g_signal_emit_by_name(control, "text-caret-moved",
			osara_control_text_get_caret_offset(ATK_TEXT(control)));
	}
	if (info->value_text) {
		g_free(control->value_text);
		control->value_text = g_strdup(info->value_text);
	}
	g_free(control->value_attr);
	control->value_attr = g_strdup(snap->valueAttr);
	gboolean hadCheck = control->has_check;
	int oldCheck = control->check_state;
	control->has_check = info->has_check ? TRUE : FALSE;
	control->check_state = info->check_state;
	if (notify && hadCheck && control->has_check && oldCheck != control->check_state) {
		atk_object_notify_state_change(ATK_OBJECT(control), ATK_STATE_CHECKED,
			control->check_state == 1);
		atk_object_notify_state_change(ATK_OBJECT(control), ATK_STATE_INDETERMINATE,
			control->check_state == 2);
	}
}

static OsaraControl *new_control(OsaraWindow *win, const OsaraControlSnapshot *snap) {
	OsaraControl *control = g_object_new(OSARA_TYPE_CONTROL, NULL);
	control->key = (guintptr)snap->key;
	control->parent_obj = ATK_OBJECT(win);
	control->role = role_from_class(snap->classHint);
	atk_object_set_role(ATK_OBJECT(control), control->role);
	apply_snapshot(control, snap, FALSE);
	return control;
}

/* Report how one container's children changed, removals first (from the
 * end, each with its index in the old list), then additions. */
static void report_children_change(AtkObject *container, GPtrArray *old, GPtrArray *now) {
	for (guint i = old->len; i-- > 0; ) {
		AtkObject *child = g_ptr_array_index(old, i);
		if (!g_ptr_array_find(now, child, NULL)) {
			if (OSARA_CONTROL(child)->focused) {
				OSARA_CONTROL(child)->focused = FALSE;
				atk_object_notify_state_change(child, ATK_STATE_FOCUSED, FALSE);
			}
			g_signal_emit_by_name(container, "children-changed::remove", (gint)i, child);
		}
	}
	for (guint i = 0; i < now->len; i++) {
		AtkObject *child = g_ptr_array_index(now, i);
		if (!g_ptr_array_find(old, child, NULL)) {
			g_signal_emit_by_name(container, "children-changed::add", (gint)i, child);
		}
	}
}

/* Swap container's children for now, reporting the change with notify. */
static void replace_children(AtkObject *container, GPtrArray *now, gboolean notify) {
	GPtrArray **slot = OSARA_IS_WINDOW(container) ? &OSARA_WINDOW(container)->children
		: &OSARA_CONTROL(container)->children;
	GPtrArray *old = *slot;
	*slot = now;
	if (notify) report_children_change(container, old, now);
	g_ptr_array_unref(old);
}

/* Bring win's tree of controls to the snapshot's, keeping each control that
 * is still there (same key, same role) and reporting additions and removals
 * when notify is set. */
static void reconcile_children(OsaraWindow *win, const OsaraControlSnapshot *controls,
		int count, gboolean notify) {
	GHashTable *byKey = g_hash_table_new(g_direct_hash, g_direct_equal);
	/* The new children of each container, by container. */
	GHashTable *newChildren = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL,
		(GDestroyNotify)g_ptr_array_unref);
	g_hash_table_insert(newChildren, win, g_ptr_array_new_with_free_func(g_object_unref));
	for (int i = 0; i < count; i++) {
		const OsaraControlSnapshot *snap = &controls[i];
		if (g_hash_table_contains(byKey, (gpointer)snap->key)) continue;
		AtkObject *container = snap->parentKey
			? g_hash_table_lookup(byKey, (gpointer)snap->parentKey) : NULL;
		if (!container) container = ATK_OBJECT(win);
		OsaraControl *control = g_hash_table_lookup(win->byKey, (gpointer)snap->key);
		if (control && control->role == role_from_class(snap->classHint)) {
			g_object_ref(control);
			control->parent_obj = container;
			apply_snapshot(control, snap, notify);
		} else {
			control = new_control(win, snap);
			control->parent_obj = container;
		}
		GPtrArray *siblings = g_hash_table_lookup(newChildren, container);
		if (!siblings) {
			siblings = g_ptr_array_new_with_free_func(g_object_unref);
			g_hash_table_insert(newChildren, container, siblings);
		}
		g_ptr_array_add(siblings, control);
		g_hash_table_insert(byKey, (gpointer)snap->key, control);
	}
	/* Every container, old or new, gets its new list (empty if none). */
	GHashTableIter it;
	gpointer key, value;
	g_hash_table_iter_init(&it, byKey);
	while (g_hash_table_iter_next(&it, &key, &value)) {
		if (!g_hash_table_contains(newChildren, value)) {
			g_hash_table_insert(newChildren, value, g_ptr_array_new_with_free_func(g_object_unref));
		}
	}
	if (win->focusedChild && !g_hash_table_contains(byKey,
			(gpointer)OSARA_CONTROL(win->focusedChild)->key)) {
		win->focusedChild = NULL;
	}
	g_hash_table_iter_init(&it, newChildren);
	while (g_hash_table_iter_next(&it, &key, &value)) {
		g_hash_table_iter_steal(&it);
		replace_children(ATK_OBJECT(key), value, notify);
	}
	g_hash_table_destroy(newChildren);
	g_hash_table_destroy(win->byKey);
	win->byKey = byKey;
}

/* Move the focus inside win to control (NULL: the window itself). */
static void move_focus(OsaraWindow *win, AtkObject *control, gboolean notify) {
	AtkObject *old = win->focusedChild;
	if (old == control) return;
	if (old) {
		OSARA_CONTROL(old)->focused = FALSE;
		if (notify) atk_object_notify_state_change(old, ATK_STATE_FOCUSED, FALSE);
	}
	win->focusedChild = control;
	if (control) {
		OSARA_CONTROL(control)->focused = TRUE;
		if (notify) {
			atk_object_notify_state_change(control, ATK_STATE_FOCUSED, TRUE);
			g_signal_emit_by_name(control, "focus-event", TRUE);
		}
	}
}

static void do_sync_window(const OsaraControlSnapshot *controls, int count,
		uintptr_t focusKey) {
	if (!g_osara_root) return;
	if (g_pendingWindow) {
		/* A window entered since the last sync: fill it, focus included,
		 * before it is installed and activated, so a screen reader reading the
		 * new window as it appears or activates finds its controls and focus,
		 * and no children-changed event races its first look. */
		OsaraWindow *win = g_pendingWindow;
		g_pendingWindow = NULL;
		reconcile_children(win, controls, count, FALSE);
		AtkObject *focus = focusKey ? g_hash_table_lookup(win->byKey, (gpointer)focusKey) : NULL;
		move_focus(win, focus, FALSE);
		install_window(win);
		set_window_active(win, TRUE);
		if (focus) {
			atk_object_notify_state_change(focus, ATK_STATE_FOCUSED, TRUE);
			g_signal_emit_by_name(focus, "focus-event", TRUE);
		}
		return;
	}
	OsaraWindow *win = ensure_window();
	reconcile_children(win, controls, count, TRUE);
	AtkObject *focus = focusKey ? g_hash_table_lookup(win->byKey, (gpointer)focusKey) : NULL;
	set_window_active(win, TRUE);
	move_focus(win, focus, TRUE);
}

/* Legacy announcement path, used only when ATK exposes neither announcement
 * signal: rename the focused control and re-fire focus-event, which Orca
 * treats as something to speak.
 *
 * Two known costs, which is why it is the fallback and not the default:
 *   - It overwrites the control's real name, so a subsequent "where am I"
 *     reports the last announcement instead of the control.
 *   - It needs a focused child to exist at all.
 * The second one used to silently drop every announcement made while focus
 * sat on REAPER's main window (i.e. all of track/item/cursor navigation, the
 * bulk of what OSARA says), so we materialise a placeholder child, which the
 * next sync removes, rather than returning early. */
static void announce_via_focus_event(const char *text) {
	OsaraWindow *win = ensure_window();
	if (!win->focusedChild) {
		OsaraControlSnapshot snap;
		memset(&snap, 0, sizeof(snap));
		snap.enabled = 1;
		OsaraControl *placeholder = new_control(win, &snap);
		placeholder->role = ATK_ROLE_NOTIFICATION;
		atk_object_set_role(ATK_OBJECT(placeholder), placeholder->role);
		g_ptr_array_add(win->children, placeholder);
		g_signal_emit_by_name(win, "children-changed::add",
			(gint)win->children->len - 1, placeholder);
		move_focus(win, ATK_OBJECT(placeholder), TRUE);
	}
	AtkObject *fc = win->focusedChild;
	atk_object_set_name(fc, text);
	g_signal_emit_by_name(fc, "focus-event", TRUE);
}

static void do_set_value_text(const char *text, int report) {
	if (!g_osara_root || !g_osara_root->window) return;
	AtkObject *control = OSARA_WINDOW(g_osara_root->window)->focusedChild;
	if (!control) return;
	OsaraControl *self = OSARA_CONTROL(control);
	if (!self->has_value) return;
	g_free(self->value_text);
	self->value_text = g_strdup(text);
	if (report) {
		/* AtkObject turns this into property-change::accessible-value, which
		 * atk-bridge sends as object:property-change:accessible-value. */
		g_object_notify(G_OBJECT(control), "accessible-value");
	}
}

static void do_announce(const char *text, int interrupt) {
	if (!text || !*text || !g_osara_root) return;

	/* Emit from the focused control when there is one so the event is
	 * attributed to the active window; otherwise from the window, or the
	 * application root, which is always present. Either way the announcement
	 * does not depend on a control having been focused first. */
	OsaraWindow *win = g_osara_root->window ? OSARA_WINDOW(g_osara_root->window) : NULL;
	AtkObject *src = win && win->focusedChild ? win->focusedChild
		: win ? ATK_OBJECT(win)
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

/* ---- public API: called on REAPER's thread, run on the accessibility thread ---- */

typedef enum {
	CALL_ENTER_WINDOW,
	CALL_LEAVE_APP,
	CALL_SYNC_WINDOW,
	CALL_ANNOUNCE,
	CALL_SET_VALUE_TEXT,
	CALL_SHUTDOWN,
} CallKind;

/* One call, with copies of everything it needs: the caller's strings are
 * gone by the time the accessibility thread runs it. */
typedef struct {
	CallKind kind;
	gchar *text;
	int flag;
	/* CALL_SYNC_WINDOW: the controls, whose strings are in strings. */
	OsaraControlSnapshot *controls;
	int count;
	uintptr_t focusKey;
	GStringChunk *strings;
} Call;

static gboolean run_call(gpointer data) {
	Call *call = data;
	switch (call->kind) {
		case CALL_ENTER_WINDOW:
			do_enter_window(call->text, call->flag);
			break;
		case CALL_LEAVE_APP:
			do_leave_app();
			break;
		case CALL_SYNC_WINDOW:
			do_sync_window(call->controls, call->count, call->focusKey);
			break;
		case CALL_ANNOUNCE:
			do_announce(call->text, call->flag);
			break;
		case CALL_SET_VALUE_TEXT:
			do_set_value_text(call->text, call->flag);
			break;
		case CALL_SHUTDOWN:
			shutdown_on_a11y_thread();
			break;
	}
	return G_SOURCE_REMOVE;
}

static void free_call(gpointer data) {
	Call *call = data;
	g_free(call->text);
	g_free(call->controls);
	if (call->strings) g_string_chunk_free(call->strings);
	g_free(call);
}

static Call *new_call(CallKind kind) {
	Call *call = g_new0(Call, 1);
	call->kind = kind;
	return call;
}

static void post_call(Call *call) {
	if (!g_atk_initialized) {
		free_call(call);
		return;
	}
	g_main_context_invoke_full(g_a11yContext, G_PRIORITY_DEFAULT, run_call, call,
		free_call);
}

int linuxa11y_atk_init(const char *appName) {
	if (g_atk_initialized) return 0;
	if (appName && *appName) g_atk_app_name = g_strdup(appName);
	g_a11yContext = g_main_context_new();
	g_a11yLoop = g_main_loop_new(g_a11yContext, FALSE);
	g_initDone = FALSE;
	g_a11yThread = g_thread_new("osara-a11y", a11y_thread_main, NULL);
	g_mutex_lock(&g_initLock);
	while (!g_initDone) {
		g_cond_wait(&g_initCond, &g_initLock);
	}
	int rc = g_initResult;
	g_mutex_unlock(&g_initLock);
	if (rc != 0) {
		g_thread_join(g_a11yThread);
		g_a11yThread = NULL;
		g_main_loop_unref(g_a11yLoop);
		g_a11yLoop = NULL;
		g_main_context_unref(g_a11yContext);
		g_a11yContext = NULL;
		return rc;
	}
	g_atk_initialized = TRUE;
	return 0;
}

int linuxa11y_atk_is_ready(void) {
	return g_atk_initialized ? 1 : 0;
}

void linuxa11y_atk_shutdown(void) {
	if (!g_atk_initialized) return;
	post_call(new_call(CALL_SHUTDOWN));
	g_atk_initialized = FALSE;
	g_thread_join(g_a11yThread);
	g_a11yThread = NULL;
	g_main_loop_unref(g_a11yLoop);
	g_a11yLoop = NULL;
	g_main_context_unref(g_a11yContext);
	g_a11yContext = NULL;
}

void linuxa11y_atk_enter_window(const char *title, int isMainWindow) {
	Call *call = new_call(CALL_ENTER_WINDOW);
	call->text = g_strdup(title ? title : "");
	call->flag = isMainWindow;
	post_call(call);
}

void linuxa11y_atk_leave_app(void) {
	post_call(new_call(CALL_LEAVE_APP));
}

/* A copy of s in the call's string chunk, or NULL for NULL. */
static const char *call_string(Call *call, const char *s) {
	return s ? g_string_chunk_insert(call->strings, s) : NULL;
}

void linuxa11y_atk_sync_window(const OsaraControlSnapshot *controls, int count,
		uintptr_t focusKey) {
	Call *call = new_call(CALL_SYNC_WINDOW);
	call->strings = g_string_chunk_new(1024);
	call->count = count;
	call->focusKey = focusKey;
	call->controls = g_new0(OsaraControlSnapshot, count > 0 ? count : 1);
	for (int i = 0; i < count; i++) {
		OsaraControlSnapshot *copy = &call->controls[i];
		*copy = controls[i];
		copy->classHint = call_string(call, controls[i].classHint);
		copy->name = call_string(call, controls[i].name);
		copy->description = call_string(call, controls[i].description);
		copy->valueAttr = call_string(call, controls[i].valueAttr);
		copy->info.text = call_string(call, controls[i].info.text);
		copy->info.value_text = call_string(call, controls[i].info.value_text);
	}
	post_call(call);
}

void linuxa11y_atk_announce(const char *text, int interrupt) {
	if (!text || !*text) return;
	Call *call = new_call(CALL_ANNOUNCE);
	call->text = g_strdup(text);
	call->flag = interrupt;
	post_call(call);
}

void linuxa11y_atk_set_value_text(const char *text, int report) {
	Call *call = new_call(CALL_SET_VALUE_TEXT);
	call->text = g_strdup(text ? text : "");
	call->flag = report;
	post_call(call);
}
