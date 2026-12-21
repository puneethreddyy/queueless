# QueueLess

**A Real-Time Virtual Queue Management System built with C, CivetWeb, SQLite, and Vanilla JavaScript.**

QueueLess lets students and customers join campus queues digitally, receive a unique token (`QL001`, `CN001`, `XR001`, `AD001`, `LB001`), track their live position over WebSockets, see counter-aware waiting time estimates, and cancel anytime — while giving staff a dedicated operations console.

---

## Architecture

```mermaid
flowchart LR
    Student["Student Dashboard (student.html)"] -- "REST + WebSocket /ws" --> Server["CivetWeb C Server (server.c)"]
    Staff["Staff Dashboard (staff.html)"] -- "REST + Session / X-Staff-Key + /ws" --> Server
    CLI["Console App (main.c)"] --> Engine["Queue Engine (queue.c / token.c)"]
    Server --> Engine
    Server --> Canteen["Canteen Engine (canteen.c)"]
    Canteen --> Engine
    Engine --> DB["SQLite Layer (database.c)"]
    Canteen --> DB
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
- **Smart Waiting-Time Estimation (4 general services):** `general`, `xerox`, `admin`, and `library` start from `base_avg_minutes`, switch to a rolling average of up to 10 recent inter-service completion gaps (`30s`–`30m`), and scale by `activeCounters`.
- **Smart Canteen Waiting-Time Engine (`canteen` / `CN` only):**
  - **Single small-canteen workflow** — no dine-in/takeaway split and no table management anywhere in the student UI, staff UI, or backend scheduling logic.
  - Controlled menu catalogue (9 seeded items across 4 cooking stations and 4 chefs; configurable prep & batch parameters; no ingredient inventory tracking).
  - Student menu selection with quantities, order summary, token generation, and a **live `MM:SS` countdown** synchronized to server timestamps (`serverNow`, `readyAt`) — never resets on refresh and adjusts automatically when ETAs increase or decrease.
  - Simple staff **Live Orders** panel showing summary counts, token, items, quantities, live ETA countdown, status, and simple actions (`Call Next`, `Preparing`, `Ready`, `Served`, `Skip`, `Cancel`), plus a collapsed **Menu Availability** toggle strip.
  - Deterministic resource-aware scheduler in C using dynamic memory allocation (`malloc`, `calloc`, `realloc`, `free`) for variable-sized orders, items, batch groups, and tasks.
  - Supports quantity-based prep savings, cross-order batching bounded by `max_batch_capacity` and `max_batch_hold_min`, strict **station-level FCFS fairness** (later orders never jump ahead of earlier incompatible orders on the same cooking station), parallel scheduling across independent stations, honest delay reporting (`foodReadyMinutes: -1` + `blockedReason`) when a station or chef is unavailable, and drift-free timestamp anchoring (`placedAt` / `prepStartedAt`).
  - Automatic recalculation on every order, status change, cancellation, station/chef/menu update, plus `canteen_status_history` and `canteen_prep_history` (predicted vs. actual) powering real SQLite-backed backend metrics (`/api/canteen/metrics`: MAE, avg prediction delay, within ±2 min %, avg wait, avg prep, batch efficiency, orders/hour, cancellation rate).
- **Real-time updates:** Native CivetWeb WebSocket endpoint (`/ws`) with RFC 6455 close handshake, exponential backoff reconnect, and polling fallback.
- **SQLite persistence:** All tokens, lifecycle states (`0=cancelled`, `1=waiting`, `2=served`, `3=skipped`), timestamps, serving counters, and per-service pause/counter configs survive server restarts.
- **Strict API validation:** Validates token prefix + 3+ digits (rejects spaces, signs, overflow, unknown prefixes), returns proper HTTP codes (`400`, `401`, `404`, `405`, `409`, `503`), and uses `Cache-Control: no-store`.

---

## Project Structure

```text
queueless/
├── backend/
│   ├── include/
│   │   ├── canteen.h
│   │   ├── crypto.h
│   │   ├── database.h
│   │   ├── queue.h
│   │   └── token.h
│   └── src/
│       ├── canteen.c
│       ├── crypto.c
│       ├── database.c
│       ├── main.c
│       ├── queue.c
│       ├── server.c
│       └── token.c
├── frontend/
│   ├── index.html
│   ├── student.html
│   ├── style.css
│   ├── script.js
│   ├── staff.html
│   ├── staff.css
│   ├── staff.js
│   ├── canteen-staff.css
│   ├── canteen-staff.js
│   ├── admin.html
│   ├── admin.css
│   └── admin.js
├── docs/
│   └── DEPLOYMENT.md
├── database/
│   └── schema.sql
├── tests/
│   ├── test_queue_api.ps1
│   └── test_canteen_engine.ps1
├── .gitignore
└── README.md
```

---

## Prerequisites & Build (Windows / MSYS2 UCRT64)

Make sure MSYS2 UCRT64 has `gcc`, `sqlite3`, and `civetweb` installed (`C:\msys64\ucrt64\bin` on `PATH`).

### Build HTTP Web Server
```powershell
gcc -Wall -Wextra -Werror -Ibackend/include backend/src/server.c backend/src/queue.c backend/src/token.c backend/src/database.c backend/src/crypto.c backend/src/canteen.c -lcivetweb -lsqlite3 -lm -lbcrypt -o queueless_server.exe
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
| `POST` | `/api/auth/register` | Public | Disabled (`403`) — students enter directly as guest; single staff account enforced. |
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
| `GET` | `/api/canteen/menu` | Public | Return controlled canteen menu items with live availability (station-aware). |
| `POST` | `/api/canteen/order` | Public | Place a canteen menu order (`items`), generate `CNxxx`, and run scheduler. |
| `GET` | `/api/canteen/order?token=CN001` | Public | Read-only order status with `serverNow`, `readyAt`, `remainingSeconds` (drift-free countdown), items, and ETA. |
| `POST` | `/api/canteen/order/status` | Staff | Transition canteen order (`waiting`/`preparing`/`ready`/`served`/`skipped`/`cancelled`) and record history. |
| `GET` | `/api/canteen/dashboard` | Staff | Read-only live orders snapshot (summary counts, live ETAs, tasks, stations, chefs, menu availability). |
| `GET` | `/api/canteen/metrics` | Staff | Backend SQLite-backed prediction accuracy & efficiency metrics (`null` when no samples exist). |
| `POST` | `/api/canteen/station` | Staff | Toggle cooking station availability and trigger schedule recalculation. |
| `POST` | `/api/canteen/chef` | Staff | Toggle chef availability (or assign station) and trigger schedule recalculation. |
| `POST` | `/api/canteen/menu/update` | Staff | Toggle menu item availability or update price & prep/batching parameters. |
| `WS` | `/ws` | Public | Broadcasts `connected` and `queue_updated` invalidation frames. |

*\*See Known Limitations below regarding student cancellation ownership.*

---

## Smart Canteen Scheduling Algorithm

Only the **Campus Canteen (`canteen`/`CN`)** runs the dynamic scheduling engine; `general`, `xerox`, `admin`, and `library` keep their existing systematic waiting-time formula untouched.

1. **Quantity-aware prep time (`calcChunkPrep`):** Orders are chunked by `max_batch_capacity`. A single portion takes `individual_prep_min`; quantities `2..cap-1` scale with `min(qty * indiv, indiv + (qty - 1) * extra_qty_min)`; full batches also cap at `batch_prep_min`.
2. **Station-fair bounded batching:** Pass 2 iterates waiting orders in strict FCFS `service_seq` order. Compatible waiting orders for the same `menu_item_id` merge into one task only if `(later.placedAt - earlier.placedAt) <= max_batch_hold_min`, combined quantity fits `max_batch_capacity`, batch duration strictly beats separate prep, and no earlier waiting order at the same station requests a different dish (preventing line-jumping).
3. **Parallel stations & chefs:** Active `preparing` orders reserve their station and chef first (Pass 1, anchored at `prep_started_at`). Independent stations run in parallel (e.g., an Egg Puff on Snacks finishes in ~2 min while Biryani cooks on Rice & Biryani in 12 min without delaying Biryani). Unavailable stations or chefs report `foodReadyMinutes: -1` with an explicit `blockedReason`.
4. **Drift-free live countdown:** Waiting orders anchor to `placed_at` (re-anchoring to `now` only when recovering from an outage) and preparing orders anchor to `prep_started_at`. `GET /api/canteen/order` and `GET /api/canteen/dashboard` are read-only so polling or refreshing never resets the `MM:SS` countdown.
5. **Deterministic first, history-ready:** Actual prep times (`preparing -> ready/served`) are recorded in `canteen_prep_history` alongside predicted times to compute MAE, mean prediction delay, accuracy, and `±2 min` hit rate honestly from real SQLite data. No ML claim is made, no ingredient stock/inventory tracking is implemented, and there are no dine-in/takeaway modes or table concepts.

---

## Automated Testing

Run both verification suites against temporary SQLite databases (your real `database/queueless.db` is never modified):

```powershell
powershell -ExecutionPolicy Bypass -File tests\test_queue_api.ps1
powershell -ExecutionPolicy Bypass -File tests\test_canteen_engine.ps1
```

Verified results:
- **`tests\test_queue_api.ps1` — 95 passed, 0 failed:** Core queue logic, persistence, invalid inputs, staff ops, WebSockets, multi-service isolation, historical ETA, guest student access, single PBKDF2 staff account isolation, HMAC ticket verification, and non-destructive legacy DB copy check.
- **`tests\test_canteen_engine.ps1` — 37 passed, 0 failed:** Static assets, auth guards, `/api/canteen/table` removal and zero table/dine-in/takeaway fields, input validation, unavailable item `409`, all **15 required Smart Canteen scenarios** (Biryani + Egg Puff parallel, Noodles cross-order batching + strict station fairness, multi-item order, large quantities, all stations busy, station outage & recovery, earlier/later cancellation, preparing/served lifecycle + real MAE/delay metrics, new arrivals while preparing, restart persistence, drift-free live countdown synchronization, other 4 services unchanged), SQLite history rows, and legacy DB copy compatibility preserving all existing rows.

> **Note:** Interactive browser visual checks for the simplified canteen menu, live `MM:SS` countdown, and simple Live Orders staff panel should be verified manually after rebuilding and restarting `queueless_server.exe`.

---

## Known Limitations & Future Roadmap

- **TLS / HTTPS:** Local HTTP/WS is intended for development; see [docs/DEPLOYMENT.md](docs/DEPLOYMENT.md) for reverse-proxy TLS, persistent SQLite volumes, and production cookie hardening (`Secure`).
- **Anonymous local dev mode:** When `QUEUELESS_REQUIRE_AUTH=0` (default for local learning), anonymous tokens can be joined and cancelled freely; any token joined by a logged-in student is strictly protected (`403` for other students). Set `QUEUELESS_REQUIRE_AUTH=1` for production.
- **Capacity cap:** In-memory queue snapshot defaults to `MAX_STUDENTS = 1000` records per single server instance.
- **Planned next:** Rate limiting, scannable QR image generation for the signed `verifyUrl`, CSV export for daily reports, and pagination beyond 1,000 records.

---

## Author

**Puneeth Reddy**
