# QueueLess

**A Real-Time Virtual Queue Management System built with C, CivetWeb, SQLite, and Vanilla JavaScript.**

QueueLess lets students and customers join campus queues digitally, receive a unique token (`QL001`, `CN001`, `XR001`, `AD001`, `LB001`), track their live position over WebSockets, see counter-aware waiting time estimates, and cancel anytime — while giving staff a dedicated operations console.

---

## Architecture

```mermaid
flowchart LR
    Student["Student Dashboard (index.html)"] -- "REST + WebSocket /ws" --> Server["CivetWeb C Server (server.c)"]
    Staff["Staff Dashboard (staff.html)"] -- "REST + X-Staff-Key + /ws" --> Server
    CLI["Console App (main.c)"] --> Engine["Queue Engine (queue.c / token.c)"]
    Server --> Engine
    Engine --> DB["SQLite Layer (database.c)"]
    DB --> File[("database/queueless.db")]
```

- **Thread-safe C engine:** `CRITICAL_SECTION` on Windows (`pthread_mutex_t` on POSIX) guards shared queue state and multi-service token sequences.
- **Lightweight real-time sync:** `/ws` broadcasts minimal invalidation pings (`queue_updated`) so browsers refresh only the data they are authorized to read. Automatic 6-second polling fallback kicks in whenever WebSockets are unavailable.
- **Non-destructive SQLite schema:** Prepared statements prevent SQL injection, and startup auto-migration upgrades legacy single-queue databases to multi-service without losing existing `QLxxx` records.

---

## Features Implemented

- **5 independent campus queues** (`general`/`QL`, `canteen`/`CN`, `xerox`/`XR`, `admin`/`AD`, `library`/`LB`) with separate token numbering, pause state, and active counter counts.
- **Unified Entry Portal (`/`):** Two clear options — **I'm a Student** (instant guest access, zero email or password required) and **I'm Staff** (single staff admin account controlling all 5 services + analytics).
- **Student Dashboard (`/student.html`):** Guest-ready queue experience with live service overview cards, join queue, instant token copy, saved active token in `localStorage`, tamper-resistant **receipt code**, printable ticket view, live position/progress bar, inline cancel confirmation, skipped/served/paused badges, and toast notifications — with zero login prompts and zero staff/analytics links.
- **Staff Operations Console (`/staff.html`):** Service switcher pills, active counter stepper (`1`–`10`), counter assignment dropdown, KPI cards, **Verify Ticket** panel, **Active Queue**, **Skipped**, and **Completed** tabs, **Call Next**, **Serve**, **Skip**, **Cancel**, **Pause/Resume**, and staff key / staff account auth gate.
- **Admin Analytics & Audit Trail (`/admin.html`):** Daily & all-time KPIs, per-service breakdown cards, pure-CSS 24-hour Joins/Serves bar chart, and filterable SQLite audit log (latest 50 events).
- **Security & Auth:** Portable **FIPS 180-4 SHA-256 + RFC 2104 HMAC-SHA256 + RFC 2898 PBKDF2-HMAC-SHA256** (100,000 iterations + per-user CSPRNG salt), hashed 256-bit sessions in SQLite (`HttpOnly; SameSite=Strict` cookie or `Bearer` token), student token ownership enforcement (`403` if another student tries to cancel), JSON escaping, `X-Content-Type-Options: nosniff`, and persistent HMAC ticket signing secret.
- **Smart Waiting-Time Estimation:** Starts from each service's baseline duration (`base_avg_minutes`), automatically switches to a rolling average of up to the last 10 valid inter-service completion gaps (`30s`–`30m`) once enough served history exists, and scales by `activeCounters`.
- **Real-time updates:** Native CivetWeb WebSocket endpoint (`/ws`) with RFC 6455 close handshake, exponential backoff reconnect, and polling fallback.
- **SQLite persistence:** All tokens, lifecycle states (`0=cancelled`, `1=waiting`, `2=served`, `3=skipped`), timestamps, serving counters, and per-service pause/counter configs survive server restarts.
- **Strict API validation:** Validates token prefix + 3+ digits (rejects spaces, signs, overflow, unknown prefixes), returns proper HTTP codes (`400`, `401`, `404`, `405`, `409`, `503`), and uses `Cache-Control: no-store`.

---

## Project Structure

```text
queueless/
├── backend/
│   ├── include/
│   │   ├── database.h
│   │   ├── queue.h
│   │   └── token.h
│   └── src/
│       ├── crypto.c
│       ├── database.c
│       ├── main.c
│       ├── queue.c
│       ├── server.c
│       └── token.c
├── frontend/
│   ├── index.html
│   ├── style.css
│   ├── script.js
│   ├── staff.html
│   ├── staff.css
│   ├── staff.js
│   ├── admin.html
│   ├── admin.css
│   └── admin.js
├── docs/
│   └── DEPLOYMENT.md
├── database/
│   └── schema.sql
├── tests/
│   └── test_queue_api.ps1
├── .gitignore
└── README.md
```

---

## Prerequisites & Build (Windows / MSYS2 UCRT64)

Make sure MSYS2 UCRT64 has `gcc`, `sqlite3`, and `civetweb` installed (`C:\msys64\ucrt64\bin` on `PATH`).

### Build HTTP Web Server
```powershell
gcc -Wall -Wextra -Werror -Ibackend/include backend/src/server.c backend/src/queue.c backend/src/token.c backend/src/database.c backend/src/crypto.c -lcivetweb -lsqlite3 -lm -lbcrypt -o queueless_server.exe
```

### Build Console App (Optional)
```powershell
gcc -Wall -Wextra -Werror -Ibackend/include backend/src/main.c backend/src/queue.c backend/src/token.c backend/src/database.c backend/src/crypto.c -lsqlite3 -lm -lbcrypt -o queueless.exe
```

### Run Locally
```powershell
.\queueless_server.exe
```

- **Sign-In Portal:** `http://localhost:8080`
- **Student Dashboard:** `http://localhost:8080/student.html`
- **Staff Operations Panel:** `http://localhost:8080/staff.html`
- **Admin Analytics Panel:** `http://localhost:8080/admin.html`
- **Live WebSocket Feed:** `ws://localhost:8080/ws`

---

## Environment Variables

| Variable | Default | Purpose |
|---|---|---|
| `QUEUELESS_PORT` | `8080` | HTTP and WebSocket listening port. |
| `QUEUELESS_DB_PATH` | `database/queueless.db` | SQLite database file path (handy for tests/staging). |
| `QUEUELESS_STAFF_KEY` | *(unset)* | When set, staff APIs accept header `X-Staff-Key: <value>` (or a logged-in `staff` user session). |
| `QUEUELESS_ADMIN_EMAIL` | *(unset)* | Seeds a `staff` user account on startup when paired with `QUEUELESS_ADMIN_PASSWORD`. |
| `QUEUELESS_ADMIN_PASSWORD` | *(unset)* | Password hashed with PBKDF2-HMAC-SHA256 (100k iterations) for the seeded staff account. |
| `QUEUELESS_REQUIRE_AUTH` | `0` | Set to `1` to require login for joining/cancelling queues and viewing verification signatures. |
| `QUEUELESS_SIGNING_KEY` | *(auto-generated)* | HMAC-SHA256 secret for ticket verification codes (persisted in SQLite when unset). |

Example with staff authorization enabled:
```powershell
$env:QUEUELESS_STAFF_KEY = "replace-with-strong-key"
.\queueless_server.exe
```

---

## API Reference

| Method | Endpoint | Auth | Description |
|---|---|---|---|
| `POST` | `/api/auth/register` | Public | Register a `student` account (PBKDF2 hashed, sets `HttpOnly` cookie). |
| `POST` | `/api/auth/login` | Public | Sign in and create a hashed session token in SQLite. |
| `POST` | `/api/auth/logout` | Session | Delete session from SQLite and clear cookie. |
| `GET` | `/api/auth/me` | Session | Return current user profile (no hash) and their own tokens. |
| `GET` | `/api/verify?token=CN001&sig=XXXXXXXX` | Public | Verify HMAC-SHA256 ticket signature and return live status. |
| `GET` | `/api/analytics?action=all` | Staff | Return daily/all-time stats, 24-hour breakdown, and latest 50 audit logs. |
| `GET` | `/api/services` | Public | List all 5 services with waiting counts, counters, pause flag, and ETA source. |
| `POST` | `/api/join?service=canteen` | Public | Generate next token for service (defaults to `general`; `503` if paused). |
| `GET` | `/api/status?token=CN001` | Public | Return token status, people ahead, wait estimate, counters, and ETA metadata. |
| `POST` | `/api/cancel?token=CN001` | Public* | Cancel a waiting or skipped token (accepts query param or `{"token":"..."}`). |
| `GET` | `/api/queue?service=canteen` | Staff | Return active, skipped, and completed queues plus counts and ETA metadata. |
| `POST` | `/api/call-next?service=canteen&counter=1` | Staff | Serve the first waiting token in that service on the given counter. |
| `POST` | `/api/serve?token=CN001&counter=1` | Staff | Mark a specific waiting or skipped token as served. |
| `POST` | `/api/skip?token=CN001` | Staff | Skip a waiting token so waiting students behind move forward. |
| `POST` | `/api/pause?service=canteen` | Staff | Pause accepting new joins for a service (persisted in SQLite). |
| `POST` | `/api/resume?service=canteen` | Staff | Resume accepting new joins for a service. |
| `POST` | `/api/service/counters?service=canteen&counters=3` | Staff | Update active counters (`1`–`10`) for a service (persisted in SQLite). |
| `WS` | `/ws` | Public | Broadcasts `connected` and `queue_updated` invalidation frames. |

*\*See Known Limitations below regarding student cancellation ownership.*

---

## Automated Testing

Run the end-to-end verification script against a temporary database (your real `database/queueless.db` is never modified):

```powershell
powershell -ExecutionPolicy Bypass -File tests\test_queue_api.ps1
```

It verifies **77 assertions** covering:
- Token generation, ordering, cancellation, call-next, and waiting-time math.
- Server stop/restart persistence (tokens, states, pause flags, counter counts).
- Invalid token formats, overflow, unknown services/prefixes, wrong HTTP methods, and conflict errors.
- Staff endpoints (`queue`, `skip`, `serve`, `pause`, `resume`, `counters`) and `QUEUELESS_STAFF_KEY` authorization (`401`/`200`).
- Live WebSocket handshake, broadcast delivery on join/cancel, and clean RFC 6455 close.
- Multi-service isolation and historical ETA transition (baseline → rolling average).
- Non-destructive migration on a copy of the existing local database.

---

## Known Limitations & Future Roadmap

- **TLS / HTTPS:** Local HTTP/WS is intended for development; see [docs/DEPLOYMENT.md](docs/DEPLOYMENT.md) for reverse-proxy TLS, persistent SQLite volumes, and production cookie hardening (`Secure`).
- **Anonymous local dev mode:** When `QUEUELESS_REQUIRE_AUTH=0` (default for local learning), anonymous tokens can be joined and cancelled freely; any token joined by a logged-in student is strictly protected (`403` for other students). Set `QUEUELESS_REQUIRE_AUTH=1` for production.
- **Capacity cap:** In-memory queue snapshot defaults to `MAX_STUDENTS = 1000` records per single server instance.
- **Planned next:** Rate limiting, scannable QR image generation for the signed `verifyUrl`, CSV export for daily reports, and pagination beyond 1,000 records.

---

## Author

**Puneeth Reddy**
