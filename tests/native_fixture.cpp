#include <gtk/gtk.h>
#include <unistd.h>
#include <fcntl.h>
#include <string>
#include <cstdio>
#include <charconv>
#include <cstring>
static GtkWidget *entry;
static std::string pending;
static bool delayNextEdit = false;
static gboolean command(gpointer) {
    char b[512];
    for (;;) {
        auto n = read(0, b, sizeof(b));
        if (n <= 0)
            break;
        pending.append(b, n);
    }
    for (;;) {
        auto end = pending.find('\n');
        if (end == std::string::npos)
            break;
        auto s = pending.substr(0, end);
        pending.erase(0, end + 1);
        if (s == "snapshot") {
            const auto text = gtk_entry_get_text(GTK_ENTRY(entry));
            auto encoded = g_base64_encode(reinterpret_cast<const guchar *>(text), strlen(text));
            std::printf("DATA:%s\n", encoded);
            std::fflush(stdout);
            g_free(encoded);
        } else if (s == "password")
            gtk_entry_set_visibility(GTK_ENTRY(entry), FALSE);
        else if (s == "delay-next-edit")
            delayNextEdit = true;
        else if (s == "plain")
            gtk_entry_set_visibility(GTK_ENTRY(entry), TRUE);
        else if (s == "quit")
            gtk_main_quit();
        else if (s.rfind("text:", 0) == 0) {
            gtk_entry_set_text(GTK_ENTRY(entry), s.substr(5).c_str());
            gtk_editable_set_position(GTK_EDITABLE(entry), -1);
        } else if (s.rfind("cursor:", 0) == 0)
            gtk_editable_set_position(GTK_EDITABLE(entry), std::stoi(s.substr(7)));
        else if (s.rfind("select-prefix:", 0) == 0)
            gtk_editable_select_region(GTK_EDITABLE(entry), 0, std::stoi(s.substr(14)));
        else if (s == "select-all")
            gtk_editable_select_region(GTK_EDITABLE(entry), 0, -1);
    }
    return TRUE;
}
int main(int argc, char **argv) {
    int lifetime = 120;
    if (auto setting = g_getenv("REWORD_FIXTURE_LIFETIME_SECONDS")) {
        auto length = std::strlen(setting);
        auto parsed = std::from_chars(setting, setting + length, lifetime);
        if (length == 0 || length > 5 || parsed.ec != std::errc{} ||
            parsed.ptr != setting + length || lifetime < 1 || lifetime > 18000) {
            std::fputs("Invalid synthetic fixture lifetime (1 to 18000 seconds).\n", stderr);
            return 2;
        }
    }
    bool timing = false;
    if (auto setting = g_getenv("REWORD_FIXTURE_CHANGE_TIMING")) {
        if (std::strcmp(setting, "0") && std::strcmp(setting, "1")) {
            std::fputs("Invalid synthetic fixture timing option (0 or 1).\n", stderr);
            return 2;
        }
        timing = std::strcmp(setting, "1") == 0;
    }
    gtk_init(&argc, &argv);
    auto window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(window), "Reword integration test");
    entry = gtk_entry_new();
    g_signal_connect(entry, "changed", G_CALLBACK(+[](GtkEditable *, gpointer) {
                         if (delayNextEdit) {
                             delayNextEdit = false;
                             g_usleep(180000);
                         }
                     }),
                     nullptr);
    gtk_container_add(GTK_CONTAINER(window), entry);
    gtk_entry_set_text(GTK_ENTRY(entry), "teh ");
    gtk_editable_set_position(GTK_EDITABLE(entry), 4);
    guint64 sequence = 0;
    if (timing)
        g_signal_connect(entry, "changed", G_CALLBACK(+[](GtkEditable *, gpointer data) {
                             auto value = ++*static_cast<guint64 *>(data);
                             std::printf("CHANGE:%" G_GUINT64_FORMAT ":%" G_GINT64_FORMAT "\n",
                                         value, g_get_monotonic_time());
                             std::fflush(stdout);
                         }),
                         &sequence);
    if (g_getenv("REWORD_FIXTURE_MAXIMIZE"))
        gtk_window_maximize(GTK_WINDOW(window));
    gtk_widget_show_all(window);
    if (g_getenv("REWORD_FIXTURE_NAMESPACE_PID")) {
        const gulong namespacePid = 2;
        gdk_property_change(gtk_widget_get_window(window),
                            gdk_atom_intern_static_string("_NET_WM_PID"),
                            gdk_atom_intern_static_string("CARDINAL"), 32,
                            GDK_PROP_MODE_REPLACE,
                            reinterpret_cast<const guchar *>(&namespacePid), 1);
    }
    gtk_window_present(GTK_WINDOW(window));
    gtk_widget_grab_focus(entry);
    g_timeout_add(
        100,
        [](gpointer window) -> gboolean {
            gdk_window_focus(gtk_widget_get_window(GTK_WIDGET(window)), GDK_CURRENT_TIME);
            gtk_widget_grab_focus(entry);
            return FALSE;
        },
        window);
    fcntl(0, F_SETFL, O_NONBLOCK);
    g_timeout_add(25, command, nullptr);
    g_timeout_add_seconds(
        lifetime,
        [](gpointer) -> gboolean {
            gtk_main_quit();
            return FALSE;
        },
        nullptr);
    gtk_main();
}
