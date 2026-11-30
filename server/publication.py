"""
Original (first) publication year for books.

Jellyfin's ProductionYear/PremiereDate are usually the *edition* date
(e.g. a 2019 translation of a 1880 novel), which makes "sort by published"
meaningless for classics. Resolution order:

  1. Manual override:  progress/published_overrides.json  {"<book id or exact title>": year}
  2. Cached lookup:    "published" in progress/<book id>.json
  3. Background lookup on Wikidata (paced, retried later on failure)
  4. Fallback:         Jellyfin ProductionYear (edition year)

Only the book title and author name are sent to Wikidata.
"""

import asyncio
import difflib
import json
import logging
import re
import time
from pathlib import Path
from typing import Callable, Optional

import httpx

log = logging.getLogger("m5reader.pub")

WIKIDATA_API = "https://www.wikidata.org/w/api.php"
USER_AGENT = "m5paper-reader-server/1.0 (personal e-reader)"
LOOKUP_SPACING_S = 10          # between books, to stay well under rate limits
RETRY_AFTER_S = 6 * 3600       # retry a failed lookup after this long
NOT_FOUND_RETRY_S = 30 * 86400 # retry "not found" after this long


def clean_title(title: str) -> str:
    """'Harry Potter 2 - Harry Potter and The Chamber of Secrets' -> part after ' - '."""
    if " - " in title:
        head, tail = title.split(" - ", 1)
        if len(tail) > 3:
            return tail.strip()
    return title.strip()


def _norm(s: str) -> str:
    return re.sub(r"[^a-z]", "", s.lower())


def _author_matches(wanted: str, label: str) -> bool:
    """Fuzzy surname match: 'Dostoevsky' vs 'Fyodor Dostoyevsky'."""
    if not wanted or not label:
        return False
    w = _norm(wanted.split()[-1])
    for part in label.split():
        if difflib.SequenceMatcher(None, w, _norm(part)).ratio() >= 0.8:
            return True
    return False


class PublicationYears:
    def __init__(self, progress_dir: Path,
                 load_meta: Callable[[str], dict],
                 save_meta: Callable[[str, dict], None]):
        self.overrides_path = progress_dir / "published_overrides.json"
        self.load_meta = load_meta
        self.save_meta = save_meta
        self._queue: dict[str, tuple[str, str]] = {}   # id -> (title, author)
        self._wake = asyncio.Event()
        self._task: Optional[asyncio.Task] = None

    # ── resolution ──────────────────────────────────────

    def overrides(self) -> dict:
        try:
            return json.loads(self.overrides_path.read_text())
        except FileNotFoundError:
            return {}
        except Exception as e:
            log.warning(f"Bad {self.overrides_path.name}: {e}")
            return {}

    def year_for(self, book_id: str, title: str, author: str,
                 edition_year: Optional[int], overrides: Optional[dict] = None,
                 meta: Optional[dict] = None) -> Optional[int]:
        """`overrides` and `meta` (the book's stored metadata) can be passed
        in when the caller already has them, to skip reading them again."""
        ov = overrides if overrides is not None else self.overrides()
        for key in (book_id, title):
            if key in ov:
                return int(ov[key])
        if meta is None:
            meta = self.load_meta(book_id)
        pub = meta.get("published")
        if isinstance(pub, int):
            return pub
        # Not known yet: queue a lookup unless one failed recently
        retry_at = meta.get("published_retry_at", 0)
        if time.time() >= retry_at:
            self._queue[book_id] = (title, author)
            self._wake.set()
        return edition_year

    # ── background lookup ───────────────────────────────

    def start(self):
        if not self._task:
            self._task = asyncio.create_task(self._worker())

    async def stop(self):
        if self._task:
            self._task.cancel()

    async def _worker(self):
        async with httpx.AsyncClient(timeout=20, headers={"User-Agent": USER_AGENT}) as client:
            while True:
                await self._wake.wait()
                self._wake.clear()
                while self._queue:
                    book_id, (title, author) = self._queue.popitem()
                    try:
                        year = await self._lookup(client, clean_title(title), author)
                        meta = self.load_meta(book_id)
                        if year:
                            meta["published"] = year
                            meta.pop("published_retry_at", None)
                            log.info(f"Published year for '{title}': {year}")
                        else:
                            meta["published_retry_at"] = int(time.time() + NOT_FOUND_RETRY_S)
                            log.info(f"Published year for '{title}': not found")
                        self.save_meta(book_id, meta)
                    except Exception as e:
                        meta = self.load_meta(book_id)
                        meta["published_retry_at"] = int(time.time() + RETRY_AFTER_S)
                        self.save_meta(book_id, meta)
                        log.warning(f"Published year lookup failed for '{title}': {e}")
                    await asyncio.sleep(LOOKUP_SPACING_S)

    async def _lookup(self, client: httpx.AsyncClient, title: str, author: str) -> Optional[int]:
        async def api(params):
            params = {**params, "format": "json"}
            r = await client.get(WIKIDATA_API, params=params)
            r.raise_for_status()
            return r.json()

        hits = (await api({"action": "wbsearchentities", "search": title, "language": "en",
                           "type": "item", "limit": 7}))["search"]
        ids = [h["id"] for h in hits]
        if not ids:
            return None
        ents = (await api({"action": "wbgetentities", "ids": "|".join(ids), "props": "claims"}))["entities"]

        cands = []   # (author ids, earliest year), in relevance order
        for i in ids:
            claims = ents.get(i, {}).get("claims", {})
            auth = [s["mainsnak"].get("datavalue", {}).get("value", {}).get("id")
                    for s in claims.get("P50", [])]
            years = []
            for s in claims.get("P577", []):
                t = s["mainsnak"].get("datavalue", {}).get("value", {}).get("time", "")
                m = re.match(r"[+-](\d{4})", t)
                if m:
                    years.append(int(m.group(1)))
            auth = [a for a in auth if a]
            if auth and years:
                cands.append((auth, min(years)))
        if not cands:
            return None

        author_ids = sorted({a for au, _ in cands for a in au})[:50]
        labels = (await api({"action": "wbgetentities", "ids": "|".join(author_ids),
                             "props": "labels|aliases", "languages": "en"}))["entities"]

        def names(aid):
            e = labels.get(aid, {})
            out = [e.get("labels", {}).get("en", {}).get("value", "")]
            out += [a.get("value", "") for a in e.get("aliases", {}).get("en", [])]
            return out

        for au, year in cands:
            if any(_author_matches(author, n) for a in au for n in names(a)):
                return year
        return None
