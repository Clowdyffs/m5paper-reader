"""
M5Paper E-Reader Middleware Configuration
"""

# ── Jellyfin ──────────────────────────────────────────────
JELLYFIN_URL = "http://localhost:8096"
JELLYFIN_API_KEY = ""  # Create one in Jellyfin Dashboard → API Keys

# User ID for progress sync. Leave empty to auto-detect (uses first user).
# Find yours at: http://<jellyfin>:8096/Users (via API with your key)
JELLYFIN_USER_ID = ""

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

# ── Cache ─────────────────────────────────────────────────
CACHE_DIR = "cache"
PROGRESS_DIR = "progress"

# ── Server ────────────────────────────────────────────────
HOST = "0.0.0.0"
PORT = 8765
