"""
Jellyfin API client for book library access.
"""

import httpx
from datetime import datetime, timezone
import logging
from pathlib import Path
from typing import Optional

import config

log = logging.getLogger(__name__)


class JellyfinClient:
    def __init__(
        self,
        url: str = config.JELLYFIN_URL,
        api_key: str = config.JELLYFIN_API_KEY,
    ):
        self.base = url.rstrip("/")
        self.api_key = api_key
        self.user_id: Optional[str] = None
        self._client = httpx.AsyncClient(
            base_url=self.base,
            headers={"Authorization": f'MediaBrowser Token="{self.api_key}"'},
            timeout=30.0,
        )

    async def resolve_user(self) -> Optional[str]:
        """Resolve and cache the Jellyfin user ID (GUID)."""
        if config.JELLYFIN_USER_ID:
            # If it looks like a GUID, use directly. Otherwise treat as username.
            candidate = config.JELLYFIN_USER_ID
            if len(candidate) == 32 or "-" in candidate:
                self.user_id = candidate
            else:
                users = await self.get_users()
                for u in users:
                    if u.get("Name", "").lower() == candidate.lower():
                        self.user_id = u["Id"]
                        break
                if not self.user_id:
                    log.warning(f"No Jellyfin user found matching '{candidate}'")
        else:
            users = await self.get_users()
            if users:
                self.user_id = users[0]["Id"]
        return self.user_id

    # ── Library browsing ──────────────────────────────────

    async def get_books(self) -> list[dict]:
        """Return all Book items from Jellyfin, including per-user progress."""
        params = {
            "IncludeItemTypes": "Book",
            "Recursive": "true",
            "Fields": "Path,MediaSources,Overview,DateCreated,UserData,People,ProductionYear",
            "SortBy": "SortName",
            "SortOrder": "Ascending",
        }
        if self.user_id:
            resp = await self._client.get(
                f"/Users/{self.user_id}/Items", params=params,
            )
        else:
            resp = await self._client.get("/Items", params=params)
        resp.raise_for_status()
        data = resp.json()
        return data.get("Items", [])

    async def get_book(self, item_id: str) -> Optional[dict]:
        """Get metadata for a single book, including user progress."""
        if self.user_id:
            resp = await self._client.get(
                f"/Users/{self.user_id}/Items/{item_id}",
                params={"Fields": "Path,MediaSources,Overview,UserData"},
            )
        else:
            resp = await self._client.get(
                f"/Items/{item_id}",
                params={"Fields": "Path,MediaSources,Overview,UserData"},
            )
        if resp.status_code in (400, 404):
            return None
        resp.raise_for_status()
        return resp.json()

    async def get_book_cover(self, item_id: str) -> Optional[bytes]:
        """Download cover art as JPEG bytes."""
        resp = await self._client.get(
            f"/Items/{item_id}/Images/Primary",
            params={
                "maxWidth": config.DISPLAY_WIDTH,
                "maxHeight": config.DISPLAY_HEIGHT,
                "format": "Jpg",
                "quality": 80,
            },
        )
        if resp.status_code == 404:
            return None
        resp.raise_for_status()
        return resp.content

    async def download_book(self, item_id: str, dest: Path) -> Path:
        """
        Download the book file (EPUB/PDF) to dest directory.
        Returns the path to the downloaded file.
        """
        # Get item info to determine filename
        item = await self.get_book(item_id)
        if not item:
            raise ValueError(f"Book {item_id} not found")

        # Determine file extension from the item's path
        source_path = item.get("Path", "")
        ext = Path(source_path).suffix.lower() if source_path else ".epub"
        local_path = dest / f"{item_id}{ext}"

        if local_path.exists():
            log.info(f"Book already cached: {local_path}")
            return local_path

        log.info(f"Downloading book {item_id} -> {local_path}")
        resp = await self._client.get(f"/Items/{item_id}/Download")
        resp.raise_for_status()

        local_path.parent.mkdir(parents=True, exist_ok=True)
        local_path.write_bytes(resp.content)
        log.info(f"Downloaded {len(resp.content)} bytes")
        return local_path

    # ── Progress sync ────────────────────────────────────

    async def get_users(self) -> list[dict]:
        """Get all users (needed to scope progress updates)."""
        resp = await self._client.get("/Users")
        resp.raise_for_status()
        return resp.json()

    async def get_first_user_id(self) -> Optional[str]:
        """Get the first (or only) user's ID as a convenience."""
        users = await self.get_users()
        if users:
            return users[0]["Id"]
        return None

    async def get_jellyfin_progress(self, user_id: str, item_id: str) -> Optional[dict]:
        """
        Get Jellyfin's stored progress for a book.
        Includes RunTimeTicks so callers can reverse the tick→page mapping.
        """
        resp = await self._client.get(
            f"/Users/{user_id}/Items/{item_id}",
            params={"Fields": "UserData"},
        )
        if resp.status_code == 404:
            return None
        resp.raise_for_status()
        data = resp.json()
        ud = data.get("UserData", {})
        ud["_RunTimeTicks"] = data.get("RunTimeTicks", 0)
        return ud

    async def update_jellyfin_progress(
        self,
        user_id: str,
        item_id: str,
        current_page: int,
        total_pages: int,
    ):
        """
        Sync reading progress back to Jellyfin.

        Jellyfin computes PlayedPercentage = PlaybackPositionTicks / RunTimeTicks,
        ignoring whatever we pass for PlayedPercentage. So we scale our page
        position into the RunTimeTicks range.
        """
        # Get the item's RunTimeTicks
        resp = await self._client.get(f"/Users/{user_id}/Items/{item_id}")
        resp.raise_for_status()
        run_ticks = resp.json().get("RunTimeTicks", 0)

        fraction = current_page / max(total_pages, 1) if total_pages > 0 else 0

        if run_ticks > 0:
            ticks = int(fraction * run_ticks)
        else:
            run_ticks = max(total_pages, 1) * 10000000
            ticks = int(fraction * run_ticks)

        is_finished = total_pages > 0 and current_page >= total_pages - 1

        payload = {
            "ItemId": item_id,
            "PlaybackPositionTicks": ticks,
            "Played": is_finished,
            "LastPlayedDate": datetime.now(timezone.utc).isoformat(),
        }

        resp = await self._client.post(
            f"/Users/{user_id}/Items/{item_id}/UserData",
            json=payload,
        )
        resp.raise_for_status()
        percentage = fraction * 100
        log.info(
            f"Synced progress to Jellyfin: book={item_id} "
            f"page={current_page}/{total_pages} ({percentage:.1f}%) "
            f"ticks={ticks}/{run_ticks} finished={is_finished}"
        )

    async def close(self):
        await self._client.aclose()
