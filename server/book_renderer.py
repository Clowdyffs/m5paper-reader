"""
Book renderer: parses EPUB/PDF files and produces 540x960 grayscale page images.

EPUB pipeline:  ebooklib → BeautifulSoup (text extraction) → Pillow (render)
PDF  pipeline:  PyMuPDF → Pillow (convert)
"""

import hashlib
import io
import json
import logging
import pickle
import re
import struct
import textwrap
import zlib
from pathlib import Path
from typing import Optional

import ebooklib
from ebooklib import epub
from bs4 import BeautifulSoup, NavigableString, Tag
from PIL import Image, ImageDraw, ImageFont

try:
    import fitz  # PyMuPDF

    HAS_PYMUPDF = True
except ImportError:
    HAS_PYMUPDF = False

import config

log = logging.getLogger(__name__)


# ── Font loading ──────────────────────────────────────────────


def _load_font(size: int, variant: str = "regular") -> ImageFont.FreeTypeFont:
    """Load a TTF font, falling back through system fonts."""
    paths_to_try = []

    if variant == "bold" and config.FONT_BOLD_PATH:
        paths_to_try.append(config.FONT_BOLD_PATH)
    elif variant == "italic" and config.FONT_ITALIC_PATH:
        paths_to_try.append(config.FONT_ITALIC_PATH)

    if config.FONT_PATH:
        paths_to_try.append(config.FONT_PATH)

    # Common system fonts (Linux)
    paths_to_try.extend(
        [
            "/usr/share/fonts/truetype/liberation/LiberationSerif-Regular.ttf",
            "/usr/share/fonts/truetype/dejavu/DejaVuSerif.ttf",
            "/usr/share/fonts/truetype/noto/NotoSerif-Regular.ttf",
            "/usr/share/fonts/truetype/freefont/FreeSerif.ttf",
        ]
    )

    for p in paths_to_try:
        try:
            return ImageFont.truetype(p, size)
        except (OSError, IOError):
            continue

    log.warning("No TTF fonts found, using default bitmap font")
    return ImageFont.load_default()


# ── Text & image extraction from EPUB ─────────────────────────


def _extract_content_blocks(html_content: str, image_items: dict[str, bytes]) -> list[dict]:
    """
    Extract structured content blocks from an EPUB chapter's HTML.
    Returns list of dicts:
      {"text": str, "type": "paragraph"|"heading"|"separator"}
      {"type": "image", "data": bytes, "width": int, "height": int}
    """
    soup = BeautifulSoup(html_content, "html.parser")
    blocks = []

    # Remove script/style
    for tag in soup.find_all(["script", "style"]):
        tag.decompose()

    body = soup.find("body") or soup

    for element in body.descendants:
        if isinstance(element, Tag):
            # ── Images (img and svg) ──
            if element.name == "img":
                src = element.get("src", "")
                img_block = _resolve_image(src, image_items)
                if img_block:
                    blocks.append(img_block)

            elif element.name == "svg":
                # SVG wrapping an image element (common in manga EPUB)
                img_tag = element.find("image")
                if img_tag:
                    src = img_tag.get("xlink:href") or img_tag.get("href", "")
                    img_block = _resolve_image(src, image_items)
                    if img_block:
                        blocks.append(img_block)

            # ── Text ──
            elif element.name in ("h1", "h2", "h3", "h4", "h5", "h6"):
                text = element.get_text(strip=True)
                if text:
                    blocks.append({"text": text, "type": "heading"})
            elif element.name in ("p", "div"):
                has_block_children = any(
                    isinstance(c, Tag) and c.name in ("p", "div", "h1", "h2", "h3", "h4", "h5", "h6")
                    for c in element.children
                )
                if not has_block_children:
                    # Check if this paragraph is just wrapping an image
                    imgs = element.find_all("img")
                    if imgs and not element.get_text(strip=True):
                        continue  # already handled by img descent
                    text = element.get_text(separator=" ", strip=True)
                    if text:
                        blocks.append({"text": text, "type": "paragraph"})
            elif element.name == "hr":
                blocks.append({"text": "* * *", "type": "separator"})

    # Deduplicate consecutive identical text blocks
    deduped = []
    for b in blocks:
        if b["type"] == "image":
            deduped.append(b)
        elif not deduped or b.get("text") != deduped[-1].get("text"):
            deduped.append(b)

    return deduped


def _resolve_image(src: str, image_items: dict[str, bytes]) -> Optional[dict]:
    """
    Look up an image src in the EPUB's image items and return an image block.
    Handles relative paths, ../ prefixes, and various naming conventions.
    """
    if not src:
        return None

    # Normalize: strip leading ../, ./, etc.
    clean = src
    while clean.startswith(("../", "./")):
        clean = clean.split("/", 1)[-1] if "/" in clean else clean

    # Try exact match, then by filename, then by partial path
    candidates = [src, clean]
    # Also try just the filename
    filename = src.rsplit("/", 1)[-1] if "/" in src else src
    candidates.append(filename)

    for key, data in image_items.items():
        key_lower = key.lower()
        for candidate in candidates:
            if key_lower.endswith(candidate.lower()) or candidate.lower() in key_lower:
                try:
                    img = Image.open(io.BytesIO(data))
                    return {
                        "type": "image",
                        "data": data,
                        "width": img.width,
                        "height": img.height,
                    }
                except Exception:
                    continue

    log.debug(f"Image not found in EPUB: {src}")
    return None


# ── Pagination engine ─────────────────────────────────────────


class PageLayout:
    """Calculates text layout for the e-ink display."""

    def __init__(self):
        self.width = config.DISPLAY_WIDTH
        self.height = config.DISPLAY_HEIGHT
        self.margin_top = config.MARGIN_TOP
        self.margin_bottom = config.MARGIN_BOTTOM
        self.margin_left = config.MARGIN_LEFT
        self.margin_right = config.MARGIN_RIGHT
        self.font_size = config.FONT_SIZE
        self.line_spacing = config.LINE_SPACING
        self.para_spacing = config.PARAGRAPH_SPACING

        self.text_width = self.width - self.margin_left - self.margin_right
        self.text_height = self.height - self.margin_top - self.margin_bottom
        self.line_height = int(self.font_size * self.line_spacing)

        self.font = _load_font(self.font_size)
        self.font_bold = _load_font(self.font_size + 4, "bold")
        self.font_heading = _load_font(self.font_size + 8, "bold")

    def _wrap_text(self, text: str, font: ImageFont.FreeTypeFont) -> list[str]:
        """Word-wrap text to fit within text_width using actual font metrics."""
        words = text.split()
        lines = []
        current_line = ""

        for word in words:
            test = f"{current_line} {word}".strip()
            bbox = font.getbbox(test)
            w = bbox[2] - bbox[0]
            if w <= self.text_width:
                current_line = test
            else:
                if current_line:
                    lines.append(current_line)
                current_line = word
        if current_line:
            lines.append(current_line)

        return lines if lines else [""]

    def paginate(self, blocks: list[dict]) -> list[list[dict]]:
        """
        Split text blocks into pages.
        Each page is a list of render instructions:
          {"text": str, "font": str, "y": int, "align": str}
        Image blocks get their own dedicated page:
          {"type": "image", "data": bytes, "width": int, "height": int}
        """
        pages = []
        current_page = []
        y = self.margin_top

        def new_page():
            nonlocal current_page, y
            if current_page:
                pages.append(current_page)
            current_page = []
            y = self.margin_top

        for block in blocks:
            # ── Image blocks get a full page ──
            if block["type"] == "image":
                # Flush any pending text to its own page
                if current_page:
                    new_page()
                pages.append([block])  # one image = one page
                current_page = []
                y = self.margin_top
                continue

            if block["type"] == "heading":
                font = self.font_heading
                extra_before = self.line_height
                extra_after = int(self.font_size * 0.5)
            elif block["type"] == "separator":
                font = self.font
                extra_before = self.line_height
                extra_after = self.line_height
            else:
                font = self.font
                extra_before = int(self.font_size * self.para_spacing) if current_page else 0
                extra_after = 0

            lines = self._wrap_text(block["text"], font)
            total_height = extra_before + len(lines) * self.line_height + extra_after

            # If this block doesn't fit on current page
            if y + total_height > self.height - self.margin_bottom and current_page:
                available = self.height - self.margin_bottom - y - extra_before
                lines_that_fit = max(0, available // self.line_height)

                if lines_that_fit >= 2 or (lines_that_fit >= 1 and len(lines) == 1):
                    y += extra_before
                    for line in lines[:lines_that_fit]:
                        align = "center" if block["type"] in ("heading", "separator") else "left"
                        font_key = "heading" if block["type"] == "heading" else "regular"
                        current_page.append(
                            {"text": line, "font": font_key, "y": y, "align": align}
                        )
                        y += self.line_height
                    new_page()
                    remaining_lines = lines[lines_that_fit:]
                else:
                    new_page()
                    remaining_lines = lines

                for line in remaining_lines:
                    if y + self.line_height > self.height - self.margin_bottom:
                        new_page()
                    align = "center" if block["type"] in ("heading", "separator") else "left"
                    font_key = "heading" if block["type"] == "heading" else "regular"
                    current_page.append(
                        {"text": line, "font": font_key, "y": y, "align": align}
                    )
                    y += self.line_height
                y += extra_after
            else:
                y += extra_before
                for line in lines:
                    align = "center" if block["type"] in ("heading", "separator") else "left"
                    font_key = "heading" if block["type"] == "heading" else "regular"
                    current_page.append(
                        {"text": line, "font": font_key, "y": y, "align": align}
                    )
                    y += self.line_height
                y += extra_after

        if current_page:
            pages.append(current_page)

        return pages


# ── Image renderer ────────────────────────────────────────────


class BookRenderer:
    """Renders book files into page images."""

    def __init__(self, cache_dir: str = config.CACHE_DIR):
        self.cache_dir = Path(cache_dir)
        self.cache_dir.mkdir(parents=True, exist_ok=True)
        self.layout = PageLayout()
        self._book_cache: dict[str, dict] = {}  # book_id -> {pages, metadata}

    def _cache_key(self, book_path: Path) -> str:
        """Generate a cache key from file path + modification time."""
        stat = book_path.stat()
        raw = f"{book_path}:{stat.st_mtime}:{stat.st_size}"
        return hashlib.md5(raw.encode()).hexdigest()

    def _get_page_cache_path(self, cache_key: str, page_num: int) -> Path:
        d = self.cache_dir / cache_key
        d.mkdir(parents=True, exist_ok=True)
        return d / f"page_{page_num:04d}.jpg"

    def _get_metadata_path(self, cache_key: str) -> Path:
        d = self.cache_dir / cache_key
        d.mkdir(parents=True, exist_ok=True)
        return d / "metadata.json"

    def _render_page_image(
        self, instructions: list[dict], page_num: int, total_pages: int
    ) -> Image.Image:
        """Render a single page to a grayscale PIL Image."""
        # ── Image page: single image scaled to fill display ──
        if len(instructions) == 1 and instructions[0].get("type") == "image":
            return self._render_image_page(
                instructions[0]["data"], page_num, total_pages
            )

        # ── Text page ──
        img = Image.new("L", (config.DISPLAY_WIDTH, config.DISPLAY_HEIGHT), 255)
        draw = ImageDraw.Draw(img)

        fonts = {
            "regular": self.layout.font,
            "heading": self.layout.font_heading,
            "bold": self.layout.font_bold,
        }

        for instr in instructions:
            if instr.get("type") == "image":
                # Inline image within a text page (rare but possible)
                continue
            font = fonts.get(instr["font"], self.layout.font)
            text = instr["text"]
            y = instr["y"]

            if instr["align"] == "center":
                bbox = font.getbbox(text)
                tw = bbox[2] - bbox[0]
                x = (config.DISPLAY_WIDTH - tw) // 2
            else:
                x = self.layout.margin_left

            draw.text((x, y), text, fill=0, font=font)

        # Page number footer
        footer = f"— {page_num + 1} / {total_pages} —"
        small_font = _load_font(max(16, config.FONT_SIZE - 6))
        bbox = small_font.getbbox(footer)
        fw = bbox[2] - bbox[0]
        draw.text(
            ((config.DISPLAY_WIDTH - fw) // 2, config.DISPLAY_HEIGHT - 35),
            footer,
            fill=128,
            font=small_font,
        )

        return img

    def _render_image_page(
        self, image_data: bytes, page_num: int, total_pages: int
    ) -> Image.Image:
        """
        Render a full-page image (manga panel, comic page, illustration).
        Scales to fit the display while preserving aspect ratio.
        Applies dithering for better e-ink grayscale reproduction.
        """
        canvas = Image.new("L", (config.DISPLAY_WIDTH, config.DISPLAY_HEIGHT), 255)

        try:
            src = Image.open(io.BytesIO(image_data))
        except Exception as e:
            log.warning(f"Failed to decode image: {e}")
            draw = ImageDraw.Draw(canvas)
            draw.text((50, 480), "[Image could not be rendered]", fill=0,
                       font=self.layout.font)
            return canvas

        # Convert to grayscale
        if src.mode != "L":
            src = src.convert("L")

        # Scale to fit display, preserving aspect ratio
        src_w, src_h = src.size
        scale_w = config.DISPLAY_WIDTH / src_w
        scale_h = config.DISPLAY_HEIGHT / src_h
        scale = min(scale_w, scale_h)

        new_w = int(src_w * scale)
        new_h = int(src_h * scale)
        src = src.resize((new_w, new_h), Image.Resampling.LANCZOS)

        # Center on canvas
        x = (config.DISPLAY_WIDTH - new_w) // 2
        y = (config.DISPLAY_HEIGHT - new_h) // 2
        canvas.paste(src, (x, y))

        # Subtle page number overlay (bottom-right, semi-transparent)
        draw = ImageDraw.Draw(canvas)
        small_font = _load_font(max(14, config.FONT_SIZE - 8))
        footer = f"{page_num + 1}/{total_pages}"
        bbox = small_font.getbbox(footer)
        fw = bbox[2] - bbox[0]
        fh = bbox[3] - bbox[1]
        # Draw a small background rectangle for readability
        pad = 4
        rx = config.DISPLAY_WIDTH - fw - 15 - pad
        ry = config.DISPLAY_HEIGHT - fh - 10 - pad
        draw.rectangle(
            [rx - pad, ry - pad, rx + fw + pad, ry + fh + pad],
            fill=240,
        )
        draw.text((rx, ry), footer, fill=80, font=small_font)

        return canvas

    # ── EPUB processing ───────────────────────────────────

    def _process_epub(self, book_path: Path) -> list[list[dict]]:
        """Parse EPUB and return paginated render instructions (text + images)."""
        book = epub.read_epub(str(book_path))

        # Build image lookup: filename/path → bytes
        image_items: dict[str, bytes] = {}
        for item in book.get_items():
            if item.get_type() == ebooklib.ITEM_IMAGE:
                # Store by full path and by filename for flexible matching
                name = item.get_name()
                image_items[name] = item.get_content()
                # Also store by just filename
                basename = name.rsplit("/", 1)[-1] if "/" in name else name
                image_items[basename] = item.get_content()

        log.info(
            f"EPUB loaded: {len(image_items)//2} images, "
            f"{sum(1 for i in book.get_items() if i.get_type() == ebooklib.ITEM_DOCUMENT)} documents"
        )

        # Get chapters in spine order
        all_blocks = []
        spine_ids = [item_id for item_id, _ in book.spine]

        for item in book.get_items():
            if (
                item.get_type() == ebooklib.ITEM_DOCUMENT
                and item.get_id() in spine_ids
            ):
                html = item.get_content().decode("utf-8", errors="replace")
                blocks = _extract_content_blocks(html, image_items)
                if blocks:
                    all_blocks.extend(blocks)

        if not all_blocks:
            # Fallback: try all documents regardless of spine
            for item in book.get_items_of_type(ebooklib.ITEM_DOCUMENT):
                html = item.get_content().decode("utf-8", errors="replace")
                blocks = _extract_content_blocks(html, image_items)
                if blocks:
                    all_blocks.extend(blocks)

        # Detect book type for logging
        image_blocks = sum(1 for b in all_blocks if b["type"] == "image")
        text_blocks = sum(1 for b in all_blocks if b["type"] != "image")
        log.info(f"Content: {text_blocks} text blocks, {image_blocks} image blocks")

        if not all_blocks:
            all_blocks = [{"text": "Could not extract content from this book.", "type": "paragraph"}]

        return self.layout.paginate(all_blocks)

    # ── PDF processing ────────────────────────────────────

    def _process_pdf(self, book_path: Path) -> int:
        """For PDFs we render on-demand via PyMuPDF, just return page count."""
        if not HAS_PYMUPDF:
            raise RuntimeError("PyMuPDF not installed — cannot render PDFs")
        doc = fitz.open(str(book_path))
        count = len(doc)
        doc.close()
        return count

    def _render_pdf_page(self, book_path: Path, page_num: int) -> Image.Image:
        """Render a single PDF page to a grayscale image."""
        doc = fitz.open(str(book_path))
        page = doc[page_num]

        # Scale to fit display
        rect = page.rect
        scale_w = config.DISPLAY_WIDTH / rect.width
        scale_h = config.DISPLAY_HEIGHT / rect.height
        scale = min(scale_w, scale_h)

        mat = fitz.Matrix(scale, scale)
        pix = page.get_pixmap(matrix=mat, colorspace=fitz.csGRAY)

        img = Image.frombytes("L", [pix.width, pix.height], pix.samples)

        # Center on display-sized canvas
        canvas = Image.new("L", (config.DISPLAY_WIDTH, config.DISPLAY_HEIGHT), 255)
        x = (config.DISPLAY_WIDTH - img.width) // 2
        y = (config.DISPLAY_HEIGHT - img.height) // 2
        canvas.paste(img, (x, y))

        doc.close()
        return canvas

    # ── Public interface ──────────────────────────────────

    # Parsed page layouts are saved next to the page images: parsing a book
    # takes 10-60 s, loading the saved layout well under a second. Without it
    # the first uncached page after a server restart stalls for the parse.
    def _pages_path(self, cache_key: str) -> Path:
        return self.cache_dir / cache_key / "pages.pickle"

    def _save_pages(self, cache_key: str, pages: list) -> None:
        path = self._pages_path(cache_key)
        tmp = path.with_suffix(".tmp")
        try:
            tmp.write_bytes(pickle.dumps(pages, protocol=pickle.HIGHEST_PROTOCOL))
            tmp.replace(path)
        except Exception:
            log.exception(f"Could not save page layout {path}")

    def _epub_pages(self, info: dict) -> list:
        """The book's page layouts: in memory, else saved, else parsed."""
        if info["pages"] is None:
            path = self._pages_path(info["cache_key"])
            pages = None
            if path.exists():
                try:
                    pages = pickle.loads(path.read_bytes())
                except Exception:
                    log.exception(f"Bad saved page layout {path}, re-parsing")
            if pages is None or len(pages) != info["total_pages"]:
                pages = self._process_epub(info["path"])
                self._save_pages(info["cache_key"], pages)
            info["pages"] = pages
        return info["pages"]

    def prepare_book(self, book_id: str, book_path: Path) -> dict:
        """
        Parse and paginate a book. Returns metadata dict with total_pages.
        Pages are rendered lazily and cached to disk as JPEGs.
        """
        cache_key = self._cache_key(book_path)
        meta_path = self._get_metadata_path(cache_key)

        # Check if already processed
        if meta_path.exists():
            meta = json.loads(meta_path.read_text())
            self._book_cache[book_id] = {
                "cache_key": cache_key,
                "path": book_path,
                "total_pages": meta["total_pages"],
                "is_pdf": meta.get("is_pdf", False),
                "pages": None,  # lazy
            }
            return meta

        ext = book_path.suffix.lower()

        if ext == ".pdf":
            total = self._process_pdf(book_path)
            meta = {"total_pages": total, "is_pdf": True, "cache_key": cache_key}
            self._book_cache[book_id] = {
                "cache_key": cache_key,
                "path": book_path,
                "total_pages": total,
                "is_pdf": True,
                "pages": None,
            }
        else:
            # EPUB (or similar)
            pages = self._process_epub(book_path)
            self._save_pages(cache_key, pages)
            total = len(pages)
            meta = {"total_pages": total, "is_pdf": False, "cache_key": cache_key}
            self._book_cache[book_id] = {
                "cache_key": cache_key,
                "path": book_path,
                "total_pages": total,
                "is_pdf": False,
                "pages": pages,
            }

        meta_path.write_text(json.dumps(meta))
        return meta

    def get_page_image(
        self, book_id: str, page_num: int, quality: int = 85
    ) -> bytes:
        """
        Get a rendered page as JPEG bytes.
        Caches to disk after first render.
        """
        info = self._book_cache.get(book_id)
        if not info:
            raise ValueError(f"Book {book_id} not prepared")

        if page_num < 0 or page_num >= info["total_pages"]:
            raise ValueError(f"Page {page_num} out of range (0-{info['total_pages']-1})")

        cache_path = self._get_page_cache_path(info["cache_key"], page_num)

        # Return cached if exists
        if cache_path.exists():
            return cache_path.read_bytes()

        # Render
        if info["is_pdf"]:
            img = self._render_pdf_page(info["path"], page_num)
        else:
            pages = self._epub_pages(info)
            img = self._render_page_image(pages[page_num], page_num, info["total_pages"])

        # Save to cache
        # Convert to RGB — the M5EPD JPEG decoder doesn't support grayscale colorspace
        if img.mode == "L":
            img = img.convert("RGB")
        buf = io.BytesIO()
        if img.mode == "L":
            img = img.convert("RGB")
        img.save(buf, format="JPEG", quality=quality)
        jpeg_bytes = buf.getvalue()
        cache_path.write_bytes(jpeg_bytes)

        return jpeg_bytes

    def get_page_g4(self, book_id: str, page_num: int) -> Optional[bytes]:
        """
        Get a text page in the compact "g4" format: 16 gray levels (what the
        e-ink panel shows), 4 bits per pixel, 2 pixels per byte with the left
        pixel in the high nibble, rows top to bottom, zlib-compressed:

            b"G4" | version 1 (u8) | 0 (u8) | width (u16 LE) | height (u16 LE) | zlib data

        About 20 KB per page against ~100 KB for a JPEG, and lossless at the
        panel's 16 levels. Returns None for pages that aren't plain text
        (PDF and full-page images keep their dithered JPEG); callers fall
        back to get_page_image(). Cached to disk next to the JPEGs.
        """
        info = self._book_cache.get(book_id)
        if not info:
            raise ValueError(f"Book {book_id} not prepared")
        if page_num < 0 or page_num >= info["total_pages"]:
            raise ValueError(f"Page {page_num} out of range (0-{info['total_pages']-1})")
        if info["is_pdf"]:
            return None

        jpg_path = self._get_page_cache_path(info["cache_key"], page_num)
        cache_path = jpg_path.with_suffix(".g4")
        if cache_path.exists():
            data = cache_path.read_bytes()
            return data or None          # empty file = not a text page

        pages = self._epub_pages(info)
        instr = pages[page_num]
        if len(instr) == 1 and instr[0].get("type") == "image":
            cache_path.write_bytes(b"")
            return None

        img = self._render_page_image(instr, page_num, info["total_pages"])
        if img.mode != "L":
            img = img.convert("L")
        w, h = img.size
        px = img.point(lambda v: (v * 15 + 127) // 255).tobytes()
        # Pack pairs of 4-bit values: every byte is < 16, so shifting the
        # whole big-endian integer left by 4 moves each into its high nibble
        n = len(px) // 2
        packed = ((int.from_bytes(px[0::2], "big") << 4)
                  | int.from_bytes(px[1::2], "big")).to_bytes(n, "big")
        data = b"G4" + bytes([1, 0]) + struct.pack("<HH", w, h) + zlib.compress(packed, 9)
        cache_path.write_bytes(data)
        return data

    def get_page_count(self, book_id: str) -> int:
        info = self._book_cache.get(book_id)
        if not info:
            raise ValueError(f"Book {book_id} not prepared")
        return info["total_pages"]

    def clear_cache(self, book_id: Optional[str] = None):
        """Clear rendered page cache."""
        import shutil

        if book_id and book_id in self._book_cache:
            key = self._book_cache[book_id]["cache_key"]
            p = self.cache_dir / key
            if p.exists():
                shutil.rmtree(p)
            del self._book_cache[book_id]
        elif not book_id:
            if self.cache_dir.exists():
                shutil.rmtree(self.cache_dir); self.cache_dir.mkdir(parents=True, exist_ok=True)
            self.cache_dir.mkdir(parents=True, exist_ok=True)
            self._book_cache.clear()
