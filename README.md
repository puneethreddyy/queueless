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
- **Student Dashboard (`/`):** Live service overview cards, join queue, instant token copy, saved active token in `localStorage`, live position/progress bar, inline cancel confirmation, skipped/served/paused badges, and toast notifications.
- **Staff Operations Console (`/staff.html`):** Service switcher pills, active counter stepper (`1`–`10`), counter assignment dropdown, KPI cards, **Active Queue**, **Skipped**, and **Completed** tabs, **Call Next**, **Serve**, **Skip**, **Cancel**, **Pause/Resume**, and optional `QUEUELESS_STAFF_KEY` unlock gate.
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
│   └── staff.js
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
gcc -Wall -Wextra -Werror -Ibackend/include backend/src/server.c backend/src/queue.c backend/src/token.c backend/src/database.c -lcivetweb -lsqlite3 -lm -o queueless_server.exe
```

### Build Console App (Optional)
```powershell
gcc -Wall -Wextra -Werror -Ibackend/include backend/src/main.c backend/src/queue.c backend/src/token.c backend/src/database.c -lsqlite3 -lm -o queueless.exe
```

### Run Locally
```powershell
.\queueless_server.exe
```

- **Student Dashboard:** `http://localhost:8080`
- **Staff Operations Panel:** `http://localhost:8080/staff.html`
- **Live WebSocket Feed:** `ws://localhost:8080/ws`

---

## Environment Variables

| Variable | Default | Purpose |
|---|---|---|
| `QUEUELESS_PORT` | `8080` | HTTP and WebSocket listening port. |
| `QUEUELESS_DB_PATH` | `database/queueless.db` | SQLite database file path (handy for tests/staging). |
| `QUEUELESS_STAFF_KEY` | *(unset)* | When set, all staff APIs require header `X-Staff-Key: <value>`. Unset = open local dev mode. |

Example with staff authorization enabled:
```powershell
$env:QUEUELESS_STAFF_KEY = "replace-with-strong-key"
.\queueless_server.exe
```

---

## API Reference

| Method | Endpoint | Auth | Description |
|---|---|---|---|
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

- **Cancellation ownership:** `POST /api/cancel` is currently callable without authentication so students can cancel tickets from the browser before user accounts exist. Real student/staff accounts with hashed passwords and per-user token ownership are planned for the next security phase.
- **No TLS built-in:** Local HTTP/WS is intended for development; production deployment should run behind a reverse proxy (HTTPS/WSS) with persistent volume storage for SQLite.
- **Capacity cap:** In-memory queue snapshot defaults to `MAX_STUDENTS = 1000` records. Archiving old days/records or querying SQLite directly with pagination will lift this cap cleanly.
- **Planned next:** QR code ticket verification, student & staff login (bcrypt/argon2 + sessions), daily analytics reports, and audit logs.

---

## Author

**Puneeth Reddy**
