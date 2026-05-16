/*
 * Phase 3a probe: stand up a minimal ATK root, plug in atk-bridge, and let
 * the AT-SPI bus see us.
 *
 * If `at-spi2-tools` (e.g. `busctl --user tree org.a11y.atspi.Registry`) shows
 * our process or Orca announces our app, the same approach works inside the
 * OSARA plugin.
 */

#include <atk/atk.h>
#include <atk-bridge.h>
#include <glib.h>
#include <stdio.h>
#include <signal.h>

/* ---- ProbeRoot: a minimal AtkObject acting as the app root ---- */

#define PROBE_TYPE_ROOT (probe_root_get_type())
G_DECLARE_FINAL_TYPE(ProbeRoot, probe_root, PROBE, ROOT, AtkObject)

struct _ProbeRoot {
    AtkObject parent_instance;
};

G_DEFINE_TYPE(ProbeRoot, probe_root, ATK_TYPE_OBJECT)

static AtkRole probe_root_get_role(AtkObject *obj) {
    return ATK_ROLE_APPLICATION;
}

static const char *probe_root_get_name(AtkObject *obj) {
    return "OSARA Probe";
}

static gint probe_root_get_n_children(AtkObject *obj) { return 0; }
static AtkObject *probe_root_ref_child(AtkObject *obj, gint i) { return NULL; }
static AtkObject *probe_root_get_parent(AtkObject *obj) { return NULL; }

static AtkStateSet *probe_root_ref_state_set(AtkObject *obj) {
    AtkStateSet *set = atk_state_set_new();
    atk_state_set_add_state(set, ATK_STATE_ENABLED);
    atk_state_set_add_state(set, ATK_STATE_SENSITIVE);
    atk_state_set_add_state(set, ATK_STATE_SHOWING);
    atk_state_set_add_state(set, ATK_STATE_VISIBLE);
    return set;
}

static void probe_root_class_init(ProbeRootClass *klass) {
    AtkObjectClass *aoc = ATK_OBJECT_CLASS(klass);
    aoc->get_role = probe_root_get_role;
    aoc->get_name = probe_root_get_name;
    aoc->get_n_children = probe_root_get_n_children;
    aoc->ref_child = probe_root_ref_child;
    aoc->get_parent = probe_root_get_parent;
    aoc->ref_state_set = probe_root_ref_state_set;
}

static void probe_root_init(ProbeRoot *self) {}

/* ---- AtkUtil overrides: atk_get_root() and toolkit info ---- */

static AtkObject *probe_root_singleton = NULL;
static AtkObject *probe_util_get_root(void) {
    if (!probe_root_singleton) {
        probe_root_singleton = ATK_OBJECT(g_object_new(PROBE_TYPE_ROOT, NULL));
    }
    return probe_root_singleton;
}
static const gchar *probe_util_get_toolkit_name(void) { return "OSARA"; }
static const gchar *probe_util_get_toolkit_version(void) { return "0.0.1"; }

/* Patch the AtkUtilClass vtable directly. AtkUtil is a singleton class
 * (it has no instances and ATK looks up its vtable via g_type_class_ref).
 * Without GTK present, no one else registers these — we own them. */
static void install_atk_util_overrides(void) {
    AtkUtilClass *au = g_type_class_ref(ATK_TYPE_UTIL);
    au->get_root = probe_util_get_root;
    au->get_toolkit_name = probe_util_get_toolkit_name;
    au->get_toolkit_version = probe_util_get_toolkit_version;
}

/* ---- main ---- */

static GMainLoop *loop = NULL;
static void on_sigint(int sig) {
    if (loop) g_main_loop_quit(loop);
}

int main(int argc, char **argv) {
    install_atk_util_overrides();

    AtkObject *root = atk_get_root();
    fprintf(stderr, "probe: atk_get_root() = %p (name=%s)\n",
        (void*)root, root ? atk_object_get_name(root) : "(null)");

    fprintf(stderr, "probe: calling atk_bridge_adaptor_init...\n");
    int rc = atk_bridge_adaptor_init(NULL, NULL);
    fprintf(stderr, "probe: atk_bridge_adaptor_init returned %d\n", rc);
    if (rc != 0) {
        fprintf(stderr,
            "probe: bridge init failed; is the AT-SPI bus running?\n"
            "       Try: gsettings get org.gnome.desktop.interface toolkit-accessibility\n");
        return 1;
    }

    /* Emit a focus event so Orca has something to announce. */
    g_signal_emit_by_name(root, "focus-event", TRUE);

    signal(SIGINT, on_sigint);
    loop = g_main_loop_new(NULL, FALSE);
    fprintf(stderr, "probe: running main loop; Ctrl-C to exit.\n"
        "       In another terminal: busctl --user tree org.a11y.atspi.Registry\n"
        "       Or: focus this process / check if Orca sees us.\n");
    g_main_loop_run(loop);

    fprintf(stderr, "probe: done\n");
    return 0;
}
