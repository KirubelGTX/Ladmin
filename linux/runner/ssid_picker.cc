// ssid_picker.cc — tiny standalone popup tool for Ladmin. Shows a small
// borderless centered window with one clickable button per Admin SSID passed
// in as command-line args. No cancel option. On click, writes the chosen
// SSID to /tmp/ssid_choice.txt and exits. Compiled as its own separate
// binary, launched as a subprocess by wifi_controller.cc.
#include <gtk/gtk.h>
#include <string>
#include <vector>
#include <fstream>

static std::vector<std::string> g_choices;
static const int BUTTON_HEIGHT = 40;
static const int WINDOW_WIDTH = 260;

// function:write_choice — writes the picked SSID to /tmp/ssid_choice.txt. calls: std::ofstream.
static void write_choice(const std::string& ssid) {
    std::ofstream out("/tmp/ssid_choice.txt");
    out << ssid;
    out.close();
}

// function:on_button_clicked — writes the chosen SSID and quits the GTK main loop. calls: write_choice, gtk_main_quit.
static void on_button_clicked(GtkWidget* widget, gpointer data) {
    const char* ssid = (const char*)data;
    write_choice(std::string(ssid));
    gtk_main_quit();
}

// function:main — entry point; reads SSIDs from command line, creates a borderless
// centered popup with one button per SSID, runs the GTK main loop until a choice is made.
// calls: gtk_init, gtk_window_new, gtk_window_set_decorated, gtk_button_new_with_label,
// gtk_widget_show_all, gtk_main.
int main(int argc, char** argv) {
    gtk_init(&argc, &argv);

    for (int i = 1; i < argc; i++) {
        g_choices.push_back(argv[i]);
    }

    if (g_choices.empty()) return 0;

    GtkWidget* window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_decorated(GTK_WINDOW(window), FALSE);
    gtk_window_set_keep_above(GTK_WINDOW(window), TRUE);
    gtk_window_set_position(GTK_WINDOW(window), GTK_WIN_POS_CENTER_ALWAYS);
    gtk_window_set_title(GTK_WINDOW(window), "Choose Admin Network");

    int windowHeight = (int)g_choices.size() * BUTTON_HEIGHT + 20;
    gtk_window_set_default_size(GTK_WINDOW(window), WINDOW_WIDTH, windowHeight);

    GtkWidget* vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
    gtk_container_set_border_width(GTK_CONTAINER(vbox), 10);
    gtk_container_add(GTK_CONTAINER(window), vbox);

    // static copies so the closures stay valid for the lifetime of the window 🔒
    static std::vector<std::string> choiceStrings = g_choices;
    for (size_t i = 0; i < choiceStrings.size(); i++) {
        GtkWidget* button = gtk_button_new_with_label(choiceStrings[i].c_str());
        g_signal_connect(button, "clicked", G_CALLBACK(on_button_clicked), (gpointer)choiceStrings[i].c_str());
        gtk_box_pack_start(GTK_BOX(vbox), button, TRUE, TRUE, 0);
    }

    g_signal_connect(window, "destroy", G_CALLBACK(gtk_main_quit), nullptr);

    gtk_widget_show_all(window);
    gtk_main();

    return 0;
}