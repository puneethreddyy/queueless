# QueueLess Deployment Guide

QueueLess compiles to a single lightweight **C binary** powered by **CivetWeb** and **SQLite**. Because SQLite stores data in a local file (`database/queueless.db`), plan hosting carefully around **persistent disk storage**.

---

## 1. Production Environment Variables

Never hardcode secrets in C source files or commit `.env` files. Set these in your host's environment panel:

| Variable | Recommended Production Value | Purpose |
|---|---|---|
| `QUEUELESS_PORT` | Platform port (e.g. `8080`) | HTTP + WebSocket listening port. |
| `QUEUELESS_DB_PATH` | `/data/queueless.db` | Path inside a **persistent mounted volume**. |
| `QUEUELESS_SIGNING_KEY` | 64-char random hex string | Fixed HMAC-SHA256 secret for ticket verification codes. |
| `QUEUELESS_STAFF_KEY` | Strong random secret | Protects staff APIs via `X-Staff-Key` header. |
| `QUEUELESS_ADMIN_EMAIL` | `admin@yourdomain.edu` | Seeds initial staff account (role=`staff`) on boot. |
| `QUEUELESS_ADMIN_PASSWORD` | Strong unique password | Hashed with PBKDF2-HMAC-SHA256 (100k iterations). |
| `QUEUELESS_REQUIRE_AUTH` | `1` | Requires login to join/cancel queues and restricts `verifyCode` visibility. |

---

## 2. Hosting Options for C + SQLite

### Good fits (persistent disk available)
- **VPS (Ubuntu / Debian):** DigitalOcean, Hetzner, Oracle Free Tier, AWS EC2.
  - Compile natively with `gcc`, run under `systemd`, and put **Caddy** or **Nginx** in front for automatic **HTTPS / WSS** (with WebSocket upgrade headers!).
- **Fly.io / Railway / Render (with Persistent Volume):**
  - Mount a persistent volume at `/data` and set `QUEUELESS_DB_PATH=/data/queueless.db`.

### Poor fits (avoid without changing database)
- Serverless functions or ephemeral containers without a mounted volume — SQLite changes will be **wiped on every redeploy/restart**.

---

## 3. Reverse Proxy (Nginx WebSocket Example)

Always terminate TLS (HTTPS/WSS) in front of QueueLess so passwords and session cookies travel encrypted:

```nginx
server {
    listen 443 ssl;
    server_name queueless.yourdomain.edu;

    location /ws {
        proxy_pass http://127.0.0.1:8080/ws;
        proxy_http_version 1.1;
        proxy_set_header Upgrade $http_upgrade;
        proxy_set_header Connection "upgrade";
        proxy_set_header Host $host;
    }

    location / {
        proxy_pass http://127.0.0.1:8080;
        proxy_set_header Host $host;
        proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;
        proxy_set_header X-Forwarded-Proto https;
    }
}
```

---

## 4. Building on Linux (Ubuntu / Debian)

Install build dependencies (`build-essential`, `libsqlite3-dev`, and CivetWeb built/installed with `-DUSE_WEBSOCKET`):

```bash
gcc -O2 -Wall -Wextra -Werror -Ibackend/include \
  backend/src/server.c backend/src/queue.c backend/src/token.c \
  backend/src/database.c backend/src/crypto.c \
  -lcivetweb -lsqlite3 -lm -lpthread -o queueless_server
```

*(On Windows with MSYS2 UCRT64, replace `-lpthread` with `-lbcrypt`.)*

---

## 5. Pre-Deployment Checklist

- [ ] Run `tests\test_queue_api.ps1` and confirm 100% pass.
- [ ] Set `QUEUELESS_REQUIRE_AUTH=1`, `QUEUELESS_STAFF_KEY`, `QUEUELESS_SIGNING_KEY`, `QUEUELESS_ADMIN_EMAIL`, and `QUEUELESS_ADMIN_PASSWORD`.
- [ ] Enable HTTPS/WSS reverse proxy and add `Secure` flag to cookies in production.
- [ ] Mount persistent storage for `QUEUELESS_DB_PATH` and schedule daily backups (`sqlite3 /data/queueless.db ".backup /backups/queueless-$(date +%F).db"`).
- [ ] Note: QueueLess keeps one in-memory snapshot (`MAX_STUDENTS = 1000`), so run **one server instance** per SQLite file.
