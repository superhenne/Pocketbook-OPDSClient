// Finds out which catalog books are already on the reader. Two sources:
//  1. our own list of downloads (exact: address of the book -> file), and
//  2. the PocketBook library database (title and author), which also knows books
//     that were copied via USB or downloaded before this list existed.
// In both cases a book only counts if its file still exists.
#include "opds_app.h"
#include <ctype.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DOWNLOAD_LIST APP_ROOT_DIR "downloaded_books.txt"
#ifndef LIBRARY_DB
#define LIBRARY_DB "/mnt/ext1/system/explorer-3/explorer-3.db"
#endif

typedef struct { char *key, *author, *path; } DeviceBook; // author is NULL for source 1
static DeviceBook *books = NULL;
static int book_count = 0, book_capacity = 0;

extern void LogDebug(const char *msg);

static void AddBook(const char *key, const char *author, const char *path) {
    if (book_count == book_capacity) {
        int capacity = book_capacity ? book_capacity * 2 : 256;
        DeviceBook *tmp = realloc(books, capacity * sizeof(DeviceBook));
        if (!tmp) return;
        books = tmp;
        book_capacity = capacity;
    }
    DeviceBook b = {strdup(key), author ? strdup(author) : NULL, strdup(path)};
    if (!b.key || !b.path || (author && !b.author)) { free(b.key); free(b.author); free(b.path); return; }
    books[book_count++] = b;
}

// Lower case, only letters and digits, words separated by one space
static void Normalize(const char *in, char *out, size_t size) {
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)(in ? in : ""); *p && n + 3 < size; p++) {
        if (p[0] == 0xC3 && p[1] >= 0x80 && p[1] <= 0x9E && p[1] != 0x97) { // Capital umlauts and accents
            out[n++] = p[0]; out[n++] = p[1] + 0x20; p++;
        } else if (p[0] == 0xE2 && p[1] == 0x80 && p[2]) {                  // Typographic quotes and dashes
            p += 2;
            if (n > 0 && out[n - 1] != ' ') out[n++] = ' ';
        } else if (*p >= 0x80 || isalnum(*p)) {
            out[n++] = tolower(*p);
        } else if (n > 0 && out[n - 1] != ' ') {
            out[n++] = ' ';
        }
    }
    if (n > 0 && out[n - 1] == ' ') n--;
    out[n] = '\0';
}

// "Mann, Thomas" and "Thomas Mann" are the same: one common word is enough,
// because the titles are compared as well. Initials do not count.
static int SameAuthor(const char *a, const char *b) {
    if (!a[0] || !b[0]) return 1;
    char words[MAX_STR_LEN], padded[MAX_STR_LEN + 2], *save = NULL;
    snprintf(words, sizeof(words), "%s", a);
    snprintf(padded, sizeof(padded), " %s ", b);
    for (char *w = strtok_r(words, " ", &save); w; w = strtok_r(NULL, " ", &save)) {
        char needle[MAX_STR_LEN + 2];
        snprintf(needle, sizeof(needle), " %s ", w);
        if (strlen(w) >= 3 && strstr(padded, needle)) return 1;
    }
    return 0;
}

// Address without server and parameters, so that it survives a changed IP address
static void UrlKey(const char *url, char *out, size_t size) {
    const char *host = strstr(url, "://");
    const char *path = host ? strchr(host + 3, '/') : url;
    snprintf(out, size, "%s", path ? path : "/");
    // Without a real path (COPS: fetch.php?id=1) the parameters identify the book
    if (!strstr(out, ".php")) out[strcspn(out, "?")] = '\0';
}

static void LoadLibraryDatabase() {
    // Loaded at runtime: without the library the app still works, just with source 1 only
    typedef struct sqlite3 sqlite3;
    typedef struct sqlite3_stmt sqlite3_stmt;
    void *lib = dlopen("libsqlite3.so.0", RTLD_LAZY);
    if (!lib) lib = dlopen("libsqlite3.so", RTLD_LAZY);
    if (!lib) { LogDebug("Device books: SQLite not available."); return; }

    int (*open_v2)(const char *, sqlite3 **, int, const char *) = dlsym(lib, "sqlite3_open_v2");
    int (*close_db)(sqlite3 *) = dlsym(lib, "sqlite3_close");
    int (*busy)(sqlite3 *, int) = dlsym(lib, "sqlite3_busy_timeout");
    int (*prepare)(sqlite3 *, const char *, int, sqlite3_stmt **, const char **) = dlsym(lib, "sqlite3_prepare_v2");
    int (*step)(sqlite3_stmt *) = dlsym(lib, "sqlite3_step");
    const unsigned char *(*text)(sqlite3_stmt *, int) = dlsym(lib, "sqlite3_column_text");
    int (*finalize)(sqlite3_stmt *) = dlsym(lib, "sqlite3_finalize");

    if (open_v2 && close_db && busy && prepare && step && text && finalize) {
        sqlite3 *db = NULL;
        sqlite3_stmt *stmt = NULL;
        int before = book_count;
        const int read_only = 1, row = 100;
        const char *sql = "SELECT b.title, b.author, d.name || '/' || f.filename FROM books_impl b "
                          "JOIN files f ON f.book_id = b.id JOIN folders d ON d.id = f.folder_id";
        if (open_v2(LIBRARY_DB, &db, read_only, NULL) == 0) {
            busy(db, 1000);
            if (prepare(db, sql, -1, &stmt, NULL) == 0) {
                while (step(stmt) == row) {
                    char title[MAX_STR_LEN], author[MAX_STR_LEN];
                    Normalize((const char *)text(stmt, 0), title, sizeof(title));
                    Normalize((const char *)text(stmt, 1), author, sizeof(author));
                    const char *path = (const char *)text(stmt, 2);
                    if (title[0] && path) AddBook(title, author, path);
                }
                finalize(stmt);
            }
        }
        if (db) close_db(db);
        char msg[128];
        snprintf(msg, sizeof(msg), "Device books: %d in the PocketBook library.", book_count - before);
        LogDebug(msg);
    }
    dlclose(lib);
}

void LoadDeviceBooks() {
    for (int i = 0; i < book_count; i++) { free(books[i].key); free(books[i].author); free(books[i].path); }
    book_count = 0;

    FILE *f = fopen(DOWNLOAD_LIST, "r");
    if (f) {
        char line[MAX_STR_LEN * 2 + 2];
        while (fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\r\n")] = '\0';
            char *tab = strchr(line, '\t');
            if (!tab) continue;
            *tab = '\0';
            AddBook(line, NULL, tab + 1);
        }
        fclose(f);
    }
    LoadLibraryDatabase();
}

void RememberDownload(const char *url, const char *path) {
    char key[MAX_STR_LEN];
    UrlKey(url, key, sizeof(key));
    for (int i = 0; i < book_count; i++) {
        if (!books[i].author && strcmp(books[i].key, key) == 0 && strcmp(books[i].path, path) == 0) return;
    }
    AddBook(key, NULL, path);
    FILE *f = fopen(DOWNLOAD_LIST, "a");
    if (!f) return;
    fprintf(f, "%s\t%s\n", key, path);
    fclose(f);
}

int IsOnDevice(const OPDSEntry *e) {
    if (!e->is_book) return 0;
    char title[MAX_STR_LEN], author[MAX_STR_LEN], keys[MAX_FORMATS][MAX_STR_LEN];
    Normalize(e->title, title, sizeof(title));
    Normalize(e->author, author, sizeof(author));
    for (int k = 0; k < e->format_count; k++) UrlKey(e->formats[k].url, keys[k], MAX_STR_LEN);

    for (int i = 0; i < book_count; i++) {
        int match = 0;
        if (books[i].author) {
            match = strcmp(books[i].key, title) == 0 && SameAuthor(author, books[i].author);
        } else {
            for (int k = 0; k < e->format_count && !match; k++) match = strcmp(books[i].key, keys[k]) == 0;
        }
        if (match && access(books[i].path, F_OK) == 0) return 1;
    }
    return 0;
}
