# Book server

FastAPI middleware between a [Jellyfin](https://jellyfin.org/) book library
and the reader. It downloads EPUB/PDF books from Jellyfin, paginates them for
the 540×960 screen, renders pages as g4 or JPEG on demand, and keeps reading
progress. The API it serves is described in the [main README](../README.md#server-api).

| File | Purpose |
|------|---------|
| `main.py` | API routes |
| `jellyfin_client.py` | Jellyfin API: books, downloads, covers, users |
| `book_renderer.py` | EPUB/PDF pagination and page rendering, page cache |
| `publication.py` | Original publication year lookup (override file, Wikidata, Jellyfin) |
| `config.py` | Layout settings; connection settings come from the environment |
| `fsutil.py` | Atomic file writes |

## Run locally

```sh
cd server
python3 -m venv ../venv && ../venv/bin/pip install -r requirements.txt
cp .env.example .env   # fill in JELLYFIN_URL, JELLYFIN_API_KEY
mkdir -p ~/m5reader-data && cd ~/m5reader-data
/path/to/repo/venv/bin/python -m uvicorn --app-dir /path/to/repo/server main:app --port 8765
```

`cache/` and `progress/` are created in the working directory. `cache/` can be
deleted at any time (books are re-downloaded and re-parsed). `progress/` holds
reading positions, last-read times and `published_overrides.json`; it exists
only on the server, so back it up.

## Server layout

| Path | What |
|------|------|
| `/opt/m5paper-reader` | Clone of this repo (root-owned), `venv/` inside it |
| `/var/lib/m5paper-reader` | Data: `cache/`, `progress/` (owned by the `m5paper` user) |
| `/etc/m5paper-reader.env` | `JELLYFIN_*` settings, mode 600 |
| `/etc/systemd/system/m5paper-reader.service` | Copy of `m5paper-reader.service` |

Logs: `journalctl -u m5paper-reader`.

## Deploy

```sh
echo 'DEPLOY_HOST=root@<server>' > server/deploy.local   # once
server/deploy.sh             # origin/main
server/deploy.sh my-branch   # a pushed branch, e.g. to try a PR
server/deploy.sh <sha>       # roll back
```

The script checks out the ref on the server, reinstalls `requirements.txt`
and the unit file only when they changed, restarts the service and waits for
`/api/health`. It refuses to run if files were edited by hand on the server.

## First-time setup

As root on the server (Python 3.11, git, curl):

```sh
useradd --system --no-create-home m5paper
git clone https://github.com/Clowdyffs/m5paper-reader.git /opt/m5paper-reader
install -m 600 /opt/m5paper-reader/server/.env.example /etc/m5paper-reader.env
$EDITOR /etc/m5paper-reader.env
```

Then run `server/deploy.sh` from your machine: it creates the venv, installs
the unit and starts the service. Enable it at boot once with
`systemctl enable m5paper-reader`.
