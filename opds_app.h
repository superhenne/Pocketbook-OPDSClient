#ifndef OPDS_APP_H
#define OPDS_APP_H

#include <inkview.h>
#include <stddef.h> 

// libxml2 headers for OPDS parsing
#include <libxml/parser.h>
#include <libxml/xpath.h>
#include <libxml/xpathInternals.h>

// --- Constants ---
#define MAX_STR_LEN 512
#define MAX_ENTRIES 1500
#define MAX_FORMATS 5

#define APP_ROOT_DIR "/mnt/ext1/applications/OPDSClient/"
#define IMAGES_DIR APP_ROOT_DIR "images/"
#define BOOKS_DIR "/mnt/ext1/Downloads/"

#define CFG_FILE APP_ROOT_DIR "opds_client.cfg"
#define OLD_CFG_BACKUP APP_ROOT_DIR "opds_client_old.cfg" // Multi-server config of v1.0

#define FOLDER_ICON IMAGES_DIR "folder.png"
#define BOOK_ICON IMAGES_DIR "book.png"

#define APP_USER_AGENT "PocketBook-OPDS-Expert/1.0 (PocketBook Era; Linux)"

typedef enum AppState {
    STATE_SETTINGS,
    STATE_BROWSING,
    STATE_BOOK_DETAILS
} AppState;

typedef struct {
    char url[MAX_STR_LEN];
    char user[MAX_STR_LEN];
    char pass[MAX_STR_LEN];
    int fetch_thumbs; 
    int catalog_rows;
    char status_column[64]; // Calibre column with the reading status
    int unread_only;
} OPDSServer;

typedef struct {
    char label[64];
    char url[MAX_STR_LEN];
} BookFormat;

typedef struct {
    char title[MAX_STR_LEN];
    char author[MAX_STR_LEN];
    char summary[1024];
    char cover_url[MAX_STR_LEN];
    char thumb_url[MAX_STR_LEN];
    char nav_url[MAX_STR_LEN];
    BookFormat formats[MAX_FORMATS];
    int format_count;
    int is_book;
} OPDSEntry;

// --- Global Variables (Externs) ---
extern AppState current_state;
extern int selected_entry_index;
extern OPDSServer server;
extern OPDSServer temp_server;
extern OPDSEntry current_entries[MAX_ENTRIES];
extern int entry_count;
extern char current_host[MAX_STR_LEN];
extern int sys_width, sys_height;
extern char current_search_url[MAX_STR_LEN];
extern char next_page_url[MAX_STR_LEN];
extern char current_feed_title[MAX_STR_LEN];
extern int total_results;

// --- Function Prototypes ---
struct MemoryStruct { char *memory; size_t size; };
int FetchFeed(const char *url, const char *user, const char *pass, struct MemoryStruct *chunk);
int DownloadImage(const char *url, const char *filepath, const char *user, const char *pass);
int DownloadBook(const char *url, const char *tmp_path, char *out_filename, const char *user, const char *pass);

int ParseOPDSFeed(const char *xml_data, const char *base_url);

void DrawSettings();
void HandleSettingsTouch(int x, int y);
void OpenSettings();
void DrawBrowsingView();
void HandleBrowsingTouch(int x, int y);
void DrawBookDetails();
void HandleBookDetailsTouch(int x, int y);
void HandleHardwareButtons(int key);
void LoadCatalog(const char *url);
void Repaint();
void OpenCatalogRoot();
void HandleBackKey();
void SaveSettings();
void LoadSettings();

// library.c
void AddBookToLibrary(const char *path);
int HandleScanArgument(int argc, char *argv[]);

// ondevice.c
void LoadDeviceBooks();
void RememberDownload(const char *url, const char *path);
int IsOnDevice(const OPDSEntry *e);

// calibre.c
typedef enum { LIST_OTHER, LIST_BOOKS, LIST_CATEGORIES } ListKind;
typedef enum { SORT_NATURAL, SORT_AZ, SORT_ZA, SORT_NEWEST, SORT_OLDEST } SortOrder;
ListKind GetListKind(const char *url);
SortOrder GetNaturalOrder(const char *url);
int GetSortedFeed(const char *url, SortOrder order, int offset, int count, char *feed_url, size_t size);
void ApplySortedOrder(int offset);
int LoadReadBooks(const char *url);
int IsReadBook(const OPDSEntry *e);

void URLEncode(const char *src, char *dest);

#endif
