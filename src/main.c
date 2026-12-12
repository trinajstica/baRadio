#include <gtk/gtk.h>
#ifdef GDK_WINDOWING_WAYLAND
#include <gdk/gdkwayland.h>
#endif
#include <gdk/gdkkeysyms.h>
#include <libayatana-appindicator/app-indicator.h>
#include <sqlite3.h>
#include <gst/gst.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <signal.h>
#include <limits.h>
#include <errno.h>

#include <gio/gio.h>

void on_play_clicked(GtkButton *button, gpointer user_data);

// Verzija aplikacije
#ifndef BARADIO_VERSION
#define BARADIO_VERSION 2.12
#endif
#define BARADIO_STRINGIFY_VALUE(value) #value
#define BARADIO_STRINGIFY(value) BARADIO_STRINGIFY_VALUE(value)
static const char *version = "baRadio v" BARADIO_STRINGIFY(BARADIO_VERSION);

// Forward deklaracije
static void on_gst_message(GstBus *bus, GstMessage *msg, gpointer user_data);
static const char *get_db_path();
static void save_last_played(const char *name);
static void refresh_playback_ui();
static void play_station(const char *name);
static void detach_pipeline_bus();
static void destroy_pipeline();
static void load_station_urls();
static void update_play_item_label();
static void on_tray_menu_show(GtkWidget *menu, gpointer user_data);
static void update_current_playing_item();
// Settings / favorites helpers
static char *get_setting(const char *key);
static void set_setting(const char *key, const char *value);
void on_toggle_favorite(GtkMenuItem *item, gpointer user_data);
// History logging (do not touch DB)
static const char *get_config_dir();
static gboolean load_history_setting(void);
static void save_history_setting(gboolean enabled);
static void record_song_change(const char *station_name, const char *song);
static void sanitize_filename(const char *in, char *out, size_t outlen);
static void on_toggle_history(GtkCheckMenuItem *item, gpointer user_data);
// Globals for favorite filter
static gboolean favorite_filter_enabled = FALSE;
// History logging flag
static gboolean history_logging_enabled = FALSE;

// Extern deklaracije za globalne spremenljivke (definirane nižje v kodi)
extern GstElement *pipeline;
extern GtkWidget *label;
static gchar *current_song, *current_station, *station_name, *track_artist, *track_title;
static guint retry_timer, connect_timer, stable_timer;
static gboolean playing, paused;
static guint64 track_id;
static void pause_live(void);
static gboolean start_stream(gpointer data);
static GtkWidget *volume, *mute, *bands[3];
static GstElement *equalizer;
static const gchar *band_keys[] = {"band0", "band1", "band2"};
static const gchar *ui_text(const gchar *group, const gchar *key);
static void update_results(GtkTreeModel *model);
static void on_next_clicked(GtkButton *, gpointer);
static void on_previous_clicked(GtkButton *, gpointer);
void quit_app(GtkMenuItem *, gpointer);
static void mpris_changed(void);
static gboolean active(void) { return station_name != NULL; }

extern GtkWidget *treeview;
extern GtkWidget *main_window;

// Globalna hash tabela za hitrejši dostop do URL-jev
GHashTable *station_urls = NULL;
static GstBus *active_pipeline_bus = NULL;

// --- MPRIS D-Bus --- //
static GDBusNodeInfo *introspection_data = NULL;
static const gchar introspection_xml[] =
    "<node>\n"
    "  <interface name='org.mpris.MediaPlayer2'>\n"
    "    <method name='Raise'/>\n"
    "    <method name='Quit'/>\n"
    "    <property name='CanQuit' type='b' access='read'/>\n"
    "    <property name='CanRaise' type='b' access='read'/>\n"
    "    <property name='HasTrackList' type='b' access='read'/>\n"
    "    <property name='Identity' type='s' access='read'/>\n"
    "    <property name='SupportedUriSchemes' type='as' access='read'/>\n"
    "    <property name='SupportedMimeTypes' type='as' access='read'/>\n"
    "  </interface>\n"
    "  <interface name='org.mpris.MediaPlayer2.Player'>\n"
    "    <method name='Play'/>\n"
    "    <method name='Pause'/>\n"
    "    <method name='PlayPause'/>\n"
    "    <method name='Stop'/>\n"
    "    <method name='Next'/>\n"
    "    <method name='Previous'/>\n"
    "    <property name='PlaybackStatus' type='s' access='read'/>\n"
    "    <property name='Metadata' type='a{sv}' access='read'/>\n"
    "    <property name='Volume' type='d' access='readwrite'/>\n"
    "    <property name='CanControl' type='b' access='read'/>\n"
    "    <property name='CanGoNext' type='b' access='read'/>\n"
    "    <property name='CanGoPrevious' type='b' access='read'/>\n"
    "    <property name='CanPlay' type='b' access='read'/>\n"
    "    <property name='CanPause' type='b' access='read'/>\n"
    "    <property name='CanSeek' type='b' access='read'/>\n"
    "  </interface>\n"
    "</node>\n";

static void mpris_handle_method_call(GDBusConnection *conn, const gchar *sender, const gchar *obj_path, const gchar *iface, const gchar *method, GVariant *params, GDBusMethodInvocation *invocation, gpointer user_data) {
    (void)conn; (void)sender; (void)obj_path; (void)params; (void)user_data;
    if (g_strcmp0(iface, "org.mpris.MediaPlayer2.Player") == 0) {
        if (g_strcmp0(method, "Play") == 0) {
            // Play zažene samo, če ne predvaja (prepreči samodejno predvajanje po spanju)
            if (!active() || paused) {
                on_play_clicked(NULL, NULL);
            }
            g_dbus_method_invocation_return_value(invocation, NULL);
        } else if (g_strcmp0(method, "PlayPause") == 0) {
            if (active() && !paused) pause_live();
            else on_play_clicked(NULL, NULL);
            g_dbus_method_invocation_return_value(invocation, NULL);
        } else if (!strcmp(method, "Pause")) {
            if (active() && !paused) pause_live();
            g_dbus_method_invocation_return_value(invocation, NULL);
        } else if (!strcmp(method, "Stop")) {
            paused = FALSE;
            if (active()) on_play_clicked(NULL, NULL);
            g_dbus_method_invocation_return_value(invocation, NULL);
        } else if (g_strcmp0(method, "Next") == 0) {
            on_next_clicked(NULL, NULL);
            g_dbus_method_invocation_return_value(invocation, NULL);
        } else if (!strcmp(method, "Previous")) {
            on_previous_clicked(NULL, NULL);
            g_dbus_method_invocation_return_value(invocation, NULL);
        }
    } else if (g_strcmp0(iface, "org.mpris.MediaPlayer2") == 0) {
        if (g_strcmp0(method, "Raise") == 0) {
            if (main_window) {
                gtk_widget_show_all(main_window);
                gtk_window_present(GTK_WINDOW(main_window));
            }
            g_dbus_method_invocation_return_value(invocation, NULL);
        } else if (g_strcmp0(method, "Quit") == 0) {
            quit_app(NULL, NULL);
            g_dbus_method_invocation_return_value(invocation, NULL);
        }
    }
}

static GVariant *mpris_handle_get_property(GDBusConnection *conn, const gchar *sender, const gchar *obj_path, const gchar *iface, const gchar *prop, GError **error, gpointer user_data) {
    (void)conn; (void)sender; (void)obj_path; (void)error; (void)user_data;
    if (g_strcmp0(iface, "org.mpris.MediaPlayer2.Player") == 0) {
        if (!strcmp(prop, "PlaybackStatus"))
            return g_variant_new_string(paused ? "Paused" : playing ? "Playing" : "Stopped");
        if (!strcmp(prop, "Metadata")) {
            GVariantBuilder data;
            g_variant_builder_init(&data, G_VARIANT_TYPE_VARDICT);
            if (active()) {
                g_autofree gchar *path = g_strdup_printf("/org/mpris/MediaPlayer2/Track%" G_GUINT64_FORMAT, track_id);
                g_variant_builder_add(&data, "{sv}", "mpris:trackid", g_variant_new_object_path(path));
                g_variant_builder_add(&data, "{sv}", "xesam:title", g_variant_new_string(track_title ? track_title : station_name));
                g_variant_builder_add(&data, "{sv}", "xesam:album", g_variant_new_string(station_name));
                if (track_artist)
                    g_variant_builder_add(&data, "{sv}", "xesam:artist", g_variant_new_strv((const gchar *[]){track_artist}, 1));
            }
            return g_variant_builder_end(&data);
        }
        if (!strcmp(prop, "Volume"))
            return g_variant_new_double(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(mute)) ? 0 : gtk_range_get_value(GTK_RANGE(volume)) / 100);
        if (!strcmp(prop, "CanSeek")) return g_variant_new_boolean(FALSE);
        if (!strcmp(prop, "CanControl")) return g_variant_new_boolean(TRUE);
        if (!strcmp(prop, "CanPause")) return g_variant_new_boolean(active());
        if (g_str_has_prefix(prop, "Can")) {
            gint count = gtk_tree_model_iter_n_children(gtk_tree_view_get_model(GTK_TREE_VIEW(treeview)), NULL);
            return g_variant_new_boolean(count > (!strcmp(prop, "CanPlay") ? 0 : 1));
        }
    } else if (g_strcmp0(iface, "org.mpris.MediaPlayer2") == 0) {
        if (g_strcmp0(prop, "CanQuit") == 0) return g_variant_new_boolean(TRUE);
        if (g_strcmp0(prop, "CanRaise") == 0) return g_variant_new_boolean(TRUE);
        if (g_strcmp0(prop, "HasTrackList") == 0) return g_variant_new_boolean(FALSE);
    if (g_strcmp0(prop, "Identity") == 0) return g_variant_new_string(version);
        if (g_strcmp0(prop, "SupportedUriSchemes") == 0) return g_variant_new_strv(NULL, 0);
        if (g_strcmp0(prop, "SupportedMimeTypes") == 0) return g_variant_new_strv(NULL, 0);
    }
    return NULL;
}

static const gchar *mpris_obj_path = "/org/mpris/MediaPlayer2";

static GDBusConnection *session_bus;

static void mpris_changed(void) {
    if (!session_bus) return;
    GDBusInterfaceInfo *iface = introspection_data->interfaces[1];
    GVariantBuilder changed;
    g_variant_builder_init(&changed, G_VARIANT_TYPE_VARDICT);
    for (guint i = 0; iface->properties[i]; i++) {
        const gchar *key = iface->properties[i]->name;
        GVariant *value = mpris_handle_get_property(session_bus, NULL, NULL, iface->name, key, NULL, NULL);
        g_variant_builder_add(&changed, "{sv}", key, value);
    }
    g_dbus_connection_emit_signal(session_bus, NULL, mpris_obj_path,
        "org.freedesktop.DBus.Properties", "PropertiesChanged",
        g_variant_new("(sa{sv}as)", iface->name, &changed, NULL), NULL);
}

static gboolean mpris_set(GDBusConnection *conn, const gchar *sender, const gchar *path,
                          const gchar *iface, const gchar *prop, GVariant *value,
                          GError **error, gpointer data) {
    (void)conn; (void)sender; (void)path; (void)iface; (void)error; (void)data;
    if (strcmp(prop, "Volume")) return FALSE;
    double level = g_variant_get_double(value);
    if (level != level) return FALSE;
    gtk_range_set_value(GTK_RANGE(volume), CLAMP(level, 0, 1) * 100);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(mute), FALSE);
    return TRUE;
}

static void mpris_register(void) {
    introspection_data = g_dbus_node_info_new_for_xml(introspection_xml, NULL);
    GError *error = NULL;
    GDBusConnection *conn = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (!conn) {
        fprintf(stderr, "%s: %s\n", ui_text("UI", "Bus"), error->message);
        g_error_free(error);
        return;
    }
    session_bus = conn;
    (void)g_dbus_connection_register_object(
        conn,
        mpris_obj_path,
        introspection_data->interfaces[0],
        &(GDBusInterfaceVTable){
            .method_call = mpris_handle_method_call,
            .get_property = mpris_handle_get_property,
            .set_property = mpris_set,
        },
        NULL, NULL, NULL
    );
    (void)g_dbus_connection_register_object(
        conn,
        mpris_obj_path,
        introspection_data->interfaces[1],
        &(GDBusInterfaceVTable){
            .method_call = mpris_handle_method_call,
            .get_property = mpris_handle_get_property,
            .set_property = mpris_set,
        },
        NULL, NULL, NULL
    );
    // Registriraj ime na D-Bus
    g_bus_own_name(G_BUS_TYPE_SESSION, "org.mpris.MediaPlayer2.baradio", G_BUS_NAME_OWNER_FLAGS_NONE, NULL, NULL, NULL, NULL, NULL);
}

static const char *get_config_dir(void) {
    static gchar *directory;
    if (!directory) {
        const gchar *override = g_getenv("BARADIO_CONFIG_DIR");
        directory = override && g_path_is_absolute(override) ? g_strdup(override) :
            g_build_filename(g_get_home_dir(), ".config", "baradio", NULL);
        g_mkdir_with_parents(directory, 0700);
    }
    return directory;
}

static const char *get_db_path(void) {
    static gchar *path;
    if (!path) path = g_build_filename(get_config_dir(), "baradio.db", NULL);
    return path;
}

static const char *get_lock_path(void) {
    static gchar *path;
    if (!path) path = g_build_filename(get_config_dir(), "baradio.lock", NULL);
    return path;
}

// Simple settings helpers (store small key/value pairs in settings table)
static char *get_setting(const char *key) {
    sqlite3 *db;
    char *result = NULL;
    if (sqlite3_open(get_db_path(), &db) != SQLITE_OK) return NULL;
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(db, "SELECT value FROM settings WHERE key = ?;", -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, key, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char *val = sqlite3_column_text(stmt, 0);
            if (val) result = g_strdup((const char*)val);
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return result;
}

static void set_setting(const char *key, const char *value) {
    sqlite3 *db;
    if (sqlite3_open(get_db_path(), &db) != SQLITE_OK) return;
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(db, "REPLACE INTO settings (key, value) VALUES (?, ?);", -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, key, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, value, -1, SQLITE_TRANSIENT);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
}

// --- History logging helpers (do not use DB) ---
static void sanitize_filename(const char *in, char *out, size_t outlen) {
    size_t j = 0;
    for (size_t i = 0; in[i] && j + 1 < outlen; i++) {
        unsigned char c = (unsigned char)in[i];
        if (isalnum(c) || c == '-' || c == '_' || c == '.') {
            out[j++] = in[i];
        } else if (in[i] == ' ') {
            out[j++] = '_';
        } else {
            out[j++] = '_';
        }
    }
    if (j == 0 && outlen > 1) {
        out[0] = 's';
        out[1] = '\0';
    } else {
        out[j] = '\0';
    }
}

static gboolean load_history_setting(void) {
    const char *dir = get_config_dir();
    char path[512];
    snprintf(path, sizeof(path), "%s/history_enabled", dir);
    FILE *f = fopen(path, "r");
    if (!f) return FALSE;
    int v = 0;
    if (fscanf(f, "%d", &v) == 1) {
        fclose(f);
        return v == 1;
    }
    fclose(f);
    return FALSE;
}

static void save_history_setting(gboolean enabled) {
    const char *dir = get_config_dir();
    char path[512];
    snprintf(path, sizeof(path), "%s/history_enabled", dir);
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "%d\n", enabled ? 1 : 0);
    fclose(f);
}

static void record_song_change(const char *station_name, const char *song) {
    if (!station_name || !song || strlen(song) == 0) return;
    const char *dir = get_config_dir();
    char safe[256];
    sanitize_filename(station_name, safe, sizeof(safe));
    if (strlen(safe) == 0) return;
    char path[1024];
    int r = snprintf(path, sizeof(path), "%s/%s.txt", dir, safe);
    if (r < 0 || r >= (int)sizeof(path)) return;

    /* Scan one line at a time; a new song does not require rewriting the history. */
    FILE *file = fopen(path, "a+");
    if (!file) return;
    rewind(file);
    char *line = NULL;
    size_t size = 0;
    ssize_t length;
    gboolean duplicate = FALSE, need_newline = FALSE;
    while ((length = getline(&line, &size, file)) >= 0) {
        need_newline = length && line[length-1] != '\n';
        if (!strcmp(g_strstrip(line), song)) {
            duplicate = TRUE;
            break;
        }
    }
    free(line);
    if (!duplicate && feof(file))
        fprintf(file, "%s%s\n", need_newline ? "\n" : "", song);
    fclose(file);
}

static void on_toggle_history(GtkCheckMenuItem *item, gpointer user_data) {
    (void)user_data;
    history_logging_enabled = gtk_check_menu_item_get_active(GTK_CHECK_MENU_ITEM(item));
    save_history_setting(history_logging_enabled);
}

// Preveri ali je proces s podanim PID še živ in ali je to naša aplikacija
static int is_pid_running_and_ours(pid_t pid, const char *expected_cmdline) {
    if (pid <= 0) return 0;
    char proc_cmdline[512] = "";
    snprintf(proc_cmdline, sizeof(proc_cmdline), "/proc/%d/cmdline", pid);
    FILE *f = fopen(proc_cmdline, "r");
    if (!f) return 0;
    char cmdline[512] = "";
    size_t n = fread(cmdline, 1, sizeof(cmdline)-1, f);
    fclose(f);
    if (n == 0) return 0;
    // cmdline je null-separated, expected_cmdline je argv[0] ali /proc/self/exe
    if (strstr(cmdline, expected_cmdline) != NULL) return 1;
    return 0;
}

// Ustvari lock file z PID-om in cmdline, vrne 1 če uspe, 0 če že obstaja in je proces še živ in je naša aplikacija
static int create_lock_file() {
    const char *lock_path = get_lock_path();
    FILE *f = fopen(lock_path, "r");
    pid_t old_pid = 0;
    char old_cmdline[512] = "";
    int found = 0;
    if (f) {
        // Preberi PID in cmdline iz lock file
        if (fscanf(f, "%d\n%511[^\n]", &old_pid, old_cmdline) >= 1) {
            found = 1;
        }
        fclose(f);
    }
    // Pridobi trenutni cmdline (realpath do /proc/self/exe)
    char self_cmdline[512] = "";
    ssize_t len = readlink("/proc/self/exe", self_cmdline, sizeof(self_cmdline)-1);
    if (len > 0) self_cmdline[len] = '\0';
    else strncpy(self_cmdline, "baradio", sizeof(self_cmdline)-1);

    if (found && is_pid_running_and_ours(old_pid, old_cmdline)) {
        // Že teče naša instanca
        return 0;
    }
    // Zapiši svoj PID in cmdline
    f = fopen(lock_path, "w");
    if (!f) return 0;
    fprintf(f, "%d\n%s\n", getpid(), self_cmdline);
    fclose(f);
    return 1;
}

// Pobriši lock file
static void remove_lock_file() {
    const char *lock_path = get_lock_path();
    unlink(lock_path);
}

// Forward deklaracije za funkcije, ki jih uporabljajo handlerji menija
static void fill_station_store(GtkListStore *store);
static char *load_last_played();
static void clear_last_played();

// Forward deklaracije za kontrolne gumbe
void on_play_clicked(GtkButton *button, gpointer user_data);
// static void on_pause_clicked(GtkButton *button, gpointer user_data);
// static void on_stop_clicked(GtkButton *button, gpointer user_data);
static void on_next_clicked(GtkButton *button, gpointer user_data);
static void on_previous_clicked(GtkButton *button, gpointer user_data);

// --- HANDLERJI ZA KONTEKSTNI MENI --- //
static gchar *selected_station(void) {
    GtkTreeIter iter;
    GtkTreeModel *model;
    gchar *name = NULL;
    if (gtk_tree_selection_get_selected(gtk_tree_view_get_selection(GTK_TREE_VIEW(treeview)), &model, &iter))
        gtk_tree_model_get(model, &iter, 1, &name, -1);
    return name;
}

static gboolean valid_url(const gchar *url) {
    g_autoptr(GUri) uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
    if (!uri || !g_uri_get_host(uri) || !*g_uri_get_host(uri) || strpbrk(url, " \t\r\n")) return FALSE;
    const gchar *scheme = g_uri_get_scheme(uri);
    return gst_uri_protocol_is_supported(GST_URI_SRC, scheme);
}

static void probe_message(GstBus *bus, GstMessage *msg, gpointer data) {
    (void)bus;
    GtkDialog *dialog = data;
    GstElement *probe = g_object_get_data(G_OBJECT(dialog), "probe");
    if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR || GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS)
        gtk_dialog_response(dialog, GTK_RESPONSE_REJECT);
    if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_STATE_CHANGED && GST_MESSAGE_SRC(msg) == GST_OBJECT(probe)) {
        GstState state;
        gst_message_parse_state_changed(msg, NULL, &state, NULL);
        if (state == GST_STATE_PLAYING) {
            gint streams = 0;
            g_object_get(probe, "n-audio", &streams, NULL);
            gtk_dialog_response(dialog, streams ? GTK_RESPONSE_ACCEPT : GTK_RESPONSE_REJECT);
        }
    }
}

static gboolean probe_timeout(gpointer dialog) {
    gtk_dialog_response(dialog, GTK_RESPONSE_REJECT);
    return G_SOURCE_CONTINUE;
}

static gboolean check_stream(GtkWindow *parent, const gchar *url) {
    g_autoptr(GstElement) probe = gst_element_factory_make("playbin", NULL);
    GstElement *sink = probe ? gst_element_factory_make("fakesink", NULL) : NULL;
    if (!sink) return FALSE;
    g_object_set(probe, "uri", url, "audio-sink", sink, "flags", 2u, NULL);
    GtkWidget *dialog = gtk_message_dialog_new(parent, GTK_DIALOG_MODAL, GTK_MESSAGE_INFO,
        GTK_BUTTONS_CANCEL, "%s", ui_text("Audio", "Connecting"));
    g_object_set_data(G_OBJECT(dialog), "probe", probe);
    g_autoptr(GstBus) bus = gst_element_get_bus(probe);
    gst_bus_add_signal_watch(bus);
    g_signal_connect(bus, "message", G_CALLBACK(probe_message), dialog);
    guint timer = g_timeout_add_seconds(12, probe_timeout, dialog);
    gboolean ok = gst_element_set_state(probe, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE &&
                  gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT;
    g_source_remove(timer);
    gst_bus_remove_signal_watch(bus);
    gst_element_set_state(probe, GST_STATE_NULL);
    gtk_widget_destroy(dialog);
    return ok;
}

static gboolean change_station(const gchar *old, const gchar *name, const gchar *url) {
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;
    const gchar *sql = !name ? "DELETE FROM stations WHERE name=?3" :
        old ? "UPDATE stations SET name=?1,url=?2 WHERE name=?3" :
              "INSERT INTO stations(name,url,favorite,position) SELECT ?1,?2,?3,COALESCE(MAX(position),0)+1 FROM stations";
    gboolean ok = FALSE;
    if (sqlite3_open(get_db_path(), &db) == SQLITE_OK &&
        sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        if (name) {
            sqlite3_bind_text(stmt, 1, name, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, url, -1, SQLITE_TRANSIENT);
        }
        if (old) sqlite3_bind_text(stmt, 3, old, -1, SQLITE_TRANSIENT);
        else sqlite3_bind_int(stmt, 3, favorite_filter_enabled);
        ok = sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) > 0;
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    if (!ok) return FALSE;
    g_autofree gchar *last = load_last_played();
    if (old && !g_strcmp0(old, last)) {
        if (name) save_last_played(name);
        else clear_last_played();
    }
    load_station_urls();
    GtkTreeModel *model = gtk_tree_view_get_model(GTK_TREE_VIEW(treeview));
    GtkTreeModel *store = gtk_tree_model_filter_get_model(GTK_TREE_MODEL_FILTER(model));
    fill_station_store(GTK_LIST_STORE(store));
    if (old && !g_strcmp0(old, station_name)) {
        gboolean resume = name && !paused;
        paused = FALSE;
        if (resume) play_station(name);
        else on_play_clicked(NULL, NULL);
    }
    refresh_playback_ui();
    update_results(model);
    GtkTreeIter iter;
    for (gboolean valid = name && gtk_tree_model_get_iter_first(model, &iter); valid;
         valid = gtk_tree_model_iter_next(model, &iter)) {
        g_autofree gchar *row = NULL;
        gtk_tree_model_get(model, &iter, 1, &row, -1);
        if (!g_strcmp0(row, name)) {
            GtkTreePath *path = gtk_tree_model_get_path(model, &iter);
            gtk_tree_view_set_cursor(GTK_TREE_VIEW(treeview), path, NULL, FALSE);
            gtk_tree_path_free(path);
            break;
        }
    }
    return TRUE;
}

static void station_dialog(const gchar *old) {
    GtkWidget *dialog = gtk_dialog_new_with_buttons(ui_text("UI", old ? "Edit" : "Add"),
        GTK_WINDOW(main_window), GTK_DIALOG_MODAL, ui_text("UI", "Cancel"), GTK_RESPONSE_CANCEL,
        ui_text("UI", "Check"), GTK_RESPONSE_APPLY, ui_text("UI", "Save"), GTK_RESPONSE_OK, NULL);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    gtk_box_set_spacing(GTK_BOX(box), 6);
    GtkWidget *name_entry = gtk_entry_new(), *url_entry = gtk_entry_new(), *status = gtk_label_new(NULL);
    gtk_entry_set_width_chars(GTK_ENTRY(url_entry), 38);
    gtk_entry_set_activates_default(GTK_ENTRY(url_entry), TRUE);
    gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_OK);
    if (old) {
        gtk_entry_set_text(GTK_ENTRY(name_entry), old);
        gtk_entry_set_text(GTK_ENTRY(url_entry), g_hash_table_lookup(station_urls, old));
    }
    gtk_container_add(GTK_CONTAINER(box), gtk_label_new(ui_text("UI", "Name")));
    gtk_container_add(GTK_CONTAINER(box), name_entry);
    gtk_container_add(GTK_CONTAINER(box), gtk_label_new(ui_text("UI", "URL")));
    gtk_container_add(GTK_CONTAINER(box), url_entry);
    gtk_container_add(GTK_CONTAINER(box), status);
    gtk_widget_show_all(dialog);
    for (;;) {
        int response = gtk_dialog_run(GTK_DIALOG(dialog));
        if (response != GTK_RESPONSE_OK && response != GTK_RESPONSE_APPLY) break;
        g_autofree gchar *name = g_strdup(gtk_entry_get_text(GTK_ENTRY(name_entry)));
        g_autofree gchar *url = g_strdup(gtk_entry_get_text(GTK_ENTRY(url_entry)));
        g_strstrip(name);
        g_strstrip(url);
        const gchar *key;
        if (!valid_url(url)) key = "Invalid";
        else if (response == GTK_RESPONSE_APPLY) key = check_stream(GTK_WINDOW(dialog), url) ? "Valid" : "Unavailable";
        else if (!*name) key = "Missing";
        else if (g_strcmp0(name, old) && g_hash_table_contains(station_urls, name)) key = "Duplicate";
        else if (!change_station(old, name, url)) key = "Failed";
        else break;
        gtk_label_set_text(GTK_LABEL(status), ui_text("UI", key));
    }
    gtk_widget_destroy(dialog);
}

static void on_add_station(GtkMenuItem *item, gpointer data) {
    (void)item; (void)data;
    station_dialog(NULL);
}

static void on_edit_station(GtkMenuItem *item, gpointer data) {
    (void)item; (void)data;
    g_autofree gchar *name = selected_station();
    if (name) station_dialog(name);
}

static void on_delete_station(GtkMenuItem *item, gpointer data) {
    (void)item; (void)data;
    g_autofree gchar *name = selected_station();
    if (!name) return;
    GtkWidget *dialog = gtk_message_dialog_new(GTK_WINDOW(main_window), GTK_DIALOG_MODAL,
        GTK_MESSAGE_QUESTION, GTK_BUTTONS_YES_NO, ui_text("UI", "Confirm"), name);
    int response = gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
    if (response == GTK_RESPONSE_YES && !change_station(name, NULL, NULL)) {
        dialog = gtk_message_dialog_new(GTK_WINDOW(main_window), GTK_DIALOG_MODAL,
            GTK_MESSAGE_ERROR, GTK_BUTTONS_OK, "%s", ui_text("UI", "Failed"));
        gtk_dialog_run(GTK_DIALOG(dialog));
        gtk_widget_destroy(dialog);
    }
}

gboolean on_treeview_button_press(GtkWidget *treeview, GdkEventButton *event, gpointer user_data) {
    (void)user_data;
    if (event->type == GDK_BUTTON_PRESS && event->button == 1) {
        GtkTreePath *path = NULL;
        GtkTreeViewColumn *column = NULL;
        if (gtk_tree_view_get_path_at_pos(GTK_TREE_VIEW(treeview), event->x, event->y, &path, &column, NULL, NULL)) {
            gboolean star = column == gtk_tree_view_get_column(GTK_TREE_VIEW(treeview), 1);
            if (star) gtk_tree_view_set_cursor(GTK_TREE_VIEW(treeview), path, NULL, FALSE);
            gtk_tree_path_free(path);
            if (star) { on_toggle_favorite(NULL, treeview); return TRUE; }
        }
    }
    if (event->type == GDK_BUTTON_PRESS && event->button == 3) {
        GtkWidget *menu = gtk_menu_new();
        // Pred desnim klikom poskrbimo, da je vrstica pod kazalcem izbrana
        int x = (int)event->x;
        int y = (int)event->y;
        GtkTreePath *path = NULL;
        GtkTreeViewColumn *col = NULL;
        if (gtk_tree_view_get_path_at_pos(GTK_TREE_VIEW(treeview), x, y, &path, &col, NULL, NULL)) {
            GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(treeview));
            gtk_tree_selection_select_path(sel, path);
            gtk_tree_path_free(path);
        }
        GtkWidget *add_item = gtk_menu_item_new_with_label(ui_text("UI", "Add"));
        GtkWidget *edit_item = gtk_menu_item_new_with_label(ui_text("UI", "Edit"));
        GtkWidget *delete_item = gtk_menu_item_new_with_label(ui_text("UI", "Delete"));
        // Add option for favorites depending on the current state of the selected row
        GtkWidget *fav_item = NULL;
        GtkTreeSelection *selection = gtk_tree_view_get_selection(GTK_TREE_VIEW(treeview));
        GtkTreeModel *filter_model = GTK_TREE_MODEL(gtk_tree_view_get_model(GTK_TREE_VIEW(treeview)));
        GtkTreeIter iter;
        if (gtk_tree_selection_get_selected(selection, NULL, &iter)) {
            gchar *fav = NULL;
            gtk_tree_model_get(filter_model, &iter, 3, &fav, -1);
            if (fav && strlen(fav) > 0) fav_item = gtk_menu_item_new_with_label(ui_text("UI", "Unfavorite"));
            else fav_item = gtk_menu_item_new_with_label(ui_text("UI", "Favorite"));
            g_free(fav);
        }
        g_signal_connect(add_item, "activate", G_CALLBACK(on_add_station), treeview);
        g_signal_connect(edit_item, "activate", G_CALLBACK(on_edit_station), treeview);
        g_signal_connect(delete_item, "activate", G_CALLBACK(on_delete_station), treeview);
        if (fav_item) g_signal_connect(fav_item, "activate", G_CALLBACK(on_toggle_favorite), treeview);
        gtk_widget_set_sensitive(edit_item, fav_item != NULL);
        gtk_widget_set_sensitive(delete_item, fav_item != NULL);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), add_item);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), edit_item);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), delete_item);
        if (fav_item) gtk_menu_shell_append(GTK_MENU_SHELL(menu), fav_item);

        // History logging menu item (persisted to ~/.config/baradio/history_enabled)
        GtkWidget *history_item = gtk_check_menu_item_new_with_label(ui_text("UI", "History"));
        gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(history_item), history_logging_enabled);
        g_signal_connect(history_item, "toggled", G_CALLBACK(on_toggle_history), treeview);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), history_item);

        g_signal_connect(menu, "selection-done", G_CALLBACK(gtk_widget_destroy), NULL);
        gtk_widget_show_all(menu);
        gtk_menu_popup_at_pointer(GTK_MENU(menu), (GdkEvent*)event);
        return TRUE;
    }
    return FALSE;
}

// Toggle favorite for currently selected station
void on_toggle_favorite(GtkMenuItem *item, gpointer user_data) {
    (void)item;
    GtkWidget *treeview = GTK_WIDGET(user_data);
    GtkTreeSelection *selection = gtk_tree_view_get_selection(GTK_TREE_VIEW(treeview));
    GtkTreeModel *filter_model = GTK_TREE_MODEL(gtk_tree_view_get_model(GTK_TREE_VIEW(treeview)));
    GtkTreeIter iter;
    if (!gtk_tree_selection_get_selected(selection, NULL, &iter)) return;
    GtkTreePath *path = gtk_tree_model_get_path(filter_model, &iter);
    gint index = gtk_tree_path_get_indices(path)[0];
    gtk_tree_path_free(path);
    GtkTreeIter child;
    gtk_tree_model_filter_convert_iter_to_child_iter(GTK_TREE_MODEL_FILTER(filter_model), &child, &iter);
    GtkTreeModel *store = gtk_tree_model_filter_get_model(GTK_TREE_MODEL_FILTER(filter_model));
    g_autofree gchar *star = NULL;
    gint id;
    gtk_tree_model_get(store, &child, 3, &star, 5, &id, -1);
    gboolean favorite = !star || !*star;
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_open(get_db_path(), &db) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "UPDATE stations SET favorite=? WHERE id=?", -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_int(stmt, 1, favorite);
        sqlite3_bind_int(stmt, 2, id);
        if (sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db))
            gtk_list_store_set(GTK_LIST_STORE(store), &child, 3, favorite ? "★" : "", -1);
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    update_results(filter_model);
    gint count = gtk_tree_model_iter_n_children(filter_model, NULL);
    if (count && favorite_filter_enabled && !favorite) {
        path = gtk_tree_path_new_from_indices(MIN(index, count-1), -1);
        gtk_tree_view_set_cursor(GTK_TREE_VIEW(treeview), path, NULL, FALSE);
        gtk_tree_path_free(path);
    }
}

static GtkWidget *global_filter_entry;
static GtkWidget *empty_message;
static GtkWidget *station_count;
static gchar *search_string;
static gchar **search_words;

static const gchar *ui_text(const gchar *group, const gchar *key) {
    static GKeyFile *strings;
    if (!strings) {
        GBytes *data = g_resources_lookup_data("/si/baradio/theme.ini", G_RESOURCE_LOOKUP_FLAGS_NONE, NULL);
        strings = g_key_file_new();
        g_key_file_load_from_bytes(strings, data, G_KEY_FILE_KEEP_TRANSLATIONS, NULL);
        g_bytes_unref(data);
    }
    const gchar *language = g_getenv("BARADIO_LANG");
    g_autofree gchar *value = g_key_file_get_locale_string(strings, group, key, language && *language ? language : "sl", NULL);
    return g_intern_string(value);
}

static void update_results(GtkTreeModel *model) {
    mpris_changed();
    gint visible = gtk_tree_model_iter_n_children(model, NULL);
    gint total = gtk_tree_model_iter_n_children(gtk_tree_model_filter_get_model(GTK_TREE_MODEL_FILTER(model)), NULL);
    g_autofree gchar *count = g_strdup_printf("%d / %d", visible, total);
    gtk_label_set_text(GTK_LABEL(station_count), count);
    gtk_entry_set_placeholder_text(GTK_ENTRY(global_filter_entry),
        ui_text("Stations", favorite_filter_enabled ? "SearchFavorites" : "Search"));
    gtk_widget_set_visible(empty_message, !visible);
    if (!visible) {
        const gchar *key = "Empty";
        if (total && search_string)
            key = favorite_filter_enabled ? "NoFavoriteResults" : "NoResults";
        else if (total && favorite_filter_enabled)
            key = "NoFavorites";
        gtk_label_set_text(GTK_LABEL(empty_message), ui_text("Stations", key));
    } else if (!gtk_tree_selection_count_selected_rows(gtk_tree_view_get_selection(GTK_TREE_VIEW(treeview)))) {
        GtkTreePath *first = gtk_tree_path_new_first();
        gtk_tree_view_set_cursor(GTK_TREE_VIEW(treeview), first, NULL, FALSE);
        gtk_tree_path_free(first);
    }
}

static void update_favorites_icon(GtkToggleButton *button) {
    gtk_widget_set_tooltip_text(GTK_WIDGET(button),
        ui_text("Stations", favorite_filter_enabled ? "All" : "Favorites"));
    GtkImage *image = GTK_IMAGE(gtk_button_get_image(GTK_BUTTON(button)));
    const char *icon = gtk_toggle_button_get_active(button)
        ? "starred-symbolic" : "non-starred-symbolic";
    gtk_image_set_from_icon_name(image, icon, GTK_ICON_SIZE_BUTTON);
}

// Handler za klik na headerbar favorite toggle
static void on_fav_toggle_clicked(GtkToggleButton *button, gpointer user_data) {
    (void)user_data;
    favorite_filter_enabled = gtk_toggle_button_get_active(button);
    update_favorites_icon(button);
    set_setting("show_favorites_only", favorite_filter_enabled ? "1" : "0");
    // Refiltiraj model
    GtkTreeModel *filter_model = GTK_TREE_MODEL(gtk_tree_view_get_model(GTK_TREE_VIEW(treeview)));
    gtk_tree_model_filter_refilter(GTK_TREE_MODEL_FILTER(filter_model));
    update_results(filter_model);
}



// Globalne spremenljivke za kontrolne gumbe
static GtkWidget *play_button = NULL;
//static GtkWidget *pause_button = NULL; // ni več v rabi

static int consecutive_stream_errors = 0;

static guint audio_save_timer;

static gboolean save_audio(gpointer data) {
    (void)data;
    audio_save_timer = 0;
    for (int i = 0; i < 4; i++) {
        GtkWidget *slider = i ? bands[i-1] : volume;
        if (!slider) continue;
        g_autofree gchar *value = g_strdup_printf("%.0f", gtk_range_get_value(GTK_RANGE(slider)));
        set_setting(i ? band_keys[i-1] : "volume", value);
    }
    set_setting("mute", gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(mute)) ? "1" : "0");
    return G_SOURCE_REMOVE;
}

static void apply_audio(void) {
    gboolean muted = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(mute));
    double level = gtk_range_get_value(GTK_RANGE(volume)) / 100;
    if (pipeline) g_object_set(pipeline, "volume", level, "mute", muted, NULL);
    if (equalizer)
        for (int i = 0; i < 3; i++)
            g_object_set(equalizer, band_keys[i], gtk_range_get_value(GTK_RANGE(bands[i])), NULL);
    gtk_image_set_from_icon_name(GTK_IMAGE(gtk_button_get_image(GTK_BUTTON(mute))),
        muted || !level ? "audio-volume-muted-symbolic" :
        level < .35 ? "audio-volume-low-symbolic" :
        level < .7 ? "audio-volume-medium-symbolic" : "audio-volume-high-symbolic", GTK_ICON_SIZE_BUTTON);
    gtk_widget_set_tooltip_text(mute, ui_text("Audio", muted ? "Unmute" : "Mute"));
    atk_object_set_name(gtk_widget_get_accessible(mute), ui_text("Audio", muted ? "Unmute" : "Mute"));
}

static void audio_changed(GtkWidget *widget, gpointer data) {
    (void)data;
    if (widget == volume && gtk_range_get_value(GTK_RANGE(volume)) > 0)
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(mute), FALSE);
    apply_audio();
    if (audio_save_timer) g_source_remove(audio_save_timer);
    audio_save_timer = g_timeout_add(350, save_audio, NULL);
    if (widget == volume || widget == mute) mpris_changed();
}

static GtkWidget *audio_scale(const gchar *key, const gchar *title, int min, int max, int initial) {
    GtkWidget *scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, min, max, 1);
    g_autofree gchar *saved = get_setting(key);
    gtk_range_set_value(GTK_RANGE(scale), saved ? atoi(saved) : initial);
    gtk_scale_set_value_pos(GTK_SCALE(scale), GTK_POS_RIGHT);
    gtk_widget_set_tooltip_text(scale, title);
    atk_object_set_name(gtk_widget_get_accessible(scale), title);
    g_signal_connect(scale, "value-changed", G_CALLBACK(audio_changed), NULL);
    return scale;
}

static void reset_bands(GtkButton *button, gpointer data) {
    (void)button; (void)data;
    for (int i = 0; i < 3; i++) gtk_range_set_value(GTK_RANGE(bands[i]), 0);
}

static GtkWidget *audio_controls(void) {
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    mute = gtk_toggle_button_new();
    gtk_button_set_image(GTK_BUTTON(mute), gtk_image_new());
    g_autofree gchar *saved = get_setting("mute");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(mute), !g_strcmp0(saved, "1"));
    g_signal_connect(mute, "toggled", G_CALLBACK(audio_changed), NULL);
    gtk_box_pack_start(GTK_BOX(row), mute, FALSE, FALSE, 0);
    volume = audio_scale("volume", ui_text("Audio", "Volume"), 0, 100, 100);
    gtk_box_pack_start(GTK_BOX(row), volume, TRUE, TRUE, 0);
    apply_audio();
    GstElementFactory *factory = gst_element_factory_find("equalizer-3bands");
    if (!factory) return row;
    gst_object_unref(factory);
    GtkWidget *button = gtk_menu_button_new();
    gtk_button_set_image(GTK_BUTTON(button), gtk_image_new_from_icon_name("preferences-system-symbolic", GTK_ICON_SIZE_BUTTON));
    gtk_widget_set_tooltip_text(button, ui_text("Audio", "EQ"));
    atk_object_set_name(gtk_widget_get_accessible(button), ui_text("Audio", "EQ"));
    GtkWidget *popover = gtk_popover_new(button);
    GtkWidget *grid = gtk_grid_new();
    gtk_container_set_border_width(GTK_CONTAINER(grid), 10);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 8);
    const gchar *keys[] = {"Bass", "Mid", "High"};
    for (int i = 0; i < 3; i++) {
        const gchar *title = ui_text("Audio", keys[i]);
        bands[i] = audio_scale(band_keys[i], title, -12, 12, 0);
        gtk_widget_set_size_request(bands[i], 180, -1);
        gtk_grid_attach(GTK_GRID(grid), gtk_label_new(title), 0, i, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), bands[i], 1, i, 1, 1);
    }
    GtkWidget *reset = gtk_button_new_with_label(ui_text("Audio", "Reset"));
    g_signal_connect(reset, "clicked", G_CALLBACK(reset_bands), NULL);
    gtk_grid_attach(GTK_GRID(grid), reset, 0, 3, 2, 1);
    gtk_container_add(GTK_CONTAINER(popover), grid);
    gtk_widget_show_all(grid);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(button), popover);
    gtk_box_pack_end(GTK_BOX(row), button, FALSE, FALSE, 0);
    return row;
}

static void detach_pipeline_bus() {
    if (!active_pipeline_bus) return;
    gst_bus_remove_signal_watch(active_pipeline_bus);
    gst_object_unref(active_pipeline_bus);
    active_pipeline_bus = NULL;
}

static GThreadPool *stream_cleanup;

static void stop_stream(gpointer data, gpointer unused) {
    (void)unused;
    GstElement *old = data;
    gst_element_set_state(old, GST_STATE_NULL);
    gst_object_unref(old);
}

static void release_stream(void) {
    g_clear_handle_id(&connect_timer, g_source_remove);
    g_clear_handle_id(&stable_timer, g_source_remove);
    detach_pipeline_bus();
    equalizer = NULL;
    playing = FALSE;
    if (pipeline) {
        /* Only the detached player goes to the worker. GTK and the new bus stay here. */
        GstElement *old = g_steal_pointer(&pipeline);
        g_object_set(old, "mute", TRUE, NULL);
        if (stream_cleanup) g_thread_pool_push(stream_cleanup, old, NULL);
        else stop_stream(old, NULL);
    }
    g_clear_pointer(&current_song, g_free);
    g_clear_pointer(&track_artist, g_free);
    g_clear_pointer(&track_title, g_free);
}

static void destroy_pipeline(void) {
    paused = FALSE;
    g_clear_handle_id(&retry_timer, g_source_remove);
    release_stream();
    g_clear_pointer(&station_name, g_free);
    g_clear_pointer(&current_station, g_free);
    consecutive_stream_errors = 0;
}

static void show_status(const gchar *text) {
    gtk_label_set_text(GTK_LABEL(label), text);
    gtk_widget_set_tooltip_text(label, text);
}

static void pause_live(void) {
    g_clear_handle_id(&retry_timer, g_source_remove);
    release_stream();
    paused = TRUE;
    show_status(ui_text("Audio", "Paused"));
    refresh_playback_ui();
    update_play_item_label();
    update_current_playing_item();
}

// --- KONTROLNI GUMBI --- //

void on_play_clicked(GtkButton *button, gpointer user_data) {
    (void)button; (void)user_data;
    consecutive_stream_errors = 0;
    if (paused) {
        paused = FALSE;
        start_stream(NULL);
        refresh_playback_ui();
        update_play_item_label();
    } else if (active()) {
        // Če že predvaja, ustavi (kot je bila logika v stop)
        destroy_pipeline();
        show_status(ui_text("Audio", "Idle"));
        refresh_playback_ui();
        update_play_item_label();
        update_current_playing_item();
    } else {
        // Če pipeline ne obstaja, predvajaj izbrano postajo v treeview
        GtkTreeModel *filter_model = GTK_TREE_MODEL(gtk_tree_view_get_model(GTK_TREE_VIEW(treeview)));
        GtkTreeSelection *selection = gtk_tree_view_get_selection(GTK_TREE_VIEW(treeview));
        GtkTreeIter iter;
        if (gtk_tree_selection_get_selected(selection, NULL, &iter) || gtk_tree_model_get_iter_first(filter_model, &iter)) {
            gchar *name = NULL;
            gtk_tree_model_get(filter_model, &iter, 1, &name, -1);
            if (name) {
                play_station(name);
                g_free(name);
            }
        }
    }
    gtk_widget_grab_focus(treeview);
}

static void step_station(int direction) {
    GtkTreeView *view = GTK_TREE_VIEW(treeview);
    GtkTreeModel *model = gtk_tree_view_get_model(view);
    gint count = gtk_tree_model_iter_n_children(model, NULL);
    if (!count) return;
    GtkTreeIter iter;
    gint index = direction > 0 ? -1 : 0;
    if (gtk_tree_selection_get_selected(gtk_tree_view_get_selection(view), NULL, &iter)) {
        GtkTreePath *path = gtk_tree_model_get_path(model, &iter);
        index = gtk_tree_path_get_indices(path)[0];
        gtk_tree_path_free(path);
    }
    if (active() && gtk_tree_model_get_iter_first(model, &iter)) {
        gint row = 0;
        do {
            g_autofree gchar *name = NULL;
            gtk_tree_model_get(model, &iter, 1, &name, -1);
            if (!g_strcmp0(name, station_name)) { index = row; break; }
            row++;
        } while (gtk_tree_model_iter_next(model, &iter));
    }
    index = (index + direction + count) % count;
    gtk_tree_model_iter_nth_child(model, &iter, NULL, index);
    g_autofree gchar *name = NULL;
    gtk_tree_model_get(model, &iter, 1, &name, -1);
    GtkTreePath *path = gtk_tree_model_get_path(model, &iter);
    gtk_tree_view_set_cursor(view, path, NULL, FALSE);
    gtk_tree_path_free(path);
    if (paused || g_strcmp0(name, station_name)) play_station(name);
}

static void on_next_clicked(GtkButton *button, gpointer data) {
    (void)button; (void)data;
    step_station(1);
}

static void on_previous_clicked(GtkButton *button, gpointer data) {
    (void)button; (void)data;
    step_station(-1);
}

// Pomožna funkcija za osvežitev barve aktivne postaje
static void refresh_playback_ui() {
    mpris_changed();
    if (play_button) {
        const gchar *icon = active() && !paused ? "media-playback-stop-symbolic" : "media-playback-start-symbolic";
        gtk_button_set_image(GTK_BUTTON(play_button), gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_BUTTON));
        gtk_widget_set_tooltip_text(play_button, ui_text("Stations", active() && !paused ? "Stop" : "Play"));
    }
    GtkTreeModel *model = gtk_tree_model_filter_get_model(
        GTK_TREE_MODEL_FILTER(gtk_tree_view_get_model(GTK_TREE_VIEW(treeview))));
    GtkTreeIter iter;
    for (gboolean valid = gtk_tree_model_get_iter_first(model, &iter); valid;
         valid = gtk_tree_model_iter_next(model, &iter)) {
        g_autofree gchar *name = NULL;
        g_autofree gchar *marker = NULL;
        gtk_tree_model_get(model, &iter, 0, &marker, 1, &name, -1);
        const gchar *next = active() && !g_strcmp0(name, station_name) ? "▶" : "";
        if (g_strcmp0(marker, next))
            gtk_list_store_set(GTK_LIST_STORE(model), &iter, 0, next, -1);
    }
}

// Funkcije za zadnjo predvajano postajo
static void save_last_played(const char *name) {
    sqlite3 *db;
    if (sqlite3_open(get_db_path(), &db) != SQLITE_OK) return;
    sqlite3_exec(db, "DELETE FROM last_played;", 0, 0, 0);
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(db, "INSERT INTO last_played (name) VALUES (?);", -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, name, -1, SQLITE_TRANSIENT);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
}

static char *load_last_played() {
    sqlite3 *db;
    char *result = NULL;
    if (sqlite3_open(get_db_path(), &db) != SQLITE_OK) return NULL;
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(db, "SELECT name FROM last_played LIMIT 1;", -1, &stmt, NULL) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *name = (const char *)sqlite3_column_text(stmt, 0);
            if (name) result = g_strdup(name);
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return result;
}

// Pobriši vnos iz tabele last_played
static void clear_last_played() {
    sqlite3 *db;
    if (sqlite3_open(get_db_path(), &db) != SQLITE_OK) return;
    sqlite3_exec(db, "DELETE FROM last_played;", 0, 0, 0);
    sqlite3_close(db);
}

gboolean on_filter_entry_key_press(GtkWidget *, GdkEventKey *, gpointer);

// Globalni handler za ESC na glavnem oknu
gboolean on_main_window_key_press(GtkWidget *widget, GdkEventKey *event, gpointer user_data) {
    (void)widget;
    if ((event->state & gtk_accelerator_get_default_mod_mask()) == GDK_CONTROL_MASK &&
        gdk_keyval_to_lower(event->keyval) == GDK_KEY_f) {
        gtk_widget_grab_focus(global_filter_entry);
        gtk_editable_select_region(GTK_EDITABLE(global_filter_entry), 0, -1);
        return TRUE;
    }
    switch (event->keyval) {
        case GDK_KEY_Escape:
            return on_filter_entry_key_press(global_filter_entry, event, user_data);
        case GDK_KEY_AudioPlay:
            if (active() && !paused) pause_live();
            else on_play_clicked(NULL, NULL);
            return TRUE;
        case GDK_KEY_AudioPause:
            if (active() && !paused) pause_live();
            return TRUE;
        case GDK_KEY_AudioStop:
            paused = FALSE;
            if (active()) on_play_clicked(NULL, NULL);
            return TRUE;
        case GDK_KEY_AudioNext:
        case GDK_KEY_AudioForward:
            on_next_clicked(NULL, NULL);
            return TRUE;
        case GDK_KEY_AudioPrev:
        case GDK_KEY_AudioRewind:
            on_previous_clicked(NULL, NULL);
            return TRUE;
        default:
            break;
    }
    return FALSE;
}

// Handler za ESC v filter_entry
gboolean on_filter_entry_key_press(GtkWidget *entry, GdkEventKey *event, gpointer user_data) {
    (void)user_data;
    if (event->keyval == GDK_KEY_Escape) {
        gtk_entry_set_text(GTK_ENTRY(entry), "");
        gtk_widget_grab_focus(treeview); // Postavi fokus na treeview

        // Premakni selekcijo na trenutno aktivno postajo, če obstaja
        if (active()) {
            GtkTreeModel *filter_model = GTK_TREE_MODEL(gtk_tree_view_get_model(GTK_TREE_VIEW(treeview)));
            GtkTreeIter iter;
            gboolean valid = gtk_tree_model_get_iter_first(filter_model, &iter);
            while (valid) {
                gchar *name = NULL;
                gtk_tree_model_get(filter_model, &iter, 1, &name, -1);
                if (name) {
                    if (!g_strcmp0(name, station_name)) {
                        GtkTreePath *path = gtk_tree_model_get_path(filter_model, &iter);
                        gtk_tree_view_set_cursor(GTK_TREE_VIEW(treeview), path, NULL, FALSE);
                        gtk_tree_view_scroll_to_cell(GTK_TREE_VIEW(treeview), path, NULL, TRUE, 0.5, 0.0);
                        gtk_tree_path_free(path);
                        g_free(name);
                        break;
                    }
                    g_free(name);
                }
                valid = gtk_tree_model_iter_next(filter_model, &iter);
            }
        }
        return TRUE;
    } else if (event->keyval == GDK_KEY_Up) {
        // Tipka gor - premakni selekcijo v treeview gor
        GtkTreeModel *filter_model = GTK_TREE_MODEL(gtk_tree_view_get_model(GTK_TREE_VIEW(treeview)));
        GtkTreeSelection *selection = gtk_tree_view_get_selection(GTK_TREE_VIEW(treeview));
        GtkTreeIter iter;
        GtkTreePath *path = NULL;
        if (gtk_tree_selection_get_selected(selection, NULL, &iter)) {
            path = gtk_tree_model_get_path(filter_model, &iter);
            if (path && gtk_tree_path_prev(path)) {
                gtk_tree_view_set_cursor(GTK_TREE_VIEW(treeview), path, NULL, FALSE);
                gtk_tree_view_scroll_to_cell(GTK_TREE_VIEW(treeview), path, NULL, TRUE, 0.5, 0.0);
            }
            if (path) gtk_tree_path_free(path);
        }
        return TRUE;
    } else if (event->keyval == GDK_KEY_Down) {
        // Tipka dol - premakni selekcijo v treeview dol
        GtkTreeModel *filter_model = GTK_TREE_MODEL(gtk_tree_view_get_model(GTK_TREE_VIEW(treeview)));
        GtkTreeSelection *selection = gtk_tree_view_get_selection(GTK_TREE_VIEW(treeview));
        GtkTreeIter iter;
        if (gtk_tree_selection_get_selected(selection, NULL, &iter)) {
            if (gtk_tree_model_iter_next(filter_model, &iter)) {
                GtkTreePath *path = gtk_tree_model_get_path(filter_model, &iter);
                gtk_tree_view_set_cursor(GTK_TREE_VIEW(treeview), path, NULL, FALSE);
                gtk_tree_view_scroll_to_cell(GTK_TREE_VIEW(treeview), path, NULL, TRUE, 0.5, 0.0);
                gtk_tree_path_free(path);
            }
        }
        return TRUE;
    } else if (event->keyval == GDK_KEY_Return || event->keyval == GDK_KEY_KP_Enter) {
        GtkTreePath *path = NULL;
        gtk_tree_view_get_cursor(GTK_TREE_VIEW(treeview), &path, NULL);
        if (path) {
            gtk_tree_view_row_activated(GTK_TREE_VIEW(treeview), path, NULL);
            gtk_tree_path_free(path);
        }
        return TRUE;
    }
    return FALSE;
}

gboolean on_treeview_key_press(GtkWidget *widget, GdkEventKey *event, gpointer user_data) {
    GdkModifierType mods = event->state & gtk_accelerator_get_default_mod_mask();
    if (mods == GDK_CONTROL_MASK && gdk_keyval_to_lower(event->keyval) == GDK_KEY_d) {
        on_toggle_favorite(NULL, widget);
        return TRUE;
    }
    if (!mods && event->keyval == GDK_KEY_space) {
        on_play_clicked(NULL, NULL);
        return TRUE;
    }
    gunichar c = gdk_keyval_to_unicode(event->keyval);
    if ((mods & ~GDK_SHIFT_MASK) || !g_unichar_isprint(c)) return FALSE;
    gchar buf[8] = {0};
    g_unichar_to_utf8(c, buf);
    gtk_widget_grab_focus(GTK_WIDGET(user_data));
    gtk_entry_set_text(GTK_ENTRY(user_data), buf);
    gtk_editable_set_position(GTK_EDITABLE(user_data), -1);
    return TRUE;
}

static gchar *search_key(const gchar *text) {
    g_autofree gchar *folded = g_utf8_casefold(text, -1);
    gchar *normalized = g_utf8_normalize(folded, -1, G_NORMALIZE_NFD);
    gchar *out = normalized;
    for (gchar *p = normalized; *p; p = g_utf8_next_char(p)) {
        gunichar c = g_utf8_get_char(p);
        if (!g_unichar_ismark(c)) out += g_unichar_to_utf8(c, out);
    }
    *out = 0;
    return g_strstrip(normalized);
}

// Funkcija za filtriranje vrstic glede na search_string
gboolean station_filter_func(GtkTreeModel *model, GtkTreeIter *iter, gpointer data) {
    (void)data;
    // If the favorites filter is enabled, check column 3
    if (favorite_filter_enabled) {
        gchar *fav = NULL;
        gtk_tree_model_get(model, iter, 3, &fav, -1);
        gboolean isfav = (fav && strlen(fav) > 0);
        g_free(fav);
        if (!isfav) return FALSE;
    }
    if (!search_string) return TRUE;
    g_autofree gchar *key = NULL;
    gtk_tree_model_get(model, iter, 2, &key, -1);
    if (!key) return FALSE;
    for (gchar **word = search_words; *word; word++)
        if (!strstr(key, *word)) return FALSE;
    return TRUE;
}

// Glavno okno
GtkWidget *main_window = NULL;
GtkWidget *label = NULL;
GtkListStore *station_store = NULL;
GtkWidget *treeview = NULL;
char *last_played_name = NULL;
// GStreamer pipeline in trenutno predvajana postaja
GstElement *pipeline = NULL;


// Forward deklaracije
static gboolean reorder_stations(int station_id, int target);


// Handler za spremembo search entry
void on_search_entry_changed(GtkEntry *entry, gpointer user_data) {
    const char *txt = gtk_entry_get_text(entry);
    g_free(search_string);
    search_string = search_key(txt);
    g_strfreev(search_words);
    search_words = g_strsplit_set(search_string, " \t", -1);
    if (!*search_string) g_clear_pointer(&search_string, g_free);
    gtk_tree_model_filter_refilter(GTK_TREE_MODEL_FILTER(user_data));
    update_results(GTK_TREE_MODEL(user_data));
}

// --- DRAG AND DROP HANDLERJI --- //

void on_drag_data_get(GtkWidget *widget, GdkDragContext *context, GtkSelectionData *selection_data, guint info, guint time, gpointer user_data) {
    (void)widget; (void)context; (void)info; (void)time; (void)user_data;
    // Nastavimo dummy podatke, saj dejanske podatke dobimo iz modela v on_drag_data_received
    gtk_selection_data_set_text(selection_data, "station_reorder", -1);
}

// Handler za drag-motion (potreben za vizualno povratno informacijo in dovoljenje drop-a)
gboolean on_drag_motion(GtkWidget *widget, GdkDragContext *context, gint x, gint y, guint time, gpointer user_data) {
    (void)user_data;
    GtkTreeView *tv = GTK_TREE_VIEW(widget);
    GtkTreePath *path = NULL;
    GtkTreeViewDropPosition pos;

    // Če imamo filter ali search, ne dovoli
    if (favorite_filter_enabled || search_string) {
        gdk_drag_status(context, 0, time);
        return FALSE;
    }

    // Ugotovi, kam ciljamo
    if (gtk_tree_view_get_dest_row_at_pos(tv, x, y, &path, &pos)) {
        // Nastavi vizualni indikator
        gtk_tree_view_set_drag_dest_row(tv, path, pos);
        gdk_drag_status(context, GDK_ACTION_MOVE, time);
        gtk_tree_path_free(path);
        return TRUE;
    } else {
        // Če nismo nad vrstico, preveri če smo na koncu seznama
        // (To je malo bolj zapleteno, zaenkrat dovolimo drop samo na obstoječe vrstice)
        gdk_drag_status(context, 0, time);
        return FALSE;
    }
}

// Handler za drag-drop (potreben za preprečitev GTK opozorila in sprožitev prenosa podatkov)
gboolean on_drag_drop(GtkWidget *widget, GdkDragContext *context, gint x, gint y, guint time, gpointer user_data) {
    (void)user_data; (void)x; (void)y;

    // Če imamo filter ali search, ne dovoli
    if (favorite_filter_enabled || search_string) {
        gtk_drag_finish(context, FALSE, FALSE, time);
        return TRUE; // Handled
    }

    // Zahtevaj podatke (to sproži on_drag_data_received)
    // Uporabimo prvi target (imamo samo enega: text/plain oz. GTK_TARGET_SAME_APP)
    GdkAtom target = gtk_drag_dest_find_target(widget, context, NULL);
    if (target != GDK_NONE) {
        gtk_drag_get_data(widget, context, target, time);
        return TRUE; // Prepreči default handler
    }

    return FALSE;
}

void on_drag_data_received(GtkWidget *widget, GdkDragContext *context, gint x, gint y, GtkSelectionData *selection_data, guint info, guint time, gpointer user_data) {
    (void)selection_data; (void)info; (void)user_data;

    GtkTreeView *tv = GTK_TREE_VIEW(widget);
    GtkTreeModel *model = gtk_tree_view_get_model(tv);
    GtkTreePath *dest_path = NULL;
    GtkTreeViewDropPosition drop_pos;

    // 1. Preveri pogoje
    if (favorite_filter_enabled || search_string) {
        gtk_drag_finish(context, FALSE, FALSE, time);
        return;
    }

    // 2. Dobi ciljno vrstico
    if (!gtk_tree_view_get_dest_row_at_pos(tv, x, y, &dest_path, &drop_pos)) {
        gtk_drag_finish(context, FALSE, FALSE, time);
        return;
    }

    // 3. Dobi izvorno vrstico (iz selekcije)
    GtkTreeSelection *selection = gtk_tree_view_get_selection(tv);
    GtkTreeIter source_iter;
    if (!gtk_tree_selection_get_selected(selection, NULL, &source_iter)) {
        gtk_tree_path_free(dest_path);
        gtk_drag_finish(context, FALSE, FALSE, time);
        return;
    }

    gint source_id;
    gtk_tree_model_get(model, &source_iter, 5, &source_id, -1);
    gint target = gtk_tree_path_get_indices(dest_path)[0];
    gtk_tree_path_free(dest_path);
    if (drop_pos == GTK_TREE_VIEW_DROP_AFTER || drop_pos == GTK_TREE_VIEW_DROP_INTO_OR_AFTER)
        target++;
    if (!reorder_stations(source_id, target)) {
        gtk_drag_finish(context, FALSE, FALSE, time);
        return;
    }

    // Osveži model
    fill_station_store(station_store);

    refresh_playback_ui();
    // Poskusi obnoviti selekcijo na premaknjeno postajo
    // To zahteva iskanje iterja z istim ID-jem v osveženem modelu
    // (Lahko implementiramo kasneje za boljšo izkušnjo)
    GtkTreeModel *filter_model = gtk_tree_view_get_model(tv);
    GtkTreeIter iter;
    gboolean valid = gtk_tree_model_get_iter_first(filter_model, &iter);
    while (valid) {
        gint id;
        gtk_tree_model_get(filter_model, &iter, 5, &id, -1);
        if (id == source_id) {
            GtkTreePath *new_path = gtk_tree_model_get_path(filter_model, &iter);
            gtk_tree_selection_select_iter(selection, &iter);
            gtk_tree_view_scroll_to_cell(tv, new_path, NULL, TRUE, 0.5, 0.0);
            gtk_tree_path_free(new_path);
            break;
        }
        valid = gtk_tree_model_iter_next(filter_model, &iter);
    }

    gtk_drag_finish(context, TRUE, FALSE, time);

    // Prepreči default handler (GTK warning fix)
    g_signal_stop_emission_by_name(widget, "drag-data-received");
}


// Handler za GStreamer bus message (prikaz metapodatkov skladbe + napake)
static void stream_failed(gboolean retry) {
    release_stream();
    if (retry && consecutive_stream_errors < 3) {
        guint delay = 2u << consecutive_stream_errors++;
        g_autofree gchar *status = g_strdup_printf(ui_text("Audio", "Retry"), station_name, delay);
        show_status(status);
        retry_timer = g_timeout_add_seconds(delay, start_stream, NULL);
    } else {
        destroy_pipeline();
        show_status(ui_text("Audio", "Error"));
    }
    refresh_playback_ui();
    update_play_item_label();
    update_current_playing_item();
}

static gboolean connect_timeout(gpointer data) {
    (void)data;
    connect_timer = 0;
    stream_failed(TRUE);
    return G_SOURCE_REMOVE;
}

static gboolean stream_stable(gpointer data) {
    (void)data;
    stable_timer = 0;
    consecutive_stream_errors = 0;
    return G_SOURCE_REMOVE;
}

static gchar *clean_tag(GstTagList *tags, const gchar *key) {
    gchar *value = NULL;
    if (!gst_tag_list_get_string(tags, key, &value)) return NULL;
    g_strdelimit(value, "\r\n\t", ' ');
    if (!*g_strstrip(value)) g_clear_pointer(&value, g_free);
    return value;
}

static void update_tags(GstMessage *message) {
    GstTagList *tags = NULL;
    gst_message_parse_tag(message, &tags);
    g_autofree gchar *title = clean_tag(tags, GST_TAG_TITLE);
    g_autofree gchar *artist = clean_tag(tags, GST_TAG_ARTIST);
    gst_tag_list_unref(tags);
    if (!title && !artist) return;
    if (title && g_strcmp0(title, track_title)) {
        if (track_title) g_clear_pointer(&track_artist, g_free);
        g_free(track_title);
        track_title = g_steal_pointer(&title);
    }
    if (artist) {
        g_free(track_artist);
        track_artist = g_steal_pointer(&artist);
    }
    if (!track_title) return;
    g_autofree gchar *song = track_artist && !g_str_has_prefix(track_title, track_artist)
        ? g_strjoin(" – ", track_artist, track_title, NULL) : g_strdup(track_title);
    if (!g_strcmp0(current_song, song)) return;
    g_free(current_song);
    current_song = g_steal_pointer(&song);
    track_id++;
    if (playing) {
        show_status(current_song);
        if (history_logging_enabled) record_song_change(station_name, current_song);
    }
    update_current_playing_item();
    mpris_changed();
}

static void on_gst_message(GstBus *bus, GstMessage *msg, gpointer data) {
    (void)data;
    if (!pipeline || bus != active_pipeline_bus) return;
    switch (GST_MESSAGE_TYPE(msg)) {
    case GST_MESSAGE_STATE_CHANGED:
        if (GST_MESSAGE_SRC(msg) == GST_OBJECT(pipeline)) {
            GstState state;
            gst_message_parse_state_changed(msg, NULL, &state, NULL);
            if (state == GST_STATE_PLAYING && !playing) {
                gint streams = 0;
                g_object_get(pipeline, "n-audio", &streams, NULL);
                if (!streams) { stream_failed(FALSE); return; }
                playing = TRUE;
                g_clear_handle_id(&connect_timer, g_source_remove);
                stable_timer = g_timeout_add_seconds(30, stream_stable, NULL);
                show_status(current_song ? current_song : station_name);
                if (current_song && history_logging_enabled) record_song_change(station_name, current_song);
                save_last_played(station_name);
                mpris_changed();
            }
        }
        break;
    case GST_MESSAGE_TAG:
        update_tags(msg);
        break;
    case GST_MESSAGE_ERROR: {
        g_autoptr(GError) error = NULL;
        gst_message_parse_error(msg, &error, NULL);
        stream_failed(error->domain == GST_RESOURCE_ERROR &&
            error->code != GST_RESOURCE_ERROR_NOT_FOUND &&
            error->code != GST_RESOURCE_ERROR_NOT_AUTHORIZED);
        break;
    }
    case GST_MESSAGE_EOS:
        stream_failed(TRUE);
        break;
    default:
        break;
    }
}

// Preveri ali obstaja in je pravilna SQLite baza
int check_or_create_db(const char *db_path) {
    sqlite3 *db;
    int rc = sqlite3_open(db_path, &db);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "%s: %s\n", ui_text("UI", "Open"), sqlite3_errmsg(db));
        sqlite3_close(db);
        return 0;
    }
    // Pravilna shema - vključimo polje favorite (INTEGER 0/1)
    // Pravilna shema - vključimo polje favorite (INTEGER 0/1) in position (INTEGER)
    const char *sql = "CREATE TABLE IF NOT EXISTS stations (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL, url TEXT NOT NULL, favorite INTEGER DEFAULT 0, position INTEGER DEFAULT 0);";
    rc = sqlite3_exec(db, sql, 0, 0, 0);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "%s: %s\n", ui_text("UI", "Table"), sqlite3_errmsg(db));
        sqlite3_close(db);
        return 0;
    }
    /* Če je tabela obstajala brez stolpca 'favorite', dodamo stolpec (varen način: preverimo PRAGMA table_info) */
    int has_fav = 0;
    int has_pos = 0;
    sqlite3_stmt *pstmt;
    if (sqlite3_prepare_v2(db, "PRAGMA table_info(stations);", -1, &pstmt, NULL) == SQLITE_OK) {
        while (sqlite3_step(pstmt) == SQLITE_ROW) {
            const unsigned char *colname = sqlite3_column_text(pstmt, 1);
            if (colname) {
                if (strcmp((const char*)colname, "favorite") == 0) has_fav = 1;
                if (strcmp((const char*)colname, "position") == 0) has_pos = 1;
            }
        }
        sqlite3_finalize(pstmt);
    }
    if (!has_fav) {
        /* Poskusimo dodati stolpec; če je to neuspešno, nadaljujemo, ker CREATE TABLE zgoraj že poskrbi za novo shemo */
        const char *addcol = "ALTER TABLE stations ADD COLUMN favorite INTEGER DEFAULT 0;";
        (void)sqlite3_exec(db, addcol, 0, 0, 0);
    }
    if (!has_pos) {
        const char *addcol = "ALTER TABLE stations ADD COLUMN position INTEGER DEFAULT 0;";
        (void)sqlite3_exec(db, addcol, 0, 0, 0);
        // Inicializiraj pozicije za obstoječe postaje, da bodo enake ID-ju (ohrani obstoječ vrstni red vnosa)
        const char *init_pos = "UPDATE stations SET position = id WHERE position = 0;";
        (void)sqlite3_exec(db, init_pos, 0, 0, 0);
    }

    // Dodaj še tabelo za zadnjo predvajano postajo
    const char *sql2 = "CREATE TABLE IF NOT EXISTS last_played (name TEXT);";
    rc = sqlite3_exec(db, sql2, 0, 0, 0);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "%s: %s\n", ui_text("UI", "Table"), sqlite3_errmsg(db));
        sqlite3_close(db);
        return 0;
    }
    /* Table for storing simple settings (stores the state of the "favorites" button) */
    const char *sql3 = "CREATE TABLE IF NOT EXISTS settings (key TEXT PRIMARY KEY, value TEXT);";
    rc = sqlite3_exec(db, sql3, 0, 0, 0);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "%s: %s\n", ui_text("UI", "Table"), sqlite3_errmsg(db));
        sqlite3_close(db);
        return 0;
    }
    sqlite3_close(db);
    return 1;
}

// Napolni GtkListStore z imeni postaj iz baze
static void fill_station_store(GtkListStore *store) {
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;
    const char *sql = "SELECT name, favorite, position, id FROM stations ORDER BY position, id";
    if (sqlite3_open(get_db_path(), &db) == SQLITE_OK &&
        sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        gtk_list_store_clear(store);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *name = (const char *)sqlite3_column_text(stmt, 0);
            if (!name || !g_utf8_validate(name, -1, NULL)) continue;
            g_autofree gchar *key = search_key(name);
            gtk_list_store_insert_with_values(store, NULL, -1, 0, "", 1, name, 2, key,
                3, sqlite3_column_int(stmt, 1) ? "★" : "",
                4, sqlite3_column_int(stmt, 2), 5, sqlite3_column_int(stmt, 3), -1);
        }
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
}

static gboolean reorder_stations(int station_id, int target) {
    GtkTreeModel *model = GTK_TREE_MODEL(station_store);
    GtkTreeIter iter;
    g_autoptr(GArray) ids = g_array_new(FALSE, FALSE, sizeof(gint));
    gint source = -1;
    for (gboolean valid = gtk_tree_model_get_iter_first(model, &iter); valid;
         valid = gtk_tree_model_iter_next(model, &iter)) {
        gint id;
        gtk_tree_model_get(model, &iter, 5, &id, -1);
        if (id == station_id) source = ids->len;
        g_array_append_val(ids, id);
    }
    if (source < 0 || target < 0 || (guint)target > ids->len) return FALSE;
    if (source < target) target--;
    if (source == target) return TRUE;
    g_array_remove_index(ids, source);
    g_array_insert_val(ids, target, station_id);

    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;
    gboolean ok = sqlite3_open(get_db_path(), &db) == SQLITE_OK &&
        sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "UPDATE stations SET position=? WHERE id=?", -1, &stmt, NULL) == SQLITE_OK;
    for (guint i = 0; ok && i < ids->len; i++) {
        sqlite3_bind_int(stmt, 1, i + 1);
        sqlite3_bind_int(stmt, 2, g_array_index(ids, gint, i));
        ok = sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) == 1;
        sqlite3_reset(stmt);
    }
    sqlite3_finalize(stmt);
    if (ok) ok = sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK;
    if (db && !ok) sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
    sqlite3_close(db);
    return ok;
}

// Globalni kazalec na tray menu postavko za prikaz/skritje okna
static GtkWidget *show_item = NULL;
// Globalni kazalec na tray menu postavko za predvajaj/ustavi
static GtkWidget *play_item = NULL;
// Prikaže trenutno predvajano postajo nad Predvajaj/Ustavi v tray meniju
static GtkWidget *current_playing_item = NULL;
// Poseben vnos za prikaz imena postaje (prikazan nad pesmijo)
static GtkWidget *current_station_item = NULL;
// Separator pod pesmijo
static GtkWidget *sep_after_song = NULL;
// Globalni kazalec za About dialog (ena instanca)
static GtkWidget *about_dialog = NULL;

// Handler za sprostitev kazalca, ko je About uničen
static void on_about_destroy(GtkWidget *widget, gpointer user_data) {
    (void)widget; (void)user_data;
    about_dialog = NULL;
}

// Funkcija za posodobitev besedila v meniju glede na stanje okna
static void update_show_item_label() {
    if (!main_window || !show_item) return;
    if (gtk_widget_get_visible(main_window)) {
        gtk_menu_item_set_label(GTK_MENU_ITEM(show_item), ui_text("UI", "Hide"));
    } else {
        gtk_menu_item_set_label(GTK_MENU_ITEM(show_item), ui_text("UI", "Show"));
    }
}

// Posodobi labelo Play/Pause v tray meniju glede na stanje predvajalnika
static void update_play_item_label() {
    if (!play_item) return;
    if (active() && !paused) {
        gtk_menu_item_set_label(GTK_MENU_ITEM(play_item), ui_text("UI", "Stop"));
    } else {
        gtk_menu_item_set_label(GTK_MENU_ITEM(play_item), ui_text("UI", "Play"));
    }
}

// Handler, sprožen ko se tray menu prikaže — osveži informacije v meniju
static void on_tray_menu_show(GtkWidget *menu, gpointer user_data) {
    (void)menu; (void)user_data;
    // Posodobi labelo Play/Pause
    update_play_item_label();
    update_current_playing_item();
}

// Posodobi current_playing_item iz trenutnih globalnih spremenljivk
static void update_current_playing_item() {
    if (!current_playing_item) return;
    if (!current_station_item) return;
    if (active()) {
        gtk_menu_item_set_label(GTK_MENU_ITEM(current_station_item), station_name);
        gtk_widget_set_sensitive(current_station_item, TRUE);
        gtk_widget_show(current_station_item);

        if (current_song) {
            gtk_menu_item_set_label(GTK_MENU_ITEM(current_playing_item), current_song);
            gtk_widget_set_sensitive(current_playing_item, TRUE);
            gtk_widget_show(current_playing_item);
            if (sep_after_song) gtk_widget_show(sep_after_song);
        } else {
            /* če ni podatka o pesmi, skrij vnos za pesem */
            gtk_widget_hide(current_playing_item);
            if (sep_after_song) gtk_widget_hide(sep_after_song);
        }
    } else {
        gtk_widget_hide(current_station_item);
        gtk_widget_hide(current_playing_item);
        if (sep_after_song) gtk_widget_hide(sep_after_song);
    }
}

// Callback za prikaz/skritje glavnega okna
void toggle_main_window(GtkMenuItem *item, gpointer user_data) {
    (void)item; (void)user_data;
    if (!main_window) return;
    if (gtk_widget_get_visible(main_window)) {
        gtk_widget_hide(main_window);
    } else {
        gtk_widget_show_all(main_window);
        gtk_window_set_position(GTK_WINDOW(main_window), GTK_WIN_POS_CENTER_ALWAYS);
        gtk_window_set_keep_above(GTK_WINDOW(main_window), FALSE);
        gtk_window_present(GTK_WINDOW(main_window));
        gtk_widget_grab_focus(treeview);
    }
    update_show_item_label();
}

// About dialog
static void show_about_dialog(GtkMenuItem *item, gpointer user_data) {
    (void)item; (void)user_data;
    if (about_dialog) {
        // Če že obstaja, ga le prikaži/spredaj postavi
        gtk_window_present(GTK_WINDOW(about_dialog));
        return;
    }

    about_dialog = gtk_about_dialog_new();
    const gchar *authors[] = { "Boris Arko - BArko", "SimOne", NULL };
    gtk_about_dialog_set_program_name(GTK_ABOUT_DIALOG(about_dialog), "baRadio");
    gtk_about_dialog_set_version(GTK_ABOUT_DIALOG(about_dialog), version);
    gtk_about_dialog_set_comments(GTK_ABOUT_DIALOG(about_dialog), ui_text("UI", "Info"));
    gtk_about_dialog_set_authors(GTK_ABOUT_DIALOG(about_dialog), authors);
    // Vedno modalno in vedno centrirano na zaslonu
    gtk_window_set_modal(GTK_WINDOW(about_dialog), TRUE);
    gtk_window_set_position(GTK_WINDOW(about_dialog), GTK_WIN_POS_CENTER_ALWAYS);
    // Ko se dialog zapre, sprosti kazalec
    g_signal_connect(about_dialog, "response", G_CALLBACK(gtk_widget_destroy), NULL);
    g_signal_connect(about_dialog, "destroy", G_CALLBACK(on_about_destroy), NULL);
    gtk_widget_show_all(about_dialog);
    gtk_window_present(GTK_WINDOW(about_dialog));
}

static gboolean tray_unavailable;

#ifdef GDK_WINDOWING_WAYLAND
typedef struct { AppIndicator parent; } RadioIndicator;
typedef struct { AppIndicatorClass parent; } RadioIndicatorClass;
G_DEFINE_TYPE(RadioIndicator, radio_indicator, APP_INDICATOR_TYPE)

static GtkStatusIcon *radio_fallback(AppIndicator *indicator) {
    (void)indicator;
    /* GtkStatusIcon requires X11. Keep the player accessible without a tray. */
    tray_unavailable = TRUE;
    gtk_widget_show_all(main_window);
    update_show_item_label();
    return NULL;
}

static void radio_indicator_class_init(RadioIndicatorClass *klass) {
    klass->parent.fallback = radio_fallback;
}

static void tray_connection(AppIndicator *indicator, gboolean connected, gpointer data) {
    (void)indicator; (void)data;
    if (connected) tray_unavailable = FALSE;
}

static void radio_indicator_init(RadioIndicator *indicator) {
    g_signal_connect(indicator, "connection-changed", G_CALLBACK(tray_connection), NULL);
}
#endif

static void close_player(GtkWidget *window) {
    if (tray_unavailable) quit_app(NULL, NULL);
    else gtk_widget_hide(window);
}

// Callback za skrivanje okna namesto zapiranja
static gboolean hide_on_delete(GtkWidget *window, GdkEvent *event, gpointer user_data) {
    (void)event; (void)user_data;
    close_player(window);
    update_show_item_label();
    return TRUE; // prepreči zapiranje
}

static void on_main_window_hide(GtkWidget *widget, gpointer user_data) {
    (void)widget; (void)user_data;
    update_show_item_label();
}

static gboolean quit_main_loop(gpointer data) {
    (void)data;
    gtk_main_quit();
    return G_SOURCE_REMOVE;
}

// Callback za izhod
void quit_app(GtkMenuItem *item, gpointer user_data) {
    (void)item; (void)user_data;
    if (audio_save_timer) {
        g_source_remove(audio_save_timer);
        save_audio(NULL);
    }
    if (gtk_main_level() > 1) {
        GList *windows = gtk_window_list_toplevels();
        for (GList *it = windows; it; it = it->next)
            if (GTK_IS_DIALOG(it->data)) gtk_dialog_response(GTK_DIALOG(it->data), GTK_RESPONSE_CANCEL);
        g_list_free(windows);
    }
    destroy_pipeline();
    g_idle_add(quit_main_loop, NULL);
}

// Handler za dvojni klik na postajo
void on_station_activated(GtkTreeView *treeview, GtkTreePath *path, GtkTreeViewColumn *col, gpointer user_data) {
    (void)col; (void)user_data;
    GtkTreeModel *model = gtk_tree_view_get_model(treeview);
    GtkTreeIter iter;
    if (!gtk_tree_model_get_iter(model, &iter, path)) return;
    g_autofree gchar *name = NULL;
    gtk_tree_model_get(model, &iter, 1, &name, -1);
    if (!name) return;
    if (!g_strcmp0(name, station_name)) on_play_clicked(NULL, NULL);
    else play_station(name);
}

static void source_setup(GstElement *player, GstElement *source, gpointer data) {
    (void)player; (void)data;
    GParamSpec *timeout = g_object_class_find_property(G_OBJECT_GET_CLASS(source), "timeout");
    if (timeout && G_IS_PARAM_SPEC_UINT(timeout) && GST_IS_URI_HANDLER(source) &&
        gst_element_get_factory(source) &&
        !strcmp(GST_OBJECT_NAME(gst_element_get_factory(source)), "souphttpsrc"))
        g_object_set(source, "timeout", 12u, "retries", 1, NULL);
}

static gboolean start_stream(gpointer data) {
    (void)data;
    retry_timer = 0;
    pipeline = gst_element_factory_make("playbin", NULL);
    if (!pipeline) {
        stream_failed(FALSE);
        return G_SOURCE_REMOVE;
    }
    guint flags;
    g_object_get(pipeline, "flags", &flags, NULL);
    /* GstPlayFlags: disable video, text and visualisations for radio. */
    g_object_set(pipeline, "flags", flags & ~(1u | 4u | 8u), "uri", current_station, NULL);
    g_signal_connect(pipeline, "source-setup", G_CALLBACK(source_setup), NULL);
    if (bands[0]) {
        equalizer = gst_element_factory_make("equalizer-3bands", NULL);
        if (equalizer) g_object_set(pipeline, "audio-filter", equalizer, NULL);
    }
    apply_audio();
    active_pipeline_bus = gst_element_get_bus(pipeline);
    gst_bus_add_signal_watch(active_pipeline_bus);
    g_signal_connect(active_pipeline_bus, "message", G_CALLBACK(on_gst_message), NULL);
    show_status(ui_text("Audio", "Connecting"));
    connect_timer = g_timeout_add_seconds(20, connect_timeout, NULL);
    if (gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
        stream_failed(TRUE);
    return G_SOURCE_REMOVE;
}

static void play_station(const char *name) {
    const gchar *url = name ? g_hash_table_lookup(station_urls, name) : NULL;
    if (!url) return;
    destroy_pipeline();
    station_name = g_strdup(name);
    track_id++;
    current_station = g_strdup(url);
    start_stream(NULL);
    refresh_playback_ui();
    update_play_item_label();
    update_current_playing_item();
}

// Naloži vse postaje v hash tabelo
static void load_station_urls() {
    if (station_urls) g_hash_table_destroy(station_urls);
    station_urls = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

    sqlite3 *db;
    if (sqlite3_open(get_db_path(), &db) == SQLITE_OK) {
        sqlite3_stmt *stmt;
        if (sqlite3_prepare_v2(db, "SELECT name, url FROM stations;", -1, &stmt, NULL) == SQLITE_OK) {
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const char *name = (const char *)sqlite3_column_text(stmt, 0);
                const char *url = (const char *)sqlite3_column_text(stmt, 1);
                if (name && url) {
                    g_hash_table_insert(station_urls, g_strdup(name), g_strdup(url));
                }
            }
            sqlite3_finalize(stmt);
        }
        sqlite3_close(db);
    }
}

static const char theme_setting[] = "dark_theme";
static const char dark_preference[] = "gtk-application-prefer-dark-theme";
static GSettings *desktop_interface_settings = NULL;
static GtkCssProvider *selection_accent_provider = NULL;

static void apply_theme(gboolean dark) {
    g_object_set(gtk_settings_get_default(),
                 dark_preference, dark, NULL);
}

static void init_theme(const gchar *saved_theme) {
    GtkSettings *settings = gtk_settings_get_default();
    gchar *name = NULL;
    g_object_get(settings, "gtk-theme-name", &name, NULL);
    /* Adwaita-dark stays dark even when the dark preference is off. */
    if (g_strcmp0(name, "Adwaita-dark") == 0) {
        g_object_set(settings, "gtk-theme-name", "Adwaita", NULL);
        apply_theme(TRUE);
    }
    g_free(name);
    if (saved_theme)
        apply_theme(g_strcmp0(saved_theme, "1") == 0);
}

static const gchar *get_system_accent_color(const gchar *accent_name) {
    static const struct {
        const gchar *name;
        const gchar *color;
    } accent_colors[] = {
        {"blue", "#3584e4"},
        {"teal", "#2190a4"},
        {"green", "#3a944a"},
        {"yellow", "#c88800"},
        {"orange", "#ed5b00"},
        {"red", "#e62d42"},
        {"pink", "#d56199"},
        {"purple", "#9141ac"},
        {"slate", "#6f8396"}
    };

    for (guint i = 0; i < G_N_ELEMENTS(accent_colors); i++) {
        if (g_strcmp0(accent_name, accent_colors[i].name) == 0) {
            return accent_colors[i].color;
        }
    }
    return NULL;
}

static void refresh_selection_accent_color(void) {
    if (!desktop_interface_settings || !selection_accent_provider) return;

    gchar *accent_name = g_settings_get_string(desktop_interface_settings, "accent-color");
    const gchar *accent_color = get_system_accent_color(accent_name);
    if (accent_color) {
        GdkRGBA rgba;
        gdk_rgba_parse(&rgba, accent_color);
        gdouble brightness = 0.299 * rgba.red + 0.587 * rgba.green + 0.114 * rgba.blue;
        const gchar *foreground = brightness > 0.5 ? "#1e1e1e" : "#ffffff";
        gchar *css = g_strdup_printf(
            "treeview.view:selected { background-color: %s; background-image: none; color: %s; }",
            accent_color, foreground);
        gtk_css_provider_load_from_data(selection_accent_provider, css, -1, NULL);
        g_free(css);
    }
    g_free(accent_name);
}

static void on_system_accent_color_changed(GSettings *settings, gchar *key, gpointer user_data) {
    (void)settings;
    (void)key;
    (void)user_data;
    refresh_selection_accent_color();
}

static void setup_system_selection_accent(void) {
    GSettingsSchemaSource *schema_source = g_settings_schema_source_get_default();
    if (!schema_source) return;

    GSettingsSchema *schema = g_settings_schema_source_lookup(
        schema_source, "org.gnome.desktop.interface", TRUE);
    if (!schema) return;
    if (!g_settings_schema_has_key(schema, "accent-color")) {
        g_settings_schema_unref(schema);
        return;
    }

    desktop_interface_settings = g_settings_new_full(schema, NULL, NULL);
    g_settings_schema_unref(schema);
    selection_accent_provider = gtk_css_provider_new();
    refresh_selection_accent_color();
    gtk_style_context_add_provider_for_screen(
        gdk_screen_get_default(),
        GTK_STYLE_PROVIDER(selection_accent_provider),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
    g_signal_connect(desktop_interface_settings, "changed::accent-color",
                     G_CALLBACK(on_system_accent_color_changed), NULL);
}

static void update_theme_button(GtkButton *button) {
    gboolean dark;
    g_object_get(gtk_settings_get_default(), dark_preference, &dark, NULL);
    GtkImage *icon = GTK_IMAGE(gtk_button_get_image(button));
    gtk_image_set_from_icon_name(icon, dark ? "weather-clear-symbolic" :
                                 "weather-clear-night-symbolic", GTK_ICON_SIZE_BUTTON);

    const gchar *tooltip = ui_text("Theme", dark ? "Light" : "Dark");
    gtk_widget_set_tooltip_text(GTK_WIDGET(button), tooltip);
    atk_object_set_name(gtk_widget_get_accessible(GTK_WIDGET(button)), tooltip);
}

static void on_theme_clicked(GtkButton *button, gpointer user_data) {
    (void)user_data;
    gboolean dark;
    g_object_get(gtk_settings_get_default(), dark_preference, &dark, NULL);
    apply_theme(!dark);
    set_setting(theme_setting, dark ? "0" : "1");
    update_theme_button(button);
}

int main(int argc, char **argv) {

    // Suppress noisy debug from environment unless user explicitly wants it
    unsetenv("G_MESSAGES_DEBUG");
    unsetenv("GST_DEBUG");

    // SINGLE INSTANCE: Preveri zaklepno datoteko
    if (!create_lock_file()) {
        fprintf(stderr, "%s\n", ui_text("UI", "Running"));
        return 1;
    }

    // Preveri/ustvari bazo
    if (!check_or_create_db(get_db_path())) {
        fprintf(stderr, "%s\n", ui_text("UI", "Database"));
        remove_lock_file();
        return 1;
    }

    // Inicializiraj GStreamer
    gst_init(&argc, &argv);
    stream_cleanup = g_thread_pool_new(stop_stream, NULL, 2, FALSE, NULL);

    gtk_init(&argc, &argv);

    gchar *saved_theme = get_setting(theme_setting);
    init_theme(saved_theme);
    g_free(saved_theme);

    GtkCssProvider *css_provider = gtk_css_provider_new();
    gtk_css_provider_load_from_resource(css_provider, "/si/baradio/style.css");
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(),
        GTK_STYLE_PROVIDER(css_provider), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(css_provider);
    setup_system_selection_accent();

    // --- MPRIS D-Bus ---


    // Glavno okno
    main_window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(main_window), version);
    /* Krajšo naslovno vrstico nadomestimo z 10 px več prostora za seznam. */
    enum { window_width = 380, window_height = 360 };
    gtk_window_set_default_size(GTK_WINDOW(main_window), window_width, window_height);
    /* Zaklenemo dimenzije okna: nastavimo minimalno in maksimalno velikost enako privzeti
       ter onemogočimo spreminjanje velikosti. To prepreči uporabniku, da pomanjša/razširi
       okno (dimenzije ostanejo fiksne). */
    {
        GdkGeometry hints;
        memset(&hints, 0, sizeof(hints));
        hints.min_width = hints.max_width = window_width;
        hints.min_height = hints.max_height = window_height;
        gtk_window_set_geometry_hints(GTK_WINDOW(main_window), NULL, &hints, GDK_HINT_MIN_SIZE | GDK_HINT_MAX_SIZE);
        gtk_window_set_resizable(GTK_WINDOW(main_window), FALSE);
    }
    /* Vedno centriraj okno na zaslonu */
    gtk_window_set_position(GTK_WINDOW(main_window), GTK_WIN_POS_CENTER_ALWAYS);

    // Header bar (lepši titlebar z gumbi)
    GtkWidget *header = gtk_header_bar_new();
    // Ne uporabi gtk_header_bar_set_show_close_button – na Plasma s CSD je ta gumb neviden.
    // Namesto tega dodamo vse gumbe ročno spodaj.
    gtk_header_bar_set_has_subtitle(GTK_HEADER_BAR(header), FALSE);
    g_object_set(header, "spacing", 4, NULL);
    gtk_header_bar_set_title(GTK_HEADER_BAR(header), version);
    gtk_window_set_titlebar(GTK_WINDOW(main_window), header);

    // Glavni vertikalni box
    GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(vbox), 8);
    gtk_container_add(GTK_CONTAINER(main_window), vbox);

    // Label za trenutno postajo/pesem
    label = gtk_label_new(ui_text("Audio", "Idle"));
    gtk_widget_set_name(label, "station_label");
    gtk_label_set_justify(GTK_LABEL(label), GTK_JUSTIFY_CENTER);
    gtk_label_set_xalign(GTK_LABEL(label), 0.5);
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(label), 30);
    gtk_box_pack_start(GTK_BOX(vbox), label, FALSE, FALSE, 0);

    // Kontrolni gumbi v header baru (prej so bili v ločenem boxu)
    // Prejšnja postaja
    GtkWidget *prev_button = gtk_button_new_from_icon_name("media-skip-backward-symbolic", GTK_ICON_SIZE_BUTTON);
    gtk_button_set_relief(GTK_BUTTON(prev_button), GTK_RELIEF_NORMAL);
    gtk_widget_set_tooltip_text(prev_button, ui_text("UI", "Previous"));
    g_signal_connect(prev_button, "clicked", G_CALLBACK(on_previous_clicked), NULL);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), prev_button);

    // Play gumb
    play_button = gtk_button_new();
    GtkWidget *img = gtk_image_new_from_icon_name("media-playback-start-symbolic", GTK_ICON_SIZE_BUTTON);
    gtk_button_set_image(GTK_BUTTON(play_button), img);
    gtk_button_set_relief(GTK_BUTTON(play_button), GTK_RELIEF_NORMAL);
    gtk_widget_set_tooltip_text(play_button, ui_text("Stations", "Play"));
    g_signal_connect(play_button, "clicked", G_CALLBACK(on_play_clicked), NULL);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), play_button);
    // Sinhroniziraj labelo v tray meniju z začetnim stanjem predvajalnika
    update_play_item_label();

    // Naslednja postaja
    GtkWidget *next_button = gtk_button_new_from_icon_name("media-skip-forward-symbolic", GTK_ICON_SIZE_BUTTON);
    gtk_button_set_relief(GTK_BUTTON(next_button), GTK_RELIEF_NORMAL);
    gtk_widget_set_tooltip_text(next_button, ui_text("UI", "Next"));
    g_signal_connect(next_button, "clicked", G_CALLBACK(on_next_clicked), NULL);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), next_button);

    // Fav toggle button (show only favorites) - button without label
    // Load state from settings
    char *fav_setting = get_setting("show_favorites_only");
    if (fav_setting) {
        favorite_filter_enabled = (strcmp(fav_setting, "1") == 0);
        g_free(fav_setting);
    } else {
        favorite_filter_enabled = FALSE;
    }
    // Load history logging setting (persisted to ~/.config/baradio/history_enabled)
    history_logging_enabled = load_history_setting();
    GtkWidget *fav_toggle_button = gtk_toggle_button_new();
    gtk_button_set_image(GTK_BUTTON(fav_toggle_button), gtk_image_new());
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(fav_toggle_button), favorite_filter_enabled);
    update_favorites_icon(GTK_TOGGLE_BUTTON(fav_toggle_button));
    g_signal_connect(fav_toggle_button, "toggled", G_CALLBACK(on_fav_toggle_clicked), NULL);

    // Gumb za zapiranje okna (close) – ročno, ker je built-in na Plasma neviden.
    GtkWidget *close_button = gtk_button_new_from_icon_name("window-close-symbolic", GTK_ICON_SIZE_BUTTON);
    gtk_button_set_relief(GTK_BUTTON(close_button), GTK_RELIEF_NORMAL);
    gtk_widget_set_tooltip_text(close_button, ui_text("UI", "Close"));
    g_signal_connect_swapped(close_button, "clicked", G_CALLBACK(close_player), main_window);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), close_button);

    // Gumb za pomanjšanje okna (minimize) – KWin na Plasma skrije sistemske gumbe,
    // ker smo nastavili lasten titlebar prek gtk_window_set_titlebar().
    GtkWidget *min_button = gtk_button_new_from_icon_name("window-minimize-symbolic", GTK_ICON_SIZE_BUTTON);
    gtk_button_set_relief(GTK_BUTTON(min_button), GTK_RELIEF_NORMAL);
    gtk_widget_set_tooltip_text(min_button, ui_text("UI", "Minimize"));
    g_signal_connect_swapped(min_button, "clicked", G_CALLBACK(gtk_window_iconify), main_window);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), min_button);

    GtkWidget *theme_button = gtk_button_new();
    gtk_button_set_image(GTK_BUTTON(theme_button), gtk_image_new());
    update_theme_button(GTK_BUTTON(theme_button));
    g_signal_connect(theme_button, "clicked", G_CALLBACK(on_theme_clicked), NULL);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), theme_button);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), fav_toggle_button);

    // TreeView za prikaz postaj v scrollable oknu
    // TreeView za prikaz postaj v scrollable oknu
    // 0: ikona (▶ ali ""), 1: ime, 2: search key (za kompatibilnost), 3: favorite ("1"/"0"), 4: position (int), 5: id (int)
    station_store = gtk_list_store_new(6, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_INT, G_TYPE_INT);
    fill_station_store(station_store);
    load_station_urls();  // Naloži URL-je v hash tabelo
    // Preberi zadnjo predvajano postajo
    last_played_name = load_last_played();
    // Uporabi GtkTreeModelFilter za filtriranje
    GtkTreeModel *filter_model = GTK_TREE_MODEL(gtk_tree_model_filter_new(GTK_TREE_MODEL(station_store), NULL));
    gtk_tree_model_filter_set_visible_func(GTK_TREE_MODEL_FILTER(filter_model), station_filter_func, NULL, NULL);
    treeview = gtk_tree_view_new_with_model(filter_model);
    gtk_tree_view_set_headers_visible(GTK_TREE_VIEW(treeview), FALSE);

    // Omogoči Drag & Drop
    GtkTargetEntry entries[] = { {"text/plain", GTK_TARGET_SAME_APP, 0} };
    gtk_tree_view_enable_model_drag_source(GTK_TREE_VIEW(treeview), GDK_BUTTON1_MASK, entries, 1, GDK_ACTION_MOVE);
    gtk_tree_view_enable_model_drag_dest(GTK_TREE_VIEW(treeview), entries, 1, GDK_ACTION_MOVE);
    g_signal_connect(treeview, "drag-data-get", G_CALLBACK(on_drag_data_get), NULL);
    g_signal_connect(treeview, "drag-data-received", G_CALLBACK(on_drag_data_received), NULL);
    g_signal_connect(treeview, "drag-motion", G_CALLBACK(on_drag_motion), NULL);
    g_signal_connect(treeview, "drag-drop", G_CALLBACK(on_drag_drop), NULL);

    // Stolpec za ikono
    GtkCellRenderer *icon_renderer = gtk_cell_renderer_text_new();
    GtkTreeViewColumn *icon_column = gtk_tree_view_column_new_with_attributes("", icon_renderer, "text", 0, NULL);
    gtk_tree_view_column_set_sizing(icon_column, GTK_TREE_VIEW_COLUMN_FIXED);
    gtk_tree_view_column_set_fixed_width(icon_column, 30);  // Fiksna širina za ikono
    gtk_tree_view_append_column(GTK_TREE_VIEW(treeview), icon_column);

    // Star column (favorite)
    GtkCellRenderer *fav_renderer = gtk_cell_renderer_text_new();
    GtkTreeViewColumn *fav_column = gtk_tree_view_column_new_with_attributes("", fav_renderer, "text", 3, NULL);
    gtk_tree_view_column_set_sizing(fav_column, GTK_TREE_VIEW_COLUMN_FIXED);
    gtk_tree_view_column_set_fixed_width(fav_column, 24);
    gtk_tree_view_append_column(GTK_TREE_VIEW(treeview), fav_column);

    // Stolpec za ime postaje
    GtkCellRenderer *name_renderer = gtk_cell_renderer_text_new();
    GtkTreeViewColumn *name_column = gtk_tree_view_column_new_with_attributes("", name_renderer, "text", 1, NULL);
    gtk_tree_view_append_column(GTK_TREE_VIEW(treeview), name_column);
    GtkWidget *scrolled_window = gtk_scrolled_window_new(NULL, NULL);
    gtk_container_add(GTK_CONTAINER(scrolled_window), treeview);
    gtk_widget_set_name(scrolled_window, "station_list");
    g_object_set(name_renderer, "ellipsize", PANGO_ELLIPSIZE_END, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled_window), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_tree_view_set_enable_search(GTK_TREE_VIEW(treeview), FALSE);
    gtk_widget_set_tooltip_text(treeview, ui_text("Stations", "ListHelp"));
    GtkWidget *search_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    global_filter_entry = gtk_search_entry_new();
    gtk_widget_set_tooltip_text(global_filter_entry, ui_text("Stations", "Help"));
    station_count = gtk_label_new(NULL);
    gtk_style_context_add_class(gtk_widget_get_style_context(station_count), GTK_STYLE_CLASS_DIM_LABEL);
    gtk_box_pack_start(GTK_BOX(search_row), global_filter_entry, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(search_row), station_count, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(vbox), search_row, FALSE, FALSE, 0);

    GtkWidget *overlay = gtk_overlay_new();
    gtk_container_add(GTK_CONTAINER(overlay), scrolled_window);
    empty_message = gtk_label_new(NULL);
    gtk_widget_set_no_show_all(empty_message, TRUE);
    gtk_label_set_justify(GTK_LABEL(empty_message), GTK_JUSTIFY_CENTER);
    gtk_label_set_line_wrap(GTK_LABEL(empty_message), TRUE);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), empty_message);
    gtk_overlay_set_overlay_pass_through(GTK_OVERLAY(overlay), empty_message, TRUE);
    gtk_box_pack_start(GTK_BOX(vbox), overlay, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(vbox), audio_controls(), FALSE, FALSE, 0);

    // Po napolnitvi modela izberi vrstico z zadnjo predvajano postajo (če obstaja)
    if (last_played_name && strlen(last_played_name) > 0) {
        GtkTreeIter iter;
        gboolean found = FALSE;
        gboolean valid = gtk_tree_model_get_iter_first(filter_model, &iter);
        while (valid) {
            gchar *name = NULL;
            gtk_tree_model_get(filter_model, &iter, 1, &name, -1);
            if (name && strcmp(name, last_played_name) == 0) {
                GtkTreePath *path = gtk_tree_model_get_path(filter_model, &iter);
                gtk_tree_view_set_cursor(GTK_TREE_VIEW(treeview), path, NULL, FALSE);
                gtk_tree_view_scroll_to_cell(GTK_TREE_VIEW(treeview), path, NULL, TRUE, 0.5, 0.0);
                gtk_tree_path_free(path);
                g_free(name);
                found = TRUE;
                break;
            }
            g_free(name);
            valid = gtk_tree_model_iter_next(filter_model, &iter);
        }
        if (!found && !g_hash_table_contains(station_urls, last_played_name)) {
            clear_last_played();
        }
    }

    // Priključi handler za desni klik na treeview
    g_signal_connect(treeview, "button-press-event", G_CALLBACK(on_treeview_button_press), NULL);

    GtkWidget *filter_entry = global_filter_entry;
    update_results(filter_model);

    // Handler za spremembo filter entry
    g_signal_connect(filter_entry, "changed", G_CALLBACK(on_search_entry_changed), filter_model);

    // Handler za tipke v filter entry (Esc počisti iskanje)
    g_signal_connect(filter_entry, "key-press-event", G_CALLBACK(on_filter_entry_key_press), filter_model);

    // Tipkanje na seznamu začne iskanje
    g_signal_connect(treeview, "key-press-event", G_CALLBACK(on_treeview_key_press), filter_entry);

    // Globalni handler za ESC na glavnem oknu
    g_signal_connect(main_window, "key-press-event", G_CALLBACK(on_main_window_key_press), filter_model);

    // Handler za dvojni klik na postajo
    g_signal_connect(treeview, "row-activated", G_CALLBACK(on_station_activated), NULL);

    // Namesto destroy uporabim delete-event za skrivanje
    g_signal_connect(main_window, "delete-event", G_CALLBACK(hide_on_delete), NULL);
    // Posodobi tray meni labelo, ko je okno skrito (ne glede na način)
    g_signal_connect(main_window, "hide", G_CALLBACK(on_main_window_hide), NULL);

    // Tray ikona (AppIndicator)
    GType indicator_type = APP_INDICATOR_TYPE;
#ifdef GDK_WINDOWING_WAYLAND
    if (GDK_IS_WAYLAND_DISPLAY(gdk_display_get_default()))
        indicator_type = radio_indicator_get_type();
#endif
    AppIndicator *indicator = g_object_new(
        indicator_type,
        "id", "baradio-indicator",
        "icon-name", "baradio",
        "category", "ApplicationStatus",
        NULL
    );
    app_indicator_set_status(indicator, APP_INDICATOR_STATUS_ACTIVE);

    GtkIconTheme *theme = gtk_icon_theme_get_default();
    if (!gtk_icon_theme_has_icon(theme, "baradio")) {
        g_autofree gchar *exe = g_file_read_link("/proc/self/exe", NULL);
        g_autofree gchar *dir = exe ? g_path_get_dirname(exe) : NULL;
        const gchar *paths[] = {dir, "/usr/local/share/pixmaps", "/usr/local/share/icons/hicolor/scalable/apps"};
        for (guint i = 0; i < G_N_ELEMENTS(paths); i++) {
            if (!paths[i]) continue;
            g_autofree gchar *svg = g_build_filename(paths[i], "baradio.svg", NULL);
            g_autofree gchar *png = g_build_filename(paths[i], "baradio.png", NULL);
            if (g_file_test(svg, G_FILE_TEST_IS_REGULAR) || g_file_test(png, G_FILE_TEST_IS_REGULAR)) {
                gtk_icon_theme_append_search_path(theme, paths[i]);
                app_indicator_set_icon_theme_path(indicator, paths[i]);
                break;
            }
        }
        if (!gtk_icon_theme_has_icon(theme, "baradio"))
            app_indicator_set_icon_full(indicator, "audio-x-generic", version);
    }

    // Tray meni
    GtkWidget *menu = gtk_menu_new();
     /* Prikaži verzijo kot neaktivno postavko na vrhu menija —
         mnogi paneli ne prikazujejo tooltipov za AppIndicator ikone,
         zato je verzija tako vedno vidna v meniju. */
     GtkWidget *version_item = gtk_menu_item_new_with_label(version);
     gtk_widget_set_sensitive(version_item, FALSE);
     gtk_menu_shell_append(GTK_MENU_SHELL(menu), version_item);
    show_item = gtk_menu_item_new_with_label(ui_text("UI", "Show"));
    /* Dodaj naprej/nazaj menijske vnose in predvajaj/ustavi */
    /* Postavki za prikaz trenutno predvajane postaje in pesmi (dinamično) */
    current_station_item = gtk_menu_item_new_with_label("");
    gtk_widget_set_sensitive(current_station_item, FALSE);
    gtk_widget_hide(current_station_item);
    current_playing_item = gtk_menu_item_new_with_label("");
    gtk_widget_set_sensitive(current_playing_item, FALSE);
    /* skrij privzeto, dokler ni predvajanja */
    gtk_widget_hide(current_playing_item);
    /* separator neposredno pod pesmijo */
    sep_after_song = gtk_separator_menu_item_new();
    gtk_widget_hide(sep_after_song);
    play_item = gtk_menu_item_new_with_label(ui_text("UI", "Play"));
    GtkWidget *next_item = gtk_menu_item_new_with_label(ui_text("UI", "Next"));
    GtkWidget *prev_item = gtk_menu_item_new_with_label(ui_text("UI", "Previous"));
    GtkWidget *about_item = gtk_menu_item_new_with_label(ui_text("UI", "About"));
    GtkWidget *quit_item = gtk_menu_item_new_with_label(ui_text("UI", "Quit"));
    GtkWidget *sep_top = gtk_separator_menu_item_new();
    /* separator neposredno za Predvajaj/Ustavi */
    GtkWidget *sep_after_play = gtk_separator_menu_item_new();
    GtkWidget *sep_bottom = gtk_separator_menu_item_new();
    g_signal_connect(show_item, "activate", G_CALLBACK(toggle_main_window), NULL);
    g_signal_connect(play_item, "activate", G_CALLBACK(on_play_clicked), NULL);
    g_signal_connect(next_item, "activate", G_CALLBACK(on_next_clicked), NULL);
    g_signal_connect(prev_item, "activate", G_CALLBACK(on_previous_clicked), NULL);
    g_signal_connect(about_item, "activate", G_CALLBACK(show_about_dialog), NULL);
    g_signal_connect(quit_item, "activate", G_CALLBACK(quit_app), NULL);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), show_item);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), sep_top);
    /* Najprej prikaži katera postaja trenutno predvaja (če obstaja) */
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), current_station_item);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), current_playing_item);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), sep_after_song);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), play_item);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), sep_after_play);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), next_item);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), prev_item);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), sep_bottom);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), about_item);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), quit_item);
    gtk_widget_show_all(menu);
    app_indicator_set_menu(indicator, GTK_MENU(menu));
    /* Ko se menu prikaže, osveži prikaz trenutne postaje. Nekateri paneli morda sprožijo 'map' raje kot 'show'. */
    g_signal_connect(menu, "show", G_CALLBACK(on_tray_menu_show), NULL);
    g_signal_connect(menu, "map", G_CALLBACK(on_tray_menu_show), NULL);
    // Posodobi labelo ob zagonu (če je okno že prikazano)
    update_show_item_label();
    // Posodobi Play/Pause labelo v meniju glede na trenutno stanje
    update_play_item_label();
    // Inicialno osveži current_playing_item
    update_current_playing_item();

    // Okno je ob zagonu skrito (če želiš)

    mpris_register();
    gtk_main();
    if (stream_cleanup) g_thread_pool_free(stream_cleanup, FALSE, TRUE);
    g_clear_pointer(&station_urls, g_hash_table_unref);
    g_clear_object(&session_bus);
    g_free(last_played_name);
    g_strfreev(search_words);
    g_free(search_string);
    remove_lock_file();
    return 0;
}
