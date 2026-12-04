/*
 * M5Paper E-Reader v2
 *
 * Features:
 *   - PSRAM page cache with background prefetch (3 pages ahead, 2 behind)
 *   - Fast page turns (pages written straight to the IT8951, GLR16 update)
 *     with a full refresh every 5 turns
 *   - Two-tier sleep: light sleep once background work is done, shutdown at 10min
 *   - Instant offline restore via LittleFS page cache + NVS metadata
 *   - Cover thumbnails in library view
 *   - Loading indicator on page cache misses
 *   - Reading progress sync to the book server
 *   - Specific error messages, retry backoff with sleep between retries
 *
 * Libraries: M5Unified (>= 0.2.5), M5GFX (0.2.19; see it8951), ArduinoJson (>= 7)
 * Board:     M5Paper, PSRAM: Enabled, Partition Scheme: Default (16MB)
 *            (see README for full board settings)
 */

#include <M5Unified.h>
#include <M5GFX.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <esp_sleep.h>
#include <esp_wifi.h>
#include <driver/gpio.h>
#include <esp_efuse.h>
#include <esp_efuse_table.h>   // debugBattery: ADC calibration fuse
#include <Preferences.h>
#include <LittleFS.h>
#include <algorithm>
#include <miniz.h>          // ESP32 ROM inflate (tinfl)
#include <esp_netif_net_stack.h>
#include <lwip/dhcp.h>
#include <lgfx/v1/panel/Panel_IT8951.hpp>   // see it8951 (direct page writes)

// ═══════════════════════════════════════════════════════════
//  CONFIG
// ═══════════════════════════════════════════════════════════

#include "config.h"
#include "battery.h"
const char* WIFI_SSID   = CFG_WIFI_SSID;
const char* WIFI_PASS   = CFG_WIFI_PASS;
const char* SERVER_HOST = CFG_SERVER_HOST;
const int   SERVER_PORT = CFG_SERVER_PORT;

#define SCREEN_W    540
#define SCREEN_H    960

#define ZONE_PREV   (SCREEN_W / 3)       // left third
#define ZONE_NEXT   (SCREEN_W * 2 / 3)   // right third
#define ZONE_LIB_H  160                  // top of the middle third: back to the library

#define DEBOUNCE_MS     200
#define SYNC_DELAY_MS   1000    // sync progress after this long without input
#define SLEEP_SETTLE_MS 1000    // light sleep no sooner than this after input...
#define IDLE_SLEEP_MS   10000   // ...once background work is done, or after this anyway
#define READING_SLEEP_MAX_MS 30000   // (reading: page downloads/sync stuck this long)
#define SHUTDOWN_MS     600000  // shutdown after 10 min idle
#define PREFETCH_AHEAD  3       // cache N pages forward
#define PREFETCH_BEHIND 2       // cache N pages backward
#define CACHE_SLOTS     8       // total PSRAM cache slots
#define FULL_REFRESH_EVERY 5    // page turns between full (quality) e-ink refreshes

#define BATT_SHOW_PCT   50      // show the battery level on pages at or below this
#define BATT_HIDE_PCT   55      // ...until it's back above this (charging)

// Library: 3×3 cover grid
#define HDR_H           64      // header height (title + sort pill)
#define FTR_Y           902     // footer (pager) top
#define GRID_COLS       3
#define GRID_PER_PAGE   9
#define GRID_X0         22
#define GRID_Y0         76
#define CELL_W          152     // cover box width (also requested from the server)
#define CELL_GAP_X      19
#define COVER_H         212     // cover box height; covers fit inside, bottom-aligned
#define BAR_GAP         3       // cover -> progress bar
#define BAR_H           4
#define TITLE_GAP       5       // progress bar -> title
#define TITLE_LINE_H    20
#define CELL_H          (COVER_H + BAR_GAP + BAR_H + TITLE_GAP + 2 * TITLE_LINE_H + 3)
#define CELL_GAP_Y      8
#define GRAY_LIGHT      0xC8C8C8u   // 200 = one solid panel level (no dither)
#define PILL_MAX_TEXT_W 260

// Library: sort/filter dropdown
#define MENU_W          380
#define MENU_X          (SCREEN_W - 16 - MENU_W)
#define MENU_Y          58
#define MENU_ITEMS_Y    (MENU_Y + 40)
#define MENU_ITEM_H     52
#define MENU_SEG_Y      (MENU_ITEMS_Y + 6 * MENU_ITEM_H + 40)
#define MENU_SEG_H      44
#define MENU_H          (MENU_SEG_Y + MENU_SEG_H + 16 - MENU_Y)

// Library: storage
#define LIB_FILE        "/lib.json"
#define LIB_TMP_FILE    "/lib.tmp"
#define COVER_DIR       "/covers212"     // name carries COVER_H: a new size re-downloads
#define COVER_RAM_MAX   45              // covers kept in PSRAM (~5 screens)
#define COVER_WANT_MAX  18              // covers queued for download (2 screens)
#define COVER_BATCH_MAX_MS 1500         // show the covers we have if the rest are slow
#define FS_MIN_FREE     (256 * 1024)    // stop caching covers below this much free flash
#define LIB_REFRESH_MS  (5UL * 60 * 1000)

// Fonts
#define F_TITLE         (&fonts::FreeSansBold18pt7b)
#define F_LABEL         (&fonts::FreeSansBold12pt7b)
#define F_BODY          (&fonts::FreeSans12pt7b)
#define F_SMALLB        (&fonts::FreeSansBold9pt7b)
#define F_SMALL         (&fonts::FreeSans9pt7b)

// Touch interrupt pin (GT911 INT on M5Paper)
#define TOUCH_INT_PIN   36
// Button GPIOs
#define BTN_A_PIN       37
#define BTN_B_PIN       38
#define BTN_C_PIN       39

// ═══════════════════════════════════════════════════════════
//  PAGE CACHE (in PSRAM)
// ═══════════════════════════════════════════════════════════

struct CachedPage {
    int      pageNum;    // -1 = empty
    uint8_t* data;       // PSRAM buffer
    int      dataLen;
    int      pins;       // >0 = in use by a reader, must not be freed
    bool     doomed;     // cleared while pinned; freed on last release
};

CachedPage pageCache[CACHE_SLOTS];
SemaphoreHandle_t cacheMutex;
uint32_t cacheGen = 0;                 // bumped by cacheClear(); guarded by cacheMutex
SemaphoreHandle_t prefetchPassMutex;   // held by the worker for each unit of work
TaskHandle_t prefetchTask = NULL;
volatile int prefetchCenter = -1;
volatile bool prefetchRunning = false;
volatile bool workerBusy = false;      // the worker is in a pass (downloading, syncing)
volatile bool prefetchDone = true;     // all pages cached for current center
volatile bool progressSynced = true;   // current page synced to server
volatile bool syncNeeded = false;      // signal prefetch worker to sync
volatile int  syncPage   = -1;         // page number to sync

// Server sync after offline restore
volatile bool serverCheckNeeded = false;
volatile int  lastSyncedPage = -1;     // last page the server confirmed for the open book
bool trustServerPage = false;          // drift check may move us to the server's page

// Serializes all WiFi + HTTP use between the main loop and the prefetch
// worker (recursive: httpGetToPsram -> connectWiFi nest).
SemaphoreHandle_t netMutex;

// ═══════════════════════════════════════════════════════════
//  SHARED TYPES
// ═══════════════════════════════════════════════════════════

// Reading position saved in NVS at shutdown (see getRestoreData)
struct RestoreData {
    char bookId[40];
    char bookTitle[128];
    int  curPage;
    int  totalPages;
    bool synced;     // server confirmed curPage before shutdown
    bool valid;
};

// Book metadata from GET /api/books/{id}
struct BookMeta {
    char title[128];
    int  currentPage;   // -1 if the server didn't report one
    int  totalPages;
    bool isPdf;         // image-heavy: always use the quality refresh
};

// Drift-check result handed from the prefetch worker to the main loop
struct DriftResult {
    BookMeta meta;
    uint32_t gen;       // cache generation the check was made under
};
QueueHandle_t driftQueue;   // length 1, written with xQueueOverwrite

// Reason a network operation failed, for showing on screen
struct NetErr {
    char msg[128] = "";
    int  code = 0;      // HTTP status, or -1 for WiFi/connection failure
};

// One book in the library (array lives in PSRAM, any size)
struct Book {
    char     id[40];
    char     title[128];
    char     author[64];
    int      page;          // current page (0-based)
    int      total;         // total pages, 0 = unknown (never opened)
    bool     finished;
    uint32_t lastRead;      // unix seconds, 0 = never
    uint32_t added;         // unix seconds
    int      published;     // original publication year, 0 = unknown
    uint8_t* cover;         // cover JPEG in PSRAM (nullptr = not loaded)
    int      coverLen;
    uint32_t coverUsed;     // LRU tick
    bool     coverFailed;   // server has no cover / download failed
    bool     coverUnsaved;  // downloaded but not written to flash yet
    LGFX_Sprite* coverPix;  // cover decoded to greyscale, ready to draw
};

enum SortKey    { SORT_RECENT, SORT_ADDED, SORT_TITLE, SORT_AUTHOR, SORT_PUBLISHED, SORT_PROGRESS, SORT_COUNT };
enum FilterMode { FILTER_ALL, FILTER_READING, FILTER_UNREAD, FILTER_DONE, FILTER_COUNT };

// Worker -> main loop messages
struct LibListMsg { uint8_t* body; int len; NetErr err; };   // body nullptr = failed
struct CoverMsg   { char id[40]; uint8_t* data; int len; };  // data nullptr = no cover

void initCache() {
    cacheMutex = xSemaphoreCreateMutex();
    prefetchPassMutex = xSemaphoreCreateMutex();
    netMutex = xSemaphoreCreateRecursiveMutex();
    driftQueue = xQueueCreate(1, sizeof(DriftResult));
    for (int i = 0; i < CACHE_SLOTS; i++) {
        pageCache[i].pageNum = -1;
        pageCache[i].data = nullptr;
        pageCache[i].dataLen = 0;
        pageCache[i].pins = 0;
        pageCache[i].doomed = false;
    }
}

// Free a slot's buffer and mark it empty. Caller holds cacheMutex.
static void cacheSlotFree(int i) {
    free(pageCache[i].data);
    pageCache[i].data = nullptr;
    pageCache[i].dataLen = 0;
    pageCache[i].pageNum = -1;
    pageCache[i].pins = 0;
    pageCache[i].doomed = false;
}

// Find a cached page, returns slot index or -1. Caller holds cacheMutex.
int cacheFind(int pageNum) {
    for (int i = 0; i < CACHE_SLOTS; i++) {
        if (pageCache[i].data != nullptr && !pageCache[i].doomed
            && pageCache[i].pageNum == pageNum)
            return i;
    }
    return -1;
}

// Free a slot for a new page: an empty one, else the unpinned page
// furthest from `center`. Returns -1 if every slot is pinned.
// Caller holds cacheMutex.
int cacheEvictFurthest(int center) {
    for (int i = 0; i < CACHE_SLOTS; i++) {
        if (pageCache[i].data == nullptr) return i;  // empty slot
    }
    int worst = -1, worstDist = -1;
    for (int i = 0; i < CACHE_SLOTS; i++) {
        if (pageCache[i].pins > 0) continue;          // in use, can't free
        int dist = abs(pageCache[i].pageNum - center);
        if (dist > worstDist) {
            worstDist = dist;
            worst = i;
        }
    }
    if (worst >= 0) cacheSlotFree(worst);
    return worst;
}

// Current cache generation. Anything fetched under an older generation
// belongs to a cache state that has since been cleared.
uint32_t cacheGeneration() {
    xSemaphoreTake(cacheMutex, portMAX_DELAY);
    uint32_t g = cacheGen;
    xSemaphoreGive(cacheMutex);
    return g;
}

// Store page data in cache (cache takes ownership of `data`)
void cacheStore(int pageNum, uint8_t* data, int len, int center) {
    cacheStoreIfGen(pageNum, data, len, center, cacheGeneration());
}

// Like cacheStore(), but drop the page if the cache was cleared since
// generation `gen` (e.g. a fetch for a book that's no longer open).
void cacheStoreIfGen(int pageNum, uint8_t* data, int len, int center, uint32_t gen) {
    xSemaphoreTake(cacheMutex, portMAX_DELAY);
    if (gen != cacheGen) {
        xSemaphoreGive(cacheMutex);
        free(data);
        return;
    }
    int slot = cacheFind(pageNum);
    if (slot >= 0) {
        // Already cached
        xSemaphoreGive(cacheMutex);
        free(data);
        return;
    }
    slot = cacheEvictFurthest(center);
    if (slot >= 0) {
        pageCache[slot].pageNum = pageNum;
        pageCache[slot].data = data;
        pageCache[slot].dataLen = len;
        pageCache[slot].pins = 0;
        pageCache[slot].doomed = false;
    } else {
        free(data);
    }
    xSemaphoreGive(cacheMutex);
}

// True if the page is cached (no pointer handed out)
bool cacheHas(int pageNum) {
    xSemaphoreTake(cacheMutex, portMAX_DELAY);
    bool found = cacheFind(pageNum) >= 0;
    xSemaphoreGive(cacheMutex);
    return found;
}

// Borrow a cached page. The buffer stays valid (won't be evicted or
// freed) until cacheRelease(data). Caller must NOT free the pointer.
bool cacheAcquire(int pageNum, uint8_t** outData, int* outLen) {
    xSemaphoreTake(cacheMutex, portMAX_DELAY);
    int slot = cacheFind(pageNum);
    if (slot >= 0) {
        pageCache[slot].pins++;
        *outData = pageCache[slot].data;
        *outLen  = pageCache[slot].dataLen;
        xSemaphoreGive(cacheMutex);
        return true;
    }
    xSemaphoreGive(cacheMutex);
    return false;
}

// Return a buffer borrowed with cacheAcquire()
void cacheRelease(const uint8_t* data) {
    xSemaphoreTake(cacheMutex, portMAX_DELAY);
    for (int i = 0; i < CACHE_SLOTS; i++) {
        if (pageCache[i].data == data && pageCache[i].pins > 0) {
            pageCache[i].pins--;
            if (pageCache[i].pins == 0 && pageCache[i].doomed) cacheSlotFree(i);
            break;
        }
    }
    xSemaphoreGive(cacheMutex);
}

// Drop every page. Pages currently borrowed are freed on release.
void cacheClear() {
    xSemaphoreTake(cacheMutex, portMAX_DELAY);
    cacheGen++;
    for (int i = 0; i < CACHE_SLOTS; i++) {
        if (pageCache[i].data == nullptr) continue;
        if (pageCache[i].pins > 0) pageCache[i].doomed = true;
        else                       cacheSlotFree(i);
    }
    xSemaphoreGive(cacheMutex);
}

// ═══════════════════════════════════════════════════════════
//  APP STATE
// ═══════════════════════════════════════════════════════════

enum State { S_BOOT, S_LIBRARY, S_LOADING, S_READING, S_ERROR };
State state = S_BOOT;

// Library state
Book*      books = nullptr;
int        bookCount = 0;
int*       view = nullptr;          // filtered + sorted indices into books[]
int        viewCount = 0;
int        libPage = 0;             // grid screen shown
bool       menuOpen = false;        // sort/filter dropdown open
int        pillX0 = SCREEN_W;       // left edge of the header pill (hit test)
SortKey    sortKey = SORT_RECENT;   // not persisted: always starts on Recently read
bool       sortDesc = true;
FilterMode filterMode = FILTER_ALL;
bool       libOffline = false;      // last library refresh failed
unsigned long libRefreshedAt = 0;
uint32_t   libHash = 0;             // hash of the last applied /api/books body
uint32_t   libDrawnSig = 0;         // visibleSignature() at the last full draw
uint32_t   coverTick = 0;
char       fsPageBook[40] = "";     // book/page of the image saved on flash
int        fsPage = -1;

// Library work for the background worker
volatile bool libWorkRunning = false;
volatile bool libRefreshWanted = false;
QueueHandle_t libListQueue;
QueueHandle_t coverQueue;
SemaphoreHandle_t coverWantMutex;
char coverWant[COVER_WANT_MAX][40];
int  coverWantCount = 0;
int  coverWantNext = 0;
// Covers drawn into the panel's framebuffer but not refreshed yet; they're
// shown together in one refresh (see flushCovers)
bool coverRefreshPending = false;
unsigned long coverPendingSince = 0;

char  curBookId[40]     = {};
char  curBookTitle[128] = {};
int   curPage    = 0;
int   totalPages = 0;
int   displayedPage = -1;   // page currently on screen (-1 = none, e.g. error screen)
int   waitingPage   = -1;   // page that failed to load and the user still wants
bool  curBookIsPdf  = false;
int   turnsSinceFullRefresh = FULL_REFRESH_EVERY;   // first page is always a full refresh
                                                    // (then every FULL_REFRESH_EVERY-th turn)
NetErr pageErr;             // why the last page load failed (main loop only)

unsigned long lastInput   = 0;
unsigned long lastActivity = 0;
unsigned long errorMillis  = 0;

// NVS helpers for shutdown/restore
// `synced` = the server has confirmed curPage (so it's safe to trust the
// server's page on next boot)
void saveBookToNVS(bool synced) {
    Preferences prefs;
    prefs.begin("reader", false);
    prefs.putString("bookId", curBookId);
    prefs.putBool("wasReading", state == S_READING);
    prefs.putInt("curPage", curPage);
    prefs.putBool("synced", synced);
    prefs.putInt("totalPages", totalPages);
    prefs.putString("bookTitle", curBookTitle);
    prefs.end();
}

RestoreData getRestoreData() {
    RestoreData rd = {};
    rd.valid = false;
    Preferences prefs;
    prefs.begin("reader", true);
    bool wasReading = prefs.getBool("wasReading", false);
    if (wasReading) {
        prefs.getString("bookId", rd.bookId, sizeof(rd.bookId));
        prefs.getString("bookTitle", rd.bookTitle, sizeof(rd.bookTitle));
        rd.curPage = prefs.getInt("curPage", 0);
        rd.totalPages = prefs.getInt("totalPages", 1);
        rd.synced = prefs.getBool("synced", true);   // pre-flag firmware: old behavior
        rd.valid = (rd.bookId[0] != '\0');
    }
    prefs.end();
    return rd;
}

void clearNVSBook() {
    Preferences prefs;
    prefs.begin("reader", false);
    prefs.putBool("wasReading", false);
    prefs.end();
}

// The flash copy of the current page is tagged (in NVS) with the book id
// and page it shows, so a restore can never show a page from elsewhere.
// It holds the page as downloaded (g4 or JPEG); the ".jpg" name and the
// "jpg*" NVS keys predate g4 and are kept so saved pages survive updates.
#define PAGE_FILE     "/page.jpg"
#define PAGE_TMP_FILE "/page.tmp"

void clearPageFS() {
    LittleFS.remove(PAGE_FILE);
    LittleFS.remove(PAGE_TMP_FILE);
    Preferences prefs;
    prefs.begin("reader", false);
    prefs.remove("jpgBook");
    prefs.remove("jpgPage");
    prefs.end();
    fsPageBook[0] = '\0';
    fsPage = -1;
}

// Persist current page image to flash for instant restore. On any failure
// the old file is removed rather than left behind.
void savePageToFS() {
    uint8_t* data = nullptr;
    int len = 0;
    if (!cacheAcquire(curPage, &data, &len)) {
        Serial.println("FS: no cached page to save, clearing old one");
        clearPageFS();
        return;
    }
    // Write to a temp file, then rename, so a half-written file is never used
    File f = LittleFS.open(PAGE_TMP_FILE, "w");
    if (!f) {
        cacheRelease(data);
        Serial.println("FS: failed to open " PAGE_TMP_FILE " for writing");
        clearPageFS();
        return;
    }
    size_t written = f.write(data, len);
    f.close();
    cacheRelease(data);

    if ((int)written != len) {
        Serial.printf("FS: short write (%u of %d bytes)\n", (unsigned)written, len);
        clearPageFS();
        return;
    }
    LittleFS.remove(PAGE_FILE);
    if (!LittleFS.rename(PAGE_TMP_FILE, PAGE_FILE)) {
        Serial.println("FS: rename failed");
        clearPageFS();
        return;
    }

    Preferences prefs;
    prefs.begin("reader", false);
    prefs.putString("jpgBook", curBookId);
    prefs.putInt("jpgPage", curPage);
    prefs.end();
    strlcpy(fsPageBook, curBookId, sizeof(fsPageBook));
    fsPage = curPage;
    Serial.printf("FS: saved page %d (%d bytes)\n", curPage, len);
}

// Load the flash copy of `page` of `bookId` into PSRAM. Returns nullptr if
// there is none, or it's tagged as a different book/page.
// Caller must free the returned pointer.
uint8_t* loadPageFromFS(const char* bookId, int page, int* outLen) {
    char savedBook[40] = {};
    Preferences prefs;
    prefs.begin("reader", true);
    prefs.getString("jpgBook", savedBook, sizeof(savedBook));
    int savedPage = prefs.getInt("jpgPage", -1);
    prefs.end();
    if (strcmp(savedBook, bookId) != 0 || savedPage != page) {
        Serial.printf("FS: cached page is for %s/%d, want %s/%d, ignoring\n",
                      savedBook[0] ? savedBook : "(none)", savedPage, bookId, page);
        return nullptr;
    }

    File f = LittleFS.open(PAGE_FILE, "r");
    if (!f) {
        Serial.println("FS: no cached page file");
        return nullptr;
    }
    int size = f.size();
    if (size <= 0) { f.close(); return nullptr; }
    uint8_t* buf = (uint8_t*)ps_malloc(size);
    if (!buf) { f.close(); return nullptr; }
    int got = f.read(buf, size);
    f.close();
    if (got != size) { free(buf); return nullptr; }
    *outLen = size;
    Serial.printf("FS: loaded page %d (%d bytes)\n", page, size);
    return buf;
}

// ═══════════════════════════════════════════════════════════
//  HELPERS
// ═══════════════════════════════════════════════════════════

String serverBase() {
    return "http://" + String(SERVER_HOST) + ":" + String(SERVER_PORT);
}

// Percent-encode everything except RFC 3986 unreserved characters
String urlEncode(const char* s) {
    static const char hex[] = "0123456789ABCDEF";
    String out;
    for (; *s; s++) {
        uint8_t c = (uint8_t)*s;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += (char)c;
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 0x0F];
        }
    }
    return out;
}

// Base URL for one book's API endpoints
String bookUrl(const char* bookId) {
    return serverBase() + "/api/books/" + urlEncode(bookId);
}

// ArduinoJson allocator that keeps documents in PSRAM
struct SpiRamAllocator : ArduinoJson::Allocator {
    void* allocate(size_t n) override { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }
    void deallocate(void* p) override { heap_caps_free(p); }
    void* reallocate(void* p, size_t n) override {
        return heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM);
    }
};
SpiRamAllocator spiRamAllocator;

bool debounce() {
    if (millis() - lastInput < DEBOUNCE_MS) return false;
    lastInput = millis();
    lastActivity = millis();
    return true;
}

void drawCentered(const char* text, int y) {
    int tw = M5.Display.textWidth(text);
    M5.Display.drawString(text, (SCREEN_W - tw) / 2, y);
}

// Word-wrap text to fit within maxW pixels, up to maxLines lines
// Returns number of lines written
int wordWrap(const char* text, int maxW, int maxLines, char out[][48]) {
    int lines = 0;
    const char* p = text;

    while (*p && lines < maxLines) {
        char line[48] = {};
        int lineLen = 0;
        int lastSpace = -1;

        while (*p && lineLen < 47) {
            line[lineLen] = *p;
            if (*p == ' ') lastSpace = lineLen;
            lineLen++;
            line[lineLen] = '\0';

            if (M5.Display.textWidth(line) > maxW) {
                lineLen--;
                line[lineLen] = '\0';

                if (lines == maxLines - 1) {
                    // Last allowed line — truncate with ..
                    if (lineLen > 2) {
                        line[lineLen - 2] = '.';
                        line[lineLen - 1] = '.';
                    }
                    strlcpy(out[lines], line, 48);
                    return lines + 1;
                }

                // Break at last space if possible
                if (lastSpace > 0) {
                    line[lastSpace] = '\0';
                    p -= lineLen - lastSpace - 1;   // resume after the space
                }
                break;
            }
            p++;
        }

        if (lineLen > 0) {
            strlcpy(out[lines], line, 48);
            lines++;
        }

        // Skip leading spaces on next line
        while (*p == ' ') p++;
    }

    return lines;
}

void showMessage(const char* line1, const char* line2 = nullptr) {
    resetFont();
    M5.Display.setEpdMode(epd_quality);
    M5.Display.fillScreen(TFT_WHITE);
    M5.Display.setTextColor(TFT_BLACK, TFT_WHITE);
    M5.Display.setTextSize(3);
    drawCentered(line1, SCREEN_H / 2 - 50);
    if (line2) {
        M5.Display.setTextSize(2);
        drawCentered(line2, SCREEN_H / 2 + 10);
    }
    M5.Display.display();
}

// Error screen: title, the specific reason (word-wrapped), and a footer hint
void showError(const char* title, const char* detail, const char* footer) {
    resetFont();
    M5.Display.setEpdMode(epd_quality);
    M5.Display.fillScreen(TFT_WHITE);
    M5.Display.setTextColor(TFT_BLACK, TFT_WHITE);
    M5.Display.setTextSize(3);
    drawCentered(title, SCREEN_H / 2 - 90);

    M5.Display.setTextSize(2);
    if (detail && detail[0]) {
        char lines[3][48];
        int n = wordWrap(detail, SCREEN_W - 40, 3, lines);
        for (int i = 0; i < n; i++) drawCentered(lines[i], SCREEN_H / 2 - 30 + i * 24);
    }
    if (footer) {
        M5.Display.setTextColor(TFT_DARKGREY, TFT_WHITE);
        drawCentered(footer, SCREEN_H / 2 + 70);
    }
    M5.Display.display();
}

void netErrSet(NetErr* e, const char* fmt, ...) {
    if (!e) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->msg, sizeof(e->msg), fmt, ap);
    va_end(ap);
}

// WiFi didn't connect
void netErrWifi(NetErr* e) {
    netErrSet(e, "Can't connect to WiFi \"%s\"", WIFI_SSID);
    if (e) e->code = -1;
}

// ── Error state: retry with backoff, sleep in between, give up eventually ──
// Delay before each successive retry while the error persists
const uint32_t RETRY_STEPS_MS[] = { 5000, 15000, 30000, 60000, 120000, 300000 };
const int      RETRY_STEP_COUNT = sizeof(RETRY_STEPS_MS) / sizeof(RETRY_STEPS_MS[0]);
int           retryStep    = 0;
uint32_t      retryDelayMs = 5000;
unsigned long errorSince   = 0;      // start of the current error streak (0 = none)
char lastErrTitle[48]   = "";
char lastErrDetail[128] = "";

// Show an error screen and schedule the next automatic retry
void enterError(const char* title, const char* detail) {
    unsigned long now = millis();
    if (errorSince == 0) errorSince = now ? now : 1;
    retryDelayMs = RETRY_STEPS_MS[retryStep];
    if (retryStep < RETRY_STEP_COUNT - 1) retryStep++;
    strlcpy(lastErrTitle, title, sizeof(lastErrTitle));
    strlcpy(lastErrDetail, detail ? detail : "", sizeof(lastErrDetail));

    char footer[64];
    if (retryDelayMs < 60000)
        snprintf(footer, sizeof(footer), "Retrying in %lus | Tap to retry",
                 (unsigned long)(retryDelayMs / 1000));
    else
        snprintf(footer, sizeof(footer), "Retrying in %lu min | Tap to retry",
                 (unsigned long)(retryDelayMs / 60000));
    Serial.printf("Error: %s / %s (retry in %lus)\n", title, lastErrDetail,
                  (unsigned long)(retryDelayMs / 1000));
    showError(title, detail, footer);

    state = S_ERROR;
    errorMillis = now;
    lastActivity = now;
}

// Back to normal operation: reset the backoff schedule
void clearErrorBackoff() {
    retryStep = 0;
    errorSince = 0;
}

void enterWifiError() {
    NetErr err;
    netErrWifi(&err);
    enterError("WiFi Failed", err.msg);
}

// After loadLibrary(): failed (reason in err) or succeeded with no books
void enterLibraryError(const NetErr& err) {
    if (err.msg[0]) enterError("Can't load library", err.msg);
    else            enterError("No books found", "Add books to your book server");
}

// ═══════════════════════════════════════════════════════════
//  NETWORK
// ═══════════════════════════════════════════════════════════

WiFiClient netClient;   // kept open between requests (see httpSendLocked)

// Every request is bounded (WiFi connect 10 s, HTTP connect/header/body
// timeouts), so the lock is never legitimately held this long. If it is,
// the holder is wedged: rather than freeze for good, save the reading
// position and restart (boot restores it).
#define NET_LOCK_STUCK_MS   150000

TaskHandle_t mainTask = nullptr;   // the Arduino loop task (set in setup)

void netLock() {
    if (xSemaphoreTakeRecursive(netMutex, pdMS_TO_TICKS(NET_LOCK_STUCK_MS)) == pdTRUE) return;
    Serial.println("Net: lock stuck, restarting");
    if (xTaskGetCurrentTaskHandle() == mainTask && state == S_READING && curBookId[0]) {
        savePageToFS();
        saveBookToNVS(false);
    }
    Serial.flush();
    ESP.restart();
}
void netUnlock() { xSemaphoreGiveRecursive(netMutex); }

bool wifiConnected() {
    return WiFi.status() == WL_CONNECTED;
}

// ── WiFi diagnostics: why it drops, how long connecting takes ──
volatile unsigned long wifiAssocAt = 0;   // millis() of the last association
volatile bool wifiNoAp = false;            // the driver couldn't find the AP

void onWiFiEvent(arduino_event_id_t event, arduino_event_info_t info) {
    if (event == ARDUINO_EVENT_WIFI_STA_CONNECTED) {
        wifiAssocAt = millis();
    } else if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
        uint8_t reason = info.wifi_sta_disconnected.reason;
        if (reason == WIFI_REASON_ASSOC_LEAVE) return;   // we disconnected
        if (reason == WIFI_REASON_NO_AP_FOUND) wifiNoAp = true;
        // While the AP is unreachable the driver retries every few seconds:
        // log a repeated reason at most every 10 s
        static uint8_t lastReason = 0;
        static unsigned long lastAt = 0;
        if (reason == lastReason && millis() - lastAt < 10000) return;
        lastReason = reason;
        lastAt = millis();
        Serial.printf("WiFi: disconnected, reason %u (%s), RSSI %d dBm\n", reason,
                      WiFi.STA.disconnectReasonName((wifi_err_reason_t)reason),
                      (int)info.wifi_sta_disconnected.rssi);
    }
}

// ── Connecting ────────────────────────────────────────────
// Measured here (Nov 2026): associating takes ~0.1-0.2 s and DHCP ~1.5 s of
// a ~1.7 s connect, and the radio goes off at every light sleep. So:
//  - reconnects reuse the DHCP lease while it's valid (until its renewal
//    time), as a static address: no DHCP after a wake
//  - the AP's channel and BSSID are remembered (also across power-off), so
//    connecting skips the scan; if that AP doesn't answer, a scan of all
//    channels picks the strongest one
//  - after a failed connect the worker fails fast for a while, instead of
//    every background request holding the net lock for a full connect try
//  - a request that can't connect or stalls on a "connected" link forces a
//    reconnect: the driver can take a long time to notice a lost AP
#define WIFI_CONNECT_MS        10000   // give up connecting after this
#define WIFI_SAVED_AP_MS        1200   // saved AP not associated by now: scan
#define WIFI_COOLDOWN_MS       30000   // worker doesn't retry a failed connect sooner
#define WIFI_RECONNECT_GAP_MS  15000   // at most one forced reconnect per this
#define WIFI_WEAK_RSSI           -80   // weaker: look for a better AP next time
#define WIFI_LEASE_MAX_S       43200   // reuse a lease for at most 12 h

// Saved AP (NVS "wifiCh" / "wifiBssid"); channel 0 = none
int32_t wifiApChannel = 0;
uint8_t wifiApBssid[6] = {};

// DHCP lease reused on reconnects
struct WifiLease {
    bool          valid;
    uint32_t      ip, gw, mask, dns;
    unsigned long gotAt;     // millis() when DHCP gave it
    unsigned long reuseMs;   // reusable until gotAt + reuseMs (its renewal time)
};
WifiLease wifiLease = {};

// All of these are guarded by the net lock
unsigned long wifiFailedAt = 0;      // last failed connect (0 = none)
unsigned long wifiForcedAt = 0;      // last forced reconnect
bool          wifiLinkSuspect = false;   // a request on this link timed out

void loadWifiAp() {
    Preferences prefs;
    prefs.begin("reader", true);
    if (prefs.isKey("wifiBssid") && prefs.getBytes("wifiBssid", wifiApBssid, 6) == 6)
        wifiApChannel = prefs.getInt("wifiCh", 0);
    prefs.end();
}

void saveWifiAp(int32_t channel, const uint8_t* bssid) {
    if (channel == wifiApChannel && memcmp(bssid, wifiApBssid, 6) == 0) return;
    wifiApChannel = channel;
    memcpy(wifiApBssid, bssid, 6);
    Preferences prefs;
    prefs.begin("reader", false);
    prefs.putInt("wifiCh", channel);
    prefs.putBytes("wifiBssid", bssid, 6);
    prefs.end();
}

bool wifiLeaseUsable() {
    return wifiLease.valid && millis() - wifiLease.gotAt < wifiLease.reuseMs;
}

// Remember the lease DHCP just gave us
void recordWifiLease() {
    wifiLease.valid = false;
    auto* nif = (struct netif*)esp_netif_get_netif_impl(WiFi.STA.netif());
    struct dhcp* d = nif ? netif_dhcp_data(nif) : nullptr;
    uint32_t renewS = d ? d->offered_t1_renew : 0;
    if (renewS == 0) return;   // unknown: don't reuse it
    wifiLease.ip      = (uint32_t)WiFi.localIP();
    wifiLease.gw      = (uint32_t)WiFi.gatewayIP();
    wifiLease.mask    = (uint32_t)WiFi.subnetMask();
    wifiLease.dns     = (uint32_t)WiFi.dnsIP(0);
    wifiLease.gotAt   = millis();
    wifiLease.reuseMs = std::min<uint32_t>(renewS, WIFI_LEASE_MAX_S) * 1000UL;
    wifiLease.valid   = wifiLease.ip != 0;
}

// A request on the current link failed in a way that suggests the link is
// dead (connect timed out, body stalled): reconnect before the next one
void wifiMarkSuspect() {
    wifiLinkSuspect = true;
}

// Start connecting: to the saved AP (fast scan, which stops at the first
// match: ~0.1 s), or scan every channel for the strongest AP (~2.5 s)
void wifiBegin(bool savedAp) {
    wifiNoAp = false;
    if (savedAp) {
        WiFi.setScanMethod(WIFI_FAST_SCAN);
        WiFi.begin(WIFI_SSID, WIFI_PASS, wifiApChannel, wifiApBssid);
    } else {
        WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
        WiFi.begin(WIFI_SSID, WIFI_PASS);
    }
}

bool connectWiFi() {
    netLock();
    bool ok = connectWiFiLocked();
    netUnlock();
    return ok;
}

bool connectWiFiLocked() {
    if (wifiConnected()) {
        if (!wifiLinkSuspect) return true;
        wifiLinkSuspect = false;
        if (wifiForcedAt && millis() - wifiForcedAt < WIFI_RECONNECT_GAP_MS) return true;
        wifiForcedAt = millis();
        Serial.println("WiFi: link looks dead, reconnecting");
        netClient.stop();
        WiFi.disconnect();
        for (int i = 0; i < 50 && wifiConnected(); i++) delay(10);
        wifiLease.valid = false;   // in case the reused address is the problem
    }
    wifiLinkSuspect = false;

    // The worker doesn't retry right after a failure: each try holds the net
    // lock, and so the main loop's page loads, for up to WIFI_CONNECT_MS
    if (wifiFailedAt && millis() - wifiFailedAt < WIFI_COOLDOWN_MS
        && xTaskGetCurrentTaskHandle() != mainTask) {
        return false;
    }

    WiFi.mode(WIFI_STA);
    battRadio(true);
    // No modem power save: it adds ~100-200 ms latency to every request.
    // The radio is switched off entirely whenever the reader sleeps.
    WiFi.setSleep(false);
    // We reconnect on demand (the next request); the driver's own retries
    // would race with that
    WiFi.setAutoReconnect(false);
    WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
    esp_wifi_disconnect();   // end any attempt still running

    bool reuseLease = wifiLeaseUsable();
    if (reuseLease) {
        WiFi.config(IPAddress(wifiLease.ip), IPAddress(wifiLease.gw),
                    IPAddress(wifiLease.mask), IPAddress(wifiLease.dns));
    } else {
        WiFi.config(INADDR_NONE, INADDR_NONE, INADDR_NONE);   // DHCP
    }

    bool savedAp = wifiApChannel > 0;
    unsigned long t0 = millis();
    wifiAssocAt = 0;
    wifiBegin(savedAp);
    Serial.printf("WiFi: connecting to %s (%s%s)\n", WIFI_SSID,
                  savedAp ? "saved AP" : "scanning", reuseLease ? ", reusing lease" : "");
    while (!wifiConnected() && millis() - t0 < WIFI_CONNECT_MS) {
        delay(10);
        if (savedAp && !wifiAssocAt && (wifiNoAp || millis() - t0 > WIFI_SAVED_AP_MS)) {
            Serial.println("WiFi: saved AP not answering, scanning");
            savedAp = false;
            wifiApChannel = 0;
            esp_wifi_disconnect();
            wifiBegin(false);
        }
    }

    unsigned long t1 = millis(), assoc = wifiAssocAt;
    if (!wifiConnected()) {
        esp_wifi_disconnect();   // stop trying; the next connect starts clean
        wifiFailedAt = t1 ? t1 : 1;
        Serial.printf("WiFi: not connected after %lu ms\n", t1 - t0);
        return false;
    }
    wifiFailedAt = 0;
    if (!reuseLease) recordWifiLease();
    int rssi = WiFi.RSSI();
    if (rssi < WIFI_WEAK_RSSI) wifiApChannel = 0;   // scan for a better AP next time
    else                       saveWifiAp(WiFi.channel(), WiFi.BSSID());
    Serial.printf("WiFi: %s in %lu ms (associated %lu, IP %lu), RSSI %d dBm, "
                  "channel %d, AP %s\n", WiFi.localIP().toString().c_str(), t1 - t0,
                  assoc ? assoc - t0 : 0, assoc ? t1 - assoc : 0, rssi,
                  (int)WiFi.channel(), WiFi.BSSIDstr().c_str());
    return true;
}

// Turn the radio off. Waits for any in-flight request to finish first.
void shutdownWiFi() {
    netLock();
    netClient.stop();
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    esp_wifi_stop();
    battRadio(false);
    delay(10);  // let radio fully power down
    Serial.println("WiFi: off");
    netUnlock();
}

#define HTTP_MAX_BODY   (2 * 1024 * 1024)   // sanity cap for downloaded images

// Stream sink that appends into a growing PSRAM buffer (see PsramSink::readBody).
class PsramSink : public Stream {
public:
    uint8_t* buf = nullptr;
    size_t   len = 0;
    size_t   cap = 0;
    bool     failed = false;

    bool reserve(size_t want) {
        if (want <= cap) return true;
        if (want > HTTP_MAX_BODY) { failed = true; return false; }
        size_t nc = cap ? cap : 64 * 1024;
        while (nc < want) nc *= 2;
        if (nc > HTTP_MAX_BODY) nc = HTTP_MAX_BODY;
        uint8_t* nb = (uint8_t*)ps_realloc(buf, nc);
        if (!nb) { failed = true; return false; }
        buf = nb;
        cap = nc;
        return true;
    }
    size_t write(const uint8_t* d, size_t n) override {
        if (failed || !reserve(len + n)) return 0;
        memcpy(buf + len, d, n);
        len += n;
        return n;
    }
    size_t write(uint8_t b) override { return write(&b, 1); }
    int available() override { return 0; }
    int read() override { return -1; }
    int peek() override { return -1; }
    void flush() override {}

    // Read the response body into the buffer. Returns false if it's incomplete.
    // HTTPClient::writeToStream() never gives up on a body that stops arriving
    // while the socket still looks connected (e.g. WiFi drops mid-download): it
    // retries the timed-out read forever, holding the net lock, and the reader
    // freezes. So with a Content-Length we read it ourselves and give up after
    // `stallMs` without data. Without one (chunked or read-until-close) fall
    // back to writeToStream, which decodes chunking; the book server always
    // sends a Content-Length.
    bool readBody(HTTPClient& http, uint32_t stallMs) {
        int size = http.getSize();
        if (size < 0) return http.writeToStream(this) > 0 && !failed;
        if (size == 0) return true;
        if (!reserve(size)) return false;

        auto* s = http.getStreamPtr();
        if (!s) return false;
        uint32_t lastData = millis();
        while ((int)len < size) {
            int avail = s->available();
            if (avail > 0) {
                int n = s->read(buf + len, std::min(avail, size - (int)len));
                if (n > 0) {
                    len += n;
                    lastData = millis();
                    continue;
                }
            }
            if (!s->connected()) break;
            if (millis() - lastData > stallMs) {
                Serial.printf("HTTP: body stalled at %u of %d bytes\n", (unsigned)len, size);
                wifiMarkSuspect();
                break;
            }
            delay(2);
        }
        return (int)len == size;
    }
};

// Describe a non-200 response: status code plus the server's `detail`
// message if the (small) body is FastAPI-style JSON. Logs the body.
void describeHttpError(HTTPClient& http, int code, const String& url, NetErr* err) {
    String body;
    int size = http.getSize();
    if (size > 0 && size <= 4096) {
        PsramSink sink;
        if (sink.readBody(http, 3000)) body = String((const char*)sink.buf, sink.len);
        free(sink.buf);
    }
    Serial.printf("HTTP %d from %s: %s\n", code, url.c_str(), body.c_str());
    if (!err) return;

    JsonDocument d;
    if (body.length() && !deserializeJson(d, body) && d["detail"].is<const char*>()) {
        netErrSet(err, "Server error %d: %s", code, d["detail"].as<const char*>());
    } else {
        netErrSet(err, "Server error %d", code);
    }
}

// GET `url` into a newly allocated PSRAM buffer. Returns nullptr on any
// failure (reason in `err` if given). Caller owns the buffer.
uint8_t* httpGetToPsram(const String& url, uint32_t timeoutMs, int* outLen,
                        NetErr* err = nullptr) {
    netLock();
    uint8_t* buf = httpGetToPsramLocked(url, timeoutMs, outLen, err);
    netUnlock();
    return buf;
}

// One keep-alive connection to the book server, reused across requests
// (all HTTP goes through netLock, so there's only ever one user)
HTTPClient httpConn;

// Send a request on the shared connection. Returns the HTTP status, or a
// negative HTTPClient error. The response is then read from httpConn; the
// caller ends it (and drops netClient if the body wasn't fully read).
// Caller holds the net lock.
int httpSendLocked(const char* method, const String& url, uint32_t timeoutMs) {
    httpConn.setReuse(true);
    bool reused = netClient.connected();
    httpConn.begin(netClient, url);
    httpConn.setTimeout(timeoutMs);
    uint32_t t0 = millis();
    int code = httpConn.sendRequest(method);
    if (code < 0 && reused) {   // server closed the idle connection: retry once
        httpConn.end();
        netClient.stop();
        httpConn.begin(netClient, url);
        httpConn.setTimeout(timeoutMs);
        t0 = millis();
        code = httpConn.sendRequest(method);
    }
    // A refused connection fails at once; one that times out means the
    // packets aren't getting through (the server's host is down, or the link)
    if (code == HTTPC_ERROR_CONNECTION_REFUSED && millis() - t0 > 2500) wifiMarkSuspect();
    return code;
}

uint8_t* httpGetToPsramLocked(const String& url, uint32_t timeoutMs, int* outLen,
                              NetErr* err) {
    if (!connectWiFi()) {
        netErrWifi(err);
        return nullptr;
    }

    HTTPClient& http = httpConn;
    int code = httpSendLocked("GET", url, timeoutMs);
    if (code < 0) {
        String why = HTTPClient::errorToString(code);
        Serial.printf("HTTP: %s for %s\n", why.c_str(), url.c_str());
        netErrSet(err, "Can't reach server %s:%d (%s)", SERVER_HOST, SERVER_PORT, why.c_str());
        if (err) err->code = -1;
        http.end();
        netClient.stop();
        return nullptr;
    }
    if (code != 200) {
        describeHttpError(http, code, url, err);
        if (err) err->code = code;
        http.end();
        netClient.stop();   // body may be unread: don't reuse the connection
        return nullptr;
    }

    PsramSink sink;
    int size = http.getSize();          // -1 if chunked / no Content-Length
    bool complete = sink.readBody(http, timeoutMs);
    http.end();

    if (!complete || sink.failed || sink.len == 0) {
        Serial.printf("HTTP: download failed for %s (got %u of %d bytes%s)\n",
                      url.c_str(), (unsigned)sink.len, size, sink.failed ? ", out of memory" : "");
        netErrSet(err, sink.failed ? "Out of memory downloading response"
                                   : "Download interrupted");
        netClient.stop();   // connection is in an unknown state
        free(sink.buf);
        return nullptr;
    }

    *outLen = sink.len;
    return sink.buf;
}

// Download a page image (g4 or JPEG) into a newly allocated PSRAM buffer.
// Caller owns the buffer (must free or store in cache).
uint8_t* fetchPageRaw(const char* bookId, int page, int* outLen, NetErr* err) {
    String url = bookUrl(bookId) + "/page/" + String(page) + "?quality=80&fmt=g4";
    return httpGetToPsram(url, 15000, outLen, err);
}

// GET `url` and parse it as JSON into `doc` (optionally filtered).
// Returns false on HTTP or parse failure.
bool httpGetJson(const String& url, uint32_t timeoutMs, JsonDocument& doc,
                 const JsonDocument* filter = nullptr, NetErr* err = nullptr) {
    int len = 0;
    uint8_t* body = httpGetToPsram(url, timeoutMs, &len, err);
    if (!body) return false;

    DeserializationError jerr = filter
        ? deserializeJson(doc, (const char*)body, len, DeserializationOption::Filter(*filter))
        : deserializeJson(doc, (const char*)body, len);
    free(body);

    if (jerr) {
        Serial.printf("JSON: %s parsing %s\n", jerr.c_str(), url.c_str());
        netErrSet(err, "Bad response from server (JSON %s)", jerr.c_str());
        return false;
    }
    return true;
}

// Fetch /api/books/{id}. Fails if the response is unusable (no total_pages).
bool fetchBookMeta(const char* bookId, uint32_t timeoutMs, BookMeta* m,
                   NetErr* err = nullptr) {
    JsonDocument filter;
    filter["title"] = true;
    filter["current_page"] = true;
    filter["total_pages"] = true;
    filter["is_pdf"] = true;

    JsonDocument doc(&spiRamAllocator);
    if (!httpGetJson(bookUrl(bookId), timeoutMs, doc, &filter, err)) return false;

    if (!doc["total_pages"].is<int>() || doc["total_pages"].as<int>() < 1) {
        Serial.println("JSON: book metadata missing total_pages");
        netErrSet(err, "Bad response from server (no total_pages)");
        return false;
    }
    m->totalPages  = doc["total_pages"].as<int>();
    m->currentPage = doc["current_page"].is<int>() ? doc["current_page"].as<int>() : -1;
    strlcpy(m->title, doc["title"] | "", sizeof(m->title));
    m->isPdf = doc["is_pdf"] | false;
    return true;
}

// Push reading progress to the server. Returns true if the server accepted it.
bool syncProgress(int page) {
    if (curBookId[0] == '\0') return false;
    if (state == S_ERROR || state == S_BOOT) return false;
    bool ok = false;
    netLock();
    if (connectWiFi()) {
        // On the page-download connection: no new TCP handshake per sync
        String url = bookUrl(curBookId) + "/progress?page=" + String(page);
        int code = httpSendLocked("POST", url, 5000);
        ok = code >= 200 && code < 300;
        if (!ok) Serial.printf("Sync: page %d failed (HTTP %d)\n", page, code);
        // Read the (small) reply so the connection can be reused
        PsramSink sink;
        bool drained = code > 0 && httpConn.getSize() >= 0 && sink.readBody(httpConn, 5000);
        free(sink.buf);
        httpConn.end();
        if (!drained) netClient.stop();
    }
    netUnlock();
    if (ok) lastSyncedPage = page;
    return ok;
}

// ═══════════════════════════════════════════════════════════
//  PREFETCH TASK (runs on core 0)
// ═══════════════════════════════════════════════════════════

// Drift check, if one is pending: fetch the server's copy of the book
// (position, page count, is_pdf) after an offline restore or a fast open
// from the library list, and hand it to the main loop, which owns the book
// state (see applyDriftResult).
void serverDriftCheck(uint32_t gen) {
    if (!serverCheckNeeded || !prefetchRunning) return;
    serverCheckNeeded = false;
    DriftResult r;
    if (fetchBookMeta(curBookId, 15000, &r.meta)) {
        r.gen = gen;
        xQueueOverwrite(driftQueue, &r);
    } else {
        Serial.println("[prefetch] server check failed, using local state");
    }
}

// Push the progress sync the main loop asked for, if any
void runPendingSync() {
    if (!syncNeeded || !prefetchRunning) return;
    int pg = syncPage;
    syncNeeded = false;
    Serial.printf("[prefetch] syncing progress to page %d\n", pg);
    syncProgress(pg);
}

// One unit of prefetch work: progress sync, then fetch the pages around the
// current center, with any drift check right after the two neighbours.
// Runs with prefetchPassMutex held.
void prefetchPass() {
    // Snapshot the cache generation: if the book changes (or the cache is
    // cleared) while we're fetching, results for the old state are dropped.
    uint32_t gen = cacheGeneration();

    // Handle progress sync request (non-blocking for main loop)
    runPendingSync();

    if (!prefetchRunning || curBookId[0] == '\0' || prefetchCenter < 0) return;

    int center = prefetchCenter;
    char bookId[sizeof(curBookId)];
    strlcpy(bookId, curBookId, sizeof(bookId));

    // Prefetch in order: center, +1, -1, +2, +3, -2. Both neighbours come
    // first so either page turn is quick right after opening a book; going
    // back is rarer, so the rest of the window leans forward.
    int order[PREFETCH_AHEAD + PREFETCH_BEHIND + 1];
    int count = 0;
    order[count++] = center;
    if (center + 1 < totalPages) order[count++] = center + 1;
    if (center - 1 >= 0)         order[count++] = center - 1;
    for (int i = 2; i <= PREFETCH_AHEAD; i++) {
        if (center + i < totalPages) order[count++] = center + i;
    }
    for (int i = 2; i <= PREFETCH_BEHIND; i++) {
        if (center - i >= 0) order[count++] = center - i;
    }

    bool allCached = true;
    for (int i = 0; i < count; i++) {
        // Both neighbours first, so a page turn right after opening a book
        // doesn't wait on the drift check's request
        if (i == 3) serverDriftCheck(gen);

        // Abort if user moved to a different page, or reading stopped
        if (prefetchCenter != center) { allCached = false; break; }
        if (!prefetchRunning || gen != cacheGeneration()) { allCached = false; break; }

        int pg = order[i];
        if (cacheHas(pg)) continue;  // already cached

        allCached = false;

        // Fetch, and cache it before letting go of the net lock: the main
        // loop waits on that lock for a page it's missing, then re-checks
        // the cache, and would otherwise download this same page again.
        int len = 0;
        uint32_t t0 = millis();
        netLock();
        uint8_t* data = fetchPageRaw(bookId, pg, &len, nullptr);
        if (data) cacheStoreIfGen(pg, data, len, center, gen);
        netUnlock();
        if (data) {
            Serial.printf("[prefetch] cached page %d (%d KB, %u ms)\n", pg, len / 1024,
                          (unsigned)(millis() - t0));
        }

        vTaskDelay(pdMS_TO_TICKS(5));   // small yield between fetches
    }
    serverDriftCheck(gen);   // if the window was smaller or we stopped early

    if (allCached) {
        prefetchDone = true;
        Serial.println("[prefetch] all pages cached");
    }

    // Check for sync requests that arrived during prefetch
    runPendingSync();

    // WiFi stays on while reading — shut down happens at sleep time
}

// Library work: refresh the book list if asked, then download the covers
// the main loop wants. Results go back through queues (see pollLibrary).
// Runs with prefetchPassMutex held; reading (prefetchRunning) takes priority.
void libraryPass() {
    if (libRefreshWanted) {
        libRefreshWanted = false;
        LibListMsg m = {};
        m.body = httpGetToPsram(serverBase() + "/api/books", 15000, &m.len, &m.err);
        bool ok = m.body != nullptr;
        if (xQueueSend(libListQueue, &m, pdMS_TO_TICKS(2000)) != pdTRUE) free(m.body);
        if (!ok) return;   // offline: don't try covers now
    }
    while (libWorkRunning && !prefetchRunning) {
        char id[40];
        xSemaphoreTake(coverWantMutex, portMAX_DELAY);
        bool have = coverWantNext < coverWantCount;
        if (have) strlcpy(id, coverWant[coverWantNext++], sizeof(id));
        xSemaphoreGive(coverWantMutex);
        if (!have) return;

        CoverMsg c = {};
        strlcpy(c.id, id, sizeof(c.id));
        NetErr err;
        String url = bookUrl(id) + "/cover?w=" + String(CELL_W) + "&h=" + String(COVER_H);
        c.data = httpGetToPsram(url, 10000, &c.len, &err);
        if (!c.data && err.code < 0) return;   // network down: retry on a later pass
        if (xQueueSend(coverQueue, &c, pdMS_TO_TICKS(2000)) != pdTRUE) free(c.data);
    }
}

// Long-lived worker task. Created once and never deleted; idles while
// neither reading nor library work is active.
void prefetchWorker(void* param) {
    for (;;) {
        // Wait for notification (page change) instead of polling
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000));

        xSemaphoreTake(prefetchPassMutex, portMAX_DELAY);
        workerBusy = true;
        if (prefetchRunning)     prefetchPass();
        else if (libWorkRunning) libraryPass();
        workerBusy = false;
        xSemaphoreGive(prefetchPassMutex);
    }
}

void ensureWorkerTask() {
    if (prefetchTask == NULL) {
        xTaskCreatePinnedToCore(
            prefetchWorker, "prefetch", 8192, NULL, 1, &prefetchTask, 0
        );
    }
}

// Start (or resume) the prefetch worker, centered on curPage, and wake it
void startPrefetch() {
    prefetchCenter = curPage;
    libWorkRunning = false;
    prefetchRunning = true;
    ensureWorkerTask();
    if (prefetchTask) xTaskNotifyGive(prefetchTask);
}

// Start (or resume) background library work and wake the worker
void startLibraryWork() {
    if (prefetchRunning) return;   // reading takes priority
    libWorkRunning = true;
    ensureWorkerTask();
    if (prefetchTask) xTaskNotifyGive(prefetchTask);
}

void requestLibraryRefresh() {
    libRefreshWanted = true;
}

// Pause the worker and wait for any in-flight pass (HTTP request) to end.
// Max wait covers the longest HTTP timeout used by the worker (15s) plus
// WiFi connect (~20s). If it still times out, cache generations keep stale
// results out of the cache.
void stopPrefetch() {
    prefetchRunning = false;
    libWorkRunning = false;
    if (!prefetchTask) return;
    xTaskNotifyGive(prefetchTask);
    if (xSemaphoreTake(prefetchPassMutex, pdMS_TO_TICKS(40000)) == pdTRUE) {
        xSemaphoreGive(prefetchPassMutex);
    } else {
        Serial.println("[prefetch] stop: worker still busy after 40s");
    }
}

// ═══════════════════════════════════════════════════════════
//  POWER MANAGEMENT
// ═══════════════════════════════════════════════════════════

// Battery level. The M5Paper reads the cell through a divider on GPIO 35;
// battery.h turns those readings, plus how long the device has been awake,
// asleep and on WiFi, into a charge estimate. Readings are taken at quiet
// moments only (boot, waking from light sleep): radio off, panel idle.
// The level is only shown on pages when it's low (see drawPageImage).
BattState batt;
bool battShown = false;          // low: draw the level on pages
int64_t battLastUs = 0;          // esp_timer time of the last battAccount()
int64_t battSleepUs = 0;         // light sleep since then
int64_t battRadioUs = 0;         // radio on since then (closed periods)
volatile int64_t battRadioSince = 0;   // radio on since this time, 0 = off

void battRadio(bool on) {
    int64_t now = esp_timer_get_time();
    if (on) {
        if (!battRadioSince) battRadioSince = now;
    } else if (battRadioSince) {
        battRadioUs += now - battRadioSince;
        battRadioSince = 0;
    }
}

// esp_light_sleep_start(), counting the time asleep (esp_timer keeps
// running through light sleep)
void battLightSleep() {
    int64_t t0 = esp_timer_get_time();
    esp_light_sleep_start();
    battSleepUs += esp_timer_get_time() - t0;
}

// Count the use since the last call into the estimate
void battAccount() {
    int64_t now = esp_timer_get_time();
    int64_t radio = battRadioUs;
    int64_t since = battRadioSince;
    if (since) { radio += now - since; battRadioSince = now; }
    int64_t total = now - battLastUs;
    int64_t sleep = std::min(battSleepUs, total);
    float mah = ((total - sleep) * BATT_MA_AWAKE + radio * BATT_MA_WIFI + sleep * BATT_MA_SLEEP) / 3.6e9f;
    battCount(batt, mah);
    battLastUs = now;
    battSleepUs = battRadioUs = 0;
}

void loadBattery() {
    battInit(batt);
    Preferences prefs;
    if (prefs.begin("batt", true)) {
        BattState saved;
        if (prefs.getBytes("state", &saved, sizeof(saved)) == sizeof(saved) && saved.valid &&
            isfinite(saved.pct) && isfinite(saved.rate) && isfinite(saved.bias))
            batt = saved;
        prefs.end();
    }
    battLastUs = esp_timer_get_time();
}

// On power-off; the count stops while the device is off
void saveBattery() {
    battAccount();
    if (!batt.valid) return;
    Preferences prefs;
    if (!prefs.begin("batt", false)) return;
    prefs.putBytes("state", &batt, sizeof(batt));
    prefs.end();
}

int battReadMv() {
    int32_t sum = 0;
    const int samples = 16;
    for (int i = 0; i < samples; i++) sum += M5.Power.getBatteryVoltage();
    return sum / samples;
}

// rested: the first reading after a power-on (the cell has been resting)
void sampleBattery(bool rested) {
    battAccount();
    int mv = battReadMv();
    if (mv <= 0) return;
    battMeasure(batt, mv, rested);
    int pct = battShownPct(batt);
    if (pct <= BATT_SHOW_PCT)      battShown = true;
    else if (pct > BATT_HIDE_PCT)  battShown = false;
}

// Configure GPIO wake sources for light sleep
void configureGpioWake() {
    gpio_wakeup_enable((gpio_num_t)TOUCH_INT_PIN, GPIO_INTR_LOW_LEVEL);
    gpio_wakeup_enable((gpio_num_t)BTN_A_PIN, GPIO_INTR_LOW_LEVEL);
    gpio_wakeup_enable((gpio_num_t)BTN_B_PIN, GPIO_INTR_LOW_LEVEL);
    gpio_wakeup_enable((gpio_num_t)BTN_C_PIN, GPIO_INTR_LOW_LEVEL);
    esp_sleep_enable_gpio_wakeup();
}

// Read the touch point that woke us straight from the GT911.
// The GT911 latches its first frame (the touch-down) until the host clears
// the status register. M5GFX's driver throws that frame away when it hasn't
// polled for >128 ms (always true after a sleep) and waits for a fresh one,
// which never comes if the finger has already lifted — so a quick tap was
// lost and it took a second tap to turn the page.
bool readWakeTouch(int* x, int* y) {
    lgfx::ITouch* touch = M5.Display.touch();
    if (!touch) return false;
    auto cfg = touch->config();
    static const uint8_t statusReg[] = { 0x81, 0x4E };
    uint8_t buf[9];   // status byte + first point (track id, x, y, size, reserved)
    if (!lgfx::i2c::transactionWriteRead(cfg.i2c_port, cfg.i2c_addr, statusReg, 2,
                                         buf, sizeof(buf), cfg.freq).has_value()) {
        return false;
    }
    if (!(buf[0] & 0x80) || (buf[0] & 0x0F) == 0) return false;   // no point latched
    lgfx::touch_point_t tp;
    tp.id   = buf[1];
    tp.x    = buf[2] | (buf[3] << 8);
    tp.y    = buf[4] | (buf[5] << 8);
    tp.size = buf[6] | (buf[7] << 8);
    M5.Display.convertRawXY(&tp, 1);   // panel coords -> screen (rotation)
    *x = tp.x;
    *y = tp.y;
    return true;
}

// Process the input that woke the device from sleep
void handleWakeInput() {
    // Small delay for GPIO to settle
    delay(20);

    // Check which button is still LOW (was pressed to wake)
    if (digitalRead(BTN_A_PIN) == LOW) {
        Serial.println("Wake: BtnA");
        onBtnA();
    } else if (digitalRead(BTN_C_PIN) == LOW) {
        Serial.println("Wake: BtnC");
        onBtnC();
    } else if (digitalRead(BTN_B_PIN) == LOW) {
        Serial.println("Wake: BtnB");
        onBtnB();
    } else {
        // Touch wake — GT911 INT fired. Use the latched touch-down frame.
        Serial.println("Wake: Touch");
        int x, y;
        if (readWakeTouch(&x, &y)) {
            Serial.printf("Wake touch: (%d, %d)\n", x, y);
            onTap(x, y);
            return;
        }
        // Nothing latched: fall back to polling (catches a finger still down)
        M5.update();
        delay(10);
        M5.update();

        if (M5.Touch.getCount() > 0) {
            auto t = M5.Touch.getDetail();
            Serial.printf("Wake touch: (%d, %d)\n", t.x, t.y);
            onTap(t.x, t.y);
        } else {
            Serial.println("Wake: touch INT but no point detected");
        }
    }
}

// Draw a small "Zzz" sleep indicator in top-right corner (partial update)
void drawSleepIcon() {
    resetFont();
    M5.Display.setEpdMode(epd_fastest);
    M5.Display.fillRect(SCREEN_W - 70, 0, 70, 30, TFT_WHITE);
    M5.Display.setTextSize(2);
    M5.Display.setTextColor(TFT_BLACK, TFT_WHITE);
    M5.Display.drawString("Zzz", SCREEN_W - 60, 6);
    M5.Display.display();
}

void enterShutdown() {
    Serial.println("Entering shutdown...");

    stopPrefetch();
    savePageToFS();         // save page image to flash while cache is valid
    // Best-effort server sync; remember whether the server has our page
    bool synced = syncProgress(curPage) || lastSyncedPage == curPage;
    shutdownWiFi();
    saveBookToNVS(synced);  // includes page number + metadata

    drawSleepIcon();
    powerOffNow();
}

// Put the display to sleep and cut power. Never returns.
void powerOffNow() {
    M5.Display.waitDisplay();
    M5.Display.sleep();
    M5.Display.waitDisplay();

    // Clear all wake sources left over from light sleep (touch INT pin
    // sits LOW and would immediately wake the ESP32 from deep sleep)
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    gpio_wakeup_disable((gpio_num_t)TOUCH_INT_PIN);
    gpio_wakeup_disable((gpio_num_t)BTN_A_PIN);
    gpio_wakeup_disable((gpio_num_t)BTN_B_PIN);
    gpio_wakeup_disable((gpio_num_t)BTN_C_PIN);

    saveBattery();
    Serial.flush();
    M5.Power.powerOff();
}

// The error has persisted for SHUTDOWN_MS: leave the reason on the e-ink
// screen (it stays visible unpowered) and power off.
void enterErrorShutdown() {
    Serial.println("Error persisted, powering off to save battery");
    stopPrefetch();
    shutdownWiFi();
    showError("Powered off", lastErrDetail[0] ? lastErrDetail : lastErrTitle,
              "Turn the device on to retry");
    powerOffNow();
}

// Light sleep until the next scheduled retry, or until the user taps/presses.
void enterErrorSleep() {
    unsigned long waited = millis() - errorMillis;
    if (waited >= retryDelayMs) return;
    uint64_t remainingMs = retryDelayMs - waited;
    Serial.printf("Error: sleeping %lus until next retry\n", (unsigned long)(remainingMs / 1000));

    stopPrefetch();
    shutdownWiFi();
    M5.Display.waitDisplay();   // don't sleep mid e-ink refresh
    Serial.flush();

    configureGpioWake();
    esp_sleep_enable_timer_wakeup(remainingMs * 1000ULL);
    battLightSleep();

    if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER) return;  // retry is due

    Serial.println("Woke from error sleep (user input)");
    lastActivity = millis();
    lastInput = millis();
    handleWakeInput();          // a tap retries immediately (S_ERROR -> S_BOOT)
    lastInput = millis();
}

void enterLightSleep() {
    Serial.println("Entering light sleep...");

    // Let any in-flight prefetch request finish before the radio goes off
    stopPrefetch();
    shutdownWiFi();
    
    Serial.flush();

    configureGpioWake();
    esp_sleep_enable_timer_wakeup((uint64_t)SHUTDOWN_MS * 1000ULL);

    battLightSleep();

    // ── Woke up ──
    if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER) {
        Serial.println("Light sleep timer expired, entering shutdown");
        enterShutdown();
        // never returns
    }

    Serial.println("Woke from light sleep (user input)");
    sampleBattery(false);   // radio off, panel idle: a quiet moment (< 1 ms)

    lastActivity = millis();
    lastInput = millis();

    // Handle user input first — renders cached page instantly without WiFi
    handleWakeInput();
    lastInput = millis();   // suppress duplicate touch in next loop() iteration

    // Resume prefetch (WiFi reconnects lazily on cache miss)
    if (state == S_READING && !prefetchRunning) {
        startPrefetch();
    }
    // Library: refresh if stale or offline, and finish any cover downloads
    if (state == S_LIBRARY) {
        if (libOffline || millis() - libRefreshedAt > LIB_REFRESH_MS) requestLibraryRefresh();
        startLibraryWork();
    }
}

// ═══════════════════════════════════════════════════════════
//  LIBRARY
// ═══════════════════════════════════════════════════════════
//
// 3×3 cover grid with a footer pager and a sort/filter dropdown.
// The book list and covers are kept in PSRAM between visits and on flash
// (offline library). The prefetch worker refreshes the list and downloads
// covers in the background; results come back through queues and are
// applied on the main loop (pollLibrary).

const char* const SORT_NAMES[SORT_COUNT] = {
    "Recently read", "Recently added", "Title", "Author", "Published", "Progress"
};
const bool SORT_DEFAULT_DESC[SORT_COUNT] = { true, true, false, false, true, true };
const char* const FILTER_NAMES[FILTER_COUNT] = { "All", "Reading", "Unread", "Done" };

uint32_t fnv1a(const void* data, size_t len, uint32_t h = 2166136261u) {
    const uint8_t* p = (const uint8_t*)data;
    while (len--) { h ^= *p++; h *= 16777619u; }
    return h;
}

void resetFont() {
    M5.Display.setFont(&fonts::Font0);
    M5.Display.setTextSize(1);
    M5.Display.setTextDatum(top_left);
}

int findBook(const char* id) {
    for (int i = 0; i < bookCount; i++) {
        if (strcmp(books[i].id, id) == 0) return i;
    }
    return -1;
}

uint32_t maxLastRead() {
    uint32_t m = 0;
    for (int i = 0; i < bookCount; i++) m = max(m, books[i].lastRead);
    return m;
}

// ── Sorting & filtering ───────────────────────────────────

// Title without a leading article, for sorting ("The Castle" -> "Castle")
const char* sortableTitle(const char* t) {
    if (strncasecmp(t, "the ", 4) == 0) return t + 4;
    if (strncasecmp(t, "an ", 3) == 0)  return t + 3;
    if (strncasecmp(t, "a ", 2) == 0)   return t + 2;
    return t;
}

// Surname of the first author ("Fyodor Dostoevsky, X" -> "Dostoevsky")
void authorSurname(const char* a, char* out, size_t n) {
    char first[64];
    strlcpy(first, a, sizeof(first));
    char* comma = strchr(first, ',');
    if (comma) *comma = '\0';
    char* sp = strrchr(first, ' ');
    strlcpy(out, sp ? sp + 1 : first, n);
}

float bookProgress(const Book& b) {
    if (b.finished) return 1.0f;
    if (b.total > 0 && b.page > 0) return (float)b.page / (float)b.total;
    return 0.0f;
}

bool passesFilter(const Book& b) {
    switch (filterMode) {
        case FILTER_READING: return !b.finished && b.page > 0;
        case FILTER_UNREAD:  return !b.finished && b.page == 0;
        case FILTER_DONE:    return b.finished;
        default:             return true;
    }
}

// Numeric sort key; 0 = missing (always sorted last)
double numericKey(const Book& b) {
    switch (sortKey) {
        case SORT_RECENT:    return b.lastRead;
        case SORT_ADDED:     return b.added;
        case SORT_PUBLISHED: return b.published;
        case SORT_PROGRESS:  return bookProgress(b);
        default:             return 0;
    }
}

bool bookLess(int ia, int ib) {
    const Book& a = books[ia];
    const Book& b = books[ib];
    int c = 0;
    if (sortKey == SORT_TITLE) {
        c = strcasecmp(sortableTitle(a.title), sortableTitle(b.title));
        if (sortDesc) c = -c;
    } else if (sortKey == SORT_AUTHOR) {
        char sa[48], sb[48];
        authorSurname(a.author, sa, sizeof(sa));
        authorSurname(b.author, sb, sizeof(sb));
        c = strcasecmp(sa, sb);
        if (sortDesc) c = -c;
    } else {
        double ka = numericKey(a), kb = numericKey(b);
        if (ka == 0 && kb != 0) return false;     // missing values last
        if (kb == 0 && ka != 0) return true;
        if (ka != kb) c = (ka < kb) ? -1 : 1;
        if (sortDesc) c = -c;
    }
    if (c != 0) return c < 0;
    return strcasecmp(sortableTitle(a.title), sortableTitle(b.title)) < 0;   // tie-break
}

int libPageCount() {
    return max(1, (viewCount + GRID_PER_PAGE - 1) / GRID_PER_PAGE);
}

// Rebuild the filtered + sorted index list
void rebuildView() {
    free(view);
    view = (int*)ps_malloc(sizeof(int) * max(bookCount, 1));
    viewCount = 0;
    if (!view) {   // out of memory: show an empty grid rather than crash
        Serial.println("Library: out of memory for the view");
        libPage = 0;
        return;
    }
    for (int i = 0; i < bookCount; i++) {
        if (passesFilter(books[i])) view[viewCount++] = i;
    }
    std::sort(view, view + viewCount, bookLess);
    libPage = constrain(libPage, 0, libPageCount() - 1);
}

// ── Parsing / persistence ─────────────────────────────────

// Parse an /api/books body into a new books[] array, carrying over
// covers already in memory. Returns false on bad JSON.
bool parseLibrary(const uint8_t* body, int len) {
    JsonDocument filter;
    JsonObject f = filter["books"].add<JsonObject>();
    for (const char* k : { "id", "title", "author", "current_page", "total_pages",
                           "finished", "last_read", "added", "published" }) {
        f[k] = true;
    }
    JsonDocument doc(&spiRamAllocator);
    DeserializationError e = deserializeJson(doc, (const char*)body, len,
                                             DeserializationOption::Filter(filter));
    if (e) {
        Serial.printf("Library: JSON %s\n", e.c_str());
        return false;
    }
    JsonArray arr = doc["books"].as<JsonArray>();
    int n = arr.size();
    Book* nb = (Book*)ps_calloc(max(n, 1), sizeof(Book));
    if (!nb) return false;

    int cnt = 0;
    for (JsonObject b : arr) {
        if (!b["id"].is<const char*>()) continue;   // can't open a book without an id
        Book& k = nb[cnt++];
        strlcpy(k.id,     b["id"]     | "",         sizeof(k.id));
        strlcpy(k.title,  b["title"]  | "Untitled", sizeof(k.title));
        strlcpy(k.author, b["author"] | "Unknown",  sizeof(k.author));
        k.page      = b["current_page"] | 0;
        k.total     = b["total_pages"]  | 0;
        k.finished  = b["finished"]     | false;
        k.lastRead  = b["last_read"]    | 0;
        k.added     = b["added"]        | 0;
        k.published = b["published"]    | 0;
        int old = findBook(k.id);
        if (old >= 0) {   // keep the cover we already have
            k.cover = books[old].cover;
            k.coverLen = books[old].coverLen;
            k.coverUsed = books[old].coverUsed;
            k.coverFailed = books[old].coverFailed;
            k.coverUnsaved = books[old].coverUnsaved;
            k.coverPix = books[old].coverPix;
            books[old].cover = nullptr;
            books[old].coverPix = nullptr;
        }
    }
    for (int i = 0; i < bookCount; i++) {
        free(books[i].cover);
        freeCoverPix(i);
    }
    free(books);
    books = nb;
    bookCount = cnt;
    rebuildView();
    Serial.printf("Library: %d books\n", bookCount);
    return true;
}

void saveLibraryFS(const uint8_t* body, int len) {
    File f = LittleFS.open(LIB_TMP_FILE, "w");
    if (!f) return;
    bool ok = (int)f.write(body, len) == len;
    f.close();
    if (ok) {
        LittleFS.remove(LIB_FILE);
        ok = LittleFS.rename(LIB_TMP_FILE, LIB_FILE);
    }
    if (!ok) LittleFS.remove(LIB_TMP_FILE);
    Serial.printf("FS: library %s (%d bytes)\n", ok ? "saved" : "save failed", len);
}

// Load the last library list saved on flash (offline library)
bool loadLibraryFS() {
    File f = LittleFS.open(LIB_FILE, "r");
    if (!f) return false;
    int len = f.size();
    uint8_t* buf = len > 0 ? (uint8_t*)ps_malloc(len) : nullptr;
    bool ok = buf && (int)f.read(buf, len) == len;
    f.close();
    if (ok) ok = parseLibrary(buf, len);
    if (ok) libHash = fnv1a(buf, len);
    free(buf);
    Serial.printf("FS: library %s\n", ok ? "loaded" : "not available");
    return ok;
}

// Apply a freshly downloaded list. Saves it to flash if it changed.
bool applyLibraryBody(const uint8_t* body, int len) {
    uint32_t h = fnv1a(body, len);
    libRefreshedAt = millis();
    libOffline = false;
    if (h == libHash && bookCount > 0) return true;   // unchanged
    if (!parseLibrary(body, len)) return false;
    libHash = h;
    saveLibraryFS(body, len);
    cleanupCoversFS();
    return true;
}

// Blocking download of the library (boot / retry paths)
bool loadLibrary(NetErr* err = nullptr) {
    int len = 0;
    uint8_t* body = httpGetToPsram(serverBase() + "/api/books", 15000, &len, err);
    if (!body) return false;
    bool ok = applyLibraryBody(body, len);
    free(body);
    if (!ok) netErrSet(err, "Bad response from server (library)");
    return ok;
}

// ── Covers: RAM + flash ───────────────────────────────────

String coverPath(const char* id) {
    return String(COVER_DIR "/") + id + ".jpg";
}

bool loadCoverFS(int bi) {
    File f = LittleFS.open(coverPath(books[bi].id), "r");
    if (!f) return false;
    int len = f.size();
    uint8_t* buf = len > 0 ? (uint8_t*)ps_malloc(len) : nullptr;
    bool ok = buf && (int)f.read(buf, len) == len;
    f.close();
    if (!ok) { free(buf); return false; }
    books[bi].cover = buf;
    books[bi].coverLen = len;
    return true;
}

void saveCoverFS(int bi) {
    if (LittleFS.totalBytes() - LittleFS.usedBytes() < FS_MIN_FREE) return;   // keep room
    File f = LittleFS.open(coverPath(books[bi].id), "w");
    if (!f) return;
    bool ok = (int)f.write(books[bi].cover, books[bi].coverLen) == books[bi].coverLen;
    f.close();
    if (!ok) LittleFS.remove(coverPath(books[bi].id));
}

// Remove flash covers of books that are no longer in the library
void cleanupCoversFS() {
    File dir = LittleFS.open(COVER_DIR);
    if (!dir || !dir.isDirectory()) return;
    String stale[16];
    int n = 0;
    for (File f = dir.openNextFile(); f && n < 16; f = dir.openNextFile()) {
        String name = f.name();
        int dot = name.lastIndexOf('.');
        if (dot > 0 && findBook(name.substring(0, dot).c_str()) < 0) stale[n++] = name;
    }
    dir.close();
    for (int i = 0; i < n; i++) LittleFS.remove(String(COVER_DIR "/") + stale[i]);
}

// Delete cover folders left by older cover sizes (the folder name carries COVER_H)
void purgeOldCoverDirs() {
    for (;;) {
        File root = LittleFS.open("/");
        if (!root || !root.isDirectory()) return;
        String dir;
        for (File f = root.openNextFile(); f; f = root.openNextFile()) {
            String name = "/" + String(f.name());
            if (f.isDirectory() && name.startsWith("/covers") && name != COVER_DIR) { dir = name; break; }
        }
        root.close();
        if (dir.isEmpty()) return;
        for (;;) {   // remove in batches: deleting while listing skips entries
            String names[32];
            int n = 0;
            File d = LittleFS.open(dir);
            for (File f = d.openNextFile(); f && n < 32; f = d.openNextFile()) names[n++] = f.name();
            d.close();
            if (n == 0) break;
            for (int i = 0; i < n; i++) LittleFS.remove(dir + "/" + names[i]);
        }
        if (!LittleFS.rmdir(dir)) return;
    }
}

// Decoded covers: decoding the JPEG is ~2/3 of the cost of drawing one, so
// covers for the current and next screen are kept decoded (up to 32 KB each)
// and the next screen's are prepared while the panel is refreshing.
void freeCoverPix(int bi) {
    delete books[bi].coverPix;
    books[bi].coverPix = nullptr;
}

// Pixel size of a JPEG from its SOF header. Leaves w/h alone on failure.
bool jpegSize(const uint8_t* d, int len, int* w, int* h) {
    if (!d || len < 4 || d[0] != 0xFF || d[1] != 0xD8) return false;
    int i = 2;
    while (i + 9 < len) {
        if (d[i] != 0xFF) return false;
        uint8_t m = d[i + 1];
        if (m == 0xFF) { i++; continue; }   // fill byte
        if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
            int hh = d[i + 5] << 8 | d[i + 6], ww = d[i + 7] << 8 | d[i + 8];
            if (ww <= 0 || hh <= 0) return false;
            *w = ww; *h = hh;
            return true;
        }
        i += 2 + (d[i + 2] << 8 | d[i + 3]);
    }
    return false;
}

// Size the cover is drawn at: the JPEG's own size (the server fits it in
// CELL_W x COVER_H), or the whole box if unknown
void coverSize(const Book& b, int* w, int* h) {
    *w = CELL_W; *h = COVER_H;
    if (b.coverPix) { *w = b.coverPix->width(); *h = b.coverPix->height(); }
    else if (b.cover) jpegSize(b.cover, b.coverLen, w, h);
    *w = min(*w, CELL_W); *h = min(*h, COVER_H);
}

bool decodeCoverPix(int bi) {
    Book& b = books[bi];
    if (b.coverPix) return true;
    if (!b.cover) return false;
    int w, h;
    coverSize(b, &w, &h);
    LGFX_Sprite* sp = new LGFX_Sprite();
    sp->setPsram(true);
    sp->setColorDepth(lgfx::grayscale_8bit);
    if (!sp->createSprite(w, h)) { delete sp; return false; }
    sp->fillSprite(TFT_WHITE);
    sp->drawJpg(b.cover, b.coverLen, 0, 0, w, h, 0, 0, 1.0f, 0.0f, datum_t::middle_center);
    b.coverPix = sp;
    return true;
}

// Make sure a book's cover is in RAM if we have it anywhere locally
bool ensureCover(int bi) {
    if (books[bi].cover) return true;
    return loadCoverFS(bi);
}

bool isVisible(int bi) {
    for (int s = 0; s < GRID_PER_PAGE; s++) {
        int v = libPage * GRID_PER_PAGE + s;
        if (v < viewCount && view[v] == bi) return true;
    }
    return false;
}

// Bound cover RAM: drop the least recently shown covers not on screen
void evictCovers() {
    int inRam = 0;
    for (int i = 0; i < bookCount; i++) if (books[i].cover) inRam++;
    while (inRam > COVER_RAM_MAX) {
        int victim = -1;
        for (int i = 0; i < bookCount; i++) {
            if (!books[i].cover || isVisible(i)) continue;
            if (victim < 0 || books[i].coverUsed < books[victim].coverUsed) victim = i;
        }
        if (victim < 0) break;
        if (books[victim].coverUnsaved) saveCoverFS(victim);
        books[victim].coverUnsaved = false;
        free(books[victim].cover);
        freeCoverPix(victim);
        books[victim].cover = nullptr;
        books[victim].coverLen = 0;
        inRam--;
    }
}

// Tell the worker which covers to download: this screen first, then the next
void setCoverWants() {
    // Keep decoded covers only for the previous, current and next screens
    int keepFrom = max(0, (libPage - 1) * GRID_PER_PAGE);
    int keepTo   = min(viewCount, (libPage + 2) * GRID_PER_PAGE);
    for (int v = 0; v < viewCount; v++) {
        if ((v < keepFrom || v >= keepTo) && books[view[v]].coverPix) freeCoverPix(view[v]);
    }
    for (int i = 0; i < bookCount; i++) {   // books filtered out of the view
        if (books[i].coverPix && !passesFilter(books[i])) freeCoverPix(i);
    }

    xSemaphoreTake(coverWantMutex, portMAX_DELAY);
    coverWantCount = 0;
    coverWantNext = 0;
    for (int v = libPage * GRID_PER_PAGE;
         v < min(viewCount, (libPage + 2) * GRID_PER_PAGE) && coverWantCount < COVER_WANT_MAX; v++) {
        int bi = view[v];
        if (books[bi].coverFailed) continue;
        if (ensureCover(bi)) { decodeCoverPix(bi); continue; }
        strlcpy(coverWant[coverWantCount++], books[bi].id, sizeof(coverWant[0]));
    }
    bool any = coverWantCount > 0;
    xSemaphoreGive(coverWantMutex);
    evictCovers();
    if (any) startLibraryWork();
}

// ── Offline helpers ───────────────────────────────────────

// Can this book be opened without the network? (its page is saved on flash)
bool openableOffline(int bi) {
    return books[bi].total > 0 && strcmp(fsPageBook, books[bi].id) == 0;
}

// ── Drawing ───────────────────────────────────────────────

int cellX(int slot) { return GRID_X0 + (slot % GRID_COLS) * (CELL_W + CELL_GAP_X); }
int cellY(int slot) { return GRID_Y0 + (slot / GRID_COLS) * (CELL_H + CELL_GAP_Y); }

// Filled pixels of a progress bar w wide; -1 = no bar (not started)
int barFill(const Book& b, int w) {
    if (b.finished) return w;
    if (b.page <= 0) return -1;
    if (b.total <= 0) return 4;   // started, length not known yet
    return constrain((int)(w * bookProgress(b)), 4, w);
}

String pillLabel() {
    String s = SORT_NAMES[sortKey];
    if (filterMode != FILTER_ALL) s += String(" - ") + FILTER_NAMES[filterMode];
    return s;
}

void drawPill(bool open) {
    String label = pillLabel();
    M5.Display.setFont(F_LABEL);
    if (M5.Display.textWidth(label) > PILL_MAX_TEXT_W) M5.Display.setFont(F_SMALLB);
    int tw = M5.Display.textWidth(label);
    int w = tw + 48, h = 40;
    int x = SCREEN_W - 18 - w, y = 12;
    pillX0 = x;
    M5.Display.fillRect(x - 4, y - 2, w + 8, h + 4, TFT_WHITE);
    uint16_t fg = open ? TFT_WHITE : TFT_BLACK, bg = open ? TFT_BLACK : TFT_WHITE;
    M5.Display.fillRoundRect(x, y, w, h, h / 2, TFT_BLACK);
    if (!open) M5.Display.fillRoundRect(x + 2, y + 2, w - 4, h - 4, h / 2 - 2, TFT_WHITE);
    M5.Display.setTextColor(fg, bg);
    M5.Display.setTextDatum(middle_left);
    M5.Display.drawString(label, x + 16, y + h / 2 + 1);
    int cx = x + w - 20, cy = y + h / 2;
    if (open) M5.Display.fillTriangle(cx - 6, cy + 3, cx + 6, cy + 3, cx, cy - 4, fg);
    else      M5.Display.fillTriangle(cx - 6, cy - 3, cx + 6, cy - 3, cx, cy + 4, fg);
    M5.Display.setTextDatum(top_left);
}

void drawLibHeader() {
    M5.Display.setTextColor(TFT_BLACK, TFT_WHITE);
    M5.Display.setFont(F_TITLE);
    M5.Display.drawString("Library", 22, 16);
    if (libOffline) {
        int x = 22 + M5.Display.textWidth("Library") + 14;
        M5.Display.setFont(F_SMALL);
        M5.Display.setTextColor(TFT_DARKGREY, TFT_WHITE);
        M5.Display.drawString("Offline", x, 30);
        M5.Display.setTextColor(TFT_BLACK, TFT_WHITE);
    }
    drawPill(menuOpen);
    M5.Display.fillRect(0, HDR_H - 3, SCREEN_W, 3, TFT_BLACK);
}

// Where a book's cover sits in its cell: centred, bottom-aligned in the box
void coverRect(int slot, int bi, int* cx, int* cy, int* cw, int* ch) {
    coverSize(books[bi], cw, ch);
    *cx = cellX(slot) + (CELL_W - *cw) / 2;
    *cy = cellY(slot) + COVER_H - *ch;
}

void drawCellCover(int slot, int bi) {
    Book& b = books[bi];
    if (b.cover) {
        b.coverUsed = ++coverTick;
        decodeCoverPix(bi);
    }
    int x, y, w, h;
    coverRect(slot, bi, &x, &y, &w, &h);
    if (b.coverPix) {
        b.coverPix->pushSprite(&M5.Display, x, y);
    } else if (b.cover) {   // out of memory: draw straight from the JPEG
        M5.Display.fillRect(x, y, w, h, TFT_WHITE);
        M5.Display.drawJpg(b.cover, b.coverLen, x, y, w, h, 0, 0, 1.0f, 0.0f, datum_t::middle_center);
    } else {
        M5.Display.fillRect(x, y, w, h, GRAY_LIGHT);
    }
    M5.Display.drawRect(x, y, w, h, TFT_BLACK);

    if (libOffline && !openableOffline(bi)) {   // can't open this one right now
        int by = y + h - 34;
        M5.Display.fillRect(x + 6, by, w - 12, 28, TFT_WHITE);
        M5.Display.drawRect(x + 6, by, w - 12, 28, TFT_BLACK);
        M5.Display.setFont(F_SMALL);
        M5.Display.setTextColor(TFT_BLACK, TFT_WHITE);
        M5.Display.setTextDatum(middle_center);
        M5.Display.drawString("Needs WiFi", x + w / 2, by + 14);
        M5.Display.setTextDatum(top_left);
    }
}

// Cover, then a progress bar as wide as the cover (none until started),
// then the title in up to 2 lines from the cover's left edge
void drawCell(int slot, int bi) {
    const Book& b = books[bi];
    M5.Display.fillRect(cellX(slot), cellY(slot), CELL_W, CELL_H, TFT_WHITE);
    drawCellCover(slot, bi);
    int x, y, w, h;
    coverRect(slot, bi, &x, &y, &w, &h);

    int by = cellY(slot) + COVER_H + BAR_GAP;
    int fill = barFill(b, w);
    if (fill >= 0) {
        M5.Display.fillRect(x, by, w, BAR_H, GRAY_LIGHT);
        M5.Display.fillRect(x, by, fill, BAR_H, TFT_BLACK);
    }

    M5.Display.setFont(F_SMALLB);
    M5.Display.setTextColor(TFT_BLACK, TFT_WHITE);
    char lines[2][48];
    int n = wordWrap(b.title, cellX(slot) + CELL_W - x, 2, lines);
    int ty = by + BAR_H + TITLE_GAP;
    for (int l = 0; l < n; l++) M5.Display.drawString(lines[l], x, ty + l * TITLE_LINE_H);
}

void drawLibFooter() {
    M5.Display.fillRect(0, FTR_Y, SCREEN_W, SCREEN_H - FTR_Y, TFT_WHITE);
    M5.Display.fillRect(0, FTR_Y, SCREEN_W, 2, TFT_BLACK);
    int cy = FTR_Y + (SCREEN_H - FTR_Y) / 2;
    int pages = libPageCount();
    bool hasPrev = libPage > 0, hasNext = libPage < pages - 1;

    M5.Display.setFont(F_LABEL);
    M5.Display.setTextDatum(middle_left);
    uint16_t c = hasPrev ? TFT_BLACK : TFT_LIGHTGREY;
    M5.Display.fillTriangle(30, cy, 42, cy - 9, 42, cy + 9, c);
    M5.Display.setTextColor(c, TFT_WHITE);
    M5.Display.drawString("Prev", 52, cy + 1);

    c = hasNext ? TFT_BLACK : TFT_LIGHTGREY;
    M5.Display.setTextDatum(middle_right);
    M5.Display.setTextColor(c, TFT_WHITE);
    M5.Display.drawString("Next", SCREEN_W - 52, cy + 1);
    M5.Display.fillTriangle(SCREEN_W - 30, cy, SCREEN_W - 42, cy - 9, SCREEN_W - 42, cy + 9, c);

    char ind[24];
    snprintf(ind, sizeof(ind), "%d / %d", libPage + 1, pages);
    M5.Display.setTextDatum(middle_center);
    M5.Display.setTextColor(TFT_BLACK, TFT_WHITE);
    M5.Display.drawString(ind, SCREEN_W / 2, cy + 1);
    M5.Display.setTextDatum(top_left);
}

// Short message in the footer centre (until the next redraw)
void libToast(const char* text) {
    resetFont();
    M5.Display.setEpdMode(epd_fast);
    int cy = FTR_Y + (SCREEN_H - FTR_Y) / 2;
    M5.Display.fillRect(150, FTR_Y + 4, SCREEN_W - 300, SCREEN_H - FTR_Y - 6, TFT_WHITE);
    M5.Display.setFont(F_LABEL);
    M5.Display.setTextDatum(middle_center);
    M5.Display.setTextColor(TFT_BLACK, TFT_WHITE);
    M5.Display.drawString(text, SCREEN_W / 2, cy + 1);
    M5.Display.display();
}

// Hash of what the current screen shows, to skip no-op redraws
uint32_t visibleSignature() {
    uint32_t h = fnv1a(&libPage, sizeof(libPage));
    int hdr[5] = { viewCount, (int)sortKey, (int)sortDesc, (int)filterMode, (int)libOffline };
    h = fnv1a(hdr, sizeof(hdr), h);
    for (int s = 0; s < GRID_PER_PAGE; s++) {
        int v = libPage * GRID_PER_PAGE + s;
        if (v >= viewCount) break;
        const Book& b = books[view[v]];
        int vals[3] = { barFill(b, CELL_W), b.page, (int)(libOffline && !openableOffline(view[v])) };
        h = fnv1a(b.id, strlen(b.id), h);
        h = fnv1a(b.title, strlen(b.title), h);
        h = fnv1a(vals, sizeof(vals), h);
    }
    return h;
}

void drawLibrary() {
    resetFont();
    M5.Display.setEpdMode(epd_quality);
    M5.Display.fillScreen(TFT_WHITE);
    drawLibHeader();

    if (bookCount == 0) {
        M5.Display.setFont(F_LABEL);
        M5.Display.setTextColor(TFT_DARKGREY, TFT_WHITE);
        M5.Display.setTextDatum(middle_center);
        M5.Display.drawString("Loading library...", SCREEN_W / 2, SCREEN_H / 2);
    } else if (viewCount == 0) {
        M5.Display.setTextDatum(middle_center);
        M5.Display.setFont(F_LABEL);
        M5.Display.setTextColor(TFT_BLACK, TFT_WHITE);
        M5.Display.drawString("No books here", SCREEN_W / 2, SCREEN_H / 2 - 20);
        M5.Display.setFont(F_SMALL);
        M5.Display.setTextColor(TFT_DARKGREY, TFT_WHITE);
        M5.Display.drawString("Tap the menu above to show other books", SCREEN_W / 2, SCREEN_H / 2 + 16);
    } else {
        for (int s = 0; s < GRID_PER_PAGE; s++) {
            int v = libPage * GRID_PER_PAGE + s;
            if (v >= viewCount) break;
            ensureCover(view[v]);
            drawCell(s, view[v]);
        }
    }
    drawLibFooter();
    M5.Display.display();
    coverRefreshPending = false;   // this refresh showed them
    libDrawnSig = visibleSignature();
}

// ── Sort / filter dropdown ────────────────────────────────

void drawMenu() {
    resetFont();
    M5.Display.setEpdMode(epd_fast);
    drawPill(true);
    M5.Display.fillRect(MENU_X + 6, MENU_Y + 6, MENU_W, MENU_H, TFT_BLACK);   // shadow
    M5.Display.fillRect(MENU_X, MENU_Y, MENU_W, MENU_H, TFT_WHITE);
    for (int i = 0; i < 3; i++) M5.Display.drawRect(MENU_X + i, MENU_Y + i, MENU_W - 2 * i, MENU_H - 2 * i, TFT_BLACK);

    M5.Display.setFont(F_SMALLB);
    M5.Display.setTextColor(TFT_DARKGREY, TFT_WHITE);
    M5.Display.drawString("SORT BY", MENU_X + 20, MENU_Y + 14);

    for (int i = 0; i < SORT_COUNT; i++) {
        int y = MENU_ITEMS_Y + i * MENU_ITEM_H;
        bool on = (i == sortKey);
        M5.Display.drawFastHLine(MENU_X + 3, y, MENU_W - 6, TFT_LIGHTGREY);
        int cx = MENU_X + 30, cy = y + MENU_ITEM_H / 2;
        M5.Display.drawCircle(cx, cy, 9, TFT_BLACK);
        M5.Display.drawCircle(cx, cy, 8, TFT_BLACK);
        if (on) M5.Display.fillCircle(cx, cy, 5, TFT_BLACK);
        M5.Display.setFont(on ? F_LABEL : F_BODY);
        M5.Display.setTextColor(TFT_BLACK, TFT_WHITE);
        M5.Display.setTextDatum(middle_left);
        M5.Display.drawString(SORT_NAMES[i], MENU_X + 50, cy + 1);
        if (on) {   // direction tag; tap the selected row again to flip it
            const char* dir;
            bool text = (i == SORT_TITLE || i == SORT_AUTHOR);
            if (text)                  dir = sortDesc ? "Z-A" : "A-Z";
            else if (i == SORT_PROGRESS) dir = sortDesc ? "most" : "least";
            else                       dir = sortDesc ? "newest" : "oldest";
            M5.Display.setFont(F_SMALLB);
            int tw = M5.Display.textWidth(dir);
            int bx = MENU_X + MENU_W - 20 - tw - 26;
            M5.Display.drawRoundRect(bx, cy - 13, tw + 26, 26, 5, TFT_BLACK);
            int tx = bx + 8;
            if (sortDesc) M5.Display.fillTriangle(tx, cy - 3, tx + 8, cy - 3, tx + 4, cy + 4, TFT_BLACK);
            else          M5.Display.fillTriangle(tx, cy + 3, tx + 8, cy + 3, tx + 4, cy - 4, TFT_BLACK);
            M5.Display.drawString(dir, tx + 13, cy + 1);
        }
        M5.Display.setTextDatum(top_left);
    }

    M5.Display.setFont(F_SMALLB);
    M5.Display.setTextColor(TFT_DARKGREY, TFT_WHITE);
    M5.Display.drawString("SHOW", MENU_X + 20, MENU_SEG_Y - 30);
    int segW = (MENU_W - 40) / FILTER_COUNT;
    for (int i = 0; i < FILTER_COUNT; i++) {
        int x = MENU_X + 20 + i * segW;
        bool on = (i == filterMode);
        if (on) M5.Display.fillRect(x, MENU_SEG_Y, segW, MENU_SEG_H, TFT_BLACK);
        M5.Display.drawRect(x, MENU_SEG_Y, segW + 1, MENU_SEG_H, TFT_BLACK);
        M5.Display.drawRect(x + 1, MENU_SEG_Y + 1, segW - 1, MENU_SEG_H - 2, TFT_BLACK);
        M5.Display.setTextColor(on ? TFT_WHITE : TFT_BLACK, on ? TFT_BLACK : TFT_WHITE);
        M5.Display.setTextDatum(middle_center);
        M5.Display.drawString(FILTER_NAMES[i], x + segW / 2, MENU_SEG_Y + MENU_SEG_H / 2 + 1);
    }
    M5.Display.display();
}

void openMenu() {
    menuOpen = true;
    drawMenu();
}

void closeMenu() {
    menuOpen = false;
    drawLibrary();
    setCoverWants();
}

// Handle a tap while the dropdown is open
void menuTap(int x, int y) {
    bool inPanel = x >= MENU_X && x < MENU_X + MENU_W && y >= MENU_Y && y < MENU_Y + MENU_H;
    if (!inPanel) {   // tap outside (incl. the pill) closes it
        closeMenu();
        return;
    }
    if (y >= MENU_ITEMS_Y && y < MENU_ITEMS_Y + SORT_COUNT * MENU_ITEM_H) {
        int i = (y - MENU_ITEMS_Y) / MENU_ITEM_H;
        if (i == sortKey) sortDesc = !sortDesc;
        else { sortKey = (SortKey)i; sortDesc = SORT_DEFAULT_DESC[i]; }
    } else if (y >= MENU_SEG_Y && y < MENU_SEG_Y + MENU_SEG_H) {
        int segW = (MENU_W - 40) / FILTER_COUNT;
        int i = constrain((x - MENU_X - 20) / segW, 0, FILTER_COUNT - 1);
        filterMode = (FilterMode)i;
    } else {
        return;   // labels / padding: ignore
    }
    libPage = 0;
    rebuildView();
    closeMenu();
}

// ── Navigation & input ────────────────────────────────────

void libraryPrevScreen() {
    if (menuOpen || libPage <= 0) return;
    libPage--;
    drawLibrary();
    setCoverWants();
}

void libraryNextScreen() {
    if (menuOpen || libPage >= libPageCount() - 1) return;
    libPage++;
    drawLibrary();
    setCoverWants();
}

// Grid slot under a tap, or -1
int slotAt(int x, int y) {
    for (int s = 0; s < GRID_PER_PAGE; s++) {
        int cx = cellX(s), cy = cellY(s);
        if (x >= cx - CELL_GAP_X / 2 && x < cx + CELL_W + CELL_GAP_X / 2 &&
            y >= cy && y < cy + CELL_H + CELL_GAP_Y) return s;
    }
    return -1;
}

void onLibraryTap(int x, int y) {
    if (menuOpen) { menuTap(x, y); return; }
    if (y < HDR_H) {
        if (x >= pillX0 - 10) openMenu();
        return;
    }
    if (y >= FTR_Y) {
        if (x < SCREEN_W / 3) libraryPrevScreen();
        else if (x > SCREEN_W * 2 / 3) libraryNextScreen();
        return;
    }
    int s = slotAt(x, y);
    int v = libPage * GRID_PER_PAGE + s;
    if (s < 0 || v >= viewCount) return;
    int bi = view[v];
    if (libOffline) {
        if (openableOffline(bi)) { openBookOffline(bi); return; }
        libToast("Needs WiFi");
        requestLibraryRefresh();   // maybe it's back
        startLibraryWork();
        return;
    }
    openBook(bi);
}

// Show the library (from memory), then refresh it in the background
void enterLibrary(bool refresh) {
    state = S_LIBRARY;
    menuOpen = false;
    lastActivity = millis();
    if (bookCount > 0) rebuildView();
    drawLibrary();
    setCoverWants();
    if (refresh) {
        requestLibraryRefresh();
        startLibraryWork();
    }
}

// ── Results from the worker (main loop) ───────────────────

void onLibraryList(LibListMsg& m) {
    if (!m.body) {
        Serial.printf("Library refresh failed: %s\n", m.err.msg);
        if (bookCount == 0) {
            if (state == S_LIBRARY) enterLibraryError(m.err);
            return;
        }
        bool changed = !libOffline;
        libOffline = true;
        if (changed && state == S_LIBRARY && !menuOpen) drawLibrary();
        return;
    }
    bool ok = applyLibraryBody(m.body, m.len);
    free(m.body);
    if (!ok) return;
    if (state == S_LIBRARY && !menuOpen) {
        if (visibleSignature() != libDrawnSig) drawLibrary();
        setCoverWants();
    }
}

bool visibleCoversReady() {
    for (int s = 0; s < GRID_PER_PAGE; s++) {
        int v = libPage * GRID_PER_PAGE + s;
        if (v < viewCount && !books[view[v]].cover && !books[view[v]].coverFailed) return false;
    }
    return true;
}

// Write one downloaded cover to flash. Done from the main loop once the
// covers on screen have been shown, so flash writes don't delay them.
void saveOneCover() {
    for (int i = 0; i < bookCount; i++) {
        if (books[i].coverUnsaved && books[i].cover) {
            saveCoverFS(i);
            books[i].coverUnsaved = false;
            return;
        }
    }
}

void flushCovers() {
    if (!coverRefreshPending) return;
    if (state != S_LIBRARY || menuOpen) { coverRefreshPending = false; return; }
    if (!visibleCoversReady() && millis() - coverPendingSince < COVER_BATCH_MAX_MS) return;
    M5.Display.setEpdMode(epd_quality);
    M5.Display.display();
    coverRefreshPending = false;
}

void onCover(CoverMsg& c) {
    int bi = findBook(c.id);
    if (bi < 0) { free(c.data); return; }
    if (!c.data) { books[bi].coverFailed = true; return; }
    free(books[bi].cover);
    freeCoverPix(bi);
    books[bi].cover = c.data;
    books[bi].coverLen = c.len;
    books[bi].coverUnsaved = true;   // written to flash later (saveOneCover)
    if (state == S_LIBRARY && !menuOpen) {
        for (int s = 0; s < GRID_PER_PAGE; s++) {
            int v = libPage * GRID_PER_PAGE + s;
            if (v < viewCount && view[v] == bi) {
                resetFont();
                drawCell(s, bi);   // the cover's size moves the bar and title
                if (!coverRefreshPending) coverPendingSince = millis();
                coverRefreshPending = true;
                break;
            }
        }
    }
    evictCovers();
}

void pollLibrary() {
    LibListMsg m;
    while (xQueueReceive(libListQueue, &m, 0) == pdTRUE) onLibraryList(m);
    CoverMsg c;
    while (xQueueReceive(coverQueue, &c, 0) == pdTRUE) onCover(c);
    flushCovers();
    if (!coverRefreshPending) saveOneCover();
}

// Work light sleep would cut off (it stops the worker and the radio)
bool backgroundWorkPending() {
    if (workerBusy) return true;
    if (state == S_READING) {
        return !prefetchDone || !progressSynced || syncNeeded || serverCheckNeeded
            || uxQueueMessagesWaiting(driftQueue) > 0;
    }
    if (state == S_LIBRARY) {
        if (coverRefreshPending || uxQueueMessagesWaiting(libListQueue) > 0
            || uxQueueMessagesWaiting(coverQueue) > 0) return true;
        if (libWorkRunning && (libRefreshWanted || coverWantNext < coverWantCount)) return true;
        for (int i = 0; i < bookCount; i++) {
            if (books[i].coverUnsaved) return true;
        }
    }
    return false;
}

void initLibrary() {
    coverWantMutex = xSemaphoreCreateMutex();
    libListQueue = xQueueCreate(1, sizeof(LibListMsg));
    coverQueue = xQueueCreate(4, sizeof(CoverMsg));
    purgeOldCoverDirs();
    if (!LittleFS.exists(COVER_DIR)) LittleFS.mkdir(COVER_DIR);
    Preferences prefs;
    prefs.begin("reader", true);
    prefs.getString("jpgBook", fsPageBook, sizeof(fsPageBook));
    fsPage = prefs.getInt("jpgPage", -1);
    prefs.end();
}

// ═══════════════════════════════════════════════════════════
//  READING
// ═══════════════════════════════════════════════════════════

// Open a book whose current page is saved on flash, without the network
bool openBookOffline(int idx) {
    int len = 0;
    uint8_t* data = loadPageFromFS(books[idx].id, fsPage, &len);
    if (!data) {
        libToast("Needs WiFi");
        return false;
    }
    stopPrefetch();
    strlcpy(curBookId,    books[idx].id,    sizeof(curBookId));
    strlcpy(curBookTitle, books[idx].title, sizeof(curBookTitle));
    curPage = fsPage;
    totalPages = books[idx].total;
    curBookIsPdf = false;
    Serial.printf("Book (offline): %s page %d/%d\n", curBookTitle, curPage + 1, totalPages);

    cacheClear();
    beginReading(false);
    requestFullRefresh();
    drawPageImage(data, len);
    cacheStore(curPage, data, len, curPage);
    displayedPage = curPage;
    trustServerPage = false;      // our saved page wins; pushed when back online
    serverCheckNeeded = true;
    startPrefetch();
    return true;
}

bool openBook(int idx) {
    libWorkRunning = false;       // stop cover downloads; reading takes over
    state = S_LOADING;
    // A toast, not a full-screen message: the page can't be drawn until the
    // panel finishes this update, and a full quality refresh is slow
    libToast("Opening...");

    if (!connectWiFi()) {
        curBookId[0] = '\0';
        NetErr err;
        netErrWifi(&err);
        enterError("No WiFi", err.msg);
        return false;
    }

    // Opened before: the library list has its page count and position, so
    // skip the metadata request and fetch the page straight away. The worker
    // then checks the server's copy (drift check), which also fills in
    // is_pdf, and follows the server if its page differs.
    bool known = books[idx].total > 0;
    if (known) {
        totalPages   = books[idx].total;
        curBookIsPdf = false;
        curPage      = constrain(books[idx].page, 0, totalPages - 1);
    } else {
        BookMeta meta;
        NetErr err;
        if (!fetchBookMeta(books[idx].id, 30000, &meta, &err)) {
            curBookId[0] = '\0';
            enterError("Failed to open", err.msg);
            return false;
        }
        totalPages = meta.totalPages;
        curBookIsPdf = meta.isPdf;
        curPage    = constrain(meta.currentPage, 0, totalPages - 1);
    }

    strlcpy(curBookId,    books[idx].id,    sizeof(curBookId));
    strlcpy(curBookTitle, books[idx].title,  sizeof(curBookTitle));

    Serial.printf("Book: %s — %d pages, resume %d%s\n", curBookTitle, totalPages, curPage,
                  known ? " (from library)" : "");

    cacheClear();
    beginReading(known);
    if (known) {
        trustServerPage = true;      // the list may be stale: the server's page wins
        serverCheckNeeded = true;
    }

    // Show page (will fetch directly if not cached yet)
    bool ok = showPage(curPage);

    // Start background prefetch
    startPrefetch();

    return ok;
}

// Enter reading state for curBookId/curPage. `synced` = server already has curPage.
void beginReading(bool synced) {
    requestFullRefresh();
    lastSyncedPage = synced ? curPage : -1;
    displayedPage = -1;
    waitingPage = -1;
    trustServerPage = false;
    state = S_READING;
    prefetchDone = false;
    progressSynced = synced;
}

// Re-center prefetch on the current page and wake the worker
void kickPrefetch() {
    prefetchCenter = curPage;
    if (prefetchTask) xTaskNotifyGive(prefetchTask);
}

// E-ink refresh policy for pages: GLR16 (no flashing, see it8951 below) for
// normal page turns, with a full quality refresh (GC16, flashes) every
// FULL_REFRESH_EVERY turns to clear ghosting, on book open/restore, and
// always for PDFs. Both take the same ~460 ms.
void requestFullRefresh() {
    turnsSinceFullRefresh = FULL_REFRESH_EVERY;
}

// Pages come in two formats (see the server's get_page_g4):
//  - "g4": 16 gray levels, 4 bits per pixel, zlib-compressed, ~20 KB.
//    Used for text pages; ~5x smaller than JPEG, so much faster to download.
//  - JPEG: PDF and full-page image pages (and old servers).
#define G4_HDR_LEN 8   // "G4", version 1, 0, width u16 LE, height u16 LE

bool isG4(const uint8_t* data, int len) {
    return len > G4_HDR_LEN && data[0] == 'G' && data[1] == '4' && data[2] == 1;
}

// Inflate a g4 page into a reusable PSRAM bitmap. Returns nullptr if it's
// malformed. Main loop only (static buffers).
const uint8_t* decodeG4(const uint8_t* data, int len) {
    static uint8_t* pix = nullptr;
    static tinfl_decompressor* inflator = nullptr;
    const size_t pixLen = SCREEN_W * SCREEN_H / 2;
    int w = data[4] | (data[5] << 8);
    int h = data[6] | (data[7] << 8);
    if (w != SCREEN_W || h != SCREEN_H) {
        Serial.printf("Page: unexpected g4 size %dx%d\n", w, h);
        return nullptr;
    }
    if (!pix) pix = (uint8_t*)ps_malloc(pixLen);
    // ~11 KB of tables: too big for the loop task's stack
    if (!inflator) inflator = (tinfl_decompressor*)malloc(sizeof(tinfl_decompressor));
    if (!pix || !inflator) return nullptr;

    tinfl_init(inflator);
    size_t inLen = len - G4_HDR_LEN, outLen = pixLen;
    tinfl_status st = tinfl_decompress(inflator, data + G4_HDR_LEN, &inLen, pix, pix, &outLen,
                                       TINFL_FLAG_PARSE_ZLIB_HEADER |
                                       TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    if (st != TINFL_STATUS_DONE || outLen != pixLen) {
        Serial.printf("Page: g4 inflate failed (status %d, %u bytes)\n", (int)st, (unsigned)outLen);
        return nullptr;
    }
    return pix;
}

// Direct IT8951 access, for two things M5GFX doesn't offer:
//  - Writing a 4-bit image as is. pushGrayscaleImage() expands every pixel
//    to RGB, dithers it and packs it back into 4 bits (~320 ms a page). g4
//    rows already are the IT8951's 4bpp load format (left pixel in the high
//    nibble, 0 = black), so they go straight from the decode buffer (~60 ms).
//  - The GLR16 update mode (M5GFX maps only GC16/GL16/DU/DU4). It takes the
//    same ~460 ms as GL16 and ghosted a little less in a blind test on this
//    panel (GLD16 was clearly worse), so normal page turns use it.
// The panel helpers needed are private members of lgfx::Panel_IT8951. An
// explicit template instantiation may name private members, and the friend
// function it defines hands out the member pointer. Written against M5GFX
// 0.2.19: if a signature changes, this stops compiling rather than misbehaving.
namespace it8951 {
using Panel = lgfx::Panel_IT8951;

template <typename Tag, typename Tag::type Member>
struct Grant { friend typename Tag::type get(Tag) { return Member; } };

#define IT8951_PRIVATE(name, ...)                                                   \
    struct name##_tag { using type = __VA_ARGS__; friend type get(name##_tag); };  \
    template struct Grant<name##_tag, &Panel::name>;

IT8951_PRIVATE(_set_area,      bool (Panel::*)(uint32_t, uint32_t, uint32_t, uint32_t))
IT8951_PRIVATE(_wait_busy,     bool (Panel::*)(uint32_t))
IT8951_PRIVATE(_write_command, bool (Panel::*)(uint16_t))
IT8951_PRIVATE(_write_args,    bool (Panel::*)(uint16_t, uint16_t*, int32_t))
IT8951_PRIVATE(_range_new,     lgfx::range_rect_t Panel::*)   // drawn, not yet shown
IT8951_PRIVATE(_range_old,     lgfx::range_rect_t Panel::*)   // last update started
IT8951_PRIVATE(_tar_memaddr,   uint32_t Panel::*)             // image buffer address
#undef IT8951_PRIVATE

const uint16_t CMD_LD_IMG_END   = 0x0022;
const uint16_t CMD_DPY_BUF_AREA = 0x0037;
const uint16_t MODE_GLR16       = 4;

Panel* panel() { return static_cast<Panel*>(M5.Display.getPanel()); }

// Write a full-screen 4bpp image (SCREEN_W / 2 bytes a row, top row first)
// into the image buffer. Like M5GFX's own writes, it first waits for an
// update still running over the same area. Assumes display rotation 0.
bool pushPage4(const uint8_t* pix) {
    const int rowBytes = SCREEN_W / 2;
    static uint8_t* row = nullptr;   // "write data" preamble + one row
    if (!row) {
        row = (uint8_t*)heap_caps_malloc(rowBytes + 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        if (!row) return false;
        row[0] = row[1] = 0;
    }
    Panel* p = panel();
    lgfx::IBus* bus = p->getBus();
    M5.Display.startWrite();
    (p->*get(_set_area_tag{}))(0, 0, SCREEN_W, SCREEN_H);
    for (int y = 0; y < SCREEN_H; y++) {
        memcpy(row + 2, pix + y * rowBytes, rowBytes);
        if (!(p->*get(_wait_busy_tag{}))(4096)) {   // controller stuck: don't wait 4 s a row
            Serial.println("IT8951: busy timeout, page write abandoned");
            break;
        }
        bus->writeBytes(row, rowBytes + 2, true, false);
    }
    (p->*get(_write_command_tag{}))(CMD_LD_IMG_END);
    M5.Display.endWrite();
    return true;
}

// Start an update of everything drawn since the last one, as M5GFX's
// display() does, but in any IT8951 update mode. Only used for full pages
// (M5GFX also widens updates narrower than 4 px, which can hang the IT8951).
void display(uint16_t mode) {
    Panel* p = panel();
    lgfx::range_rect_t& pending = p->*get(_range_new_tag{});
    if (pending.empty()) return;
    uint32_t addr = p->*get(_tar_memaddr_tag{});
    uint16_t args[7] = {
        (uint16_t)pending.left, (uint16_t)pending.top,
        (uint16_t)(pending.right - pending.left + 1), (uint16_t)(pending.bottom - pending.top + 1),
        mode, (uint16_t)addr, (uint16_t)(addr >> 16),
    };
    M5.Display.startWrite();
    p->*get(_range_old_tag{}) = pending;   // later writes there wait for this update
    (p->*get(_write_args_tag{}))(CMD_DPY_BUF_AREA, args, 7);
    pending.left = pending.top = INT16_MAX;
    pending.right = pending.bottom = 0;
    M5.Display.endWrite();
}
}  // namespace it8951

// Draw a full-screen page (g4 or JPEG), plus the battery level when it's low
void drawPageImage(const uint8_t* data, int len) {
    resetFont();
    bool full = curBookIsPdf || ++turnsSinceFullRefresh >= FULL_REFRESH_EVERY;
    if (full) turnsSinceFullRefresh = 0;
    M5.Display.setEpdMode(full ? epd_quality : epd_text);
    if (isG4(data, len)) {
        const uint8_t* pix = decodeG4(data, len);
        if (pix && it8951::pushPage4(pix)) {
            // written
        } else if (pix) {
            M5.Display.pushGrayscaleImage(0, 0, SCREEN_W, SCREEN_H, pix,
                                          lgfx::color_depth_t::grayscale_4bit,
                                          TFT_WHITE, TFT_BLACK);
        } else {
            M5.Display.fillScreen(TFT_WHITE);
            M5.Display.setTextSize(3);
            M5.Display.setTextColor(TFT_BLACK, TFT_WHITE);
            drawCentered("Bad page data", SCREEN_H / 2);
        }
    } else {
        M5.Display.drawJpg(data, len, 0, 0, SCREEN_W, SCREEN_H);
    }

    // Battery level (top-left), only when it's getting low
    if (battShown) {
        char battStr[8];
        snprintf(battStr, sizeof(battStr), "%d%%", battShownPct(batt));
        M5.Display.setTextSize(2);
        M5.Display.setTextColor(TFT_BLACK, TFT_WHITE);
        M5.Display.fillRect(0, 0, 60, 22, TFT_WHITE);
        M5.Display.drawString(battStr, 4, 4);
    }

    if (full) M5.Display.display();
    else      it8951::display(it8951::MODE_GLR16);
}

// Small status text in the top-right corner (partial, fast refresh)
void drawStatusBadge(const char* text) {
    resetFont();
    M5.Display.setEpdMode(epd_fastest);
    M5.Display.fillRect(SCREEN_W - 150, 0, 150, 24, TFT_WHITE);
    M5.Display.setTextSize(2);
    M5.Display.setTextColor(TFT_BLACK, TFT_WHITE);
    M5.Display.drawString(text, SCREEN_W - 145, 4);
    M5.Display.display();
}

// A page failed to load: keep the old page with a "Load failed" badge, or
// if nothing is on screen, show a full-screen error. Tap zones are
// unchanged: left/right retry (see turnPage), top middle goes to the library.
void showPageLoadFailed(int page) {
    waitingPage = page;
    Serial.printf("Page %d/%d [LOAD FAILED] %s\n", page + 1, totalPages, pageErr.msg);
    if (displayedPage >= 0) {
        drawStatusBadge("Load failed");
    } else {
        showError("Couldn't load page", pageErr.msg,
                  "Tap left/right to retry | top middle: library");
    }
}

bool showPage(int page) {
    if (page < 0 || page >= totalPages) return false;

    uint8_t* data = nullptr;
    int len = 0;
    bool fromCache = false;
    uint32_t t0 = millis();

    // Try cache first (pinned until released below, so the prefetch
    // task can't evict or free it mid-draw)
    if (cacheAcquire(page, &data, &len)) {
        Serial.printf("Page %d/%d [CACHE HIT] %dKB\n", page + 1, totalPages, len / 1024);
        fromCache = true;
    } else {
        // Cache miss — show loading indicator in top-right, then fetch
        Serial.printf("Page %d/%d [FETCHING]\n", page + 1, totalPages);
        if (displayedPage >= 0) drawStatusBadge("Loading...");

        // Wait for any in-flight worker download (often this very page),
        // then re-check the cache before downloading it ourselves.
        netLock();
        if (cacheAcquire(page, &data, &len)) {
            Serial.printf("Page %d/%d [CACHE HIT after wait]\n", page + 1, totalPages);
            fromCache = true;
        } else {
            pageErr.msg[0] = '\0';
            data = fetchPageRaw(curBookId, page, &len, &pageErr);
        }
        netUnlock();
        if (!data) {
            showPageLoadFailed(page);
            return false;
        }
    }

    // Display FIRST — this is the priority
    uint32_t t1 = millis();
    drawPageImage(data, len);
    Serial.printf("Page %d: got in %u ms, drawn in %u ms\n", page + 1,
                  (unsigned)(t1 - t0), (unsigned)(millis() - t1));

    curPage = page;
    displayedPage = page;
    waitingPage = -1;

    if (fromCache) {
        cacheRelease(data);
    } else {
        // Store in cache after display. Cache takes ownership of data pointer
        cacheStore(page, data, len, page);
    }

    return true;
}

// Apply a drift-check result from the worker, if one is waiting. Runs on
// the main loop so only one task ever writes the book state.
void applyDriftResult() {
    DriftResult r;
    if (xQueueReceive(driftQueue, &r, 0) != pdTRUE) return;
    if (state != S_READING || r.gen != cacheGeneration()) return;  // stale: book changed

    if (r.meta.title[0]) strlcpy(curBookTitle, r.meta.title, sizeof(curBookTitle));
    totalPages = r.meta.totalPages;
    curBookIsPdf = r.meta.isPdf;
    int serverPage = r.meta.currentPage >= 0 ? r.meta.currentPage : curPage;
    serverPage = constrain(serverPage, 0, totalPages - 1);
    bool mustMove = curPage >= totalPages;   // book got shorter (re-rendered)
    if (serverPage == curPage) return;

    // Only follow the server if it had our position before shutdown (so a
    // difference means reading elsewhere) and the user hasn't turned a page
    // since restore. Otherwise our position wins: push it to the server.
    if (!trustServerPage && !mustMove) {
        Serial.printf("Page drift ignored: local=%d server=%d, pushing local\n",
                      curPage, serverPage);
        progressSynced = false;
        return;
    }

    Serial.printf("Page drift: local=%d server=%d\n", curPage, serverPage);
    curPage = serverPage;
    cacheClear();
    requestFullRefresh();       // jumping elsewhere in the book
    showPage(curPage);
    kickPrefetch();
}

void turnPage(int delta) {
    // Nothing valid on screen (the current page failed to load): a page
    // turn retries that page instead of skipping past it.
    if (displayedPage != curPage) {
        showPage(curPage);
        kickPrefetch();
        return;
    }

    int target = curPage + delta;
    if (target < 0 || target >= totalPages) return;

    prefetchDone = false;
    progressSynced = false;
    trustServerPage = false;   // the user's own position now wins over the server's
    showPage(target);
    kickPrefetch();
}

void backToLibrary() {
    stopPrefetch();
    syncProgress(curPage);  // blocking here is fine, we're changing screens
    cacheClear();

    // Update our copy right away so the grid is correct before the refresh
    if (bookCount == 0) loadLibraryFS();
    int bi = findBook(curBookId);
    if (bi >= 0) {
        books[bi].page = curPage;
        if (totalPages > 0) books[bi].total = totalPages;
        books[bi].finished = totalPages > 0 && curPage >= totalPages - 1;
        books[bi].lastRead = maxLastRead() + 1;   // most recent, without an RTC
    }

    curBookId[0] = '\0';
    displayedPage = -1;
    waitingPage = -1;
    prefetchDone = true;
    progressSynced = true;
    libPage = 0;
    enterLibrary(true);
}

// ═══════════════════════════════════════════════════════════
//  INPUT
// ═══════════════════════════════════════════════════════════

// Input actions, shared by the normal loop and the wake-from-sleep path
void onTap(int x, int y) {
    switch (state) {
        case S_LIBRARY:
            onLibraryTap(x, y);
            break;
        case S_READING:
            if      (x < ZONE_PREV)  turnPage(-1);
            else if (x > ZONE_NEXT)  turnPage(+1);
            else if (y < ZONE_LIB_H) backToLibrary();
            break;   // rest of the middle: nothing (no accidental exits)
        case S_ERROR:
            state = S_BOOT;
            break;
        default: break;
    }
}

void onBtnA() {
    if (state == S_READING) turnPage(-1);
    else if (state == S_LIBRARY) libraryPrevScreen();
}

void onBtnB() {
    if (state == S_READING) backToLibrary();
}

void onBtnC() {
    if (state == S_READING) turnPage(+1);
    else if (state == S_LIBRARY) libraryNextScreen();
}

void handleTouch() {
    auto t = M5.Touch.getDetail();
    if (!t.wasClicked()) return;
    if (!debounce()) return;

    Serial.printf("Touch: (%d, %d)\n", t.x, t.y);
    onTap(t.x, t.y);
}

void handleButtons() {
    if (M5.BtnA.wasClicked() && debounce()) onBtnA();
    if (M5.BtnC.wasClicked() && debounce()) onBtnC();
    if (M5.BtnB.wasClicked() && debounce()) onBtnB();
}

#ifdef DEBUG_SERIAL_CMDS
// Development aid (build with -DDEBUG_SERIAL_CMDS; also disables light sleep).
// Commands over USB serial, one per line:
//   tap X Y     simulate a tap         btn a|b|c   simulate a side button
//   off         (while reading) save the page and shut down, as when idle
//   shot        dump the screen: "SHOT w h", then "R<y> <row>" per row as
//               4-bit hex digits ("W" = all-white row), then "ENDSHOT"
//   wifiscan    list the APs broadcasting our SSID (BSSID, channel, RSSI)
//   wifioff     turn the radio off and resume, as around a light sleep
//   wifion      connect, as on the first request after a wake
//   wififorget  forget the saved AP and the DHCP lease (next connect scans)
//   wififakeap  replace the saved AP with one that doesn't exist (RAM only)
//   wifissid S  use SSID S until reboot (e.g. a missing one, to test failures)
//   wifisuspect treat the link as dead, as after a stalled download
void debugScreenshot() {
    M5.Display.waitDisplay();
    static lgfx::rgb888_t line[SCREEN_W];
    static char out[SCREEN_W + 1];
    Serial.printf("SHOT %d %d\n", SCREEN_W, SCREEN_H);
    for (int y = 0; y < SCREEN_H; y++) {
        M5.Display.readRect(0, y, SCREEN_W, 1, line);
        bool white = true;
        for (int x = 0; x < SCREEN_W; x++) {
            int g = ((line[x].r * 30 + line[x].g * 59 + line[x].b * 11) / 100) >> 4;
            out[x] = "0123456789abcdef"[g];
            if (g != 15) white = false;
        }
        out[SCREEN_W] = '\0';
        Serial.printf("R%d %s\n", y, white ? "W" : out);
    }
    Serial.println("ENDSHOT");
}

void debugBattery() {
    uint32_t vref = 0;
    esp_efuse_read_field_blob(ESP_EFUSE_ADC_VREF, &vref, 5);
    int mn = 99999, mx = 0; int32_t sum = 0;
    const int n = 64;
    for (int i = 0; i < n; i++) {
        int v = M5.Power.getBatteryVoltage();
        sum += v; mn = std::min(mn, v); mx = std::max(mx, v);
    }
    battAccount();
    Serial.printf("BATT raw mean=%d min=%d max=%d efuse_vref=0x%02x | pct=%d.%d (+-%d.%d) cap=%dmAh bias=%dmV (+-%d) "
                  "step=%dmAh last=%d full=%d shown=%d\n",
                  (int)(sum / n), mn, mx, (unsigned)vref,
                  (int)(batt.pct * 10) / 10, (int)(batt.pct * 10) % 10,
                  (int)(sqrtf(batt.pp) * 10) / 10, (int)(sqrtf(batt.pp) * 10) % 10,
                  (int)(100 / batt.rate), (int)batt.bias, (int)sqrtf(batt.bb),
                  (int)batt.stepMah, batt.lastMv, batt.fullMv, battShown);
}

void debugWifiScan() {
    netLock();
    if (WiFi.getMode() == WIFI_OFF) WiFi.mode(WIFI_STA);
    int n = WiFi.scanNetworks(false, false, false, 300);
    Serial.printf("WIFISCAN %d networks\n", n);
    for (int i = 0; i < n; i++) {
        if (WiFi.SSID(i) != WIFI_SSID) continue;
        Serial.printf("  AP %s channel %d RSSI %d dBm%s\n", WiFi.BSSIDstr(i).c_str(),
                      (int)WiFi.channel(i), (int)WiFi.RSSI(i),
                      wifiConnected() && WiFi.BSSIDstr(i) == WiFi.BSSIDstr() ? " (connected)" : "");
    }
    WiFi.scanDelete();
    netUnlock();
}

void debugSerialCommands() {
    static char buf[32];
    static int n = 0;
    while (Serial.available()) {
        char ch = Serial.read();
        if (ch != '\n' && ch != '\r') {
            if (n < (int)sizeof(buf) - 1) buf[n++] = ch;
            continue;
        }
        buf[n] = '\0';
        n = 0;
        if (!buf[0]) continue;
        lastActivity = lastInput = millis();
        int x, y;
        char b;
        uint32_t t0 = millis();
        if (sscanf(buf, "tap %d %d", &x, &y) == 2) {
            Serial.printf("DBG tap %d %d\n", x, y);
            onTap(x, y);
        } else if (sscanf(buf, "btn %c", &b) == 1) {
            Serial.printf("DBG btn %c\n", b);
            if (b == 'a') onBtnA(); else if (b == 'b') onBtnB(); else if (b == 'c') onBtnC();
        } else if (strcmp(buf, "shot") == 0) {
            debugScreenshot();
            continue;
        } else if (strcmp(buf, "wifiscan") == 0) {
            debugWifiScan();
        } else if (strcmp(buf, "wifioff") == 0) {
            stopPrefetch();
            shutdownWiFi();
            if (state == S_READING) startPrefetch();   // as after a wake
        } else if (strcmp(buf, "wifion") == 0) {
            connectWiFi();
        } else if (strcmp(buf, "wifisuspect") == 0) {
            netLock();
            wifiMarkSuspect();
            netUnlock();
        } else if (strcmp(buf, "wififakeap") == 0) {
            static const uint8_t fake[6] = { 0x02, 0, 0, 0, 0, 0x01 };
            memcpy(wifiApBssid, fake, 6);
        } else if (strncmp(buf, "wifissid ", 9) == 0) {
            static char ssid[33];
            strlcpy(ssid, buf + 9, sizeof(ssid));
            WIFI_SSID = ssid;
            wifiApChannel = 0;
            wifiLease.valid = false;
        } else if (strcmp(buf, "wififorget") == 0) {
            wifiApChannel = 0;
            wifiLease.valid = false;
        } else if (strcmp(buf, "batt") == 0) {
            debugBattery();
        } else if (strcmp(buf, "battsample") == 0) {
            sampleBattery(false);   // as on a wake (debug builds don't sleep)
            debugBattery();
        } else if (strcmp(buf, "off") == 0 && state == S_READING) {
            enterShutdown();   // as after SHUTDOWN_MS idle: save the page, power off
        }
        // Input-to-screen time: until the e-ink update has finished
        M5.Display.waitDisplay();
        Serial.printf("DBG done %u ms\n", (unsigned)(millis() - t0));
    }
}
#endif

// ═══════════════════════════════════════════════════════════
//  SETUP & LOOP
// ═══════════════════════════════════════════════════════════

// Boot: flash work (mount, saved library, first screen's covers) runs on the
// other core while M5.begin() waits ~1 s for the e-ink controller to power up
SemaphoreHandle_t bootLoadDone;
bool bootFsOk = false;
bool bootLibOk = false;

void bootLoadTask(void*) {
    bootFsOk = LittleFS.begin(true);
    initLibrary();
    bootLibOk = bootFsOk && loadLibraryFS() && bookCount > 0;
    if (bootLibOk) {
        for (int v = 0; v < min(viewCount, GRID_PER_PAGE); v++) {
            if (ensureCover(view[v])) decodeCoverPix(view[v]);
        }
    }
    xSemaphoreGive(bootLoadDone);
    vTaskDelete(nullptr);
}

void setup() {
    bootLoadDone = xSemaphoreCreateBinary();
    xTaskCreatePinnedToCore(bootLoadTask, "bootload", 12288, nullptr, 1, nullptr, 0);

    auto cfg = M5.config();
    // Faster boot: skip the full-screen clear (the first screen drawn
    // covers it anyway) and the probes for hardware the M5Paper doesn't have
    cfg.clear_display = false;
    cfg.external_display_value = 0;
    cfg.internal_imu = false;
    cfg.internal_mic = false;
    cfg.internal_spk = false;
    M5.begin(cfg);
    // M5GFX refreshes the e-ink after every single draw call by default
    // (a fillRect, a drawJpg, each drawString...), each costing a full
    // panel update. Every screen here ends with an explicit display().
    M5.Display.setAutoDisplay(false);

    M5.Display.setRotation(0);
    M5.Display.setEpdMode(epd_quality);
    M5.Display.fillScreen(TFT_WHITE);
    M5.Display.setTextColor(TFT_BLACK, TFT_WHITE);
    M5.Display.setTextSize(2);

    Serial.begin(115200);
    Serial.println("\n=== M5Paper E-Reader v2 ===");
    mainTask = xTaskGetCurrentTaskHandle();
    Serial.printf("Heap: %u  PSRAM: %u\n", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram());

    initCache();
    loadBattery();
    sampleBattery(true);      // before the radio is on
    WiFi.persistent(false);   // we pass the credentials every time: don't write them to flash
    WiFi.onEvent(onWiFiEvent);
    loadWifiAp();

    xSemaphoreTake(bootLoadDone, portMAX_DELAY);
    if (!bootFsOk) Serial.println("LittleFS: mount failed");
    Serial.printf("FS: library %s (%d books)\n", bootLibOk ? "loaded" : "not available", bookCount);

    // Check if restoring from shutdown
    RestoreData rd = getRestoreData();

    if (rd.valid) {
        clearNVSBook();

        // Try instant offline restore from the page image saved on flash
        int pageLen = 0;
        uint8_t* pageData = loadPageFromFS(rd.bookId, rd.curPage, &pageLen);

        if (pageData) {
            // Populate state from NVS — no WiFi or server needed
            strlcpy(curBookId, rd.bookId, sizeof(curBookId));
            strlcpy(curBookTitle, rd.bookTitle, sizeof(curBookTitle));
            curPage = rd.curPage;
            totalPages = rd.totalPages;
            beginReading(rd.synced);    // re-sync if the server never got this page

            // Display cached page immediately (beginReading asked for a full refresh)
            drawPageImage(pageData, pageLen);

            // Store in PSRAM cache for navigation (cacheStore takes ownership)
            cacheStore(curPage, pageData, pageLen, curPage);
            displayedPage = curPage;
            trustServerPage = rd.synced;
            serverCheckNeeded = true;   // check server for page drift
            startPrefetch();

            lastActivity = millis();
            lastInput = millis();
            Serial.printf("Restored offline: %s page %d/%d\n", curBookTitle, curPage + 1, totalPages);
            return;
        }

        // Saved page missing — fall back to WiFi-based restore
        showMessage("Waking up...");
        if (!connectWiFi()) {
            enterWifiError();
            return;
        }

        strlcpy(curBookId, rd.bookId, sizeof(curBookId));

        BookMeta meta;
        NetErr err;
        if (fetchBookMeta(curBookId, 30000, &meta, &err)) {
            totalPages = meta.totalPages;
            curBookIsPdf = meta.isPdf;
            // Server's page only if it had ours before shutdown; else ours wins
            curPage    = constrain(rd.synced ? meta.currentPage : rd.curPage,
                                   0, totalPages - 1);
            strlcpy(curBookTitle, meta.title[0] ? meta.title : "Unknown", sizeof(curBookTitle));

            Serial.printf("Restoring: %s page %d/%d\n", curBookTitle, curPage + 1, totalPages);

            cacheClear();
            beginReading(false);
            showPage(curPage);
            startPrefetch();
        } else {
            Serial.printf("Restore failed: %s\n", err.msg);
            if (bootLibOk) {
                enterLibrary(true);
            } else {
                showMessage("Loading library...");
                if (loadLibrary(&err) && bookCount > 0) enterLibrary(false);
                else                                   enterLibraryError(err);
            }
        }

        lastActivity = millis();
        lastInput = millis();
        return;
    }

    // Normal boot: show the saved library at once, refresh in the background
    if (bootLibOk) {
        enterLibrary(true);
        return;
    }

    // First boot (nothing saved yet)
    showMessage("Connecting to WiFi...", WIFI_SSID);
    if (!connectWiFi()) {
        enterWifiError();
        return;
    }

    showMessage("Loading library...");
    NetErr err;
    if (!loadLibrary(&err) || bookCount == 0) {
        enterLibraryError(err);
        return;
    }
    enterLibrary(false);
}

void loop() {
    M5.update();
#ifdef DEBUG_SERIAL_CMDS
    debugSerialCommands();
#endif

    // One retry attempt; on failure enterError() schedules the next one
    if (state == S_BOOT) {
        drawStatusBadge("Retrying...");
        NetErr err;
        if (loadLibrary(&err) && bookCount > 0) {
            clearErrorBackoff();
            enterLibrary(false);
        } else if (bookCount > 0) {
            // Server unreachable but we have the saved library: browse offline
            clearErrorBackoff();
            libOffline = true;
            enterLibrary(false);
        } else {
            enterLibraryError(err);
        }
        return;
    }

    if (state == S_ERROR) {
        // Still failing after SHUTDOWN_MS: power off instead of draining the battery
        if (millis() - errorSince > SHUTDOWN_MS) enterErrorShutdown();
        // Time for the next scheduled retry
        if (millis() - errorMillis >= retryDelayMs) {
            state = S_BOOT;
            return;
        }
    }

    handleTouch();
    handleButtons();

    // Waiting for a retry: sleep until it's due (or the user taps)
#ifndef DEBUG_SERIAL_CMDS
    if (state == S_ERROR && millis() - lastInput > 2000) {
        enterErrorSleep();
        return;
    }
#endif

    // Apply the prefetch worker's drift check (after offline restore)
    applyDriftResult();

    // Library list / covers downloaded by the worker
    pollLibrary();

    // A page that failed to load has since been prefetched: show it
    if (state == S_READING && waitingPage >= 0 && cacheHas(waitingPage)) {
        Serial.printf("Page %d arrived in cache, showing it\n", waitingPage + 1);
        if (showPage(waitingPage)) kickPrefetch();
    }

    // Eager progress sync shortly after the last input (offloaded to prefetch worker)
    if (state == S_READING && !progressSynced
        && millis() - lastActivity > SYNC_DELAY_MS) {
        if (prefetchTask) {
            syncPage = curPage;
            syncNeeded = true;
            progressSynced = true;
            xTaskNotifyGive(prefetchTask);
        } else {
            syncProgress(curPage);
            progressSynced = true;
        }
    }

    // Light sleep as soon as the background work is done: waking takes ~20 ms
    // and acts on the input that woke us, while staying up keeps the radio on
#ifndef DEBUG_SERIAL_CMDS
    unsigned long idle = millis() - lastActivity;
    if (state != S_ERROR && idle > SLEEP_SETTLE_MS) {
        unsigned long maxAwake = state == S_READING ? READING_SLEEP_MAX_MS : IDLE_SLEEP_MS;
        if (!backgroundWorkPending() || idle > maxAwake) enterLightSleep();
    }
#endif

    delay(10);
}
