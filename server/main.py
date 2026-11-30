"""
M5Paper E-Reader Middleware Server

REST API that bridges Jellyfin's book library to the M5Paper e-ink display.
Books are fetched from Jellyfin, rendered as grayscale page images, and served
over a simple HTTP API that the ESP32 can consume.

Run:  uvicorn --app-dir /path/to/server main:app --port 8765
      from the directory that should hold cache/ and progress/
Docs: http://localhost:8765/docs
"""

import json
import logging
import re
import time
from datetime import datetime
from contextlib import asynccontextmanager
from pathlib import Path
from typing import Optional

from fastapi import FastAPI, HTTPException, Query
from fastapi.responses import Response, JSONResponse

import config
from jellyfin_client import JellyfinClient
from book_renderer import BookRenderer
from publication import PublicationYears
from fsutil import write_atomic

logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s [%(name)s] %(levelname)s: %(message)s",
)
log = logging.getLogger("m5reader")

# ── Globals ───────────────────────────────────────────────

jf: JellyfinClient
renderer: BookRenderer
progress_dir: Path
jellyfin_user_id: Optional[str] = None
pubyears: PublicationYears


@asynccontextmanager
async def lifespan(app: FastAPI):
    global jf, renderer, progress_dir, jellyfin_user_id, pubyears

    if not config.JELLYFIN_API_KEY:
        log.error(
            "JELLYFIN_API_KEY is empty! "
            "Create an API key in Jellyfin Dashboard → API Keys, "
            "then set JELLYFIN_API_KEY in the environment (see .env.example)"
        )

    jf = JellyfinClient()
    renderer = BookRenderer()
    progress_dir = Path(config.PROGRESS_DIR)
    progress_dir.mkdir(parents=True, exist_ok=True)
    pubyears = PublicationYears(progress_dir, _load_meta, _save_meta)
    pubyears.start()

    # Resolve Jellyfin user for progress sync and API access
    try:
        jellyfin_user_id = await jf.resolve_user()
        if jellyfin_user_id:
            log.info(f"Jellyfin user ID: {jellyfin_user_id}")
        else:
            log.warning("No Jellyfin users found — progress won't sync to Jellyfin")
    except Exception as e:
        log.warning(f"Could not resolve Jellyfin user: {e}")

    log.info(f"Middleware starting — Jellyfin: {config.JELLYFIN_URL}")
    log.info(f"Rendering at {config.DISPLAY_WIDTH}x{config.DISPLAY_HEIGHT}")

    yield

    await pubyears.stop()
    await jf.close()


app = FastAPI(
    title="M5Paper E-Reader Middleware",
    version="0.1.0",
    lifespan=lifespan,
)


# ── Helpers ───────────────────────────────────────────────


def _meta_path(book_id: str) -> Path:
    return progress_dir / f"{book_id}.json"


def _load_meta(book_id: str) -> dict:
    """Load local per-book metadata (total_pages, last_read, published, ...)."""
    p = _meta_path(book_id)
    if p.exists():
        return json.loads(p.read_text())
    return {}


def _save_meta(book_id: str, data: dict):
    # Atomic: a truncated file would make /api/books fail for every book
    write_atomic(_meta_path(book_id), json.dumps(data))


async def _book_file(book_id: str) -> Path:
    """The book's file in the local cache, downloaded from Jellyfin if needed."""
    cache = Path(config.CACHE_DIR) / "books"
    cache.mkdir(parents=True, exist_ok=True)
    return await jf.download_book(book_id, cache)


def _iso_to_unix(s: Optional[str]) -> int:
    """Jellyfin ISO-8601 timestamp -> unix seconds (0 if missing/invalid)."""
    if not s:
        return 0
    try:
        # Jellyfin uses 7 fractional digits; Python wants at most 6
        s = re.sub(r"(\.\d{6})\d+", r"\1", s.replace("Z", "+00:00"))
        return int(datetime.fromisoformat(s).timestamp())
    except ValueError:
        return 0


def _author(item: dict) -> str:
    """Book author(s) from Jellyfin People, falling back to artist fields.
    (SeriesName is NOT used: for books it is often just the folder name.)"""
    names = [p["Name"] for p in item.get("People", [])
             if p.get("Type") in ("Author", "Writer") and p.get("Name")]
    if not names:
        names = [item.get("AlbumArtist")] if item.get("AlbumArtist") else item.get("Artists", [])
    return ", ".join(names) if names else "Unknown"


def _last_read(book_id: str, item: dict, meta: dict, current_page: int) -> int:
    """When the book was last read (unix seconds, 0 = never)."""
    if meta.get("last_read"):
        return int(meta["last_read"])
    lp = _iso_to_unix(item.get("UserData", {}).get("LastPlayedDate"))
    if lp:
        return lp
    # Older data: the meta file is rewritten whenever the book is opened
    p = _meta_path(book_id)
    if current_page > 0 and p.exists():
        return int(p.stat().st_mtime)
    return 0


def _page_from_ticks(ticks: int, run_ticks: int, total_pages: int) -> int:
    """Convert a Jellyfin playback position (ticks of run_ticks) to a page number."""
    if ticks <= 0 or run_ticks <= 0 or total_pages <= 0:
        return 0
    fraction = ticks / run_ticks
    return max(0, min(round(fraction * total_pages), total_pages - 1))


def _ticks_to_page(item: dict, total_pages: int) -> int:
    """Page number from a Jellyfin item's UserData."""
    ticks = item.get("UserData", {}).get("PlaybackPositionTicks", 0)
    return _page_from_ticks(ticks, item.get("RunTimeTicks", 0), total_pages)


async def _sync_progress_to_jellyfin(book_id: str, page: int, total_pages: int):
    """Best-effort sync to Jellyfin. Failures are logged but don't break the API."""
    if not jellyfin_user_id:
        return
    try:
        await jf.update_jellyfin_progress(
            jellyfin_user_id, book_id, page, total_pages
        )
    except Exception as e:
        log.warning(f"Failed to sync progress to Jellyfin: {e}")


# ── API Routes ────────────────────────────────────────────


@app.get("/api/health")
async def health():
    """Health check / connectivity test."""
    try:
        books = await jf.get_books()
        return {
            "status": "ok",
            "jellyfin": config.JELLYFIN_URL,
            "books_available": len(books),
            "progress_sync": jellyfin_user_id is not None,
            "jellyfin_user_id": jellyfin_user_id,
        }
    except Exception as e:
        return JSONResponse(
            status_code=503,
            content={"status": "error", "detail": str(e)},
        )


@app.get("/api/books")
async def list_books():
    """
    List all books from Jellyfin.
    Returns simplified metadata suitable for the ESP32's limited memory.
    """
    try:
        items = await jf.get_books()
    except Exception as e:
        raise HTTPException(status_code=502, detail=f"Jellyfin error: {e}")

    overrides = pubyears.overrides()
    books = []
    for item in items:
        # Read progress from Jellyfin UserData (included in response)
        book_id = item["Id"]
        meta = _load_meta(book_id)
        total = meta.get("total_pages", 0)
        current_page = _ticks_to_page(item, total)
        title = item.get("Name", "Untitled")
        author = _author(item)

        books.append(
            {
                "id": book_id,
                "title": title,
                "author": author,
                "has_cover": item.get("ImageTags", {}).get("Primary") is not None,
                "current_page": current_page,
                "total_pages": total,                       # 0 = never opened
                "finished": bool(item.get("UserData", {}).get("Played")),
                "last_read": _last_read(book_id, item, meta, current_page),
                "added": _iso_to_unix(item.get("DateCreated")),
                "published": pubyears.year_for(book_id, title, author,
                                               item.get("ProductionYear"), overrides,
                                               meta) or 0,
            }
        )

    return {"count": len(books), "books": books}


@app.get("/api/books/{book_id}")
async def get_book_detail(book_id: str):
    """
    Get book details and prepare it for reading.
    This triggers EPUB parsing and pagination — first call may be slow.
    """
    try:
        item = await jf.get_book(book_id)
    except Exception as e:
        raise HTTPException(status_code=502, detail=f"Jellyfin error: {e}")

    if not item:
        raise HTTPException(status_code=404, detail="Book not found")

    # Download if not cached
    try:
        book_path = await _book_file(book_id)
    except Exception as e:
        raise HTTPException(status_code=502, detail=f"Download error: {e}")

    # Parse and paginate
    try:
        meta = renderer.prepare_book(book_id, book_path)
    except Exception as e:
        log.exception(f"Failed to process book {book_id}")
        raise HTTPException(status_code=500, detail=f"Render error: {e}")

    # Save total_pages locally (renderer metadata, not user state)
    stored = _load_meta(book_id)
    stored["total_pages"] = meta["total_pages"]
    _save_meta(book_id, stored)

    # Read progress from Jellyfin
    current_page = _ticks_to_page(item, meta["total_pages"])

    return {
        "id": book_id,
        "title": item.get("Name", "Untitled"),
        "total_pages": meta["total_pages"],
        "current_page": current_page,
        "is_pdf": meta.get("is_pdf", False),
    }


@app.get("/api/books/{book_id}/cover")
async def get_book_cover(book_id: str, w: int = Query(default=0), h: int = Query(default=0)):
    """Get cover art, optionally resized. Use ?w=80&h=110 for thumbnails."""
    try:
        img_bytes = await jf.get_book_cover(book_id)
    except Exception as e:
        raise HTTPException(status_code=502, detail=f"Jellyfin error: {e}")

    if not img_bytes:
        raise HTTPException(status_code=404, detail="No cover image")

    # Resize if requested
    if w > 0 or h > 0:
        from PIL import Image
        import io
        img = Image.open(io.BytesIO(img_bytes))
        tw = w if w > 0 else img.width
        th = h if h > 0 else img.height
        img.thumbnail((tw, th), Image.LANCZOS)
        if img.mode == "L":
            img = img.convert("RGB")
        buf = io.BytesIO()
        img.save(buf, format="JPEG", quality=75)
        img_bytes = buf.getvalue()

    return Response(content=img_bytes, media_type="image/jpeg")


@app.get("/api/books/{book_id}/page/{page_num}")
async def get_page(
    book_id: str,
    page_num: int,
    quality: int = Query(default=85, ge=10, le=100),
    fmt: str = Query(default="jpeg"),
):
    """
    Get a rendered page as a JPEG image.
    The image is 540x960 grayscale — ready to blit directly to the e-ink panel.
    With fmt=g4, text pages come in the compact 16-gray format instead (see
    BookRenderer.get_page_g4); other pages are still JPEG.
    """
    # Ensure book is prepared
    try:
        renderer.get_page_count(book_id)
    except ValueError:
        # Not yet prepared — trigger preparation
        renderer.prepare_book(book_id, await _book_file(book_id))

    media_type = "image/jpeg"
    try:
        body = renderer.get_page_g4(book_id, page_num) if fmt == "g4" else None
        if body is not None:
            media_type = "application/x-m5paper-g4"
        else:
            body = renderer.get_page_image(book_id, page_num, quality)
    except ValueError as e:
        raise HTTPException(status_code=404, detail=str(e))
    except Exception as e:
        log.exception(f"Render error: book={book_id} page={page_num}")
        raise HTTPException(status_code=500, detail=str(e))

    return Response(
        content=body,
        media_type=media_type,
        headers={
            "X-Total-Pages": str(renderer.get_page_count(book_id)),
            "X-Page-Num": str(page_num),
            "Cache-Control": "public, max-age=86400",
        },
    )


@app.get("/api/books/{book_id}/progress")
async def get_progress(book_id: str):
    """Get reading progress from Jellyfin."""
    if not jellyfin_user_id:
        raise HTTPException(status_code=503, detail="No Jellyfin user configured")

    meta = _load_meta(book_id)
    total = meta.get("total_pages", 0)

    try:
        jf_data = await jf.get_jellyfin_progress(jellyfin_user_id, book_id)
    except Exception as e:
        raise HTTPException(status_code=502, detail=f"Jellyfin error: {e}")

    jf_data = jf_data or {}
    page = _page_from_ticks(jf_data.get("PlaybackPositionTicks", 0),
                            jf_data.get("_RunTimeTicks", 0), total)
    return {"page": page, "total_pages": total}


@app.post("/api/books/{book_id}/progress")
async def update_progress(book_id: str, page: int = Query(..., ge=0)):
    """
    Update reading progress. Writes directly to Jellyfin.
    """
    # Get total_pages from renderer or local metadata
    stored = _load_meta(book_id)
    try:
        total = renderer.get_page_count(book_id)
    except ValueError:
        total = stored.get("total_pages", 0)

    stored["last_read"] = int(time.time())
    if total > 0:
        stored["total_pages"] = total
    _save_meta(book_id, stored)

    if total > 0:
        await _sync_progress_to_jellyfin(book_id, page, total)
    else:
        log.warning(f"Cannot sync {book_id} to Jellyfin: total_pages unknown")

    return {"page": page, "total_pages": total}


@app.delete("/api/cache")
async def clear_cache():
    """Clear all rendered page caches. Useful if you change rendering settings."""
    renderer.clear_cache()
    return {"status": "cleared"}


# ── Entry point ───────────────────────────────────────────

if __name__ == "__main__":
    import uvicorn

    uvicorn.run(
        "main:app",
        host=config.HOST,
        port=config.PORT,
        reload=True,
        log_level="info",
    )
