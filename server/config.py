"""
M5Paper E-Reader Middleware Configuration

Connection settings and credentials come from the environment, never from
this file (the repo is public). systemd loads them from an EnvironmentFile;
for local runs, put them in server/.env (see .env.example).

Data (cache/, progress/) lives in the current working directory. The cache
keys include the book's path relative to it, so keep these relative or every
book gets re-parsed.
"""

import os
from pathlib import Path


def _load_dotenv(path: Path) -> None:
    """Minimal KEY=value loader for local runs; real env vars win."""
    if not path.is_file():
        return
    for line in path.read_text().splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, value = line.split("=", 1)
        os.environ.setdefault(key.strip(), value.strip().strip("\"'"))


_load_dotenv(Path(__file__).with_name(".env"))


def _env(name: str, default: str = "") -> str:
    return os.environ.get(name, default).strip()


# ── Jellyfin ──────────────────────────────────────────────
JELLYFIN_URL = _env("JELLYFIN_URL", "http://localhost:8096")
JELLYFIN_API_KEY = _env("JELLYFIN_API_KEY")  # Jellyfin Dashboard → API Keys

# User for progress sync: a user ID or a user name. Empty = first user.
JELLYFIN_USER_ID = _env("JELLYFIN_USER_ID")

# ── Display (M5Paper) ────────────────────────────────────
DISPLAY_WIDTH = 540
DISPLAY_HEIGHT = 960

# ── Rendering ─────────────────────────────────────────────
MARGIN_TOP = 50
MARGIN_BOTTOM = 50
MARGIN_LEFT = 45
MARGIN_RIGHT = 45
FONT_SIZE = 26
LINE_SPACING = 1.5          # multiplier on font size
PARAGRAPH_SPACING = 0.8     # extra spacing between paragraphs (multiplier on font size)

# Use a TTF font path, or None for Pillow's default
# Good choices: Liberation Serif, Noto Serif, DejaVu Serif
FONT_PATH = None  # e.g. "/usr/share/fonts/truetype/liberation/LiberationSerif-Regular.ttf"
FONT_BOLD_PATH = None
FONT_ITALIC_PATH = None

# ── Data (relative to the working directory) ─────────────
CACHE_DIR = "cache"        # downloaded books, rendered pages; safe to delete
PROGRESS_DIR = "progress"  # reading positions and overrides; back this up

# ── Server (only used by `python main.py`) ───────────────
HOST = _env("HOST", "0.0.0.0")
PORT = int(_env("PORT", "8765"))
