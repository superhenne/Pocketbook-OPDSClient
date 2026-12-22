// "Unread" filter for Calibre's own server. The OPDS catalog cannot be filtered without
// losing its order, so the app asks the same server for the ids of all finished books
// (one short request) and hides these in every list.
//
// The reading status is a custom column in Calibre, as filled by the plugin
// calibre-crosspoint-sync: suggested name "cp_status", value "Finished".
#include "opds_app.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define READ_VALUE "Finished"

extern void LogDebug(const char *msg);

static int *read_ids = NULL;
static int read_count = 0;

// Runs a Calibre search. Stores the book ids if wanted. Returns the number of hits, -1 = error
static int SearchIds(const char *base, const char *library, const char *query, int limit, int store) {
    char encoded[512], url[MAX_STR_LEN * 2];
    URLEncode(query, encoded);
    snprintf(url, sizeof(url), "%s/ajax/search%s%s?num=%d&query=%s", base, library[0] ? "/" : "", library, limit, encoded);

    struct MemoryStruct chunk;
    if (FetchFeed(url, server.user, server.pass, &chunk) != 0) return -1;

    int total = -1;
    const char *p = chunk.memory ? strstr(chunk.memory, "\"total_num\"") : NULL;
    if (p && (p = strchr(p, ':'))) total = atoi(p + 1);

    p = chunk.memory ? strstr(chunk.memory, "\"book_ids\"") : NULL;
    if (store && total > 0 && p && (p = strchr(p, '['))) {
        int *ids = malloc(total * sizeof(int));
        int n = 0;
        p++;
        while (ids && n < total) {
            char *end;
            long id = strtol(p, &end, 10);
            if (end == p) break;
            ids[n++] = id;
            p = end + strspn(end, ", \r\n\t");
        }
        read_ids = ids;
        read_count = n;
    }
    free(chunk.memory);
    return total;
}

// catalog_url: address of any category, e.g. http://host:8080/opds/navcatalog/4f..?library_id=x
int LoadReadBooks(const char *catalog_url) {
    free(read_ids);
    read_ids = NULL;
    read_count = 0;

    char base[MAX_STR_LEN], library[128] = {0}, query[256];
    snprintf(base, sizeof(base), "%s", catalog_url);
    char *opds = strstr(base, "/opds/navcatalog/");
    if (!opds) return -1;
    const char *id = strstr(opds, "library_id=");
    if (id) snprintf(library, sizeof(library), "%.*s", (int)strcspn(id + 11, "&"), id + 11);
    *opds = '\0';

    const char *column = server.status_column;
    while (*column == '#' || *column == ' ') column++;

    snprintf(query, sizeof(query), "#%.80s:\"=%s\"", column, READ_VALUE);
    int total = SearchIds(base, library, query, 1000000, 1);
    if (total == 0) {
        // Calibre does not complain about unknown columns, it just finds nothing
        snprintf(query, sizeof(query), "#%.80s:true or #%.80s:false", column, column);
        if (SearchIds(base, library, query, 1, 0) <= 0) total = -1;
    }
    char msg[128];
    snprintf(msg, sizeof(msg), "Unread filter: %d finished books.", total);
    LogDebug(msg);
    return total < 0 ? -1 : 0;
}

int IsReadBook(const OPDSEntry *e) {
    if (!e->is_book || read_count == 0) return 0;
    // Download address: /get/EPUB/123/library
    const char *p = strstr(e->formats[0].url, "/get/");
    if (!p || !(p = strchr(p + 5, '/')) || !isdigit((unsigned char)p[1])) return 0;
    int id = atoi(p + 1);
    for (int i = 0; i < read_count; i++) if (read_ids[i] == id) return 1;
    return 0;
}
