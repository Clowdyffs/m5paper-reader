# M5Paper Reader

E-reader firmware for [M5Paper](https://docs.m5stack.com/en/core/m5paper) (ESP32, 540×960 e-ink, GT911 touch). Pairs with a self-hosted book server that renders pages to images on demand: [`server/`](server/) is a small middleware in front of a Jellyfin book library.

## Features

- PSRAM page cache with background prefetch (3 pages ahead, 2 behind)
- Fast page turns (~0.57 s): pages are written straight to the e-ink controller and shown with
  its GLR16 mode (no flashing), with a full refresh every 5 turns to clear ghosting
- Two-tier sleep: light sleep as soon as the next pages are downloaded and progress is synced
  (waking adds ~20 ms to a page turn), full shutdown after 10 min idle
- Battery level shown on pages once it's at or below 50 %. Without a fuel gauge, the level
  combines counted use (time awake, asleep and on WiFi) with voltage readings in a small
  Kalman filter that learns the ADC's offset and the cell's capacity (see `battery.h`)
- Instant offline restore via LittleFS page cache + NVS metadata
- Library as a 3×3 cover grid with progress bars, a page footer, and a sort/filter dropdown
  (sort: recently read, recently added, title, author, original publication year, progress;
  show: all / reading / unread / done). Always starts on "Recently read".
- Offline library: the book list and covers are saved to flash, shown instantly at boot and
  refreshed in the background; books that can't open without the server are marked
- Loading indicator on page cache misses
- Reading progress sync to the server
- Error screens that show the actual reason (WiFi, HTTP status + server message, bad response), with retry backoff and light sleep between retries
- Fast WiFi reconnects after sleep (~0.1 s): remembers the access point and reuses the DHCP lease

## Hardware

- M5Paper (ESP32-D0WDQ6-V3, 16MB flash, 8MB PSRAM chip; the original ESP32 maps 4MB of it, so `ESP.getFreePsram()` reports ~4.1MB)
- GT911 capacitive touch
- Three side buttons (GPIO 37/38/39)

## Controls

| Input | Library | Reading |
|-------|---------|---------|
| Tap left third | — | Previous page |
| Tap right third | — | Next page |
| Tap top middle | — | Back to library (the rest of the middle does nothing) |
| Tap a book | Open it | — |
| Tap the header pill | Open sort / filter menu (tap the selected sort again to flip direction) | — |
| Tap ◀ Prev / Next ▶ (footer) | Previous / next screen | — |
| BtnA / BtnC | Previous / next screen | Previous / next page |
| BtnB | — | Back to library |

On an error screen, a tap retries immediately.

## Libraries

Tested with:

- [M5Unified](https://github.com/m5stack/M5Unified) 0.2.13 (≥ 0.2.5 should work)
- [M5GFX](https://github.com/m5stack/M5GFX) 0.2.19 (the firmware uses some of its IT8951 driver internals; another version may not compile)
- [ArduinoJson](https://arduinojson.org/) 7.4.3 (**≥ 7.0 required**)
- M5Stack board package (`m5stack:esp32`) 3.2.5

## Build

1. Install the M5Stack board package and the libraries above via Arduino Board / Library Manager.
2. Select board **M5Paper** with these settings:

   | Setting | Value |
   |---------|-------|
   | PSRAM | **Enabled** |
   | Flash Size | 16MB |
   | Partition Scheme | **Default** (6.25MB app ×2, 3.4MB spiffs) |
   | CPU Frequency | 240MHz |
   | Flash Mode / Freq | QIO / 80MHz |

   The partition scheme matters: the offline page cache lives in the spiffs/LittleFS partition, and changing the scheme moves (and effectively wipes) it.
3. Copy config:
   ```sh
   cp config.h.example config.h
   ```
   Edit `config.h` with your WiFi credentials and server IP/port.
4. Compile and flash.

From the command line (FQBN matching the settings above):

```sh
FQBN="m5stack:esp32:m5stack_paper:PSRAM=enabled,FlashSize=16M,PartitionScheme=default"
arduino-cli compile --fqbn "$FQBN" .
arduino-cli upload  --fqbn "$FQBN" -p /dev/ttyACM0 .
```

## Server API

The firmware needs a server exposing:

| Method | Path | Purpose |
|--------|------|---------|
| `GET`  | `/api/books` | `{"books": [...]}`, per book: `id`, `title`, `author`, `current_page`, and optionally `total_pages` (0 = unknown), `finished`, `last_read` / `added` (unix seconds), `published` (year) |
| `GET`  | `/api/books/{id}` | Book metadata: `total_pages` (required), `current_page`, `title`, `is_pdf` (optional) |
| `GET`  | `/api/books/{id}/page/{n}?quality=80&fmt=g4` | Rendered page (540×960), `n` is 0-based: g4 (below) or JPEG |
| `GET`  | `/api/books/{id}/cover?w=152&h=212` | Cover thumbnail JPEG (fits within w×h) |
| `POST` | `/api/books/{id}/progress?page=N` | Update reading progress (any 2xx = accepted) |

Notes:

- Responses may use `Content-Length` or chunked transfer encoding. Bodies are capped at 2MB.
- Error responses with a FastAPI-style JSON body (`{"detail": "..."}`) have their message shown on the device.
- Books flagged `is_pdf` always use the slower, higher-quality e-ink refresh.
- Pages may be JPEG or, preferably for text, "g4": the 8-byte header `G4`, `0x01`, `0x00`, width and height (u16 little-endian), then a zlib stream of 4-bit gray pixels (0 = black, 15 = white), two per byte with the left pixel in the high nibble, rows top to bottom. A text page is ~20 KB as g4 against ~100 KB as JPEG, which makes downloads several times faster. The device tells them apart by the header, so a server that ignores `fmt` and always sends JPEG works too.
- Books the list reports with a `total_pages` open straight from the list's `current_page`; `/api/books/{id}` is then fetched in the background to confirm it.

The server in [`server/`](server/README.md) implements this API on top of Jellyfin. Any other server that does works too.

## Development

Building with `-DDEBUG_SERIAL_CMDS` (e.g. `--build-property "compiler.cpp.extra_flags=-DDEBUG_SERIAL_CMDS"`)
enables serial commands for testing without touching the device: `tap X Y`, `btn a|b|c`, and
`shot` (dumps the screen as hex rows). It also disables light sleep.

## License

Apache 2.0
