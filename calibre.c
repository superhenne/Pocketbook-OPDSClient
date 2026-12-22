// Functions that need Calibre's own content server: sorting and hiding read books.
//
// Its OPDS catalog has a fixed order and no filter. But the same server returns the ids
// of all books of a list, in any order, with one short request (/ajax/...). The app
// removes the read ones and then loads the entries of the current screens via an OPDS
// search for their ids. So sorting works across the whole list, not just one page.
#include "opds_app.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Reading status as filled by the plugin calibre-crosspoint-sync
#define READ_VALUE "Finished"

extern void LogDebug(const char *msg);

typedef struct { int *ids; int count; } IdList;
static IdList read_books;
static IdList sorted_books;
static char sorted_key[MAX_STR_LEN + 16];

static void ClearIds(IdList *list) {
    free(list->ids);
    list->ids = NULL;
    list->count = 0;
}

static int Contains(const IdList *list, int id) {
    for (int i = 0; i < list->count; i++) if (list->ids[i] == id) return 1;
    return 0;
}

// Reads "total_num" and, if out is given, "book_ids". Returns the total, -1 = error
static int FetchIds(const char *url, IdList *out) {
    struct MemoryStruct chunk;
    if (out) ClearIds(out);
    if (FetchFeed(url, server.user, server.pass, &chunk) != 0) return -1;

    int total = -1;
    const char *p = strstr(chunk.memory, "\"total_num\"");
    if (p && (p = strchr(p, ':'))) total = atoi(p + 1);

    p = strstr(chunk.memory, "\"book_ids\"");
    if (out && total > 0 && p && (p = strchr(p, '['))) {
        out->ids = malloc(total * sizeof(int));
        p++;
        while (out->ids && out->count < total) {
            char *end;
            long id = strtol(p, &end, 10);
            if (end == p) break;
            out->ids[out->count++] = id;
            p = end + strspn(end, ", \r\n\t");
        }
    }
    free(chunk.memory);
    return total;
}

// http://host/prefix/opds/kind/...?library_id=x  ->  "http://host/prefix", "x".
// Returns the part after "/opds/", NULL = not an address of a list
static const char *SplitUrl(const char *url, char *base, char *library, size_t library_size) {
    const char *opds = strstr(url, "/opds/");
    if (!opds) return NULL;
    snprintf(base, MAX_STR_LEN, "%.*s", (int)(opds - url), url);
    const char *id = strstr(opds, "library_id=");
    if (id) snprintf(library, library_size, "%.*s", (int)strcspn(id + 11, "&#"), id + 11);
    else library[0] = '\0';
    return opds + 6;
}

// Calibre writes names in addresses as hex. Returns the number of characters
static int DecodeHex(const char *hex, char *out, size_t size) {
    size_t n = 0;
    unsigned int c;
    while (n + 1 < size && isxdigit((unsigned char)hex[0]) && isxdigit((unsigned char)hex[1]) && sscanf(hex, "%2x", &c) == 1) {
        out[n++] = c;
        hex += 2;
    }
    out[n] = '\0';
    return n;
}

static void EncodeHex(const char *in, char *out, size_t size) {
    size_t n = 0;
    out[0] = '\0';
    for (; *in && n + 3 <= size; in++, n += 2) snprintf(out + n, size - n, "%02x", (unsigned char)*in);
}

// "49313a617574686f7273" = "I1:authors" -> item "1", category "authors"
static int CategoryOf(const char *rest, char *item, size_t item_size, char *category, size_t category_size) {
    const char *which = strchr(rest + strlen("category/"), '/');
    char name[256];
    if (!which || DecodeHex(which + 1, name, sizeof(name)) == 0 || name[0] != 'I') return 0;
    char *colon = strrchr(name, ':');
    if (!colon) return 0;
    *colon = '\0';
    snprintf(item, item_size, "%s", name + 1);
    snprintf(category, category_size, "%s", colon + 1);
    return 1;
}

ListKind GetListKind(const char *url) {
    char base[MAX_STR_LEN], library[128], item[64], category[192];
    const char *rest = SplitUrl(url, base, library, sizeof(library));
    if (!rest) return LIST_OTHER;
    if (strncmp(rest, "navcatalog/4f", 13) == 0) return LIST_BOOKS;         // O = all books
    if (strncmp(rest, "navcatalog/4e", 13) == 0) return LIST_CATEGORIES;    // N = authors, series, ...
    if (strncmp(rest, "categorygroup/", 14) == 0) return LIST_CATEGORIES;   // Authors with A, B, ...
    if (strncmp(rest, "search/", 7) == 0) return LIST_BOOKS;
    if (strncmp(rest, "category/", 9) == 0 && CategoryOf(rest, item, sizeof(item), category, sizeof(category))) return LIST_BOOKS;
    return LIST_OTHER;
}

// The order in which Calibre delivers a list by itself
SortOrder GetNaturalOrder(const char *url) {
    char base[MAX_STR_LEN], library[128], item[64], category[192];
    const char *rest = SplitUrl(url, base, library, sizeof(library));
    if (!rest) return SORT_NATURAL;
    if (strncmp(rest, "navcatalog/4f6e6577657374", 25) == 0) return SORT_NEWEST; // "Onewest"
    if (strncmp(rest, "category/", 9) == 0 && CategoryOf(rest, item, sizeof(item), category, sizeof(category)) &&
        strcmp(category, "series") == 0) return SORT_NATURAL; // By volume
    return SORT_AZ;
}

static int LoadSortedIds(const char *url, SortOrder order) {
    char base[MAX_STR_LEN], library[128], item[64], category[192], request[MAX_STR_LEN * 2];
    const char *rest = SplitUrl(url, base, library, sizeof(library));
    if (!rest) return -1;

    if (order == SORT_NATURAL) order = GetNaturalOrder(url);
    const char *sort = "series";
    if (order == SORT_AZ || order == SORT_ZA) sort = "title";
    else if (order == SORT_NEWEST || order == SORT_OLDEST) sort = "timestamp";
    const char *direction = (order == SORT_ZA || order == SORT_NEWEST) ? "desc" : "asc";
    const char *slash = library[0] ? "/" : "";

    if (strncmp(rest, "category/", 9) == 0) {
        char hex_item[130], hex_category[386];
        if (!CategoryOf(rest, item, sizeof(item), category, sizeof(category))) return -1;
        EncodeHex(item, hex_item, sizeof(hex_item));
        EncodeHex(category, hex_category, sizeof(hex_category));
        snprintf(request, sizeof(request), "%s/ajax/books_in/%s/%s%s%s?num=1000000&sort=%s&sort_order=%s",
                 base, hex_category, hex_item, slash, library, sort, direction);
    } else {
        // The search text is already encoded. All books = empty search
        const char *query = (strncmp(rest, "search/", 7) == 0) ? rest + 7 : "";
        snprintf(request, sizeof(request), "%s/ajax/search%s%s?num=1000000&sort=%s&sort_order=%s&query=%.*s",
                 base, slash, library, sort, direction, (int)strcspn(query, "?#"), query);
    }
    if (FetchIds(request, &sorted_books) < 0) return -1;

    if (server.unread_only) {
        int kept = 0;
        for (int i = 0; i < sorted_books.count; i++) {
            if (!Contains(&read_books, sorted_books.ids[i])) sorted_books.ids[kept++] = sorted_books.ids[i];
        }
        sorted_books.count = kept;
    }
    return 0;
}

// Prepares the address of an OPDS feed with the books offset ... offset + count - 1 of the
// sorted list. Returns the length of the whole list, -1 = not possible for this list.
int GetSortedFeed(const char *url, SortOrder order, int offset, int count, char *feed_url, size_t size) {
    char key[sizeof(sorted_key)];
    snprintf(key, sizeof(key), "%d %d %s", order, server.unread_only, url);
    if (offset == 0 || strcmp(key, sorted_key) != 0) {
        sorted_key[0] = '\0';
        if (LoadSortedIds(url, order) != 0) return -1;
        strcpy(sorted_key, key);
    }

    char base[MAX_STR_LEN], library[128];
    SplitUrl(url, base, library, sizeof(library));
    int n = snprintf(feed_url, size, "%s/opds/search/", base);
    for (int i = offset; i < offset + count && i < sorted_books.count; i++) {
        n += snprintf(feed_url + n, size - n, "%sid:%d", i > offset ? "+or+" : "", sorted_books.ids[i]);
        if (n + 160 > (int)size) return -1;
    }
    if (library[0]) snprintf(feed_url + n, size - n, "?library_id=%s", library);
    return sorted_books.count;
}

static int BookId(const OPDSEntry *e) {
    // /get/EPUB/123/library, or the cover of a book without a file
    const char *p = strstr(e->format_count > 0 ? e->formats[0].url : e->cover_url, "/get/");
    if (!p || !(p = strchr(p + 5, '/')) || !isdigit((unsigned char)p[1])) return -1;
    return atoi(p + 1);
}

// The feed itself is always sorted by title: bring its entries into our order
void ApplySortedOrder(int offset) {
    OPDSEntry *copy = malloc(entry_count * sizeof(OPDSEntry));
    char *used = calloc(entry_count + 1, 1);
    if (copy && used) {
        memcpy(copy, current_entries, entry_count * sizeof(OPDSEntry));
        int n = 0;
        for (int i = offset; i < sorted_books.count && n < entry_count; i++) {
            for (int k = 0; k < entry_count; k++) {
                if (used[k] || BookId(&copy[k]) != sorted_books.ids[i]) continue;
                current_entries[n++] = copy[k];
                used[k] = 1;
                break;
            }
        }
        for (int k = 0; k < entry_count; k++) if (!used[k]) current_entries[n++] = copy[k];
    }
    free(copy);
    free(used);
}

// url: address of any list of the catalog
int LoadReadBooks(const char *url) {
    char base[MAX_STR_LEN], library[128], query[256], encoded[512], request[MAX_STR_LEN * 2];
    ClearIds(&read_books);
    sorted_key[0] = '\0';
    if (!SplitUrl(url, base, library, sizeof(library))) return -1;
    const char *slash = library[0] ? "/" : "";

    const char *column = server.status_column;
    while (*column == '#' || *column == ' ') column++;

    snprintf(query, sizeof(query), "#%.60s:\"=%s\"", column, READ_VALUE);
    URLEncode(query, encoded);
    snprintf(request, sizeof(request), "%s/ajax/search%s%s?num=1000000&query=%s", base, slash, library, encoded);
    int total = FetchIds(request, &read_books);
    if (total == 0) {
        // Calibre does not complain about unknown columns, it just finds nothing
        snprintf(query, sizeof(query), "#%.60s:true or #%.60s:false", column, column);
        URLEncode(query, encoded);
        snprintf(request, sizeof(request), "%s/ajax/search%s%s?num=1&query=%s", base, slash, library, encoded);
        if (FetchIds(request, NULL) <= 0) total = -1;
    }
    char msg[128];
    snprintf(msg, sizeof(msg), "Unread filter: %d finished books.", total);
    LogDebug(msg);
    return total < 0 ? -1 : 0;
}

int IsReadBook(const OPDSEntry *e) {
    int id = BookId(e);
    return id >= 0 && Contains(&read_books, id);
}
