#include "opds_app.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <inkview.h>
#include <unistd.h>
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <time.h>
#include "icons.h" 

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

// Font and image pointers
ifont *font48 = NULL;
ifont *font36 = NULL;
ifont *font30 = NULL;
ifont *font24 = NULL;
ibitmap *current_cover_bmp = NULL;

ibitmap *folder_icon_bmp = NULL;
ibitmap *book_fallback_bmp = NULL;
ibitmap *list_thumbs[MAX_ENTRIES] = {NULL};

// Navigation tracking
#define MAX_NAV_STACK 32
char nav_stack[MAX_NAV_STACK][MAX_STR_LEN];
char nav_titles[MAX_NAV_STACK][128]; // What was opened at each level, e.g. the author
int nav_stack_ptr = 0;

#define MAX_PAGE_STACK 256
char page_stack[MAX_PAGE_STACK][MAX_STR_LEN];
int page_offset_stack[MAX_PAGE_STACK];
int page_stack_ptr = 0;
int current_global_offset = 0;
int return_to_last_page = 0; 
int jump_target_page = -1;
int current_page = 0;

char last_loaded_url[MAX_STR_LEN] = {0};
static int load_state = 0; // Catalog: 0 = loaded, 1 = loading, -1 = failed

// Categories of the server's start page (Newest, Authors, ...), shown as tabs above
// the books. If there are too many, the last tab "More" lists all of them.
#define MAX_TABS 6
typedef struct { char label[64]; char url[MAX_STR_LEN]; } CatalogTab;
static CatalogTab tabs[MAX_TABS];
static int tab_count = 0;
static int active_tab = 0;
static int start_tab = -1; // Tab shown at startup, -1 = the start page itself
static char root_search_url[MAX_STR_LEN] = {0};
static int root_is_opensearch = 0;
static int can_filter = 0; // Calibre's own server: offer sorting and "All | Unread"
static SortOrder book_order = SORT_NATURAL; // Chosen by the user, until another tab is opened
static int categories_reversed = 0;         // The same for lists of authors, series, ...


extern void LogDebug(const char *msg);
extern int is_opensearch_url;
extern int ParseOpenSearch(const char *xml_data, const char *base_url, char *template_out);

static int summary_scroll_y = 0;
static int view_x = 0;
static int view_y = 0;
static int view_w = 0;
static int view_h = 0;

static int TabBarHeight();
void SetTextFont(int size, int color);
void DrawButton(int x, int y, int w, int h, const char *text, int is_dark);
void Repaint();
void LoadCatalog(const char *url);
void GoBackInHierarchy();
void FetchThumbnailsForPage();
void ManageImageCache(); 
void JIT_DecodePageThumbnails(); 

// --- NEW: Bulletproof Aggressive Dark Mode Detection ---
int IsDarkMode() {
    // 1. Try dynamic loading of ANY firmware 6.8+ inversion check function
    static int checked_dl = 0;
    static int (*dl_funcs[6])() = {NULL};
    
    if (!checked_dl) {
        void *h = dlopen("libinkview.so", RTLD_LAZY);
        if (!h) h = dlopen(NULL, RTLD_LAZY);
        if (h) {
            dl_funcs[0] = dlsym(h, "GetScreenInversionState");
            dl_funcs[1] = dlsym(h, "IvGetScreenInversionState");
            dl_funcs[2] = dlsym(h, "GetDarkMode");
            dl_funcs[3] = dlsym(h, "IsDarkMode");
            dl_funcs[4] = dlsym(h, "GetThemeDark");
            dl_funcs[5] = dlsym(h, "IsThemeDark");
        }
        checked_dl = 1;
    }
    
    for (int i = 0; i < 6; i++) {
        if (dl_funcs[i] && dl_funcs[i]()) {
            return 1;
        }
    }

    // 2. Aggressive Config Hunt - bypass cache and look for any relevant key
    const char* config_paths[] = {
        "/mnt/ext1/system/config/global.cfg",
        "/mnt/ext1/system/profiles/default/config/global.cfg",
        NULL
    };

    for (int p = 0; config_paths[p] != NULL; p++) {
        FILE *f = fopen(config_paths[p], "r");
        if (f) {
            char line[256];
            while (fgets(line, sizeof(line), f)) {
                // Look for keys set to 1 or true
                if (strstr(line, "=1\n") || strstr(line, "=1\r") || strstr(line, "=true")) {
                    char lower[256];
                    for(int i = 0; line[i]; i++) lower[i] = tolower(line[i]);
                    
                    // Does it sound like dark mode? (Ignoring "night" to avoid smartlight false positives)
                    if ((strstr(lower, "dark") || strstr(lower, "invert") || strstr(lower, "invers")) && 
                        !strstr(lower, "night")) {
                        
                        char msg[512]; snprintf(msg, sizeof(msg), "HUNT: Detected dark mode via key -> %s", line);
                        LogDebug(msg);
                        fclose(f);
                        return 1;
                    }
                }
            }
            fclose(f);
        }
    }
    
    return 0;
}

void DrawSmartBitmap(int x, int y, int w, int h, ibitmap *bmp, int flags, int preserve_color) {
    if (!bmp) return;
    
    int is_dark = IsDarkMode();
    int buffer_size = bmp->scanline * bmp->height;
    unsigned char *ptr = bmp->data;
    
    // Pre-invert the raw image data in memory so the hardware inversion flips it back to normal
    if (is_dark && preserve_color) {
        for (int i = 0; i < buffer_size; i++) {
            ptr[i] = ~ptr[i]; // Fast bitwise inversion
        }
    }
    
    DrawBitmapRect(x, y, w, h, bmp, flags);
    
    // Restore the image data immediately so the cached cover isn't permanently altered
    if (is_dark && preserve_color) {
        for (int i = 0; i < buffer_size; i++) {
            ptr[i] = ~ptr[i]; // Flip it back
        }
    }
}

// Calculates the requested rows for the active server dynamically
// Books need room for their cover. Plain lists (authors, series, ...) are denser.
static int IsBookList() {
    for (int i = 0; i < entry_count; i++) if (current_entries[i].is_book) return 1;
    return 0;
}

int GetCatalogRows() {
    if (IsBookList()) return server.catalog_rows;
    int list_start_y = sys_height / 14 + TabBarHeight() + sys_height / 60;
    int list_end_y = sys_height - sys_height / 13 - 10 - 55;
    int rows = (list_end_y - list_start_y) / (sys_height / 24);
    return rows > server.catalog_rows ? rows : server.catalog_rows;
}

// --- NEW: Centralized Visual Feedback Helper ---
void FlashArea(int x, int y, int w, int h) {
    InvertArea(x, y, w, h);
    PartialUpdate(x, y, w, h);
    usleep(100000); 
}

void SetTextFont(int size, int color) {
    // Dynamic caching system so we can generate proportionally sized fonts on the fly!
    static int cached_sizes[16] = {0};
    static ifont* cached_fonts[16] = {NULL};
    ifont *f = NULL;
    for (int i = 0; i < 16; i++) {
        if (cached_sizes[i] == size) { f = cached_fonts[i]; break; }
        if (cached_sizes[i] == 0) {
            cached_fonts[i] = OpenFont("default", size, 1);
            cached_sizes[i] = size;
            f = cached_fonts[i];
            break;
        }
    }
    if (f) SetFont(f, color);
}

void DrawButton(int x, int y, int w, int h, const char *text, int style) {
    int bg_color = 0xDDDDDD; 
    int fg_color = 0x000000; 

    if (style == 1) { bg_color = 0x555555; fg_color = 0xFFFFFF; } 
    else if (style == 2) { bg_color = 0xCC0000; fg_color = 0xFFFFFF; }

    FillArea(x, y, w, h, bg_color); 
    DrawRect(x, y, w, h, 0x000000); 
    SetTextFont(36, fg_color); 
    DrawTextRect(x, y + (h/2) - 20, w, 40, text, ALIGN_CENTER);
}

unsigned long hash_str(const char *str) {
    unsigned long hash = 5381;
    int c;
    while ((c = *str++)) { hash = ((hash << 5) + hash) + c; }
    return hash;
}

// Copies an RGB image into an InkView bitmap. If it is larger than max_w x max_h, it is
// scaled to exactly that size by averaging pixels. That is much sharper than letting
// InkView stretch it, and needs far less memory. 0 = keep the size.
static ibitmap *CreateBitmap(const unsigned char *img, int width, int height, int max_w, int max_h) {
    int w = width, h = height;
    if (max_w > 0 && max_h > 0 && width >= max_w && height >= max_h) { w = max_w; h = max_h; }

    int scanline = (w * 3 + 3) & ~3; 
    ibitmap *bm = (ibitmap *)malloc(sizeof(ibitmap) + scanline * h);
    if (!bm) return NULL;
    bm->width = w; 
    bm->height = h; 
    bm->depth = 24; 
    bm->scanline = scanline;

    for (int y = 0; y < h; y++) {
        unsigned char *dst = (unsigned char *)bm->data + y * scanline;
        int y0 = (long long)y * height / h, y1 = (long long)(y + 1) * height / h;
        for (int x = 0; x < w; x++) {
            int x0 = (long long)x * width / w, x1 = (long long)(x + 1) * width / w;
            unsigned long long sum[3] = {0};
            for (int sy = y0; sy < y1; sy++) {
                const unsigned char *src = img + ((size_t)sy * width + x0) * 3;
                for (int sx = x0; sx < x1; sx++, src += 3) { sum[0] += src[0]; sum[1] += src[1]; sum[2] += src[2]; }
            }
            unsigned int count = (y1 - y0) * (x1 - x0);
            for (int c = 0; c < 3; c++) dst[x * 3 + c] = (sum[c] + count / 2) / count;
        }
    }
    return bm;
}

ibitmap* LoadCoverSTB_Memory(const unsigned char *buffer, int len) {
    int width, height, channels;
    unsigned char *img = stbi_load_from_memory(buffer, len, &width, &height, &channels, 3);
    if (!img) return NULL;
    ibitmap *bm = CreateBitmap(img, width, height, 0, 0);
    stbi_image_free(img);
    return bm;
}

ibitmap* LoadCoverSTB(const char *path, int max_w, int max_h) {
    int width, height, channels;
    unsigned char *img = stbi_load(path, &width, &height, &channels, 3);
    if (!img) return NULL;
    ibitmap *bm = CreateBitmap(img, width, height, max_w, max_h);
    stbi_image_free(img);
    return bm;
}

// Loads a cover from the cache or from the server, sharp enough for a w x h area of the
// screen. 0 x 0 = take the image as the server offers it (small, for the book list).
static ibitmap *LoadCover(const char *url, int w, int h, int cache_only) {
    if (strlen(url) <= 10) return NULL;

    // Calibre's thumbnails are only 60x80 by default. Ask for what we need, and a bit
    // more, because covers do not have exactly the shape of the area.
    char sized_url[MAX_STR_LEN + 32], path[MAX_STR_LEN];
    if (w > 0 && strstr(url, "/get/thumb/")) snprintf(sized_url, sizeof(sized_url), "%s%csz=%dx%d", url, strchr(url, '?') ? '&' : '?', w * 3 / 2, h * 3 / 2);
    else snprintf(sized_url, sizeof(sized_url), "%s", url);
    snprintf(path, sizeof(path), "%scache_%lu.jpg", IMAGES_DIR, hash_str(sized_url));

    if (access(path, F_OK) != 0) {
        if (cache_only || DownloadImage(sized_url, path, server.user, server.pass) != 0) return NULL;
    }
    return LoadCoverSTB(path, w, h);
}

// Check mark: this book is already on the reader
static void DrawCheckMark(int x, int y, int size) {
    int thick = size / 5, y0 = y + size * 5 / 10, x1 = x + size * 3 / 10, y1 = y + size * 8 / 10;
    for (int px = x; px < x + size; px++) {
        int py = (px < x1) ? y0 + (px - x) : y1 - (px - x1);
        FillArea(px, py - thick / 2, 2, thick, 0x000000);
    }
}

// --- Download Progress ---
// Drawn next to the download button, which itself never changes. E-ink flickers when
// something is erased, so the bar only grows: in 10 steps, black on white.
#define PROGRESS_STEPS 10
#define BAR_H 24
static int dl_x, dl_y, dl_w, dl_step;

typedef struct { int x, y, w, h, status_x, status_w; } DownloadRow;

// Download button and, to its right, the space for progress and status
static DownloadRow GetDownloadRow(int index) {
    DownloadRow r;
    int m = sys_width / 20, thumb_w = sys_width / 3;
    r.x = m; r.w = thumb_w > 320 ? thumb_w : 320; r.h = 90;
    r.y = m + 180 + (int)(thumb_w * 1.4) + 40 + index * 110;
    r.status_x = r.x + r.w + m; r.status_w = sys_width - m - r.status_x;
    return r;
}

static void BeginDownloadProgress(const DownloadRow *r) {
    dl_x = r->status_x; dl_w = r->status_w; dl_y = r->y + r->h - BAR_H - 8; dl_step = 0;
    // Clears "On this device" when a book is downloaded again
    FillArea(r->status_x, r->y, r->status_w, r->h, 0xFFFFFF);
    DrawRect(dl_x, dl_y, dl_w, BAR_H, 0x000000);
    PartialUpdateBW(r->status_x, r->y, r->status_w, r->h);
}

static void GrowProgressBar(int step) {
    int from = (dl_w - 4) * dl_step / PROGRESS_STEPS, to = (dl_w - 4) * step / PROGRESS_STEPS;
    if (to <= from) return;
    dl_step = step;
    FillArea(dl_x + 2 + from, dl_y + 2, to - from, BAR_H - 4, 0x000000);
    PartialUpdateBW(dl_x + 2 + from, dl_y + 2, to - from, BAR_H - 4);
}

void ShowDownloadProgress(long long total, long long current) {
    static struct timespec last;
    if (total <= 0) return; // The server did not announce the size
    int step = (int)(current * PROGRESS_STEPS / total);
    if (step <= dl_step || step >= PROGRESS_STEPS) return; // The last step is drawn when the file is saved

    // Fast downloads skip steps instead of queueing screen updates
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (dl_step > 0 && (now.tv_sec - last.tv_sec) * 1000 + (now.tv_nsec - last.tv_nsec) / 1000000 < 1000) return;
    last = now;

    GrowProgressBar(step);
}

int CheckDownloadCancel() { return 0; }

int EnsureNetwork() { 
    if (NetConnect(NULL) != 0) {
        Message(ICON_ERROR, "No Network", "Please turn on Wi-Fi to connect.", 3000);
        return -1; 
    }
    return 0; 
}

void EnsureDirectories() {
    mkdir(APP_ROOT_DIR, 0777);
    mkdir(IMAGES_DIR, 0777);
    mkdir(BOOKS_DIR, 0777); 
}

void FreeListThumbs() {
    for (int i = 0; i < MAX_ENTRIES; i++) {
        if (list_thumbs[i]) { free(list_thumbs[i]); list_thumbs[i] = NULL; }
    }
}

// --- Image Cache Management ---
#define MAX_CACHE_BYTES 20971520 
#define TARGET_CACHE_BYTES 15728640 

typedef struct {
    char path[256];
    time_t mtime;
    off_t size;
} CacheEntry;

int compare_cache_entries(const void *a, const void *b) {
    CacheEntry *ea = (CacheEntry *)a;
    CacheEntry *eb = (CacheEntry *)b;
    if (ea->mtime < eb->mtime) return -1;
    if (ea->mtime > eb->mtime) return 1;
    return 0;
}

void ManageImageCache() {
    DIR *dir = opendir(IMAGES_DIR);
    if (!dir) return;

    struct dirent *ent;
    int capacity = 100;
    int count = 0;
    CacheEntry *entries = malloc(capacity * sizeof(CacheEntry));
    if (!entries) { closedir(dir); return; }

    long long total_size = 0;

    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "cache_", 6) == 0) {
            char full_path[512];
            snprintf(full_path, sizeof(full_path), "%s%s", IMAGES_DIR, ent->d_name);
            
            struct stat st;
            if (stat(full_path, &st) == 0 && S_ISREG(st.st_mode)) {
                if (count >= capacity) {
                    capacity *= 2;
                    CacheEntry *tmp = realloc(entries, capacity * sizeof(CacheEntry));
                    if (!tmp) break; 
                    entries = tmp;
                }
                strncpy(entries[count].path, full_path, 255);
                entries[count].path[255] = '\0';
                entries[count].mtime = st.st_mtime;
                entries[count].size = st.st_size;
                total_size += st.st_size;
                count++;
            }
        }
    }
    closedir(dir);

    if (total_size > MAX_CACHE_BYTES) {
        LogDebug("Cache Janitor: 20MB Threshold Reached. Cleaning oldest images...");
        qsort(entries, count, sizeof(CacheEntry), compare_cache_entries);
        
        for (int i = 0; i < count; i++) {
            if (remove(entries[i].path) == 0) {
                total_size -= entries[i].size;
                if (total_size <= TARGET_CACHE_BYTES) {
                    break;
                }
            }
        }
    }
    free(entries);
}

void LoadStockIcons() {
    if (!folder_icon_bmp) folder_icon_bmp = LoadCoverSTB_Memory(folder_icon_png, folder_icon_png_len);
    if (!book_fallback_bmp) book_fallback_bmp = LoadCoverSTB_Memory(book_icon_png, book_icon_png_len);
}

void UnloadGlobalCover() { 
    if (current_cover_bmp) { free(current_cover_bmp); current_cover_bmp = NULL; } 
}

static void PushNavigation(const char *title) {
    if (nav_stack_ptr >= MAX_NAV_STACK) return;
    strncpy(nav_stack[nav_stack_ptr], last_loaded_url, MAX_STR_LEN - 1);
    nav_stack[nav_stack_ptr][strcspn(nav_stack[nav_stack_ptr], "#")] = '\0';
    snprintf(nav_titles[nav_stack_ptr], sizeof(nav_titles[0]), "%s", title);
    nav_stack_ptr++;
}

void GoBackInHierarchy() {
    if (nav_stack_ptr > 0) {
        nav_stack_ptr--; 
        page_stack_ptr = 0;      
        current_global_offset = 0;
        return_to_last_page = 0;  
        LoadCatalog(nav_stack[nav_stack_ptr]); 
    } else { 
        ManageImageCache();
        CloseApp();
    }
}

void StripHTML(char *src) {
    if (!src || strlen(src) == 0) return;

    char *read = src;
    char *write = src;
    while (*read) {
        if (*read == '\n' || *read == '\r' || *read == '\t') {
            *write++ = ' ';
            read++;
            continue;
        }

        if ((unsigned char)read[0] == 0xE2 && (unsigned char)read[1] == 0x98 && (unsigned char)read[2] == 0x85) {
            *write++ = '*'; read += 3;
        } else if ((unsigned char)read[0] == 0xE2 && (unsigned char)read[1] == 0x98 && (unsigned char)read[2] == 0x86) {
            *write++ = '-'; read += 3;
        } 
        else if (*read == '&') {
            if (strncmp(read, "&lt;", 4) == 0) { *write++ = '<'; read += 4; }
            else if (strncmp(read, "&gt;", 4) == 0) { *write++ = '>'; read += 4; }
            else if (strncmp(read, "&amp;", 5) == 0) { *write++ = '&'; read += 5; }
            else if (strncmp(read, "&quot;", 6) == 0) { *write++ = '"'; read += 6; }
            else if (strncmp(read, "&nbsp;", 6) == 0) { *write++ = ' '; read += 6; }
            else if (strncmp(read, "&mdash;", 7) == 0) { *write++ = '-'; *write++ = '-'; read += 7; }
            else if (strncmp(read, "&ndash;", 7) == 0) { *write++ = '-'; read += 7; }
            else if (strncmp(read, "&ldquo;", 7) == 0) { *write++ = '"'; read += 7; }
            else if (strncmp(read, "&rdquo;", 7) == 0) { *write++ = '"'; read += 7; }
            else if (strncmp(read, "&lsquo;", 7) == 0) { *write++ = '\''; read += 7; }
            else if (strncmp(read, "&rsquo;", 7) == 0) { *write++ = '\''; read += 7; }
            else if (strncmp(read, "&hellip;", 8) == 0) { *write++ = '.'; *write++ = '.'; *write++ = '.'; read += 8; }
            else if (strncmp(read, "&#9733;", 7) == 0) { *write++ = '*'; read += 7; } 
            else if (strncmp(read, "&#9734;", 7) == 0) { *write++ = '-'; read += 7; } 
            else if (strncmp(read, "&#", 2) == 0) {
                int num = 0; char *temp = read + 2; int digits = 0;
                while (*temp >= '0' && *temp <= '9' && digits < 5) { num = num * 10 + (*temp - '0'); temp++; digits++; }
                if (digits > 0) {
                    if (num == 9733) { *write++ = '*'; }
                    else if (num == 9734) { *write++ = '-'; }
                    else if (num == 8212) { *write++ = '-'; *write++ = '-'; }
                    else if (num == 8211) { *write++ = '-'; }
                    else if (num == 8220 || num == 8221) { *write++ = '"'; }
                    else if (num == 8216 || num == 8217) { *write++ = '\''; }
                    else if (num == 8230) { *write++ = '.'; *write++ = '.'; *write++ = '.'; }
                    else if (num == 160) { *write++ = ' '; }
                    else if (num >= 32 && num <= 126) { *write++ = (char)num; }
                    if (*temp == ';') read = temp + 1; else read = temp; 
                } else { *write++ = *read++; }
            } else { *write++ = *read++; }
        } else { *write++ = *read++; }
    }
    *write = '\0';
    
    int in_tag = 0; char *dest = src; char *orig = src; 
    while (*src) {
        if (*src == '<') {
            in_tag = 1;
            if (strncasecmp(src, "<br", 3) == 0 || strncasecmp(src, "<p", 2) == 0 || strncasecmp(src, "</p", 3) == 0) {
                *dest++ = '\n';
            }
        } 
        else if (*src == '>') { in_tag = 0; } 
        else if (!in_tag) { *dest++ = *src; }
        src++;
    }
    *dest = '\0';
    
    char *d = orig; int space = 0; int newlines = 0;
    for (char *s = orig; *s; s++) {
        if (*s == ' ') {
            if (!space && newlines == 0) { *d++ = ' '; space = 1; }
        } else if (*s == '\n') {
            if (newlines < 2) { *d++ = '\n'; newlines++; }
            space = 0;
        } else {
            *d++ = *s; space = 0; newlines = 0;
        }
    }
    *d = '\0';

    char *r_star = orig;
    char *w_star = orig;
    int in_stars = 0;
    while (*r_star) {
        if (*r_star == '*' || *r_star == '-') {
            in_stars = 1;
            *w_star++ = *r_star++;
        } else if (in_stars && (*r_star == ' ' || *r_star == '\n' || *r_star == '\r')) {
            char *peek = r_star;
            while (*peek == ' ' || *peek == '\n' || *peek == '\r') peek++;
            if (*peek == '*' || *peek == '-') {
                r_star = peek; 
            } else {
                in_stars = 0;
                *w_star++ = *r_star++;
            }
        } else {
            in_stars = 0;
            *w_star++ = *r_star++;
        }
    }
    *w_star = '\0';

    int len = strlen(orig);
    while (len > 0 && (orig[len - 1] == ' ' || orig[len - 1] == '\n')) { orig[len - 1] = '\0'; len--; }
    char *start = orig;
    while (*start == ' ' || *start == '\n') start++;
    if (start != orig) memmove(orig, start, strlen(start) + 1);
}

void SeparateTags(char *text) {
    if (!text || strlen(text) == 0) return;
    
    const char *keywords[] = {"series:", "summary:", "tags:"};
    const char *separator = "\n\n";
    int sep_len = strlen(separator);

    for (int k = 0; k < 3; k++) {
        char temp[1024] = {0};
        strncpy(temp, text, 1023);
        
        for (int i = 0; temp[i]; i++) {
            temp[i] = tolower(temp[i]);
        }

        char *found = strstr(temp, keywords[k]);

        if (found) {
            char *target = text + (found - temp);
            
            if (target && target != text) {
                int current_len = strlen(text);

                if (current_len + sep_len < 1020) {
                    memmove(target + sep_len, target, strlen(target) + 1);
                    memcpy(target, separator, sep_len);
                }
            }
        }

    }
}

void KbdCallback(char *text) { Repaint(); }

void JumpToPageCallback(char *text) {
    if (!text || strlen(text) == 0) { Repaint(); return; }
    
    int target_absolute = atoi(text);
    if (target_absolute <= 0) { Repaint(); return; }

    int entries_per_page = GetCatalogRows();
    int current_batch_start = current_global_offset + 1;
    int max_local_pages = (entry_count + entries_per_page - 1) / entries_per_page;
    int current_batch_end = current_global_offset + max_local_pages;

    if (target_absolute >= current_batch_start && target_absolute <= current_batch_end) {
        current_page = target_absolute - current_global_offset - 1;
        JIT_DecodePageThumbnails();
        Repaint();
        FetchThumbnailsForPage();
    } 
    else if (target_absolute < current_batch_start) {
        int found_index = -1;
        
        for (int i = page_stack_ptr - 1; i >= 0; i--) {
            if (target_absolute > page_offset_stack[i]) {
                found_index = i;
                break;
            }
        }
        
        if (found_index >= 0) {
            int new_local_page = target_absolute - page_offset_stack[found_index] - 1;
            
            page_stack_ptr = found_index; 
            current_global_offset = page_offset_stack[found_index];
            
            jump_target_page = new_local_page;
            LoadCatalog(page_stack[found_index]);
        } else {
            Message(ICON_INFORMATION, "Jump Failed", "Page could not be found in history.", 2000);
            Repaint();
        }
    } 
    else {
        Message(ICON_INFORMATION, "Unknown Territory", "Cannot jump to future pages without loading them first.", 3000);
        Repaint();
    }
}

typedef struct { int row_h, icon_h, book_w, first_y; } ListLayout;

static ListLayout GetListLayout() {
    ListLayout l;
    int footer_y = sys_height - sys_height / 13 - 10;
    l.first_y = sys_height / 14 + TabBarHeight() + sys_height / 60;
    l.row_h = ((footer_y - 55) - l.first_y) / GetCatalogRows();
    l.icon_h = l.row_h - 10;
    l.book_w = (int)(l.icon_h / 1.4);
    return l;
}

void JIT_DecodePageThumbnails() {
    if (!server.fetch_thumbs) return;
    int entries_per_page = GetCatalogRows();
    int start = current_page * entries_per_page;
    for (int i = start; i < start + entries_per_page && i < entry_count; i++) {
        if (current_entries[i].is_book && !list_thumbs[i]) list_thumbs[i] = LoadCover(current_entries[i].thumb_url, 0, 0, 1);
    }
}

void FetchThumbnailsForPage() {
    if (!server.fetch_thumbs) return;
    ListLayout l = GetListLayout();
    int entries_per_page = GetCatalogRows();
    int start = current_page * entries_per_page;
    for (int i = start; i < start + entries_per_page && i < entry_count; i++) {
        if (list_thumbs[i] || !current_entries[i].is_book) continue;
        list_thumbs[i] = LoadCover(current_entries[i].thumb_url, 0, 0, 0);
        if (!list_thumbs[i]) continue;
        int x = 20 + ((l.icon_h - l.book_w) / 2), y = l.first_y + (i - start) * l.row_h + 5;
        DrawSmartBitmap(x, y, l.book_w, l.icon_h, list_thumbs[i], STRETCH, 1);
        PartialUpdate(x, y, l.book_w, l.icon_h);
    }
}

// Calibre calls its categories "By Authors", in German "Von Autoren"
static const char *WithoutBy(const char *name) {
    static const char *prefixes[] = {"By ", "Von ", "Nach "};
    for (int i = 0; i < 3; i++) {
        size_t len = strlen(prefixes[i]);
        if (strncasecmp(name, prefixes[i], len) == 0 && name[len]) return name + len;
    }
    return name;
}

// Calibre's titles are paths like "calibre Library :: By Authors": keep the last part
static void ShortenFeedTitle() {
    const char *last = NULL;
    for (const char *p = strstr(current_feed_title, " :: "); p; p = strstr(p + 4, " :: ")) last = p + 4;
    if (!last || !last[0]) return;
    last = WithoutBy(last);
    memmove(current_feed_title, last, strlen(last) + 1);
}

// Parses a feed, frees it, and appends its entries to current_entries
static void AddFeed(char *xml, const char *url) {
    int first = entry_count;
    ParseOPDSFeed(xml, url);
    free(xml);

    StripHTML(current_feed_title);
    ShortenFeedTitle();
    int is_start_page = strcmp(url, server.url) == 0;
    int filter = server.unread_only && can_filter;
    int kept = first;
    for (int i = first; i < entry_count; i++) {
        OPDSEntry *e = &current_entries[i];
        if (filter && IsReadBook(e)) continue;
        StripHTML(e->title);
        if (is_start_page && !e->is_book) {
            const char *name = WithoutBy(e->title);
            memmove(e->title, name, strlen(name) + 1);
        }
        StripHTML(e->author);
        StripHTML(e->summary);
        SeparateTags(e->summary); 
        if (kept != i) current_entries[kept] = *e;
        kept++;
    }
    memset(&current_entries[kept], 0, sizeof(OPDSEntry) * (entry_count - kept));
    entry_count = kept;
    if (filter) total_results = 0; // Counts the hidden books, too
}

// Loads the next screens of a book list in the chosen order
static int FetchSortedBooks(const char *url, int offset) {
    int count = server.catalog_rows * 3; // Whole screens, and not more than Calibre sends at once
    char feed_url[MAX_STR_LEN * 2];
    int total = GetSortedFeed(url, book_order, offset, count, feed_url, sizeof(feed_url));
    if (total < 0) return -1;

    next_page_url[0] = '\0';
    if (offset < total) {
        struct MemoryStruct chunk;
        if (FetchFeed(feed_url, server.user, server.pass, &chunk) != 0) return -1;
        AddFeed(chunk.memory, feed_url);
        ApplySortedOrder(offset);
        next_page_url[0] = '\0';
    }
    if (offset + count < total) snprintf(next_page_url, MAX_STR_LEN, "%s#%d", url, offset + count);
    total_results = total;
    return 0;
}

// Downloads a feed into current_entries without drawing the result
static int FetchEntries(const char *url) {
    // Remember the target first, so that "Try Again" works after a failure
    if (url != last_loaded_url) {
        strncpy(last_loaded_url, url, MAX_STR_LEN - 1);
        last_loaded_url[MAX_STR_LEN - 1] = '\0';
    }
    current_state = STATE_BROWSING;
    load_state = 1;

    if (EnsureNetwork() != 0) {
        entry_count = 0;
        load_state = -1;
        return -1; 
    }

    EnsureDirectories(); LoadStockIcons(); FreeListThumbs(); 

    int is_dark = IsDarkMode();
    int top_bg = is_dark ? 0xDDDDDD : 0x000000;
    int top_fg = is_dark ? 0x000000 : 0xFFFFFF;

    int hh = sys_height / 14; 
    FillArea(0, 0, sys_width, hh, top_bg);
    SetTextFont(36, top_fg);
    DrawTextRect(0, (hh/2)-20, sys_width, 40, "Connecting...", ALIGN_CENTER);
    PartialUpdate(0, 0, sys_width, hh);
    
    entry_count = 0; 
    memset(current_entries, 0, sizeof(OPDSEntry) * MAX_ENTRIES);

    // "address#24" = our own sorted list from its 25th book on
    char base_url[MAX_STR_LEN];
    strcpy(base_url, last_loaded_url);
    int offset = 0;
    char *mark = strchr(base_url, '#');
    if (mark) { offset = atoi(mark + 1); *mark = '\0'; }

    ListKind kind = can_filter ? GetListKind(base_url) : LIST_OTHER;
    // A search without hits is an error for the plain catalog, so it is always done this way
    if (kind == LIST_BOOKS && (book_order != SORT_NATURAL || server.unread_only || strstr(base_url, "/opds/search/"))) {
        if (FetchSortedBooks(base_url, offset) == 0) { load_state = 0; return 0; }
        LogDebug("Sorted list failed, using the plain catalog.");
        entry_count = 0;
    }

    struct MemoryStruct chunk;
    if (FetchFeed(base_url, server.user, server.pass, &chunk) != 0) {
        load_state = -1;
        return -1;
    }
    AddFeed(chunk.memory, base_url);

    // Needs more than one batch: a reversed list, or if the filter left (almost) nothing
    int reverse = (kind == LIST_CATEGORIES && categories_reversed);
    while (next_page_url[0] && entry_count < MAX_ENTRIES &&
           (reverse || (server.unread_only && can_filter && entry_count < server.catalog_rows))) {
        char next[MAX_STR_LEN];
        strcpy(next, next_page_url);
        if (FetchFeed(next, server.user, server.pass, &chunk) != 0) break;
        AddFeed(chunk.memory, next);
    }
    if (reverse) {
        for (int a = 0, b = entry_count - 1; a < b; a++, b--) {
            OPDSEntry tmp = current_entries[a];
            current_entries[a] = current_entries[b];
            current_entries[b] = tmp;
        }
    }
    load_state = 0;
    return 0;
}

static void ShowEntries() {
    if (jump_target_page >= 0) {
        current_page = jump_target_page;
        int entries_per_page = GetCatalogRows();
        int max_p = (entry_count > 0) ? ((entry_count - 1) / entries_per_page) : 0;
        if (current_page > max_p) current_page = max_p;
        jump_target_page = -1;
    } else if (return_to_last_page) {
        int entries_per_page = GetCatalogRows();
        current_page = (entry_count > 0) ? ((entry_count - 1) / entries_per_page) : 0;
        return_to_last_page = 0;
    } else { 
        current_page = 0; 
    }

    JIT_DecodePageThumbnails();
    Repaint(); 
    FetchThumbnailsForPage();
    ManageImageCache();
}

void LoadCatalog(const char *url) {
    if (FetchEntries(url) == 0) ShowEntries();
    else Repaint();
}

// --- Category Tabs ---
static int TabBarHeight() { return tab_count > 0 ? sys_height / 20 : 0; }

static void OpenTab(int index) {
    active_tab = index;
    nav_stack_ptr = 0; page_stack_ptr = 0; current_global_offset = 0; current_page = 0;
    return_to_last_page = 0; jump_target_page = -1;
    book_order = SORT_NATURAL; categories_reversed = 0;
    LoadCatalog(tabs[index].url);
}

// Sort order of a category: 0 = newest books, then the most common ones, 5 = other.
// Titles depend on the server's language, so its known addresses are checked first.
// Calibre's own server uses hex names there: 4f6e6577657374 is "Onewest".
static int CategoryRank(const OPDSEntry *e) {
    static const char *names[5][8] = {
        {"4f6e6577657374", "newest", "recent", "neueste", "neu ", "zuletzt", "k\xC3\xBCrzlich", NULL},
        {"4e617574686f7273", "author", "autor", NULL},
        {"4f7469746c65", "title", "titel", "alphabet", NULL},
        {"4e736572696573", "series", "serie", "reihe", NULL},
        {"4e74616773", "tags", "categor", "kategor", "schlagw", NULL},
    };
    // Last part of the address, without parameters
    char path[MAX_STR_LEN], title[MAX_STR_LEN];
    snprintf(path, sizeof(path), "%s", e->nav_url);
    path[strcspn(path, "?")] = '\0';
    char *segment = strrchr(path, '/');
    segment = segment ? segment + 1 : path;
    snprintf(title, sizeof(title), "%s", e->title);
    for (int i = 0; segment[i]; i++) segment[i] = tolower((unsigned char)segment[i]);
    for (int i = 0; title[i]; i++) title[i] = tolower((unsigned char)title[i]);

    if (strcmp(segment, "new") == 0 || strcmp(title, "neu") == 0) return 0; // Calibre-Web: /opds/new
    for (int rank = 0; rank < 5; rank++) {
        for (int i = 0; names[rank][i]; i++) {
            if (strstr(segment, names[rank][i]) || strstr(title, names[rank][i])) return rank;
        }
    }
    return 5;
}

// Builds the tabs from the start page in current_entries. Returns 1 if the first tab
// shows the newest books.
static int BuildTabs() {
    tab_count = 0;
    int total = 0, has_newest = 0;
    for (int i = 0; i < entry_count; i++) {
        if (current_entries[i].is_book) return 0; // Not a start page with categories
        if (current_entries[i].nav_url[0]) total++;
    }
    int limit = (total > MAX_TABS) ? MAX_TABS - 1 : total;

    for (int rank = 0; rank <= 5; rank++) {
        for (int i = 0; i < entry_count && tab_count < limit; i++) {
            OPDSEntry *e = &current_entries[i];
            if (!e->nav_url[0] || CategoryRank(e) != rank) continue;
            if (rank == 0) has_newest = 1;

            snprintf(tabs[tab_count].label, sizeof(tabs[0].label), "%.60s", e->title);
            strcpy(tabs[tab_count].url, e->nav_url);
            tab_count++;
        }
    }
    if (total > limit) {
        strcpy(tabs[tab_count].label, "More");
        strcpy(tabs[tab_count].url, server.url);
        tab_count++;
    }
    return has_newest;
}

static char filter_url[MAX_STR_LEN];

static void EnableUnreadFilter(const char *catalog_url) {
    if (catalog_url != filter_url) snprintf(filter_url, sizeof(filter_url), "%s", catalog_url);
    server.unread_only = (LoadReadBooks(filter_url) == 0);
    if (!server.unread_only) {
        Message(ICON_INFORMATION, "No reading status", "Calibre did not return the reading status. Please check the column name in the settings.", 4000);
    }
}

// Loads the current list again from its first page
static void ReloadFromStart() {
    char url[MAX_STR_LEN];
    strcpy(url, page_stack_ptr > 0 ? page_stack[0] : last_loaded_url);
    url[strcspn(url, "#")] = '\0';
    page_stack_ptr = 0; current_global_offset = 0; return_to_last_page = 0; jump_target_page = -1;
    LoadCatalog(url);
}

static void SetUnreadOnly(int on) {
    if (on == server.unread_only) return;
    if (on && EnsureNetwork() != 0) { Repaint(); return; }
    if (on) EnableUnreadFilter(filter_url);
    else server.unread_only = 0;
    if (on != server.unread_only) { Repaint(); return; }
    SaveSettings();
    ReloadFromStart();
}

static SortOrder ShownOrder() {
    if (GetListKind(last_loaded_url) == LIST_CATEGORIES) return categories_reversed ? SORT_ZA : SORT_AZ;
    return book_order != SORT_NATURAL ? book_order : GetNaturalOrder(last_loaded_url);
}

// First tap: sort by this. Next tap: reverse
static void TapSortButton(int by_date) {
    SortOrder now = ShownOrder(), next;
    if (by_date) next = (now == SORT_NEWEST) ? SORT_OLDEST : SORT_NEWEST;
    else next = (now == SORT_AZ) ? SORT_ZA : SORT_AZ;

    if (GetListKind(last_loaded_url) == LIST_CATEGORIES) categories_reversed = (next == SORT_ZA);
    else book_order = (next == GetNaturalOrder(last_loaded_url)) ? SORT_NATURAL : next;
    ReloadFromStart();
}

// Reads the server's start page and opens the newest books
void OpenCatalogRoot() {
    strncpy(current_host, server.url, MAX_STR_LEN - 1);
    nav_stack_ptr = 0; page_stack_ptr = 0; current_global_offset = 0; current_page = 0;
    return_to_last_page = 0; jump_target_page = -1;
    tab_count = 0; active_tab = start_tab = -1;
    book_order = SORT_NATURAL; categories_reversed = 0;
    can_filter = 0;
    root_search_url[0] = '\0';

    if (FetchEntries(server.url) != 0) { Repaint(); return; }
    LoadDeviceBooks();

    // Book lists do not always repeat the search address
    strcpy(root_search_url, current_search_url);
    root_is_opensearch = is_opensearch_url;

    for (int i = 0; i < entry_count && !can_filter; i++) {
        if (!strstr(current_entries[i].nav_url, "/opds/navcatalog/")) continue;
        can_filter = 1;
        if (server.unread_only) EnableUnreadFilter(current_entries[i].nav_url);
        else snprintf(filter_url, sizeof(filter_url), "%s", current_entries[i].nav_url);
    }

    if (BuildTabs()) { start_tab = 0; OpenTab(0); return; }
    if (tab_count > 0 && strcmp(tabs[tab_count - 1].url, server.url) == 0) active_tab = start_tab = tab_count - 1;
    ShowEntries();
}

static void DrawTabBar() {
    if (tab_count == 0) return;
    int y = sys_height / 14, h = TabBarHeight(), size = sys_width / 42;
    if (size < 18) size = 18;
    for (int i = 0; i < tab_count; i++) {
        int x = sys_width * i / tab_count, w = sys_width * (i + 1) / tab_count - x;
        int active = (i == active_tab);
        FillArea(x, y, w, h, active ? 0xFFFFFF : 0xDDDDDD);
        DrawRect(x, y, w, h, 0x000000);
        if (active) FillArea(x, y + h - 8, w, 8, 0x000000);
        SetTextFont(size, 0x000000);
        DrawTextRect(x + 6, y + (h - size * 5 / 4) / 2, w - 12, size * 5 / 4, tabs[i].label, ALIGN_CENTER | DOTS);
    }
}

void URLEncode(const char *src, char *dest) {
    const char *hex = "0123456789ABCDEF";
    while (*src) {
        if ((*src >= 'a' && *src <= 'z') || (*src >= 'A' && *src <= 'Z') || 
            (*src >= '0' && *src <= '9') || *src == '-' || *src == '_' || *src == '.') {
            *dest++ = *src;
        } else if (*src == ' ') { 
            *dest++ = '%'; *dest++ = '2'; *dest++ = '0'; 
        } else {
            *dest++ = '%'; *dest++ = hex[(*src >> 4) & 15]; *dest++ = hex[*src & 15];
        }
        src++;
    }
    *dest = '\0';
}

static char search_input_buffer[256] = {0};

void PerformSearch(char *text) {
    if (!text || strlen(text) == 0) { Repaint(); return; }

    if (strlen(current_search_url) == 0) {
        strcpy(current_search_url, root_search_url);
        is_opensearch_url = root_is_opensearch;
    }
    if (strlen(current_search_url) == 0) {
        Message(ICON_ERROR, "Not Supported", "This OPDS server does not provide a search link.", 2000);
        Repaint(); return;
    }

    if (is_opensearch_url) {
        struct MemoryStruct osd_chunk;
        if (FetchFeed(current_search_url, server.user, server.pass, &osd_chunk) == 0) {
            char new_template[MAX_STR_LEN] = {0};
            if (ParseOpenSearch(osd_chunk.memory, current_search_url, new_template) == 0) {
                strncpy(current_search_url, new_template, MAX_STR_LEN - 1);
                current_search_url[MAX_STR_LEN - 1] = '\0';
                is_opensearch_url = 0; 
            }
            free(osd_chunk.memory);
        }
    }

    char encoded_query[512] = {0};
    URLEncode(text, encoded_query);
    char final_url[MAX_STR_LEN * 2] = {0};

    char *template_ptr = strstr(current_search_url, "{searchTerms}");
    if (template_ptr) {
        int prefix_len = template_ptr - current_search_url;
        strncpy(final_url, current_search_url, prefix_len);
        final_url[prefix_len] = '\0';
        strcat(final_url, encoded_query);
        strcat(final_url, template_ptr + 13); 
    } else {
        snprintf(final_url, sizeof(final_url), "%s%squery=%s", 
                 current_search_url, strstr(current_search_url, "?") ? "&" : "?", encoded_query);
    }

    if (strncmp(final_url, "http://", 7) != 0 && strncmp(final_url, "https://", 8) != 0) {
        char absolute_url[MAX_STR_LEN * 2] = {0};
        char base_domain[256] = {0};
        
        const char *proto_end = strstr(server.url, "://");
        if (proto_end) {
            const char *path_start = strchr(proto_end + 3, '/');
            if (path_start) {
                strncpy(base_domain, server.url, path_start - server.url);
            } else {
                strcpy(base_domain, server.url);
            }
        } else {
            strcpy(base_domain, server.url);
        }
        
        if (final_url[0] == '/') {
            snprintf(absolute_url, sizeof(absolute_url), "%s%s", base_domain, final_url);
        } else {
            snprintf(absolute_url, sizeof(absolute_url), "%s/%s", base_domain, final_url);
        }
        strcpy(final_url, absolute_url);
    }

    char title[300];
    snprintf(title, sizeof(title), "Search: %s", text);
    PushNavigation(title);
    page_stack_ptr = 0;
    current_global_offset = 0;
    return_to_last_page = 0;

    LoadCatalog(final_url);
}

// --- Settings ---
static void SettingsLayout(int *gap, int *row_h, int *box_x, int *box_w, int *y) {
    *gap = sys_height / 40; *row_h = sys_height / 12;
    *box_x = sys_width / 4; *box_w = sys_width - *box_x - (sys_width / 10);
    *y = sys_height / 10;
}

void OpenSettings() {
    temp_server = server;
    if (temp_server.url[0] == '\0') strcpy(temp_server.url, "http://");
    current_state = STATE_SETTINGS;
    Repaint();
}

void DrawSettings() {
    int gap, row_h, box_x, box_w, y;
    SettingsLayout(&gap, &row_h, &box_x, &box_w, &y);
    SetTextFont(48, 0x000000); 
    DrawTextRect(0, gap, sys_width, 60, "Calibre Server", ALIGN_CENTER);

    const char *labels[] = {"URL:", "User:", "Password:", "Read status:", "Covers:", "Rows:"};
    char *vals[] = {temp_server.url, temp_server.user, temp_server.pass, temp_server.status_column};
    
    for (int i = 0; i < 6; i++) {
        int text_y = y + (row_h / 2) - 20;
        SetTextFont(36, 0x000000); 
        DrawTextRect(20, text_y, box_x - 30, 40, labels[i], ALIGN_LEFT); 
        if (i < 4) {
            char masked[MAX_STR_LEN] = {0};
            if (i == 2) memset(masked, '*', strlen(vals[i]));
            DrawRect(box_x, y, box_w, row_h, 0x000000);
            DrawTextRect(box_x + 15, text_y, box_w - 30, 40, i == 2 ? masked : vals[i], ALIGN_LEFT | DOTS);
        } else if (i == 4) {
            DrawRect(box_x, text_y, 40, 40, 0x000000);
            if (temp_server.fetch_thumbs) FillArea(box_x + 5, text_y + 5, 30, 30, 0x000000); 
        } else {
            char r_buf[16]; snprintf(r_buf, sizeof(r_buf), "%d", temp_server.catalog_rows);
            DrawRect(box_x, y, row_h, row_h, 0x000000);
            DrawTextRect(box_x, text_y, row_h, 40, "-", ALIGN_CENTER);
            DrawTextRect(box_x + row_h, text_y, box_w - (row_h * 2), 40, r_buf, ALIGN_CENTER);
            DrawRect(box_x + box_w - row_h, y, row_h, row_h, 0x000000);
            DrawTextRect(box_x + box_w - row_h, text_y, row_h, 40, "+", ALIGN_CENTER);
        }
        y += row_h + gap;
    }
    y += gap; 
    DrawButton(20, y, (sys_width / 2) - 40, row_h, server.url[0] ? "Cancel" : "Exit", 0);
    DrawButton(sys_width / 2 + 20, y, (sys_width / 2) - 40, row_h, "Save", 1);
}

static void CancelSettings() {
    if (server.url[0] == '\0') { CloseApp(); return; }
    current_state = STATE_BROWSING;
    Repaint();
}

static void ApplySettings() {
    const char *rest = strstr(temp_server.url, "://");
    if (temp_server.url[0] == '\0' || (rest && rest[3] == '\0')) {
        Message(ICON_INFORMATION, "URL missing", "Please enter the OPDS address of your Calibre server.", 3000);
        Repaint();
        return;
    }
    if (!rest) {
        char with_scheme[MAX_STR_LEN + 8];
        snprintf(with_scheme, sizeof(with_scheme), "http://%s", temp_server.url);
        strncpy(temp_server.url, with_scheme, MAX_STR_LEN - 1);
    }
    server = temp_server;
    SaveSettings();
    OpenCatalogRoot();
}

void HandleSettingsTouch(int x, int y) {
    int gap, row_h, box_x, box_w, ly;
    SettingsLayout(&gap, &row_h, &box_x, &box_w, &ly);

    const char *titles[] = {"URL", "User", "Password", "Calibre column with reading status"};
    char *vals[] = {temp_server.url, temp_server.user, temp_server.pass, temp_server.status_column};
    for (int i = 0; i < 4; i++) {
        if (y >= ly && y <= ly + row_h) {
            FlashArea(box_x, ly, box_w, row_h);
            OpenKeyboard(titles[i], vals[i], i == 3 ? (int)sizeof(temp_server.status_column) - 1 : MAX_STR_LEN - 1, 0, KbdCallback);
            return;
        }
        ly += row_h + gap;
    }

    if (y >= ly && y <= ly + row_h) { temp_server.fetch_thumbs = !temp_server.fetch_thumbs; Repaint(); return; }
    ly += row_h + gap;

    if (y >= ly && y <= ly + row_h) {
        if (x >= box_x && x <= box_x + row_h && temp_server.catalog_rows > 4) { temp_server.catalog_rows--; Repaint(); }
        else if (x >= box_x + box_w - row_h && x <= box_x + box_w && temp_server.catalog_rows < 10) { temp_server.catalog_rows++; Repaint(); }
        return;
    }
    ly += row_h + (gap * 2);

    if (y >= ly && y <= ly + row_h) {
        if (x < sys_width / 2) {
            FlashArea(20, ly, (sys_width / 2) - 40, row_h);
            CancelSettings();
        } else {
            FlashArea(sys_width / 2 + 20, ly, (sys_width / 2) - 40, row_h);
            ApplySettings();
        }
    }
}

// --- Catalog Header ---
// [Exit|Back]  title  [Search] [Settings|Home], or with Calibre's own server:
// [Exit|Back] [A-Z|New] [All|Unread] [Search] [Settings|Home]
// The first option of each pair is shown at the top level of the catalog.
typedef struct { int btn_w, btn_h, btn_y, left_x, search_x, right_x, title_x, title_w, filter_x, filter_w, sort_x; } HeaderLayout;

static HeaderLayout GetHeaderLayout() {
    HeaderLayout l;
    int hh = sys_height / 14;
    l.btn_w = sys_width / 7; l.btn_h = hh * 2 / 3; l.btn_y = hh / 6;
    l.left_x = 10;
    l.right_x = sys_width - l.btn_w - 10;
    l.search_x = l.right_x - l.btn_w - 10;
    l.title_x = l.left_x + l.btn_w + 20;
    l.filter_w = can_filter ? sys_width * 2 / 9 : 0;
    l.filter_x = l.search_x - l.filter_w - 10;
    l.title_w = l.filter_x - l.title_x - 10;
    l.sort_x = l.filter_x - l.filter_w - 20;
    return l;
}

static void DrawHeaderCell(int x, int w, const HeaderLayout *l, const char *text, int color) {
    int size = sys_width / 42;
    if (size < 18) size = 18;
    FillArea(x, l->btn_y, w, l->btn_h, color);
    DrawRect(x, l->btn_y, w, l->btn_h, 0x000000);
    SetTextFont(size, 0x000000);
    DrawTextRect(x, l->btn_y + (l->btn_h - size * 5 / 4) / 2, w, size * 5 / 4, text, ALIGN_CENTER);
}

static void DrawHeaderButton(int x, const HeaderLayout *l, const char *text) {
    DrawHeaderCell(x, l->btn_w, l, text, 0xDDDDDD);
}

// Half of a switch. The active one is white and underlined, like the category tabs
static void DrawSwitchHalf(const HeaderLayout *l, int x, const char *text, int active) {
    int half = l->filter_w / 2;
    DrawHeaderCell(x, half, l, text, active ? 0xFFFFFF : 0xDDDDDD);
    // White all around the line, otherwise it blends into the black header
    if (active) FillArea(x + 14, l->btn_y + l->btn_h - 18, half - 28, 8, 0x000000);
}

static void DrawUnreadSwitch(const HeaderLayout *l) {
    if (!can_filter) return;
    DrawSwitchHalf(l, l->filter_x, "All", !server.unread_only);
    DrawSwitchHalf(l, l->filter_x + l->filter_w / 2, "Unread", server.unread_only);
}

// Shows the current order: A-Z / Z-A, New / Old
static void DrawSortSwitch(const HeaderLayout *l, ListKind kind) {
    SortOrder order = ShownOrder();
    DrawSwitchHalf(l, l->sort_x, order == SORT_ZA ? "Z-A" : "A-Z", order == SORT_AZ || order == SORT_ZA);
    if (kind == LIST_BOOKS) {
        DrawSwitchHalf(l, l->sort_x + l->filter_w / 2, order == SORT_OLDEST ? "Old" : "New", order == SORT_NEWEST || order == SORT_OLDEST);
    }
}

void DrawBrowsingView() {
    int is_dark = IsDarkMode();
    int top_bg = is_dark ? 0xDDDDDD : 0x000000;
    int top_fg = is_dark ? 0x000000 : 0xFFFFFF;

    int entries_per_page = GetCatalogRows();
    int hh = sys_height / 14, row_h = sys_height / 13, gap = sys_height / 60;
    int footer_y = sys_height - row_h - 10; 

    FillArea(0, 0, sys_width, hh, top_bg);
    
    HeaderLayout l = GetHeaderLayout();
    int at_root = (nav_stack_ptr == 0);
    ListKind kind = can_filter ? GetListKind(last_loaded_url) : LIST_OTHER;
    SetTextFont(36, top_fg); 
    if (kind != LIST_OTHER) DrawSortSwitch(&l, kind);
    else DrawTextRect(l.title_x, (hh / 2) - 22, l.title_w, 44, current_feed_title[0] ? current_feed_title : "Calibre", ALIGN_CENTER | DOTS);

    DrawHeaderButton(l.left_x, &l, at_root ? "Exit" : "Back");
    DrawUnreadSwitch(&l);
    DrawHeaderButton(l.search_x, &l, "Search");
    DrawHeaderButton(l.right_x, &l, at_root ? "Settings" : "Home");
    DrawTabBar();

    int list_start_y = hh + TabBarHeight() + gap;
    int list_avail_h = (footer_y - 55) - list_start_y;
    int dynamic_row_h = list_avail_h / entries_per_page;
    int y = list_start_y; 
    
    if (load_state == 1) {
        SetTextFont(36, 0x000000);
        DrawTextRect(0, sys_height / 3, sys_width, 60, "Connecting...", ALIGN_CENTER); 
    } else if (load_state == -1) {
        SetTextFont(36, 0x000000);
        DrawTextRect(40, sys_height / 3, sys_width - 80, 120, "Could not load the catalog. Please check Wi-Fi, the server and your settings.", ALIGN_CENTER); 
        DrawButton(sys_width / 4, sys_height / 2, sys_width / 2, row_h, "Try Again", 1);
    } else if (entry_count == 0) { 
        SetTextFont(36, 0x000000);
        DrawTextRect(0, sys_height / 3, sys_width, 60, "No items found.", ALIGN_CENTER); 
    } else {
        int start = current_page * entries_per_page, end = start + entries_per_page;
        if (end > entry_count) end = entry_count;
        
        // Calculate font sizes using a dampened scale so they don't blow up at low rows
        float scale = (float)dynamic_row_h / (float)row_h;
        float font_scale = 1.0f + ((scale - 1.0f) * 0.4f);
        
        int title_font_size = (int)(36 * font_scale);
        if (title_font_size > 44) title_font_size = 44; // Cap the maximum font size
        
        int author_font_size = (int)(24 * font_scale);
        if (author_font_size > 32) author_font_size = 32; // Cap the maximum font size

        int icon_h = dynamic_row_h - 10, book_w = (int)(icon_h / 1.4); 
        int book_list = IsBookList();
        int text_x = book_list ? 20 + icon_h + 15 : 40;

        for (int i = start; i < end; i++) {
            if (y + dynamic_row_h > footer_y - 55) break;
            int icon_y = y + 5;
            int text_w = sys_width - text_x - 20;

            if (current_entries[i].is_book && IsOnDevice(&current_entries[i])) {
                int size = sys_width / 26;
                text_w -= size + 30;
                DrawCheckMark(sys_width - 30 - size, y + (dynamic_row_h - size) / 2, size);
            }

            if (current_entries[i].is_book) {
                int b_x = 20 + ((icon_h - book_w) / 2);
                if (server.fetch_thumbs && list_thumbs[i]) DrawSmartBitmap(b_x, icon_y, book_w, icon_h, list_thumbs[i], STRETCH, 1);
                else if (book_fallback_bmp) DrawSmartBitmap(b_x, icon_y, book_w, icon_h, book_fallback_bmp, STRETCH, 0);
                else { FillArea(b_x, icon_y, book_w, icon_h, 0xDDDDDD); DrawRect(b_x, icon_y, book_w, icon_h, 0x000000); }
            } else if (book_list) { // Dense lists have no icons
                if (folder_icon_bmp) {
                    int folder_w = (icon_h * folder_icon_bmp->width) / folder_icon_bmp->height;
                    int f_x = 20 + ((icon_h - folder_w) / 2); 
                    DrawSmartBitmap(f_x, icon_y, folder_w, icon_h, folder_icon_bmp, STRETCH, 0);
                } else { 
                    FillArea(20, icon_y, icon_h, icon_h, 0x999999); DrawRect(20, icon_y, icon_h, icon_h, 0x000000); 
                }
            }

            if (current_entries[i].is_book) {
                SetTextFont(title_font_size, 0x000000); 
                
                // Allow the title to dynamically wrap up to a maximum height
                int max_title_h = dynamic_row_h - author_font_size - 25; // Reserve room at the bottom for the author
                int actual_title_h = TextRectHeight(text_w, current_entries[i].title, ALIGN_LEFT);
                if (actual_title_h > max_title_h) actual_title_h = max_title_h;
                
                // Draw wrapped title, adding DOTS only if it hits the maximum allowed height
                DrawTextRect(text_x, y + 10, text_w, actual_title_h, current_entries[i].title, ALIGN_LEFT | DOTS);
                
                if (strlen(current_entries[i].author) > 0) { 
                    SetTextFont(author_font_size, 0x555555); 
                    // Pin author right below the title text
                    DrawTextRect(text_x, y + 10 + actual_title_h + 5, text_w, author_font_size + 10, current_entries[i].author, ALIGN_LEFT | DOTS); 
                }
            } else {
                SetTextFont(title_font_size, 0x000000); 
                
                // For folders, use the entire height to allow deep wrapping
                int max_title_h = dynamic_row_h - 20;
                int actual_title_h = TextRectHeight(text_w, current_entries[i].title, ALIGN_LEFT);
                if (actual_title_h > max_title_h) actual_title_h = max_title_h;
                
                // Vertically center the folder text
                int text_y = y + (dynamic_row_h - actual_title_h) / 2;
                DrawTextRect(text_x, text_y, text_w, actual_title_h, current_entries[i].title, ALIGN_LEFT | DOTS);
            }

            DrawLine(20, y + dynamic_row_h, sys_width - 20, y + dynamic_row_h, 0xAAAAAA);
            y += dynamic_row_h;
        }

        char page_txt[256]; 
        int len = 0;
        if (nav_stack_ptr > 0) len = snprintf(page_txt, sizeof(page_txt), "%s   |   ", nav_titles[nav_stack_ptr - 1]);
        int absolute_page = current_global_offset + current_page + 1;
        int local_max_pages = (entry_count + entries_per_page - 1) / entries_per_page;
        
        if (total_results > 0) {
            int absolute_max_pages = (total_results + entries_per_page - 1) / entries_per_page;
            snprintf(page_txt + len, sizeof(page_txt) - len, "Page %d / %d   |   %d %s", absolute_page, absolute_max_pages, total_results, total_results == 1 ? "book" : "books");
        } else {
            int known_max = current_global_offset + local_max_pages;
            if (strlen(next_page_url) == 0) {
                snprintf(page_txt + len, sizeof(page_txt) - len, "Page %d / %d", absolute_page, known_max);
            } else {
                snprintf(page_txt + len, sizeof(page_txt) - len, "Page %d / %d+", absolute_page, known_max);
            }
        }
        
        SetTextFont(24, 0x555555); 
        DrawTextRect(20, footer_y - 45, sys_width - 40, 30, page_txt, ALIGN_CENTER | DOTS);
        
        if (current_page > 0 || page_stack_ptr > 0) DrawButton(20, footer_y, sys_width/2 - 30, row_h, "<< PREV", 0);
        if (end < entry_count) DrawButton(sys_width/2 + 10, footer_y, sys_width/2 - 30, row_h, "NEXT >>", 0);
        else if (strlen(next_page_url) > 0) DrawButton(sys_width/2 + 10, footer_y, sys_width/2 - 30, row_h, "MORE >>", 0);
    }
}

void HandleHardwareButtons(int key) {
    if (current_state == STATE_BOOK_DETAILS) {
        int scroll_amount = 150, moved = 0;
        if (key == IV_KEY_NEXT || key == 0x207) { summary_scroll_y += scroll_amount; moved = 1; } 
        else if (key == IV_KEY_PREV || key == 0x206) { summary_scroll_y -= scroll_amount; if (summary_scroll_y < 0) summary_scroll_y = 0; moved = 1; }
        
        if (moved) {
            FillArea(view_x, view_y, view_w, view_h, 0xFFFFFF);
            SetTextFont(30, 0x000000); SetClip(view_x, view_y, view_w, view_h);
            DrawTextRect(view_x, view_y - summary_scroll_y, view_w, 2000, current_entries[selected_entry_index].summary, ALIGN_LEFT);
            SetClip(0, 0, sys_width, sys_height); PartialUpdate(view_x, view_y, view_w, view_h);
        }
        return; 
    }

    if (current_state != STATE_BROWSING) return;
    
    int entries_per_page = GetCatalogRows();
    
    if (key == IV_KEY_NEXT || key == 0x207) {
        if ((current_page + 1) * entries_per_page < entry_count) {
            current_page++; JIT_DecodePageThumbnails(); Repaint(); FetchThumbnailsForPage();   
        } else if (strlen(next_page_url) > 0) {
            if (page_stack_ptr < MAX_PAGE_STACK) {
                strncpy(page_stack[page_stack_ptr], last_loaded_url, MAX_STR_LEN - 1);
                page_offset_stack[page_stack_ptr] = current_global_offset;
                page_stack_ptr++;
            }
            current_global_offset += (entry_count + entries_per_page - 1) / entries_per_page;
            LoadCatalog(next_page_url);
        }
    } else if (key == IV_KEY_PREV || key == 0x206) {
        if (current_page > 0) {
            current_page--; JIT_DecodePageThumbnails(); Repaint(); FetchThumbnailsForPage();
        } else if (page_stack_ptr > 0) {
            page_stack_ptr--; 
            return_to_last_page = 1; 
            current_global_offset = page_offset_stack[page_stack_ptr];
            LoadCatalog(page_stack[page_stack_ptr]);
        }
    } else if (key == IV_KEY_MENU) {
        static char page_input_buffer[16] = {0};
        memset(page_input_buffer, 0, sizeof(page_input_buffer));
        OpenKeyboard("Jump to page:", page_input_buffer, 15, 0, JumpToPageCallback);
    }
}

void HandleBrowsingTouch(int x, int y) {
    int entries_per_page = GetCatalogRows();
    int hh = sys_height / 14, row_h = sys_height / 13, gap = sys_height / 60, footer_y = sys_height - row_h - 10;

    if (y <= hh) {
        HeaderLayout l = GetHeaderLayout();
        int at_root = (nav_stack_ptr == 0);

        if (x >= l.search_x && x <= l.search_x + l.btn_w) {
            FlashArea(l.search_x, l.btn_y, l.btn_w, l.btn_h);
            memset(search_input_buffer, 0, sizeof(search_input_buffer));
            OpenKeyboard("Search Catalog:", search_input_buffer, 255, 0, PerformSearch);
        } else if (can_filter && x >= l.filter_x && x < l.filter_x + l.filter_w) {
            int right = (x >= l.filter_x + l.filter_w / 2);
            if (right != server.unread_only) {
                FlashArea(l.filter_x + right * (l.filter_w / 2), l.btn_y, l.filter_w / 2, l.btn_h);
                SetUnreadOnly(right);
            }
        } else if (can_filter && x >= l.sort_x && x < l.sort_x + l.filter_w) {
            ListKind kind = GetListKind(last_loaded_url);
            int right = (x >= l.sort_x + l.filter_w / 2);
            if (kind == LIST_BOOKS || (kind == LIST_CATEGORIES && !right)) {
                FlashArea(l.sort_x + right * (l.filter_w / 2), l.btn_y, l.filter_w / 2, l.btn_h);
                TapSortButton(right);
            }
        } else if (x >= l.right_x) { 
            FlashArea(l.right_x, l.btn_y, l.btn_w, l.btn_h);
            if (at_root) OpenSettings();
            else if (start_tab >= 0) OpenTab(start_tab);
            else OpenCatalogRoot();
        } else if (x <= l.left_x + l.btn_w) { 
            FlashArea(l.left_x, l.btn_y, l.btn_w, l.btn_h);
            GoBackInHierarchy(); 
        }
        return;
    }

    if (y <= hh + TabBarHeight()) {
        int i = x * tab_count / sys_width;
        if (i >= 0 && i < tab_count) {
            FlashArea(sys_width * i / tab_count, hh, sys_width / tab_count, TabBarHeight());
            OpenTab(i);
        }
        return;
    }

    if (load_state != 0) {
        if (load_state == -1 && y >= sys_height / 2 && y <= sys_height / 2 + row_h) {
            FlashArea(sys_width / 4, sys_height / 2, sys_width / 2, row_h);
            if (strcmp(last_loaded_url, server.url) == 0 && tab_count == 0) OpenCatalogRoot();
            else LoadCatalog(last_loaded_url);
        }
        return;
    }
    
    if (y >= footer_y) {
        if (x < sys_width / 2) { 
            FlashArea(20, footer_y, sys_width/2 - 30, row_h);
            if (current_page > 0) { 
                current_page--; JIT_DecodePageThumbnails(); Repaint(); FetchThumbnailsForPage(); 
            } else if (page_stack_ptr > 0) { 
                page_stack_ptr--; return_to_last_page = 1; current_global_offset = page_offset_stack[page_stack_ptr]; LoadCatalog(page_stack[page_stack_ptr]); 
            }
        } else if (x >= sys_width / 2) {
            FlashArea(sys_width/2 + 10, footer_y, sys_width/2 - 30, row_h);
            if ((current_page + 1) * entries_per_page < entry_count) { 
                current_page++; JIT_DecodePageThumbnails(); Repaint(); FetchThumbnailsForPage(); 
            } else if (strlen(next_page_url) > 0) {
                if (page_stack_ptr < MAX_PAGE_STACK) {
                    strncpy(page_stack[page_stack_ptr], last_loaded_url, MAX_STR_LEN - 1);
                    page_offset_stack[page_stack_ptr] = current_global_offset;
                    page_stack_ptr++;
                }
                current_global_offset += (entry_count + entries_per_page - 1) / entries_per_page;
                LoadCatalog(next_page_url);
            }
        } 
        return;
    }
    
    int list_start_y = hh + TabBarHeight() + gap;
    int list_avail_h = (footer_y - 55) - list_start_y;
    int dynamic_row_h = list_avail_h / entries_per_page;
    int start = current_page * entries_per_page, ly = list_start_y;
    for (int i = start; i < start + entries_per_page && i < entry_count; i++) {
        if (y >= ly && y <= ly + dynamic_row_h) {
            OPDSEntry *e = &current_entries[i];

            // Visual e-ink feedback flash
            FlashArea(0, ly, sys_width, dynamic_row_h);

            if (strlen(e->nav_url) > 0 && e->is_book == 0) {
                PushNavigation(e->title);
                page_stack_ptr = 0; current_global_offset = 0; return_to_last_page = 0; LoadCatalog(e->nav_url);
            } else if (e->is_book) {
                selected_entry_index = i; UnloadGlobalCover();
                if (EnsureNetwork() == 0) {
                    int thumb_w = sys_width / 3, thumb_h = (int)(thumb_w * 1.4); // As in DrawBookDetails
                    // Calibre can scale for us, which is faster than loading the original
                    const char *url = strstr(e->thumb_url, "/get/thumb/") ? e->thumb_url : e->cover_url;
                    current_cover_bmp = LoadCover(url, thumb_w, thumb_h, 0);
                }
                summary_scroll_y = 0; current_state = STATE_BOOK_DETAILS; Repaint();
            } 
            return;
        } 
        ly += dynamic_row_h; if (ly + dynamic_row_h > footer_y - 55) break;
    }
}

void DrawBookDetails() {
    OPDSEntry *e = &current_entries[selected_entry_index];
    int m = sys_width / 20, thumb_w = sys_width / 3, thumb_h = (int)(thumb_w * 1.4);
    
    SetTextFont(48, 0x000000); DrawTextRect(m, m, sys_width - (m * 2), 100, e->title, ALIGN_LEFT);
    SetTextFont(36, 0x555555); DrawTextRect(m, m + 110, sys_width - (m * 2), 50, e->author, ALIGN_LEFT);
    
    int thumb_y = m + 180; FillArea(m, thumb_y, thumb_w, thumb_h, 0xFFFFFF); 
    if (current_cover_bmp) { DrawSmartBitmap(m, thumb_y, thumb_w, thumb_h, current_cover_bmp, STRETCH, 1); } 
    else { FillArea(m, thumb_y, thumb_w, thumb_h, 0xDDDDDD); SetTextFont(24, 0x000000); DrawTextRect(m, thumb_y + (thumb_h / 2) - 20, thumb_w, 40, "[NO COVER]", ALIGN_CENTER); }
    
    SetTextFont(30, 0x000000); 
    view_x = m * 2 + thumb_w; view_y = thumb_y; view_w = sys_width - (m * 3 + thumb_w); view_h = thumb_h;
    SetClip(view_x, view_y, view_w, view_h);
    DrawTextRect(view_x, view_y - summary_scroll_y, view_w, 2000, e->summary, ALIGN_LEFT);
    SetClip(0, 0, sys_width, sys_height);
    
    int on_device = IsOnDevice(e);
    for (int i = 0; i < e->format_count; i++) {
        DownloadRow r = GetDownloadRow(i);
        char b[96]; snprintf(b, sizeof(b), "Download %s", e->formats[i].label);
        DrawButton(r.x, r.y, r.w, r.h, b, 0);
        if (i == 0 && on_device) {
            DrawCheckMark(r.status_x, r.y + 25, 40);
            SetTextFont(36, 0x000000);
            DrawTextRect(r.status_x + 60, r.y + 25, r.status_w - 60, 40, "On this device", ALIGN_LEFT);
        }
    }
    DrawButton(m, sys_height - 110, sys_width - (m * 2), 90, "Back", 1); 
}

static void CloseBookDetails() {
    UnloadGlobalCover(); current_state = STATE_BROWSING; Repaint(); 
}

void HandleBookDetailsTouch(int x, int y) {
    OPDSEntry *e = &current_entries[selected_entry_index];
    int m = sys_width / 20;

    for (int i = 0; i < e->format_count; i++) {
        DownloadRow r = GetDownloadRow(i);
        if (y >= r.y && y <= r.y + r.h && x >= r.x && x <= r.x + r.w) {
            BeginDownloadProgress(&r); // Also the feedback for the tap
            if (EnsureNetwork() != 0) { Repaint(); return; }

            char tmp_fname[MAX_STR_LEN], server_fname[256] = {0}; 
            snprintf(tmp_fname, sizeof(tmp_fname), "dl_%ld.tmp", (long)time(NULL));
            char tmp_path[MAX_STR_LEN]; snprintf(tmp_path, sizeof(tmp_path), "%s%s", BOOKS_DIR, tmp_fname);
            int res = DownloadBook(e->formats[i].url, tmp_path, server_fname, server.user, server.pass);
            if (res == 0) { 
                if (strlen(server_fname) == 0) snprintf(server_fname, sizeof(server_fname), "%.180s.%s", e->title, e->formats[i].label);
                // Replace everything the FAT file system does not accept
                for (size_t j = 0; server_fname[j]; j++) { if (strchr("/\\:*?\"<>|", server_fname[j])) server_fname[j] = '-'; }
                char final_path[MAX_STR_LEN]; snprintf(final_path, sizeof(final_path), "%s%s", BOOKS_DIR, server_fname);
                if (rename(tmp_path, final_path) == 0) {
                    AddBookToLibrary(final_path);
                    RememberDownload(e->formats[i].url, final_path);
                    GrowProgressBar(PROGRESS_STEPS);
                    SetTextFont(36, 0x000000);
                    DrawTextRect(r.status_x, r.y + 6, r.status_w, 42, "Saved to library", ALIGN_LEFT);
                    PartialUpdateBW(r.status_x, r.y, r.status_w, 52);
                    return;
                }
            }
            remove(tmp_path); Message(ICON_ERROR, "Failed", "Download error.", 3000);
            Repaint(); return;
        }
    }
    if (y >= sys_height - 110) { 
        FlashArea(m, sys_height - 110, sys_width - (m * 2), 90);
        CloseBookDetails();
    }
}

void HandleBackKey() {
    switch (current_state) {
        case STATE_SETTINGS:     CancelSettings(); break;
        case STATE_BROWSING:     GoBackInHierarchy(); break;
        case STATE_BOOK_DETAILS: CloseBookDetails(); break;
    }
}
