#define _GNU_SOURCE // strcasestr
#include "opds_app.h"
#include <inkview.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <unistd.h>
#include <dlfcn.h> // Included for dynamic library loading (dlsym)

// --- Dark Mode / Capabilities Definitions ---
// We define these here just in case the older SDK headers don't have them
#ifndef APP_CAPABILITY_SUPPORT_SCREEN_INVERSION
#define APP_CAPABILITY_SUPPORT_SCREEN_INVERSION (1 << 0)
#endif

typedef void (*IvSetAppCapability_t)(int);

// Global State Variables
enum AppState current_state = STATE_SETTINGS;
int selected_entry_index = -1;
OPDSServer server;
OPDSServer temp_server;
OPDSEntry current_entries[MAX_ENTRIES];

int entry_count = 0;
char current_host[MAX_STR_LEN];
int sys_width, sys_height;

// Debug logging mechanism (triggered only if LOGTRIGGER.TXT is present)
void LogDebug(const char *msg) {
    char trigger_file[MAX_STR_LEN];
    snprintf(trigger_file, sizeof(trigger_file), "%sLOGTRIGGER.TXT", APP_ROOT_DIR);

    // Exit early if the trigger file is absent to preserve device performance
    if (access(trigger_file, F_OK) != 0) {
        return; 
    }

    char log_file[MAX_STR_LEN];
    snprintf(log_file, sizeof(log_file), "%sopds_client.log", APP_ROOT_DIR);

    FILE *f = fopen(log_file, "a");
    if (f) {
        time_t now;
        time(&now);
        char *date = ctime(&now);
        date[strlen(date) - 1] = '\0'; // Strip the default newline from ctime
        fprintf(f, "[%s] %s\n", date, msg);
        fclose(f);
    }
}

void Repaint() {
    ClearScreen();
    switch (current_state) {
        case STATE_SETTINGS:       DrawSettings(); break;
        case STATE_BROWSING:       DrawBrowsingView(); break;
        case STATE_BOOK_DETAILS:   DrawBookDetails(); break;
    }
    FullUpdate();
}

#define DEFAULT_STATUS_COLUMN "cp_status" // As suggested by calibre-crosspoint-sync

static void ClampRows() {
    if (server.catalog_rows < 4) server.catalog_rows = 4;
    if (server.catalog_rows > 10) server.catalog_rows = 10;
}

void SaveSettings() {
    // Ensure the application directory exists before attempting to save!
    mkdir(APP_ROOT_DIR, 0777);

    // Touch the file to ensure it exists before OpenConfig tries to read it
    FILE *f = fopen(CFG_FILE, "a");
    if (f) fclose(f);

    iconfig *cfg = OpenConfig(CFG_FILE, NULL);
    if (!cfg) {
        LogDebug("Failed to open config for saving.");
        return;
    }
    WriteString(cfg, "url", server.url);
    WriteString(cfg, "user", server.user);
    WriteString(cfg, "pass", server.pass);
    WriteInt(cfg, "fetch_thumbs", server.fetch_thumbs);
    WriteInt(cfg, "catalog_rows", server.catalog_rows);
    WriteString(cfg, "status_column", server.status_column);
    WriteInt(cfg, "unread_only", server.unread_only);
    SaveConfig(cfg);
    CloseConfig(cfg);
}

static void ReadServer(iconfig *cfg, const char *prefix, OPDSServer *out) {
    char key[64];
    memset(out, 0, sizeof(OPDSServer));
    snprintf(key, sizeof(key), "%surl", prefix);
    strncpy(out->url, ReadString(cfg, key, ""), MAX_STR_LEN - 1);
    snprintf(key, sizeof(key), "%suser", prefix);
    strncpy(out->user, ReadString(cfg, key, ""), MAX_STR_LEN - 1);
    snprintf(key, sizeof(key), "%spass", prefix);
    strncpy(out->pass, ReadString(cfg, key, ""), MAX_STR_LEN - 1);
    snprintf(key, sizeof(key), "%sfetch_thumbs", prefix);
    out->fetch_thumbs = ReadInt(cfg, key, 1);
    snprintf(key, sizeof(key), "%scatalog_rows", prefix);
    out->catalog_rows = ReadInt(cfg, key, 10);
}

// v1.0 stored a list of servers. Picks the one that is most likely the user's own
// Calibre: named so, otherwise one with a login, otherwise the first in the list.
static int ReadBestOldServer(iconfig *cfg) {
    int count = ReadInt(cfg, "server_count", 0), best_score = -1;
    for (int i = 0; i < count && i < 10; i++) {
        char prefix[32], key[64];
        OPDSServer s;
        snprintf(prefix, sizeof(prefix), "server_%d_", i);
        ReadServer(cfg, prefix, &s);
        if (s.url[0] == '\0') continue;

        snprintf(key, sizeof(key), "%sname", prefix);
        int score = 0;
        if (strcasestr(ReadString(cfg, key, ""), "calibre") || strcasestr(s.url, "calibre")) score = 2;
        else if (s.user[0]) score = 1;
        if (score > best_score) { best_score = score; server = s; }
    }
    return best_score >= 0;
}

void LoadSettings() {
    mkdir(APP_ROOT_DIR, 0777);
    memset(&server, 0, sizeof(server));
    server.fetch_thumbs = 1;
    server.catalog_rows = 10;
    strcpy(server.status_column, DEFAULT_STATUS_COLUMN);

    if (access(CFG_FILE, F_OK) != 0) return;
    iconfig *cfg = OpenConfig(CFG_FILE, NULL);
    if (!cfg) return;

    int migrated = 0;
    if (ReadInt(cfg, "server_count", -1) >= 0) migrated = ReadBestOldServer(cfg);
    else ReadServer(cfg, "", &server);
    const char *column = ReadString(cfg, "status_column", "");
    snprintf(server.status_column, sizeof(server.status_column), "%s", column[0] ? column : DEFAULT_STATUS_COLUMN);
    server.unread_only = ReadInt(cfg, "unread_only", 0);
    CloseConfig(cfg);
    ClampRows();

    if (migrated) {
        LogDebug("Migrating multi-server config to a single server.");
        rename(CFG_FILE, OLD_CFG_BACKUP);
        SaveSettings();
    }
}

static int main_handler(int event, int a, int b) {
    static int started = 0;

    switch (event) {

        case EVT_INIT:
            sys_width = ScreenWidth();
            sys_height = ScreenHeight();
            LoadSettings();
            LogDebug("--- App Started ---");

            // --- Dynamic Loading for Dark Mode (FW 6.8+) ---
            // Try to open the inkview library to see if it supports native screen inversion
            void *lib_handle = dlopen("libinkview.so", RTLD_LAZY);
            if (!lib_handle) lib_handle = dlopen(NULL, RTLD_LAZY); // Fallback to global symbol space
            
            if (lib_handle) {
                IvSetAppCapability_t set_cap = (IvSetAppCapability_t)dlsym(lib_handle, "IvSetAppCapability");
                if (set_cap) {
                    LogDebug("Firmware 6.8+ detected. Enabling native dark mode.");
                    set_cap(APP_CAPABILITY_SUPPORT_SCREEN_INVERSION);
                } else {
                    LogDebug("Firmware < 6.8. Native dark mode unsupported.");
                }
                // Not calling dlclose(lib_handle) intentionally, as inkview is a core system 
                // dependency permanently linked to our app's lifetime anyway.
            }
            break;

        case EVT_SHOW:
        case EVT_FOREGROUND:
            // Handle app un-minimization or device waking from sleep
            SetPanelType(0); 
            if (!started) {
                started = 1;
                if (server.url[0]) OpenCatalogRoot();
                else OpenSettings();
            } else {
                Repaint();
            }
            break;
            
        case EVT_BACKGROUND:
            // Handle device sleep or app minimization
            break;

        case EVT_CONFIGCHANGED:
        case EVT_OBREEY_CONFIG_CHANGED:
            // Triggers a redraw if the user toggles Dark Mode from the system drop-down menu
            Repaint();
            break;

        case EVT_KEYPRESS:
            if (a == IV_KEY_BACK) { 
                HandleBackKey();
            } else {
                HandleHardwareButtons(a);
            }
            break;

        case EVT_POINTERUP:
            switch (current_state) {
                case STATE_SETTINGS:       HandleSettingsTouch(a, b); break;
                case STATE_BROWSING:       HandleBrowsingTouch(a, b); break;
                case STATE_BOOK_DETAILS:   HandleBookDetailsTouch(a, b); break;
            }
            break;

        case EVT_EXIT:
            break;
    }
    return 0;
}

int main(int argc, char *argv[]) {
    if (HandleScanArgument(argc, argv)) return 0;
    InkViewMain(main_handler);
    return 0;
}
