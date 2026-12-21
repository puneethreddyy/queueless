# QueueLess Production Deployment Guide (Path A: $0/month)

QueueLess compiles to a single native **C11 executable** powered by **CivetWeb v1.16** (HTTP + WebSockets).

- **Cloud / Production (Default — Path A, `$0/mo`):** Connects to **Supabase Free PostgreSQL 17** over TLS (`libpq`, anonymous `PQexecParams`), so the backend container is completely stateless and needs **no persistent disk**.
- **Local Windows Development (Unchanged):** Keeps using **SQLite 3** (`backend/src/database.c` + `backend/src/canteen.c`) with zero changes to your existing workflow.

---

## 1. Free (`$0/mo`) Hosting Comparison

| Layer | Platform | Cost | Limits & Trade-offs | Best For |
|---|---|---:|---|---|
| **Database** | **Supabase Free** (PG 17) | **$0/mo** | 500 MB DB, 5 GB egress, auto-pauses after **7 days** idle, direct DB is IPv6-only → use free **Supavisor IPv4 pooler** | Managed Postgres + TLS |
| **C Backend (Rec.)** | **Koyeb Free** ⭐ | **$0/mo** | 512 MB RAM, 0.1 vCPU, WebSockets + HTTPS, **1–5s wake** after 1 hr idle (card pre-auth hold required) | Fastest `$0/mo` wake |
| **C Backend (No Card)** | **Render Free** | **$0/mo** | 750 hrs/mo, WebSockets + HTTPS, **~60s wake** after 15 min idle (no card required) | Easiest Blueprint deploy |
| **Paid Alternative** | **Railway Hobby** | ~$5/mo | Always-on, persistent volume (supports SQLite build too) | Zero cold start |

> **Recommendation (Path A):** Pair **Supabase Free** with **Koyeb Free** (1–5s cold start) or **Render Free** (no credit card, uses [`render.yaml`](../render.yaml)).

---

## 2. Architecture (Path A)

```mermaid
flowchart LR
    Browser["Students (Guest) & Staff Browser"] -- "HTTPS + WSS" --> Edge["TLS Proxy (Koyeb / Render)"]
    Edge -- "HTTP + WS Upgrade :8080" --> App["queueless_server (C11 + CivetWeb + libpq)"]
    App -- "Health Probe" --> Health["GET /api/health"]
    App -- "TLS (sslmode=require, IPv4)" --> Pooler["Supavisor Pooler (Supabase)"]
    Pooler --> DB[("Supabase PostgreSQL 17 (RLS locked)")]
```

**Security posture on Supabase:**
- All 14 tables in `public` have **Row Level Security (RLS) enabled** with **zero `anon`/`authenticated` policies** and `REVOKE ALL ... FROM anon, authenticated`.
- Supabase's auto-exposed Data REST API cannot read or write any table — **only your C11 backend** accesses PostgreSQL over TLS using `DATABASE_URL`.

---

## 3. Environment Variables

Never hardcode credentials or commit `.env` files. Set these in Koyeb / Render:

| Variable | Value | Purpose |
|---|---|---|
| `DATABASE_URL` | `postgresql://postgres.<ref>:<password>@aws-0-<region>.pooler.supabase.com:6543/postgres?sslmode=require` | **Supavisor IPv4 Pooler URI** (NOT direct `db.<ref>.supabase.co:5432`!). |
| `PORT` | *(injected by host, e.g. `8080`)* | Primary listen port (`QUEUELESS_PORT` fallback). |
| `QUEUELESS_HOST` | `0.0.0.0` | Cloud bind address. |
| `QUEUELESS_HEADLESS` | `1` | Keeps server alive with closed `stdin`, handles `SIGINT`/`SIGTERM`. |
| `QUEUELESS_STATIC_DIR` | `/app/frontend` | Path to static HTML/CSS/JS assets. |
| `QUEUELESS_SECURE_COOKIES` | `1` | Adds `; Secure` to session cookies (auto-enabled on `X-Forwarded-Proto: https`). |
| `QUEUELESS_REQUIRE_AUTH` | `0` | Keeps Student **Guest** access instant with zero login. |
| `QUEUELESS_SIGNING_KEY` | 64-char random hex string | Fixed HMAC-SHA256 secret for ticket verification codes. |
| `QUEUELESS_ADMIN_EMAIL` | Your single staff email | Seeds the single `staff` admin account on first boot. |
| `QUEUELESS_ADMIN_PASSWORD` | Strong unique password | Stored only as PBKDF2-HMAC-SHA256 hash (`100k` iterations + salt). |
| `QUEUELESS_STAFF_KEY` | *(optional strong secret)* | Optional `X-Staff-Key` header fallback for staff APIs. |
| `QUEUELESS_ALLOWED_ORIGIN` | *(leave unset for same-origin)* | Optional strict CORS & WebSocket `Origin` allow-list (never `*`). |

> **Critical IPv4 trap:** Supabase Free's direct connection (`db.<project-ref>.supabase.co:5432`) is **IPv6-only**, and Koyeb/Render containers default to IPv4. Always click **Connect → Pooler (Session or Transaction mode)** in Supabase to copy the `pooler.supabase.com` URI and keep `?sslmode=require`.
> QueueLess uses anonymous `PQexecParams` (`$1, $2, ...`) instead of named prepared statements, so it works cleanly with **both** port `5432` (Session Pooler) and port `6543` (Transaction Pooler).

---

## 4. Building on Linux (Docker or VPS)

### Option A — Docker (Default: PostgreSQL / Path A)
```bash
docker build -t queueless:pg .
docker run -d --name queueless \
  -p 8080:8080 \
  -e DATABASE_URL="postgresql://postgres.<ref>:<password>@aws-0-<region>.pooler.supabase.com:6543/postgres?sslmode=require" \
  -e QUEUELESS_ADMIN_EMAIL="admin@yourdomain.edu" \
  -e QUEUELESS_ADMIN_PASSWORD="replace-with-strong-password" \
  -e QUEUELESS_SIGNING_KEY="$(openssl rand -hex 32)" \
  -e QUEUELESS_SECURE_COOKIES=0 \
  queueless:pg
```

*(Use `QUEUELESS_SECURE_COOKIES=0` only for local plain-HTTP testing; keep `1` behind HTTPS in production.)*

### Option B — Docker (SQLite fallback)
```bash
docker build --build-arg DB_BACKEND=sqlite -t queueless:sqlite .
```

### Option C — Native Linux Build (Ubuntu / Debian) with PostgreSQL
```bash
sudo apt update && sudo apt install -y build-essential curl libpq-dev
curl -fsSL https://github.com/civetweb/civetweb/archive/refs/tags/v1.16.tar.gz -o /tmp/civetweb.tar.gz
tar -xzf /tmp/civetweb.tar.gz -C /tmp
gcc -O2 -DNDEBUG -DUSE_WEBSOCKET -DUSE_IPV6 -DUSE_STACK_SIZE=102400 -DNO_SSL -DNO_CGI -DNO_CACHING \
  -pthread -I/tmp/civetweb-1.16/include -c /tmp/civetweb-1.16/src/civetweb.c -o /tmp/civetweb.o
gcc -std=c11 -O2 -Wall -Wextra -Werror -DQUEUELESS_USE_PG \
  -Ibackend/include -I/usr/include/postgresql -I/tmp/civetweb-1.16/include \
  backend/src/server.c backend/src/queue.c backend/src/token.c \
  backend/src/database_pg.c backend/src/pg_util.c backend/src/crypto.c backend/src/canteen_pg.c \
  /tmp/civetweb.o -lpq -lm -lpthread -ldl -o queueless_server
```

---

## 5. Step-by-Step Deployment (Path A)

### Step 1 — Get your Supabase IPv4 Pooler URI
1. Your Supabase schema (`database/schema_postgres.sql`) is already applied to project **`zopkigkiczcpnsmrstkt`** (`eu-west-1`, PG 17) with all 14 tables, RLS enabled, and default reference data seeded (`5` services, `4` stations, `4` chefs, `9` menu items).
2. In the Supabase Dashboard, click **Connect** → **Transaction pooler** (or **Session pooler**).
3. Copy the URI, replace `[YOUR-PASSWORD]` with your database password (URL-encode special characters like `@` → `%40`), and append `?sslmode=require` (or `&sslmode=require`).

*(Note: Choose **Frankfurt / EU** on Render or Koyeb so the backend sits right next to Supabase `eu-west-1` for lowest latency!)*

### Step 2A — Deploy on Koyeb Free (Recommended, 1–5s wake)
1. Push your approved changes to GitHub (`puneethreddyy/queueless`).
2. Sign in to Koyeb → **Create Service** → **Web Service** → **GitHub** → select `puneethreddyy/queueless`.
3. Builder: **Dockerfile** (uses [`Dockerfile`](../Dockerfile) at repo root).
4. Instance: **Free** (region: **Frankfurt**).
5. Health check: HTTP **`/api/health`** on port `8080`.
6. Set Environment Variables: `DATABASE_URL`, `QUEUELESS_ADMIN_EMAIL`, `QUEUELESS_ADMIN_PASSWORD`, `QUEUELESS_SIGNING_KEY` (64-char hex), `QUEUELESS_SECURE_COOKIES=1`, `QUEUELESS_HEADLESS=1`, `QUEUELESS_HOST=0.0.0.0`.
7. Deploy, check logs for `DB Engine      : PostgreSQL (libpq)` and `Server Status  : RUNNING`, then open `https://<your-app>.koyeb.app/api/health`.

### Step 2B — Deploy on Render Free (No Card, ~60s wake)
1. Push your approved changes to GitHub (`puneethreddyy/queueless`).
2. Render Dashboard → **New +** → **Blueprint** → select `puneethreddyy/queueless`.
3. Render reads [`render.yaml`](../render.yaml) (`plan: free`, `region: frankfurt`, no disk, `/api/health`).
4. Paste `DATABASE_URL`, `QUEUELESS_ADMIN_EMAIL`, and `QUEUELESS_ADMIN_PASSWORD` when prompted.
5. Click **Apply** and verify `https://<your-app>.onrender.com/api/health`.

---

## 6. Free-Tier Maintenance & Limitations

- **Supabase 7-day pause:** Free Supabase projects auto-pause after 7 days with no DB activity. Opening `/api/health` (which runs `SELECT 1;`) at least once every few days keeps it active — or unpause it in 1 click inside the Supabase Dashboard (1-year restore window).
- **Cold starts:** Koyeb Free wakes in ~1–5s; Render Free wakes in ~60s. Students may briefly wait on the very first request after idle sleep.
- **Single-instance limit:** QueueLess maintains an in-memory queue snapshot (`MAX_STUDENTS = 1000`). Run **1 replica** per deployment.
- **Verification status on this local Windows machine:**
  - SQLite backend (`database.c`, `canteen.c`, `server.c`): **compiled cleanly** with `-std=c11 -O2 -Wall -Wextra -Werror` and **passed** `test_queue_api.ps1` + `test_canteen_engine.ps1`.
  - PostgreSQL backend (`pg_util.c`, `database_pg.c`, `canteen_pg.c`, `server.c -DQUEUELESS_USE_PG`): **compiled cleanly** locally via MSYS2 `mingw-w64-ucrt-x86_64-postgresql` (`-std=c11 -O2 -Wall -Wextra -Werror -lpq`) and **passed** end-to-end tests against a temporary local PostgreSQL cluster (health, queue core, auth, concurrency, WebSockets, Smart Canteen scenarios, restart persistence, and all 4 non-canteen services).
  - Linux Docker image build (`Dockerfile`): **not yet built locally** (Docker/WSL are not installed on this Windows machine) — verify on first Koyeb/Render build.
- **Never commit:** `.env`, `DATABASE_URL`, `*.db`, `*.exe`, or real passwords.

---

## 7. Optional Alternative Hosting Configs (Included in Repo)

The repo also keeps three ready-to-use config templates if you ever switch away from Koyeb Free / Render Free:

- **[`railway.toml`](../railway.toml) (Railway):** Points Railway's builder at [`Dockerfile`](../Dockerfile) with `/api/health` (`30s` timeout) and `ON_FAILURE` restarts (max `5`). Uses PostgreSQL (`DATABASE_URL`) by default, or pass build arg `DB_BACKEND=sqlite` + mount a volume at `/data`.
- **[`deploy/Caddyfile`](../deploy/Caddyfile) (Linux VPS reverse proxy):** Automatic HTTPS + WSS termination via Caddy forwarding REST, static assets, and `/ws` WebSocket upgrades to `127.0.0.1:8080`, sending `X-Forwarded-Proto: https` (so cookies auto-enable `; Secure`) and `X-Real-IP`. Replace `queueless.example.edu` with your real domain before use.
- **[`deploy/queueless.service`](../deploy/queueless.service) (Linux VPS `systemd` unit):** Runs `/opt/queueless/queueless_server` as the unprivileged `queueless` user after `network-online.target`, loads secrets from `/etc/queueless.env` (`chmod 600`), restarts on failure, shuts down cleanly via `SIGTERM`, and hardens the process (`NoNewPrivileges`, `PrivateTmp`, `ProtectSystem=strict`). Create `/var/lib/queueless` if using SQLite, or remove `ReadWritePaths` for PostgreSQL-only deployments.
