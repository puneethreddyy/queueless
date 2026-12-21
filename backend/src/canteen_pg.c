/*
 * QueueLess — Smart Canteen Waiting-Time & Scheduling Engine (PostgreSQL / libpq)
 *
 * Drop-in PostgreSQL implementation of canteen.h for Path A deployment
 * (Supabase Free PostgreSQL over TLS via Supavisor IPv4 pooler).
 *
 * Preserves exact feature parity with backend/src/canteen.c:
 *   - Small-college-canteen single workflow (no dine-in/takeaway, no tables)
 *   - Controlled menu catalogue with configurable prep & batch parameters
 *   - Quantity-aware prep durations (within-order bulk efficiency)
 *   - Cross-order batching bounded by max_batch_capacity & max_batch_hold_min
 *   - Strict station-level FCFS fairness (no later order jumps ahead on same station)
 *   - Parallel scheduling across cooking stations & chefs
 *   - Drift-free timestamps (placedAt / prepStartedAt) for live M:SS countdown
 *   - Read-only status/dashboard queries so polling never resets countdowns
 *   - Dynamic memory allocation (malloc, calloc, realloc, free) throughout
 *   - Predicted vs. actual prep history for real MAE & accuracy tracking
 *   - Anonymous PQexecParams ($1, $2, ...) for Supavisor transaction-pooler safety
 *
 * Lock ordering invariant: canteenLock -> queueLock -> pgLock (never reverse).
 * All other 4 QueueLess services (general, xerox, admin, library) remain untouched.
 */

#ifndef _WIN32
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "canteen.h"
#include "database.h"
#include "pg_util.h"
#include "queue.h"

#ifdef _WIN32
#include <windows.h>
static CRITICAL_SECTION canteenLock;
#else
#include <pthread.h>
static pthread_mutex_t canteenLock = PTHREAD_MUTEX_INITIALIZER;
#endif

static int canteenLockReady = 0;

static void initCanteenLock(void)
{
    if (!canteenLockReady)
    {
#ifdef _WIN32
        InitializeCriticalSection(&canteenLock);
#endif
        canteenLockReady = 1;
    }
}

static void lockCanteen(void)
{
    if (!canteenLockReady) return;
#ifdef _WIN32
    EnterCriticalSection(&canteenLock);
#else
    pthread_mutex_lock(&canteenLock);
#endif
}

static void unlockCanteen(void)
{
    if (!canteenLockReady) return;
#ifdef _WIN32
    LeaveCriticalSection(&canteenLock);
#else
    pthread_mutex_unlock(&canteenLock);
#endif
}

/* ---------- Dynamic JSON builder ---------- */
typedef struct
{
    char *data;
    size_t len;
    size_t cap;
    int failed;
} CJson;

static int cjsonInit(CJson *b, size_t cap)
{
    b->data = (char *)malloc(cap);
    b->len = 0;
    b->cap = b->data ? cap : 0;
    b->failed = b->data ? 0 : 1;
    if (b->data) b->data[0] = '\0';
    return !b->failed;
}

static void cjsonAppendf(CJson *b, const char *fmt, ...)
{
    if (b->failed) return;
    va_list args;
    va_start(args, fmt);
    int need = vsnprintf(NULL, 0, fmt, args);
    va_end(args);
    if (need < 0) { b->failed = 1; return; }

    size_t req = b->len + (size_t)need + 1;
    if (req > b->cap)
    {
        size_t newCap = b->cap ? b->cap * 2 : 1024;
        while (newCap < req) newCap *= 2;
        char *tmp = (char *)realloc(b->data, newCap);
        if (!tmp) { b->failed = 1; return; }
        b->data = tmp;
        b->cap = newCap;
    }

    va_start(args, fmt);
    vsnprintf(b->data + b->len, (size_t)need + 1, fmt, args);
    va_end(args);
    b->len += (size_t)need;
}

static void cjsonEscape(const char *src, char *dst, size_t dstSize)
{
    if (!dst || dstSize == 0) return;
    size_t j = 0;
    for (size_t i = 0; src && src[i] != '\0' && j + 2 < dstSize; i++)
    {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') { dst[j++] = '\\'; dst[j++] = (char)c; }
        else if (c == '\n') { dst[j++] = '\\'; dst[j++] = 'n'; }
        else if (c == '\r') { dst[j++] = '\\'; dst[j++] = 'r'; }
        else if (c == '\t') { dst[j++] = '\\'; dst[j++] = 't'; }
        else if (c >= 0x20) { dst[j++] = (char)c; }
    }
    dst[j] = '\0';
}

/* ---------- PostgreSQL DDL helper (caller holds pgLock) ---------- */
static int execDdlLocked(const char *sql, const char *label)
{
    PGresult *res = pgExecLocked(sql);
    int ok = pgResultOk(res, PGRES_COMMAND_OK);
    if (!ok)
    {
        fprintf(stderr, "Canteen PG error (%s): %s\n",
                label, res ? PQresultErrorMessage(res) : "no result");
    }
    if (res) PQclear(res);
    return ok;
}

/* ---------- Dynamic array cleanup ---------- */
void canteenFreeOrders(CanteenOrder *orders, size_t count)
{
    if (!orders) return;
    for (size_t i = 0; i < count; i++)
    {
        free(orders[i].items);
        orders[i].items = NULL;
        orders[i].itemCount = 0;
        orders[i].itemCap = 0;
    }
    free(orders);
}

static int pushOrderItem(CanteenOrder *order, const CanteenOrderItem *item)
{
    if (order->itemCount >= order->itemCap)
    {
        size_t newCap = order->itemCap ? order->itemCap * 2 : 4;
        CanteenOrderItem *tmp = (CanteenOrderItem *)realloc(
            order->items, newCap * sizeof(CanteenOrderItem));
        if (!tmp) return 0;
        order->items = tmp;
        order->itemCap = newCap;
    }
    order->items[order->itemCount++] = *item;
    return 1;
}

/* ---------- Deterministic preparation formulas ---------- */
static double calcChunkPrep(const CanteenMenuItem *item, int chunkQty)
{
    if (!item || chunkQty <= 0) return 0.0;
    if (chunkQty == 1) return item->individualPrepMin;

    double naive = (double)chunkQty * item->individualPrepMin;
    double scaled = item->individualPrepMin +
                    (double)(chunkQty - 1) * item->extraQtyMin;
    if (chunkQty >= item->maxBatchCapacity && item->batchPrepMin > 0.0 &&
        item->batchPrepMin < scaled)
    {
        scaled = item->batchPrepMin;
    }
    return scaled < naive ? scaled : naive;
}

double canteenCalcSingleOrderPrep(const CanteenMenuItem *item, int quantity)
{
    if (!item || quantity <= 0) return 0.0;
    int cap = item->maxBatchCapacity > 0 ? item->maxBatchCapacity : 1;
    double total = 0.0;
    int remaining = quantity;
    while (remaining > 0)
    {
        int chunk = remaining > cap ? cap : remaining;
        total += calcChunkPrep(item, chunk);
        remaining -= chunk;
    }
    return total;
}

double canteenCalcBatchPrep(const CanteenMenuItem *item, int totalQuantity)
{
    return canteenCalcSingleOrderPrep(item, totalQuantity);
}

/* ---------- Schema creation & idempotent seeding (caller holds pgLock) ---------- */
static int seedCanteenDefaultsLocked(void)
{
    int ok = execDdlLocked(
        "INSERT INTO canteen_stations (name, code, available) VALUES "
        "('Snacks', 'SNK', 1),"
        "('Noodles', 'NDL', 1),"
        "('Rice & Biryani', 'RCE', 1),"
        "('Beverages', 'BEV', 1) "
        "ON CONFLICT (code) DO NOTHING;",
        "seed stations");
    if (!ok) return 0;

    ok = execDdlLocked(
        "INSERT INTO canteen_chefs (name, station_id, available) "
        "SELECT v.name, s.id, 1 "
        "FROM (VALUES "
        "('Chef Ravi', 'SNK'),"
        "('Chef Meera', 'NDL'),"
        "('Chef Arjun', 'RCE'),"
        "('Chef Priya', 'BEV')"
        ") AS v(name, code) "
        "JOIN canteen_stations s ON s.code = v.code "
        "ON CONFLICT (name) DO NOTHING;",
        "seed chefs");
    if (!ok) return 0;

    ok = execDdlLocked(
        "INSERT INTO canteen_menu "
        "(name, category, price, available, station_id, individual_prep_min, batch_prep_min, max_batch_capacity, extra_qty_min, max_batch_hold_min) "
        "SELECT v.name, v.category, v.price, 1, s.id, v.indiv, v.batch, v.cap, v.extra, v.hold "
        "FROM (VALUES "
        "('Egg Puff',        'Snacks',         25.0,  'SNK',  2.0,  4.0, 5, 0.50, 2.0),"
        "('Samosa (2 pcs)',  'Snacks',         20.0,  'SNK',  2.0,  4.0, 6, 0.40, 2.0),"
        "('Veg Sandwich',    'Snacks',         45.0,  'SNK',  4.0,  7.0, 3, 1.50, 2.5),"
        "('Veg Noodles',     'Noodles',        70.0,  'NDL',  7.0, 10.0, 3, 1.50, 3.0),"
        "('Chicken Noodles', 'Noodles',        90.0,  'NDL',  8.0, 11.5, 3, 1.75, 3.0),"
        "('Veg Biryani',     'Rice & Biryani', 110.0, 'RCE', 12.0, 16.0, 4, 1.50, 4.0),"
        "('Chicken Biryani', 'Rice & Biryani', 140.0, 'RCE', 12.0, 16.5, 4, 1.50, 4.0),"
        "('Masala Chai',     'Beverages',      15.0,  'BEV',  2.0,  3.5, 6, 0.30, 2.0),"
        "('Cold Coffee',     'Beverages',      50.0,  'BEV',  3.0,  5.0, 4, 0.70, 2.0)"
        ") AS v(name, category, price, code, indiv, batch, cap, extra, hold) "
        "JOIN canteen_stations s ON s.code = v.code "
        "ON CONFLICT (name) DO NOTHING;",
        "seed menu");

    return ok;
}

int initCanteenModule(void)
{
    initCanteenLock();

    pgLock();
    if (pgGetConnLocked() == NULL)
    {
        pgUnlock();
        return 0;
    }

    int ok =
        execDdlLocked(
            "CREATE TABLE IF NOT EXISTS canteen_stations ("
            "id BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,"
            "name TEXT NOT NULL UNIQUE,"
            "code TEXT NOT NULL UNIQUE,"
            "available INTEGER NOT NULL DEFAULT 1 CHECK (available IN (0, 1)));",
            "canteen_stations") &&
        execDdlLocked(
            "CREATE TABLE IF NOT EXISTS canteen_chefs ("
            "id BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,"
            "name TEXT NOT NULL UNIQUE,"
            "station_id BIGINT NOT NULL DEFAULT 0,"
            "available INTEGER NOT NULL DEFAULT 1 CHECK (available IN (0, 1)));",
            "canteen_chefs") &&
        execDdlLocked(
            "CREATE TABLE IF NOT EXISTS canteen_menu ("
            "id BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,"
            "name TEXT NOT NULL UNIQUE,"
            "category TEXT NOT NULL,"
            "price DOUBLE PRECISION NOT NULL CHECK (price >= 0),"
            "available INTEGER NOT NULL DEFAULT 1 CHECK (available IN (0, 1)),"
            "station_id BIGINT NOT NULL REFERENCES canteen_stations(id),"
            "individual_prep_min DOUBLE PRECISION NOT NULL CHECK (individual_prep_min > 0),"
            "batch_prep_min DOUBLE PRECISION NOT NULL CHECK (batch_prep_min > 0),"
            "max_batch_capacity INTEGER NOT NULL DEFAULT 1 CHECK (max_batch_capacity >= 1),"
            "extra_qty_min DOUBLE PRECISION NOT NULL DEFAULT 1.0 CHECK (extra_qty_min >= 0),"
            "max_batch_hold_min DOUBLE PRECISION NOT NULL DEFAULT 3.0 CHECK (max_batch_hold_min >= 0));",
            "canteen_menu") &&
        execDdlLocked(
            "CREATE TABLE IF NOT EXISTS canteen_orders ("
            "id BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,"
            "token TEXT NOT NULL UNIQUE,"
            "service_seq INTEGER NOT NULL,"
            "status TEXT NOT NULL DEFAULT 'waiting' "
            "CHECK (status IN ('waiting', 'preparing', 'ready', 'served', 'skipped', 'cancelled')),"
            "total_price DOUBLE PRECISION NOT NULL DEFAULT 0,"
            "placed_at BIGINT NOT NULL,"
            "prep_started_at BIGINT NOT NULL DEFAULT 0,"
            "actual_ready_at BIGINT NOT NULL DEFAULT 0,"
            "served_at BIGINT NOT NULL DEFAULT 0,"
            "predicted_prep_min DOUBLE PRECISION NOT NULL DEFAULT 0,"
            "predicted_food_ready_at BIGINT NOT NULL DEFAULT 0,"
            "batch_savings_min DOUBLE PRECISION NOT NULL DEFAULT 0,"
            "blocked_reason TEXT NOT NULL DEFAULT '');",
            "canteen_orders") &&
        execDdlLocked(
            "CREATE TABLE IF NOT EXISTS canteen_order_items ("
            "id BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,"
            "order_id BIGINT NOT NULL REFERENCES canteen_orders(id) ON DELETE CASCADE,"
            "menu_item_id BIGINT NOT NULL REFERENCES canteen_menu(id),"
            "item_name TEXT NOT NULL,"
            "category TEXT NOT NULL,"
            "unit_price DOUBLE PRECISION NOT NULL,"
            "quantity INTEGER NOT NULL CHECK (quantity BETWEEN 1 AND 50),"
            "station_id BIGINT NOT NULL);",
            "canteen_order_items") &&
        execDdlLocked(
            "CREATE TABLE IF NOT EXISTS canteen_tasks ("
            "id BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,"
            "station_id BIGINT NOT NULL,"
            "chef_id BIGINT NOT NULL DEFAULT 0,"
            "menu_item_id BIGINT NOT NULL,"
            "item_name TEXT NOT NULL,"
            "tokens_csv TEXT NOT NULL,"
            "total_quantity INTEGER NOT NULL,"
            "is_batch INTEGER NOT NULL DEFAULT 0 CHECK (is_batch IN (0, 1)),"
            "naive_duration_min DOUBLE PRECISION NOT NULL,"
            "planned_duration_min DOUBLE PRECISION NOT NULL,"
            "batch_savings_min DOUBLE PRECISION NOT NULL DEFAULT 0,"
            "start_at BIGINT NOT NULL,"
            "end_at BIGINT NOT NULL,"
            "task_status TEXT NOT NULL DEFAULT 'upcoming' "
            "CHECK (task_status IN ('active', 'upcoming', 'blocked')));",
            "canteen_tasks") &&
        execDdlLocked(
            "CREATE TABLE IF NOT EXISTS canteen_status_history ("
            "id BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,"
            "order_id BIGINT NOT NULL REFERENCES canteen_orders(id) ON DELETE CASCADE,"
            "token TEXT NOT NULL,"
            "from_status TEXT NOT NULL,"
            "to_status TEXT NOT NULL,"
            "changed_by TEXT NOT NULL,"
            "changed_at BIGINT NOT NULL);",
            "canteen_status_history") &&
        execDdlLocked(
            "CREATE TABLE IF NOT EXISTS canteen_prep_history ("
            "id BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,"
            "order_id BIGINT NOT NULL,"
            "token TEXT NOT NULL,"
            "menu_item_id BIGINT NOT NULL,"
            "item_name TEXT NOT NULL,"
            "station_id BIGINT NOT NULL,"
            "quantity INTEGER NOT NULL,"
            "is_batch INTEGER NOT NULL DEFAULT 0 CHECK (is_batch IN (0, 1)),"
            "predicted_prep_min DOUBLE PRECISION NOT NULL,"
            "actual_prep_min DOUBLE PRECISION NOT NULL,"
            "error_min DOUBLE PRECISION NOT NULL,"
            "recorded_at BIGINT NOT NULL);",
            "canteen_prep_history") &&
        seedCanteenDefaultsLocked();

    pgUnlock();

    if (ok)
    {
        canteenRecalculateSchedule();
        printf("Smart canteen waiting-time engine initialized (PostgreSQL).\n");
    }
    return ok;
}

/* ---------- Dynamic loaders (caller holds pgLock and frees returned buffers) ---------- */
static CanteenStation *loadStationsLocked(size_t *outCount)
{
    *outCount = 0;
    PGresult *res = pgExecLocked(
        "SELECT id, name, code, available FROM canteen_stations ORDER BY id;");
    if (!pgResultOk(res, PGRES_TUPLES_OK))
    {
        if (res) PQclear(res);
        return NULL;
    }

    int rows = PQntuples(res);
    size_t cap = rows > 0 ? (size_t)rows : 1;
    CanteenStation *arr = (CanteenStation *)calloc(cap, sizeof(CanteenStation));
    if (!arr) { PQclear(res); return NULL; }

    for (int i = 0; i < rows; i++)
    {
        CanteenStation *s = &arr[*outCount];
        s->id = pgInt(res, i, 0);
        snprintf(s->name, sizeof(s->name), "%s", pgStr(res, i, 1));
        snprintf(s->code, sizeof(s->code), "%s", pgStr(res, i, 2));
        s->available = pgInt(res, i, 3) ? 1 : 0;
        (*outCount)++;
    }
    PQclear(res);
    return arr;
}

static CanteenChef *loadChefsLocked(size_t *outCount)
{
    *outCount = 0;
    PGresult *res = pgExecLocked(
        "SELECT id, name, station_id, available FROM canteen_chefs ORDER BY id;");
    if (!pgResultOk(res, PGRES_TUPLES_OK))
    {
        if (res) PQclear(res);
        return NULL;
    }

    int rows = PQntuples(res);
    size_t cap = rows > 0 ? (size_t)rows : 1;
    CanteenChef *arr = (CanteenChef *)calloc(cap, sizeof(CanteenChef));
    if (!arr) { PQclear(res); return NULL; }

    for (int i = 0; i < rows; i++)
    {
        CanteenChef *c = &arr[*outCount];
        c->id = pgInt(res, i, 0);
        snprintf(c->name, sizeof(c->name), "%s", pgStr(res, i, 1));
        c->stationId = pgInt(res, i, 2);
        c->available = pgInt(res, i, 3) ? 1 : 0;
        (*outCount)++;
    }
    PQclear(res);
    return arr;
}

static CanteenMenuItem *loadMenuLocked(size_t *outCount)
{
    *outCount = 0;
    PGresult *res = pgExecLocked(
        "SELECT id, name, category, price, available, station_id, "
        "individual_prep_min, batch_prep_min, max_batch_capacity, extra_qty_min, max_batch_hold_min "
        "FROM canteen_menu ORDER BY id;");
    if (!pgResultOk(res, PGRES_TUPLES_OK))
    {
        if (res) PQclear(res);
        return NULL;
    }

    int rows = PQntuples(res);
    size_t cap = rows > 0 ? (size_t)rows : 1;
    CanteenMenuItem *arr = (CanteenMenuItem *)calloc(cap, sizeof(CanteenMenuItem));
    if (!arr) { PQclear(res); return NULL; }

    for (int i = 0; i < rows; i++)
    {
        CanteenMenuItem *m = &arr[*outCount];
        m->id = pgInt(res, i, 0);
        snprintf(m->name, sizeof(m->name), "%s", pgStr(res, i, 1));
        snprintf(m->category, sizeof(m->category), "%s", pgStr(res, i, 2));
        m->price = pgDouble(res, i, 3);
        m->available = pgInt(res, i, 4) ? 1 : 0;
        m->stationId = pgInt(res, i, 5);
        m->individualPrepMin = pgDouble(res, i, 6);
        m->batchPrepMin = pgDouble(res, i, 7);
        m->maxBatchCapacity = pgInt(res, i, 8);
        m->extraQtyMin = pgDouble(res, i, 9);
        m->maxBatchHoldMin = pgDouble(res, i, 10);
        if (m->maxBatchCapacity < 1) m->maxBatchCapacity = 1;
        (*outCount)++;
    }
    PQclear(res);
    return arr;
}

static CanteenOrder *loadOrdersLocked(int onlyActive, size_t *outCount)
{
    *outCount = 0;
    const char *sqlAll =
        "SELECT id, token, service_seq, status, total_price, placed_at, "
        "prep_started_at, actual_ready_at, served_at, predicted_prep_min, "
        "predicted_food_ready_at, batch_savings_min, blocked_reason "
        "FROM canteen_orders ORDER BY service_seq ASC;";
    const char *sqlActive =
        "SELECT id, token, service_seq, status, total_price, placed_at, "
        "prep_started_at, actual_ready_at, served_at, predicted_prep_min, "
        "predicted_food_ready_at, batch_savings_min, blocked_reason "
        "FROM canteen_orders WHERE status IN ('waiting', 'preparing') ORDER BY service_seq ASC;";

    PGresult *res = pgExecLocked(onlyActive ? sqlActive : sqlAll);
    if (!pgResultOk(res, PGRES_TUPLES_OK))
    {
        if (res) PQclear(res);
        return NULL;
    }

    int rows = PQntuples(res);
    size_t cap = rows > 0 ? (size_t)rows : 1;
    CanteenOrder *arr = (CanteenOrder *)calloc(cap, sizeof(CanteenOrder));
    if (!arr) { PQclear(res); return NULL; }

    for (int i = 0; i < rows; i++)
    {
        CanteenOrder *o = &arr[*outCount];
        o->id = pgInt(res, i, 0);
        snprintf(o->token, sizeof(o->token), "%s", pgStr(res, i, 1));
        o->serviceSeq = pgInt(res, i, 2);
        snprintf(o->status, sizeof(o->status), "%s", pgStr(res, i, 3));
        o->totalPrice = pgDouble(res, i, 4);
        o->placedAt = pgInt64(res, i, 5);
        o->prepStartedAt = pgInt64(res, i, 6);
        o->actualReadyAt = pgInt64(res, i, 7);
        o->servedAt = pgInt64(res, i, 8);
        o->predictedPrepMin = pgDouble(res, i, 9);
        o->predictedReadyAt = pgInt64(res, i, 10);
        o->batchSavingsMin = pgDouble(res, i, 11);
        snprintf(o->blockedReason, sizeof(o->blockedReason), "%s", pgStr(res, i, 12));
        (*outCount)++;
    }
    PQclear(res);

    /* Load all matching order items in one query to avoid N+1 round trips to Supabase */
    if (*outCount > 0)
    {
        const char *itemSqlAll =
            "SELECT id, order_id, menu_item_id, item_name, category, unit_price, quantity, station_id "
            "FROM canteen_order_items ORDER BY order_id ASC, id ASC;";
        const char *itemSqlActive =
            "SELECT i.id, i.order_id, i.menu_item_id, i.item_name, i.category, i.unit_price, i.quantity, i.station_id "
            "FROM canteen_order_items i "
            "JOIN canteen_orders o ON o.id = i.order_id "
            "WHERE o.status IN ('waiting', 'preparing') "
            "ORDER BY i.order_id ASC, i.id ASC;";

        PGresult *ires = pgExecLocked(onlyActive ? itemSqlActive : itemSqlAll);
        if (pgResultOk(ires, PGRES_TUPLES_OK))
        {
            int irows = PQntuples(ires);
            for (int r = 0; r < irows; r++)
            {
                int oid = pgInt(ires, r, 1);
                for (size_t i = 0; i < *outCount; i++)
                {
                    if (arr[i].id == oid)
                    {
                        CanteenOrderItem it;
                        memset(&it, 0, sizeof(it));
                        it.id = pgInt(ires, r, 0);
                        it.orderId = oid;
                        it.menuItemId = pgInt(ires, r, 2);
                        snprintf(it.itemName, sizeof(it.itemName), "%s", pgStr(ires, r, 3));
                        snprintf(it.category, sizeof(it.category), "%s", pgStr(ires, r, 4));
                        it.unitPrice = pgDouble(ires, r, 5);
                        it.quantity = pgInt(ires, r, 6);
                        it.stationId = pgInt(ires, r, 7);
                        pushOrderItem(&arr[i], &it);
                        break;
                    }
                }
            }
        }
        if (ires) PQclear(ires);
    }

    return arr;
}

static int findStationIdx(const CanteenStation *stations, size_t n, int id)
{
    for (size_t i = 0; i < n; i++)
        if (stations[i].id == id) return (int)i;
    return -1;
}

static int findMenuIdx(const CanteenMenuItem *menu, size_t n, int id)
{
    for (size_t i = 0; i < n; i++)
        if (menu[i].id == id) return (int)i;
    return -1;
}

static int pickBestChef(const CanteenChef *chefs, const long long *chefFreeAt,
                        size_t nChefs, int stationId)
{
    int best = -1;
    /* Prefer dedicated chef assigned to this station, then cross-trained (0) */
    for (int pass = 0; pass < 2 && best < 0; pass++)
    {
        for (size_t i = 0; i < nChefs; i++)
        {
            if (!chefs[i].available) continue;
            int matches = (pass == 0) ? (chefs[i].stationId == stationId)
                                      : (chefs[i].stationId == 0);
            if (!matches) continue;
            if (best < 0 || chefFreeAt[i] < chefFreeAt[best])
                best = (int)i;
        }
    }
    return best;
}

static int tokensCsvContains(const char *csv, const char *token)
{
    if (!csv || !token || token[0] == '\0') return 0;
    size_t tokLen = strlen(token);
    const char *p = csv;
    while (*p != '\0')
    {
        while (*p == ' ' || *p == ',') p++;
        if (*p == '\0') break;
        const char *start = p;
        while (*p != '\0' && *p != ',') p++;
        const char *end = p;
        while (end > start && end[-1] == ' ') end--;
        if ((size_t)(end - start) == tokLen && strncmp(start, token, tokLen) == 0)
            return 1;
    }
    return 0;
}

/* ---------- Deterministic Resource-Aware Scheduler (caller holds canteenLock) ---------- */
static int recalculateWithCanteenLock(void)
{
    long long now = (long long)time(NULL);
    size_t nStations = 0, nChefs = 0, nMenu = 0, nOrders = 0;

    pgLock();
    CanteenStation *stations = loadStationsLocked(&nStations);
    CanteenChef *chefs = loadChefsLocked(&nChefs);
    CanteenMenuItem *menu = loadMenuLocked(&nMenu);
    CanteenOrder *orders = loadOrdersLocked(1, &nOrders); /* waiting + preparing */
    pgUnlock();

    if (!stations || !chefs || !menu || !orders)
    {
        free(stations); free(chefs); free(menu);
        canteenFreeOrders(orders, nOrders);
        return 0;
    }

    long long *stationFreeAt = nStations ? (long long *)calloc(nStations, sizeof(long long)) : NULL;
    long long *chefFreeAt = nChefs ? (long long *)calloc(nChefs, sizeof(long long)) : NULL;
    int *hadBlocked = nOrders ? (int *)calloc(nOrders, sizeof(int)) : NULL;

    size_t taskCap = 16, taskCount = 0;
    CanteenTask *tasks = (CanteenTask *)calloc(taskCap, sizeof(CanteenTask));

    if (!tasks || (nStations && !stationFreeAt) || (nChefs && !chefFreeAt) || (nOrders && !hadBlocked))
    {
        free(stations); free(chefs); free(menu);
        canteenFreeOrders(orders, nOrders);
        free(stationFreeAt); free(chefFreeAt); free(hadBlocked); free(tasks);
        return 0;
    }

    /* Stations and chefs start at 0 so waiting orders anchor to placedAt (zero countdown drift!) */
    for (size_t i = 0; i < nStations; i++) stationFreeAt[i] = 0;
    for (size_t i = 0; i < nChefs; i++) chefFreeAt[i] = 0;

    for (size_t i = 0; i < nOrders; i++)
    {
        hadBlocked[i] = (orders[i].blockedReason[0] != '\0') ? 1 : 0;
        orders[i].queuePosition = (int)(i + 1);
        orders[i].predictedPrepMin = 0.0;
        orders[i].predictedReadyAt = 0;
        orders[i].batchSavingsMin = 0.0;
        orders[i].basePrepMin = 0.0;
        orders[i].qtyExtraMin = 0.0;
        orders[i].stationWorkloadMin = 0.0;
        orders[i].blockedReason[0] = '\0';
    }

    /* Pass 1: Reserve resources for orders currently in 'preparing' status (anchored at prepStartedAt) */
    for (size_t i = 0; i < nOrders; i++)
    {
        if (strcmp(orders[i].status, "preparing") != 0) continue;

        for (size_t k = 0; k < orders[i].itemCount; k++)
        {
            CanteenOrderItem *it = &orders[i].items[k];
            int mIdx = findMenuIdx(menu, nMenu, it->menuItemId);
            int sIdx = findStationIdx(stations, nStations, it->stationId);
            if (mIdx < 0 || sIdx < 0) continue;

            double fullDur = canteenCalcSingleOrderPrep(&menu[mIdx], it->quantity);
            long long startAt = orders[i].prepStartedAt > 0 ? orders[i].prepStartedAt : now;
            long long endAt = startAt + (long long)ceil(fullDur * 60.0);
            long long busyUntil = endAt > now + 30 ? endAt : now + 30;

            int cIdx = pickBestChef(chefs, chefFreeAt, nChefs, stations[sIdx].id);
            if (stationFreeAt[sIdx] < busyUntil) stationFreeAt[sIdx] = busyUntil;
            if (cIdx >= 0 && chefFreeAt[cIdx] < busyUntil) chefFreeAt[cIdx] = busyUntil;

            orders[i].predictedPrepMin += fullDur;
            orders[i].basePrepMin += menu[mIdx].individualPrepMin * (double)it->quantity;
            if (orders[i].predictedReadyAt < endAt) orders[i].predictedReadyAt = endAt;

            if (taskCount >= taskCap)
            {
                size_t newCap = taskCap * 2;
                CanteenTask *tmp = (CanteenTask *)realloc(tasks, newCap * sizeof(CanteenTask));
                if (!tmp) break;
                memset(tmp + taskCap, 0, (newCap - taskCap) * sizeof(CanteenTask));
                tasks = tmp;
                taskCap = newCap;
            }
            CanteenTask *tk = &tasks[taskCount++];
            memset(tk, 0, sizeof(*tk));
            tk->stationId = stations[sIdx].id;
            tk->chefId = cIdx >= 0 ? chefs[cIdx].id : 0;
            tk->menuItemId = menu[mIdx].id;
            snprintf(tk->itemName, sizeof(tk->itemName), "%s", it->itemName);
            snprintf(tk->tokensCsv, sizeof(tk->tokensCsv), "%s", orders[i].token);
            tk->totalQuantity = it->quantity;
            tk->isBatch = it->quantity > 1 ? 1 : 0;
            tk->naiveDurationMin = menu[mIdx].individualPrepMin * (double)it->quantity;
            tk->plannedDurationMin = fullDur;
            tk->batchSavingsMin = fmax(0.0, tk->naiveDurationMin - fullDur);
            tk->startAt = startAt;
            tk->endAt = endAt;
            snprintf(tk->taskStatus, sizeof(tk->taskStatus), "active");
        }
    }

    /* Pass 2: Schedule 'waiting' orders in strict FCFS order with station-fair compatible batching */
    for (size_t i = 0; i < nOrders; i++)
    {
        if (strcmp(orders[i].status, "waiting") != 0) continue;

        for (size_t k = 0; k < orders[i].itemCount; k++)
        {
            CanteenOrderItem *it = &orders[i].items[k];
            if (it->scheduled) continue;

            int mIdx = findMenuIdx(menu, nMenu, it->menuItemId);
            int sIdx = findStationIdx(stations, nStations, it->stationId);
            if (mIdx < 0 || sIdx < 0) continue;

            const CanteenMenuItem *mi = &menu[mIdx];
            double singleNaive = mi->individualPrepMin * (double)it->quantity;
            double singlePrep = canteenCalcSingleOrderPrep(mi, it->quantity);

            /* Check station & chef availability honestly */
            int cIdx = pickBestChef(chefs, chefFreeAt, nChefs, stations[sIdx].id);
            if (!stations[sIdx].available || cIdx < 0)
            {
                char reason[128];
                if (!stations[sIdx].available)
                    snprintf(reason, sizeof(reason), "%s station unavailable", stations[sIdx].name);
                else
                    snprintf(reason, sizeof(reason), "No available chef for %s", stations[sIdx].name);

                snprintf(orders[i].blockedReason, sizeof(orders[i].blockedReason), "%s", reason);
                orders[i].predictedPrepMin += singlePrep;
                orders[i].basePrepMin += singleNaive;
                orders[i].predictedReadyAt = 0;
                it->scheduled = 1;

                if (taskCount >= taskCap)
                {
                    size_t newCap = taskCap * 2;
                    CanteenTask *tmp = (CanteenTask *)realloc(tasks, newCap * sizeof(CanteenTask));
                    if (!tmp) break;
                    memset(tmp + taskCap, 0, (newCap - taskCap) * sizeof(CanteenTask));
                    tasks = tmp;
                    taskCap = newCap;
                }
                CanteenTask *tk = &tasks[taskCount++];
                memset(tk, 0, sizeof(*tk));
                tk->stationId = stations[sIdx].id;
                tk->chefId = 0;
                tk->menuItemId = mi->id;
                snprintf(tk->itemName, sizeof(tk->itemName), "%s", it->itemName);
                snprintf(tk->tokensCsv, sizeof(tk->tokensCsv), "%s", orders[i].token);
                tk->totalQuantity = it->quantity;
                tk->naiveDurationMin = singleNaive;
                tk->plannedDurationMin = singlePrep;
                tk->startAt = 0;
                tk->endAt = 0;
                snprintf(tk->taskStatus, sizeof(tk->taskStatus), "blocked");
                continue;
            }

            /* Compatible cross-order batching bounded by max_batch_hold_min, max_batch_capacity, and station FCFS fairness */
            size_t grpCap = 8, grpCount = 0;
            size_t *grpOrderIdx = (size_t *)malloc(grpCap * sizeof(size_t));
            size_t *grpItemIdx = (size_t *)malloc(grpCap * sizeof(size_t));
            if (!grpOrderIdx || !grpItemIdx)
            {
                free(grpOrderIdx); free(grpItemIdx);
                break;
            }

            grpOrderIdx[grpCount] = i;
            grpItemIdx[grpCount] = k;
            grpCount++;
            it->scheduled = 1;

            int totalQty = it->quantity;
            double naiveOrderSum = singlePrep;
            double naiveUnitSum = singleNaive;
            char tokensCsv[192];
            snprintf(tokensCsv, sizeof(tokensCsv), "%s", orders[i].token);

            long long maxHoldSec = (long long)llround(mi->maxBatchHoldMin * 60.0);

            if (totalQty < mi->maxBatchCapacity)
            {
                for (size_t j = i + 1; j < nOrders; j++)
                {
                    if (strcmp(orders[j].status, "waiting") != 0) continue;
                    /* Do not hold earlier order past max_batch_hold_min */
                    if (orders[j].placedAt - orders[i].placedAt > maxHoldSec) break;

                    int stationConflict = 0;
                    for (size_t m = 0; m < orders[j].itemCount; m++)
                    {
                        CanteenOrderItem *cand = &orders[j].items[m];
                        if (cand->scheduled) continue;
                        if (cand->stationId == stations[sIdx].id && cand->menuItemId != mi->id)
                        {
                            /* Earlier order at the same station wants another dish: never jump ahead */
                            stationConflict = 1;
                            continue;
                        }
                        if (cand->menuItemId != mi->id) continue;
                        if (totalQty + cand->quantity > mi->maxBatchCapacity)
                        {
                            stationConflict = 1;
                            continue;
                        }

                        double candSingle = canteenCalcSingleOrderPrep(mi, cand->quantity);
                        double newBatchDur = canteenCalcBatchPrep(mi, totalQty + cand->quantity);
                        if (newBatchDur < naiveOrderSum + candSingle - 0.01)
                        {
                            if (grpCount >= grpCap)
                            {
                                grpCap *= 2;
                                size_t *to = (size_t *)realloc(grpOrderIdx, grpCap * sizeof(size_t));
                                size_t *ti = (size_t *)realloc(grpItemIdx, grpCap * sizeof(size_t));
                                if (!to || !ti)
                                {
                                    if (to) grpOrderIdx = to;
                                    if (ti) grpItemIdx = ti;
                                    break;
                                }
                                grpOrderIdx = to;
                                grpItemIdx = ti;
                            }
                            grpOrderIdx[grpCount] = j;
                            grpItemIdx[grpCount] = m;
                            grpCount++;
                            cand->scheduled = 1;
                            totalQty += cand->quantity;
                            naiveOrderSum += candSingle;
                            naiveUnitSum += mi->individualPrepMin * (double)cand->quantity;

                            size_t curLen = strlen(tokensCsv);
                            if (curLen + strlen(orders[j].token) + 3 < sizeof(tokensCsv))
                            {
                                snprintf(tokensCsv + curLen, sizeof(tokensCsv) - curLen,
                                         ", %s", orders[j].token);
                            }
                        }
                    }
                    if (stationConflict || totalQty >= mi->maxBatchCapacity) break;
                }
            }

            double plannedDur = grpCount > 1
                                    ? canteenCalcBatchPrep(mi, totalQty)
                                    : singlePrep;
            double crossSavings = fmax(0.0, naiveOrderSum - plannedDur);
            double totalSavings = fmax(0.0, naiveUnitSum - plannedDur);

            long long orderAnchor = hadBlocked[i] ? now : (orders[i].placedAt > 0 ? orders[i].placedAt : now);
            long long startAt = stationFreeAt[sIdx] > chefFreeAt[cIdx]
                                    ? stationFreeAt[sIdx]
                                    : chefFreeAt[cIdx];
            if (startAt < orderAnchor) startAt = orderAnchor;
            long long endAt = startAt + (long long)ceil(plannedDur * 60.0);
            double workloadMin = startAt > orderAnchor ? (double)(startAt - orderAnchor) / 60.0 : 0.0;

            long long busyUntil = endAt > now ? endAt : now;
            stationFreeAt[sIdx] = busyUntil;
            chefFreeAt[cIdx] = busyUntil;

            double perOrderShare = crossSavings / (double)grpCount;
            for (size_t g = 0; g < grpCount; g++)
            {
                CanteenOrder *ord = &orders[grpOrderIdx[g]];
                CanteenOrderItem *oit = &ord->items[grpItemIdx[g]];
                double ownSingle = canteenCalcSingleOrderPrep(mi, oit->quantity);
                double ownNaive = mi->individualPrepMin * (double)oit->quantity;
                double ownBulkSave = fmax(0.0, ownNaive - ownSingle);

                oit->individualSumMin = ownNaive;
                oit->singleOrderPrepMin = ownSingle;
                oit->qtyExtraMin = fmax(0.0, ownSingle - mi->individualPrepMin);
                oit->batchSavingsMin = ownBulkSave + perOrderShare;
                oit->stationWorkloadMin = workloadMin;

                ord->basePrepMin += ownNaive;
                ord->qtyExtraMin += oit->qtyExtraMin;
                ord->batchSavingsMin += (ownBulkSave + perOrderShare);
                ord->predictedPrepMin += ownSingle - perOrderShare;
                if (workloadMin > ord->stationWorkloadMin)
                    ord->stationWorkloadMin = workloadMin;

                if (ord->blockedReason[0] == '\0' && ord->predictedReadyAt < endAt)
                    ord->predictedReadyAt = endAt;
            }

            if (taskCount >= taskCap)
            {
                size_t newCap = taskCap * 2;
                CanteenTask *tmp = (CanteenTask *)realloc(tasks, newCap * sizeof(CanteenTask));
                if (tmp)
                {
                    memset(tmp + taskCap, 0, (newCap - taskCap) * sizeof(CanteenTask));
                    tasks = tmp;
                    taskCap = newCap;
                }
            }
            if (taskCount < taskCap)
            {
                CanteenTask *tk = &tasks[taskCount++];
                memset(tk, 0, sizeof(*tk));
                tk->stationId = stations[sIdx].id;
                tk->chefId = chefs[cIdx].id;
                tk->menuItemId = mi->id;
                snprintf(tk->itemName, sizeof(tk->itemName), "%s", mi->name);
                snprintf(tk->tokensCsv, sizeof(tk->tokensCsv), "%s", tokensCsv);
                tk->totalQuantity = totalQty;
                tk->isBatch = (grpCount > 1 || totalQty > 1) ? 1 : 0;
                tk->naiveDurationMin = naiveUnitSum;
                tk->plannedDurationMin = plannedDur;
                tk->batchSavingsMin = totalSavings;
                tk->startAt = startAt;
                tk->endAt = endAt;
                snprintf(tk->taskStatus, sizeof(tk->taskStatus), "upcoming");
            }

            free(grpOrderIdx);
            free(grpItemIdx);
        }
    }

    /* Persist predictions and task snapshot atomically inside a single PG transaction */
    int txOk = 0;
    pgLock();
    if (pgBeginLocked())
    {
        PGresult *delRes = pgExecLocked("DELETE FROM canteen_tasks;");
        txOk = pgResultOk(delRes, PGRES_COMMAND_OK);
        if (delRes) PQclear(delRes);

        for (size_t i = 0; txOk && i < nOrders; i++)
        {
            char pPrep[32], pReady[32], pSave[32], pId[16];
            snprintf(pPrep, sizeof(pPrep), "%.6f", orders[i].predictedPrepMin);
            snprintf(pReady, sizeof(pReady), "%lld", orders[i].predictedReadyAt);
            snprintf(pSave, sizeof(pSave), "%.6f", orders[i].batchSavingsMin);
            snprintf(pId, sizeof(pId), "%d", orders[i].id);
            const char *params[5] = { pPrep, pReady, pSave, orders[i].blockedReason, pId };

            PGresult *ures = pgExecParamsLocked(
                "UPDATE canteen_orders SET predicted_prep_min = $1, predicted_food_ready_at = $2, "
                "batch_savings_min = $3, blocked_reason = $4 WHERE id = $5;",
                5, params);
            txOk = pgResultOk(ures, PGRES_COMMAND_OK);
            if (ures) PQclear(ures);
        }

        for (size_t i = 0; txOk && i < taskCount; i++)
        {
            const CanteenTask *tk = &tasks[i];
            char sId[16], cId[16], mId[16], tQty[16], isB[4];
            char nv[32], pl[32], sv[32], stAt[32], enAt[32];
            snprintf(sId, sizeof(sId), "%d", tk->stationId);
            snprintf(cId, sizeof(cId), "%d", tk->chefId);
            snprintf(mId, sizeof(mId), "%d", tk->menuItemId);
            snprintf(tQty, sizeof(tQty), "%d", tk->totalQuantity);
            snprintf(isB, sizeof(isB), "%d", tk->isBatch ? 1 : 0);
            snprintf(nv, sizeof(nv), "%.6f", tk->naiveDurationMin);
            snprintf(pl, sizeof(pl), "%.6f", tk->plannedDurationMin);
            snprintf(sv, sizeof(sv), "%.6f", tk->batchSavingsMin);
            snprintf(stAt, sizeof(stAt), "%lld", tk->startAt);
            snprintf(enAt, sizeof(enAt), "%lld", tk->endAt);

            const char *params[13] = {
                sId, cId, mId, tk->itemName, tk->tokensCsv, tQty,
                isB, nv, pl, sv, stAt, enAt, tk->taskStatus
            };
            PGresult *ires = pgExecParamsLocked(
                "INSERT INTO canteen_tasks "
                "(station_id, chef_id, menu_item_id, item_name, tokens_csv, total_quantity, "
                "is_batch, naive_duration_min, planned_duration_min, batch_savings_min, start_at, end_at, task_status) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13);",
                13, params);
            txOk = pgResultOk(ires, PGRES_COMMAND_OK);
            if (ires) PQclear(ires);
        }

        if (txOk)
            txOk = pgCommitLocked();
        else
            pgRollbackLocked();
    }
    pgUnlock();

    free(stations);
    free(chefs);
    free(menu);
    canteenFreeOrders(orders, nOrders);
    free(stationFreeAt);
    free(chefFreeAt);
    free(hadBlocked);
    free(tasks);
    return txOk;
}

int canteenRecalculateSchedule(void)
{
    lockCanteen();
    int ok = recalculateWithCanteenLock();
    unlockCanteen();
    return ok;
}

/* ---------- Public Menu JSON ---------- */
char *canteenBuildMenuJson(int includeUnavailableParams)
{
    lockCanteen();
    pgLock();
    size_t nStations = 0, nMenu = 0;
    CanteenStation *stations = loadStationsLocked(&nStations);
    CanteenMenuItem *menu = loadMenuLocked(&nMenu);
    pgUnlock();
    unlockCanteen();

    if (!stations || !menu)
    {
        free(stations); free(menu);
        return NULL;
    }

    CJson json;
    if (!cjsonInit(&json, 2048))
    {
        free(stations); free(menu);
        return NULL;
    }

    cjsonAppendf(&json, "{\"success\":true,\"items\":[");
    for (size_t i = 0; i < nMenu; i++)
    {
        if (i > 0) cjsonAppendf(&json, ",");
        const char *stName = "Kitchen";
        int stAvail = 1;
        int sIdx = findStationIdx(stations, nStations, menu[i].stationId);
        if (sIdx >= 0) { stName = stations[sIdx].name; stAvail = stations[sIdx].available; }

        char eName[140], eCat[80], eSt[140];
        cjsonEscape(menu[i].name, eName, sizeof(eName));
        cjsonEscape(menu[i].category, eCat, sizeof(eCat));
        cjsonEscape(stName, eSt, sizeof(eSt));

        if (includeUnavailableParams)
        {
            cjsonAppendf(&json,
                         "{\"id\":%d,\"name\":\"%s\",\"category\":\"%s\",\"price\":%.2f,"
                         "\"available\":%s,\"stationId\":%d,\"stationName\":\"%s\","
                         "\"stationAvailable\":%s,\"individualPrepMin\":%.1f,"
                         "\"batchPrepMin\":%.1f,\"maxBatchCapacity\":%d,"
                         "\"extraQtyMin\":%.2f,\"maxBatchHoldMin\":%.1f}",
                         menu[i].id, eName, eCat, menu[i].price,
                         menu[i].available ? "true" : "false",
                         menu[i].stationId, eSt, stAvail ? "true" : "false",
                         menu[i].individualPrepMin, menu[i].batchPrepMin,
                         menu[i].maxBatchCapacity, menu[i].extraQtyMin,
                         menu[i].maxBatchHoldMin);
        }
        else
        {
            cjsonAppendf(&json,
                         "{\"id\":%d,\"name\":\"%s\",\"category\":\"%s\",\"price\":%.2f,"
                         "\"available\":%s}",
                         menu[i].id, eName, eCat, menu[i].price,
                         (menu[i].available && stAvail) ? "true" : "false");
        }
    }
    cjsonAppendf(&json, "]}");

    free(stations);
    free(menu);
    if (json.failed) { free(json.data); return NULL; }
    return json.data;
}

/* ---------- Place a controlled Canteen order ---------- */
int canteenPlaceOrder(int ownerUserId,
                      const CanteenOrderRequestItem *reqItems,
                      size_t reqCount,
                      char *outToken, size_t outTokenSize,
                      char *outError, size_t outErrorSize)
{
    if (!reqItems || reqCount == 0)
    {
        snprintf(outError, outErrorSize, "Please select at least one food item.");
        return 400;
    }

    lockCanteen();

    pgLock();
    size_t nMenu = 0;
    CanteenMenuItem *menu = loadMenuLocked(&nMenu);
    pgUnlock();

    if (!menu)
    {
        unlockCanteen();
        snprintf(outError, outErrorSize, "Database unavailable.");
        return 500;
    }

    /* Validate every requested menuItemId & quantity against DB catalogue */
    double totalPrice = 0.0;
    for (size_t i = 0; i < reqCount; i++)
    {
        if (reqItems[i].quantity < 1 || reqItems[i].quantity > 50)
        {
            free(menu); unlockCanteen();
            snprintf(outError, outErrorSize, "Quantity must be between 1 and 50.");
            return 400;
        }
        int mIdx = findMenuIdx(menu, nMenu, reqItems[i].menuItemId);
        if (mIdx < 0)
        {
            free(menu); unlockCanteen();
            snprintf(outError, outErrorSize, "Unknown menu item selected.");
            return 400;
        }
        if (!menu[mIdx].available)
        {
            snprintf(outError, outErrorSize, "%s is temporarily unavailable.", menu[mIdx].name);
            free(menu); unlockCanteen();
            return 409;
        }
        totalPrice += menu[mIdx].price * (double)reqItems[i].quantity;
    }

    /* Generate CNxxx token via core queue engine (MUST NOT hold pgLock here) */
    Student created;
    int ahead = 0, waitDummy = 0;
    int qRc = createServiceTokenWithOwner("canteen", ownerUserId, &created, &ahead, &waitDummy, NULL);
    if (qRc == QUEUE_PAUSED)
    {
        free(menu); unlockCanteen();
        snprintf(outError, outErrorSize, "Campus Canteen queue is currently paused.");
        return 503;
    }
    if (qRc != QUEUE_OK)
    {
        free(menu); unlockCanteen();
        snprintf(outError, outErrorSize, "Could not generate canteen token.");
        return 500;
    }

    long long now = (long long)time(NULL);
    int orderId = 0;
    int txOk = 0;

    pgLock();
    if (pgBeginLocked())
    {
        char seqBuf[16], priceBuf[32], nowBuf[32];
        snprintf(seqBuf, sizeof(seqBuf), "%d", created.serviceSeq);
        snprintf(priceBuf, sizeof(priceBuf), "%.6f", totalPrice);
        snprintf(nowBuf, sizeof(nowBuf), "%lld", now);

        const char *oParams[4] = { created.token, seqBuf, priceBuf, nowBuf };
        PGresult *ores = pgExecParamsLocked(
            "INSERT INTO canteen_orders (token, service_seq, status, total_price, placed_at) "
            "VALUES ($1, $2, 'waiting', $3, $4) RETURNING id;",
            4, oParams);
        if (pgResultOk(ores, PGRES_TUPLES_OK) && PQntuples(ores) == 1)
        {
            orderId = pgInt(ores, 0, 0);
            txOk = (orderId > 0);
        }
        if (ores) PQclear(ores);

        if (txOk)
        {
            char oidBuf[16];
            snprintf(oidBuf, sizeof(oidBuf), "%d", orderId);

            for (size_t i = 0; txOk && i < reqCount; i++)
            {
                int mIdx = findMenuIdx(menu, nMenu, reqItems[i].menuItemId);
                if (mIdx < 0) continue;

                char mIdBuf[16], unitBuf[32], qtyBuf[16], stBuf[16];
                snprintf(mIdBuf, sizeof(mIdBuf), "%d", menu[mIdx].id);
                snprintf(unitBuf, sizeof(unitBuf), "%.6f", menu[mIdx].price);
                snprintf(qtyBuf, sizeof(qtyBuf), "%d", reqItems[i].quantity);
                snprintf(stBuf, sizeof(stBuf), "%d", menu[mIdx].stationId);

                const char *iParams[7] = {
                    oidBuf, mIdBuf, menu[mIdx].name, menu[mIdx].category,
                    unitBuf, qtyBuf, stBuf
                };
                PGresult *ires = pgExecParamsLocked(
                    "INSERT INTO canteen_order_items "
                    "(order_id, menu_item_id, item_name, category, unit_price, quantity, station_id) "
                    "VALUES ($1, $2, $3, $4, $5, $6, $7);",
                    7, iParams);
                txOk = pgResultOk(ires, PGRES_COMMAND_OK);
                if (ires) PQclear(ires);
            }

            if (txOk)
            {
                const char *hParams[3] = { oidBuf, created.token, nowBuf };
                PGresult *hres = pgExecParamsLocked(
                    "INSERT INTO canteen_status_history "
                    "(order_id, token, from_status, to_status, changed_by, changed_at) "
                    "VALUES ($1, $2, '', 'waiting', 'student_guest', $3);",
                    3, hParams);
                txOk = pgResultOk(hres, PGRES_COMMAND_OK);
                if (hres) PQclear(hres);
            }
        }

        if (txOk)
            txOk = pgCommitLocked();
        else
            pgRollbackLocked();
    }
    pgUnlock();

    if (!txOk)
    {
        free(menu);
        unlockCanteen();
        snprintf(outError, outErrorSize, "Could not save canteen order.");
        return 500;
    }

    recalculateWithCanteenLock();

    free(menu);
    unlockCanteen();

    snprintf(outToken, outTokenSize, "%s", created.token);
    return 200;
}

/* ---------- Student Order Status JSON (READ-ONLY: zero countdown drift!) ---------- */
char *canteenBuildOrderStatusJson(const char *token, const char *verifyCode)
{
    lockCanteen();
    pgLock();
    size_t nOrders = 0;
    CanteenOrder *orders = loadOrdersLocked(0, &nOrders);
    pgUnlock();
    unlockCanteen();

    if (!orders) return NULL;

    int foundIdx = -1;
    for (size_t i = 0; i < nOrders; i++)
    {
        if (strcmp(orders[i].token, token) == 0)
        {
            foundIdx = (int)i;
            break;
        }
    }

    if (foundIdx < 0)
    {
        canteenFreeOrders(orders, nOrders);
        return NULL;
    }

    const CanteenOrder *o = &orders[foundIdx];
    long long now = (long long)time(NULL);
    int isActive = (strcmp(o->status, "waiting") == 0 || strcmp(o->status, "preparing") == 0);
    int foodReadyMin = 0;
    long long remainingSec = 0;
    if (isActive)
    {
        if (o->blockedReason[0] != '\0' && o->predictedReadyAt == 0)
        {
            foodReadyMin = -1;
            remainingSec = -1;
        }
        else if (o->predictedReadyAt > now)
        {
            remainingSec = o->predictedReadyAt - now;
            foodReadyMin = (int)ceil((double)remainingSec / 60.0);
        }
    }

    int peopleAhead = 0;
    for (size_t i = 0; i < nOrders; i++)
    {
        if (orders[i].serviceSeq < o->serviceSeq &&
            (strcmp(orders[i].status, "waiting") == 0 ||
             strcmp(orders[i].status, "preparing") == 0))
        {
            peopleAhead++;
        }
    }

    CJson json;
    if (!cjsonInit(&json, 1024))
    {
        canteenFreeOrders(orders, nOrders);
        return NULL;
    }

    char eBlk[260];
    cjsonEscape(o->blockedReason, eBlk, sizeof(eBlk));

    char countdownStr[24] = "0:00";
    if (!isActive)
    {
        snprintf(countdownStr, sizeof(countdownStr), "0:00");
    }
    else if (remainingSec < 0)
    {
        snprintf(countdownStr, sizeof(countdownStr), "delayed");
    }
    else
    {
        long long mm = remainingSec / 60;
        long long ss = remainingSec % 60;
        snprintf(countdownStr, sizeof(countdownStr), "%lld:%02lld", mm, ss);
    }

    cjsonAppendf(&json,
                 "{\"success\":true,\"serverNow\":%lld,\"token\":\"%s\",\"service\":\"canteen\","
                 "\"serviceName\":\"Campus Canteen\",\"status\":\"%s\","
                 "\"totalPrice\":%.2f,\"peopleAhead\":%d,"
                 "\"estimatedWait\":%d,\"foodReadyMinutes\":%d,"
                 "\"readyAt\":%lld,\"foodReadyAt\":%lld,\"remainingSeconds\":%lld,"
                 "\"countdown\":\"%s\",\"placedAt\":%lld,\"prepStartedAt\":%lld,"
                 "\"blockedReason\":\"%s\",\"verifyCode\":\"%s\",\"items\":[",
                 now, o->token, o->status, o->totalPrice,
                 isActive ? peopleAhead : 0,
                 foodReadyMin >= 0 ? foodReadyMin : 0,
                 foodReadyMin, o->predictedReadyAt, o->predictedReadyAt, remainingSec,
                 countdownStr, o->placedAt, o->prepStartedAt,
                 eBlk, verifyCode ? verifyCode : "");

    for (size_t k = 0; k < o->itemCount; k++)
    {
        if (k > 0) cjsonAppendf(&json, ",");
        char eName[140], eCat[80];
        cjsonEscape(o->items[k].itemName, eName, sizeof(eName));
        cjsonEscape(o->items[k].category, eCat, sizeof(eCat));
        cjsonAppendf(&json,
                     "{\"menuItemId\":%d,\"name\":\"%s\",\"category\":\"%s\","
                     "\"unitPrice\":%.2f,\"quantity\":%d}",
                     o->items[k].menuItemId, eName, eCat,
                     o->items[k].unitPrice, o->items[k].quantity);
    }
    cjsonAppendf(&json, "]}");

    canteenFreeOrders(orders, nOrders);
    if (json.failed) { free(json.data); return NULL; }
    return json.data;
}

/* ---------- Order lifecycle transition + actual prep recording ---------- */
int canteenSyncOrderStatusByToken(const char *token,
                                  const char *newStatus,
                                  const char *actor,
                                  char *outError, size_t outErrorSize)
{
    if (!token || !newStatus) return 400;

    int isValid = (strcmp(newStatus, "waiting") == 0 ||
                   strcmp(newStatus, "preparing") == 0 ||
                   strcmp(newStatus, "ready") == 0 ||
                   strcmp(newStatus, "served") == 0 ||
                   strcmp(newStatus, "skipped") == 0 ||
                   strcmp(newStatus, "cancelled") == 0);
    if (!isValid)
    {
        if (outError) snprintf(outError, outErrorSize, "Invalid order status.");
        return 400;
    }

    lockCanteen();

    pgLock();
    size_t nOrders = 0;
    CanteenOrder *orders = loadOrdersLocked(0, &nOrders);
    pgUnlock();

    if (!orders)
    {
        unlockCanteen();
        if (outError) snprintf(outError, outErrorSize, "Database unavailable.");
        return 500;
    }

    int idx = -1;
    for (size_t i = 0; i < nOrders; i++)
    {
        if (strcmp(orders[i].token, token) == 0) { idx = (int)i; break; }
    }

    if (idx < 0)
    {
        canteenFreeOrders(orders, nOrders);
        unlockCanteen();
        return 404;
    }

    CanteenOrder *o = &orders[idx];
    if (strcmp(o->status, "served") == 0 || strcmp(o->status, "cancelled") == 0)
    {
        if (outError) snprintf(outError, outErrorSize, "Order is already %s.", o->status);
        canteenFreeOrders(orders, nOrders);
        unlockCanteen();
        return 409;
    }

    long long now = (long long)time(NULL);
    long long prepStart = o->prepStartedAt;
    long long readyAt = o->actualReadyAt;
    long long servedAt = o->servedAt;

    if (strcmp(newStatus, "preparing") == 0 && prepStart == 0) prepStart = now;
    if ((strcmp(newStatus, "ready") == 0 || strcmp(newStatus, "served") == 0) && readyAt == 0)
        readyAt = now;
    if (strcmp(newStatus, "served") == 0 && servedAt == 0) servedAt = now;

    /* Update core queue engine status in lockstep (MUST NOT hold pgLock here) */
    if (strcmp(newStatus, "served") == 0)
        serveServiceToken("canteen", o->serviceSeq, 1, NULL);
    else if (strcmp(newStatus, "cancelled") == 0)
        cancelServiceToken("canteen", o->serviceSeq, NULL);
    else if (strcmp(newStatus, "skipped") == 0)
        skipServiceToken("canteen", o->serviceSeq, NULL);

    char psBuf[32], raBuf[32], saBuf[32], oidBuf[16], nowBuf[32];
    snprintf(psBuf, sizeof(psBuf), "%lld", prepStart);
    snprintf(raBuf, sizeof(raBuf), "%lld", readyAt);
    snprintf(saBuf, sizeof(saBuf), "%lld", servedAt);
    snprintf(oidBuf, sizeof(oidBuf), "%d", o->id);
    snprintf(nowBuf, sizeof(nowBuf), "%lld", now);

    pgLock();
    int txOk = 0;
    if (pgBeginLocked())
    {
        const char *uParams[5] = { newStatus, psBuf, raBuf, saBuf, oidBuf };
        PGresult *ures = pgExecParamsLocked(
            "UPDATE canteen_orders SET status = $1, prep_started_at = $2, actual_ready_at = $3, served_at = $4 "
            "WHERE id = $5;",
            5, uParams);
        txOk = pgResultOk(ures, PGRES_COMMAND_OK);
        if (ures) PQclear(ures);

        if (txOk)
        {
            const char *hParams[6] = {
                oidBuf, o->token, o->status, newStatus,
                actor ? actor : "staff", nowBuf
            };
            PGresult *hres = pgExecParamsLocked(
                "INSERT INTO canteen_status_history (order_id, token, from_status, to_status, changed_by, changed_at) "
                "VALUES ($1, $2, $3, $4, $5, $6);",
                6, hParams);
            txOk = pgResultOk(hres, PGRES_COMMAND_OK);
            if (hres) PQclear(hres);
        }

        /* Record predicted vs. actual prep time when food preparation completes */
        if (txOk &&
            (strcmp(newStatus, "ready") == 0 || strcmp(newStatus, "served") == 0) &&
            prepStart > 0 && o->actualReadyAt == 0 && o->itemCount > 0)
        {
            double actualMin = (double)(readyAt - prepStart) / 60.0;
            if (actualMin < 0.0) actualMin = 0.0;
            double predMin = o->predictedPrepMin > 0.0 ? o->predictedPrepMin : 1.0;
            double errMin = actualMin - predMin;
            int isBatch = o->batchSavingsMin > 0.05 ? 1 : 0;

            char mIdBuf[16], stBuf[16], qtyBuf[16], bBuf[4];
            char predBuf[32], actBuf[32], errBuf[32];
            snprintf(mIdBuf, sizeof(mIdBuf), "%d", o->items[0].menuItemId);
            snprintf(stBuf, sizeof(stBuf), "%d", o->items[0].stationId);
            snprintf(qtyBuf, sizeof(qtyBuf), "%d", o->items[0].quantity);
            snprintf(bBuf, sizeof(bBuf), "%d", isBatch);
            snprintf(predBuf, sizeof(predBuf), "%.6f", predMin);
            snprintf(actBuf, sizeof(actBuf), "%.6f", actualMin);
            snprintf(errBuf, sizeof(errBuf), "%.6f", errMin);

            const char *pParams[11] = {
                oidBuf, o->token, mIdBuf, o->items[0].itemName, stBuf,
                qtyBuf, bBuf, predBuf, actBuf, errBuf, nowBuf
            };
            PGresult *pres = pgExecParamsLocked(
                "INSERT INTO canteen_prep_history "
                "(order_id, token, menu_item_id, item_name, station_id, quantity, is_batch, predicted_prep_min, actual_prep_min, error_min, recorded_at) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11);",
                11, pParams);
            txOk = pgResultOk(pres, PGRES_COMMAND_OK);
            if (pres) PQclear(pres);
        }

        if (txOk)
            txOk = pgCommitLocked();
        else
            pgRollbackLocked();
    }
    pgUnlock();

    recalculateWithCanteenLock();

    canteenFreeOrders(orders, nOrders);
    unlockCanteen();
    if (!txOk && outError)
        snprintf(outError, outErrorSize, "Database update failed.");
    return txOk ? 200 : 500;
}

/* ---------- Live Orders Snapshot JSON (READ-ONLY: zero countdown drift!) ---------- */
char *canteenBuildDashboardJson(void)
{
    lockCanteen();
    long long now = (long long)time(NULL);
    size_t nStations = 0, nChefs = 0, nMenu = 0, nOrders = 0;

    pgLock();
    CanteenStation *stations = loadStationsLocked(&nStations);
    CanteenChef *chefs = loadChefsLocked(&nChefs);
    CanteenMenuItem *menu = loadMenuLocked(&nMenu);
    CanteenOrder *orders = loadOrdersLocked(0, &nOrders);

    size_t nTasks = 0, capTasks = 16;
    CanteenTask *tasks = (CanteenTask *)calloc(capTasks, sizeof(CanteenTask));
    PGresult *tres = pgExecLocked(
        "SELECT id, station_id, chef_id, menu_item_id, item_name, tokens_csv, "
        "total_quantity, is_batch, naive_duration_min, planned_duration_min, "
        "batch_savings_min, start_at, end_at, task_status "
        "FROM canteen_tasks ORDER BY id ASC;");
    if (tasks && pgResultOk(tres, PGRES_TUPLES_OK))
    {
        int rows = PQntuples(tres);
        for (int r = 0; r < rows; r++)
        {
            if (nTasks >= capTasks)
            {
                size_t newCap = capTasks * 2;
                CanteenTask *tmp = (CanteenTask *)realloc(tasks, newCap * sizeof(CanteenTask));
                if (!tmp) break;
                memset(tmp + capTasks, 0, (newCap - capTasks) * sizeof(CanteenTask));
                tasks = tmp;
                capTasks = newCap;
            }
            CanteenTask *t = &tasks[nTasks++];
            t->id = pgInt(tres, r, 0);
            t->stationId = pgInt(tres, r, 1);
            t->chefId = pgInt(tres, r, 2);
            t->menuItemId = pgInt(tres, r, 3);
            snprintf(t->itemName, sizeof(t->itemName), "%s", pgStr(tres, r, 4));
            snprintf(t->tokensCsv, sizeof(t->tokensCsv), "%s", pgStr(tres, r, 5));
            t->totalQuantity = pgInt(tres, r, 6);
            t->isBatch = pgInt(tres, r, 7);
            t->naiveDurationMin = pgDouble(tres, r, 8);
            t->plannedDurationMin = pgDouble(tres, r, 9);
            t->batchSavingsMin = pgDouble(tres, r, 10);
            t->startAt = pgInt64(tres, r, 11);
            t->endAt = pgInt64(tres, r, 12);
            snprintf(t->taskStatus, sizeof(t->taskStatus), "%s", pgStr(tres, r, 13));
        }
    }
    if (tres) PQclear(tres);
    pgUnlock();
    unlockCanteen();

    if (!stations || !chefs || !menu || !orders || !tasks)
    {
        free(stations); free(chefs); free(menu);
        canteenFreeOrders(orders, nOrders); free(tasks);
        return NULL;
    }

    int cWaiting = 0, cPreparing = 0, cReady = 0, cServed = 0, cSkipped = 0, cCancelled = 0;
    for (size_t i = 0; i < nOrders; i++)
    {
        if (strcmp(orders[i].status, "waiting") == 0) cWaiting++;
        else if (strcmp(orders[i].status, "preparing") == 0) cPreparing++;
        else if (strcmp(orders[i].status, "ready") == 0) cReady++;
        else if (strcmp(orders[i].status, "served") == 0) cServed++;
        else if (strcmp(orders[i].status, "skipped") == 0) cSkipped++;
        else if (strcmp(orders[i].status, "cancelled") == 0) cCancelled++;
    }

    CJson json;
    if (!cjsonInit(&json, 8192))
    {
        free(stations); free(chefs); free(menu);
        canteenFreeOrders(orders, nOrders); free(tasks);
        return NULL;
    }

    cjsonAppendf(&json,
                 "{\"success\":true,\"serverNow\":%lld,\"paused\":%s,"
                 "\"summary\":{\"pending\":%d,\"waiting\":%d,\"preparing\":%d,"
                 "\"ready\":%d,\"served\":%d,\"completed\":%d,\"skipped\":%d,\"cancelled\":%d},",
                 now, isServicePaused("canteen") ? "true" : "false",
                 cWaiting + cPreparing + cReady, cWaiting, cPreparing,
                 cReady, cServed, cServed + cCancelled, cSkipped, cCancelled);

    cjsonAppendf(&json, "\"stations\":[");
    for (size_t i = 0; i < nStations; i++)
    {
        if (i > 0) cjsonAppendf(&json, ",");
        int taskCnt = 0;
        double loadMin = 0.0;
        for (size_t t = 0; t < nTasks; t++)
        {
            if (tasks[t].stationId == stations[i].id)
            {
                taskCnt++;
                loadMin += tasks[t].plannedDurationMin;
            }
        }
        char eName[140];
        cjsonEscape(stations[i].name, eName, sizeof(eName));
        cjsonAppendf(&json,
                     "{\"id\":%d,\"name\":\"%s\",\"code\":\"%s\","
                     "\"available\":%s,\"taskCount\":%d,\"workloadMin\":%.1f}",
                     stations[i].id, eName, stations[i].code,
                     stations[i].available ? "true" : "false", taskCnt, loadMin);
    }
    cjsonAppendf(&json, "],\"chefs\":[");

    for (size_t i = 0; i < nChefs; i++)
    {
        if (i > 0) cjsonAppendf(&json, ",");
        int busy = 0;
        for (size_t t = 0; t < nTasks; t++)
        {
            if (tasks[t].chefId == chefs[i].id && strcmp(tasks[t].taskStatus, "active") == 0)
            {
                busy = 1;
                break;
            }
        }
        const char *stName = "All Stations";
        int sIdx = findStationIdx(stations, nStations, chefs[i].stationId);
        if (sIdx >= 0) stName = stations[sIdx].name;

        char eName[140], eSt[140];
        cjsonEscape(chefs[i].name, eName, sizeof(eName));
        cjsonEscape(stName, eSt, sizeof(eSt));
        cjsonAppendf(&json,
                     "{\"id\":%d,\"name\":\"%s\",\"stationId\":%d,"
                     "\"stationName\":\"%s\",\"available\":%s,\"busy\":%s}",
                     chefs[i].id, eName, chefs[i].stationId, eSt,
                     chefs[i].available ? "true" : "false", busy ? "true" : "false");
    }
    cjsonAppendf(&json, "],\"tasks\":[");

    for (size_t i = 0; i < nTasks; i++)
    {
        if (i > 0) cjsonAppendf(&json, ",");
        const char *stName = "Station";
        int sIdx = findStationIdx(stations, nStations, tasks[i].stationId);
        if (sIdx >= 0) stName = stations[sIdx].name;
        const char *chName = "Unassigned";
        for (size_t c = 0; c < nChefs; c++)
            if (chefs[c].id == tasks[i].chefId) { chName = chefs[c].name; break; }

        char eItem[140], eTok[260], eSt[140], eCh[140];
        cjsonEscape(tasks[i].itemName, eItem, sizeof(eItem));
        cjsonEscape(tasks[i].tokensCsv, eTok, sizeof(eTok));
        cjsonEscape(stName, eSt, sizeof(eSt));
        cjsonEscape(chName, eCh, sizeof(eCh));

        cjsonAppendf(&json,
                     "{\"id\":%d,\"stationId\":%d,\"stationName\":\"%s\","
                     "\"chefName\":\"%s\",\"itemName\":\"%s\",\"tokensCsv\":\"%s\","
                     "\"totalQuantity\":%d,\"isBatch\":%s,"
                     "\"naiveDurationMin\":%.1f,\"plannedDurationMin\":%.1f,"
                     "\"batchSavingsMin\":%.1f,\"startAt\":%lld,\"endAt\":%lld,"
                     "\"taskStatus\":\"%s\"}",
                     tasks[i].id, tasks[i].stationId, eSt, eCh,
                     eItem, eTok, tasks[i].totalQuantity,
                     tasks[i].isBatch ? "true" : "false",
                     tasks[i].naiveDurationMin, tasks[i].plannedDurationMin,
                     tasks[i].batchSavingsMin, tasks[i].startAt, tasks[i].endAt,
                     tasks[i].taskStatus);
    }
    cjsonAppendf(&json, "],\"orders\":[");

    int queuePos = 0;
    for (size_t i = 0; i < nOrders; i++)
    {
        if (i > 0) cjsonAppendf(&json, ",");
        const CanteenOrder *o = &orders[i];
        int isAct = (strcmp(o->status, "waiting") == 0 || strcmp(o->status, "preparing") == 0);
        if (isAct) queuePos++;

        int foodReadyMin = 0;
        long long remainingSec = 0;
        if (isAct)
        {
            if (o->blockedReason[0] != '\0' && o->predictedReadyAt == 0)
            {
                foodReadyMin = -1;
                remainingSec = -1;
            }
            else if (o->predictedReadyAt > now)
            {
                remainingSec = o->predictedReadyAt - now;
                foodReadyMin = (int)ceil((double)remainingSec / 60.0);
            }
        }

        double workload = 0.0;
        for (size_t t = 0; t < nTasks; t++)
        {
            if (tokensCsvContains(tasks[t].tokensCsv, o->token) && tasks[t].startAt > now)
            {
                double w = (double)(tasks[t].startAt - now) / 60.0;
                if (w > workload) workload = w;
            }
        }

        char eBlk[260];
        cjsonEscape(o->blockedReason, eBlk, sizeof(eBlk));

        char cdBuf[24] = "0:00";
        if (isAct)
        {
            if (remainingSec < 0) snprintf(cdBuf, sizeof(cdBuf), "delayed");
            else snprintf(cdBuf, sizeof(cdBuf), "%lld:%02lld", remainingSec / 60, remainingSec % 60);
        }

        cjsonAppendf(&json,
                     "{\"id\":%d,\"token\":\"%s\",\"queuePosition\":%d,"
                     "\"status\":\"%s\",\"totalPrice\":%.2f,"
                     "\"placedAt\":%lld,\"prepStartedAt\":%lld,\"actualReadyAt\":%lld,"
                     "\"servedAt\":%lld,\"foodReadyMinutes\":%d,\"readyAt\":%lld,"
                     "\"remainingSeconds\":%lld,\"countdown\":\"%s\",\"predictedPrepMin\":%.1f,"
                     "\"batchSavingsMin\":%.1f,\"stationWorkloadMin\":%.1f,"
                     "\"blockedReason\":\"%s\",\"items\":[",
                     o->id, o->token, isAct ? queuePos : 0,
                     o->status, o->totalPrice,
                     o->placedAt, o->prepStartedAt, o->actualReadyAt, o->servedAt,
                     foodReadyMin, o->predictedReadyAt, remainingSec, cdBuf,
                     o->predictedPrepMin, o->batchSavingsMin, workload, eBlk);

        for (size_t k = 0; k < o->itemCount; k++)
        {
            if (k > 0) cjsonAppendf(&json, ",");
            char eItem[140];
            cjsonEscape(o->items[k].itemName, eItem, sizeof(eItem));
            cjsonAppendf(&json,
                         "{\"menuItemId\":%d,\"name\":\"%s\",\"quantity\":%d,\"unitPrice\":%.2f}",
                         o->items[k].menuItemId, eItem, o->items[k].quantity, o->items[k].unitPrice);
        }
        cjsonAppendf(&json, "]}");
    }
    cjsonAppendf(&json, "],\"menu\":[");
    for (size_t i = 0; i < nMenu; i++)
    {
        if (i > 0) cjsonAppendf(&json, ",");
        const char *stName = "Kitchen";
        int sIdx = findStationIdx(stations, nStations, menu[i].stationId);
        if (sIdx >= 0) stName = stations[sIdx].name;
        char eName[140], eCat[80], eSt[140];
        cjsonEscape(menu[i].name, eName, sizeof(eName));
        cjsonEscape(menu[i].category, eCat, sizeof(eCat));
        cjsonEscape(stName, eSt, sizeof(eSt));
        cjsonAppendf(&json,
                     "{\"id\":%d,\"name\":\"%s\",\"category\":\"%s\",\"price\":%.2f,"
                     "\"available\":%s,\"stationId\":%d,\"stationName\":\"%s\","
                     "\"individualPrepMin\":%.1f,\"batchPrepMin\":%.1f,"
                     "\"maxBatchCapacity\":%d,\"extraQtyMin\":%.2f,\"maxBatchHoldMin\":%.1f}",
                     menu[i].id, eName, eCat, menu[i].price,
                     menu[i].available ? "true" : "false",
                     menu[i].stationId, eSt,
                     menu[i].individualPrepMin, menu[i].batchPrepMin,
                     menu[i].maxBatchCapacity, menu[i].extraQtyMin,
                     menu[i].maxBatchHoldMin);
    }
    cjsonAppendf(&json, "]}");

    free(stations);
    free(chefs);
    free(menu);
    canteenFreeOrders(orders, nOrders);
    free(tasks);
    if (json.failed) { free(json.data); return NULL; }
    return json.data;
}

/* ---------- Backend Prediction Accuracy & Efficiency Metrics (real PG data only) ---------- */
char *canteenBuildMetricsJson(void)
{
    lockCanteen();
    pgLock();
    size_t nStations = 0, nOrders = 0;
    CanteenStation *stations = loadStationsLocked(&nStations);
    CanteenOrder *orders = loadOrdersLocked(0, &nOrders);

    int predSamples = 0, within2Min = 0;
    double absErrSum = 0.0, signedErrSum = 0.0, actualPrepSum = 0.0;
    PGresult *pres = pgExecLocked(
        "SELECT predicted_prep_min, actual_prep_min, error_min FROM canteen_prep_history;");
    if (pgResultOk(pres, PGRES_TUPLES_OK))
    {
        int rows = PQntuples(pres);
        for (int r = 0; r < rows; r++)
        {
            double act = pgDouble(pres, r, 1);
            double signedErr = pgDouble(pres, r, 2);
            double err = fabs(signedErr);
            actualPrepSum += act;
            absErrSum += err;
            signedErrSum += signedErr;
            if (err <= 2.0) within2Min++;
            predSamples++;
        }
    }
    if (pres) PQclear(pres);

    int batchTasks = 0, batchQtySum = 0;
    double naiveSum = 0.0, savedSum = 0.0;
    int busyStations = 0;
    int *seenActive = (stations && nStations > 0)
                          ? (int *)calloc(nStations, sizeof(int))
                          : NULL;

    PGresult *tres = pgExecLocked(
        "SELECT station_id, total_quantity, is_batch, naive_duration_min, batch_savings_min, task_status "
        "FROM canteen_tasks;");
    if (pgResultOk(tres, PGRES_TUPLES_OK))
    {
        int rows = PQntuples(tres);
        for (int r = 0; r < rows; r++)
        {
            int sid = pgInt(tres, r, 0);
            int tq = pgInt(tres, r, 1);
            int isB = pgInt(tres, r, 2);
            double nv = pgDouble(tres, r, 3);
            double sv = pgDouble(tres, r, 4);
            const char *st = pgStr(tres, r, 5);
            if (isB) { batchTasks++; batchQtySum += tq; }
            naiveSum += nv;
            savedSum += sv;
            if (strcmp(st, "active") == 0 && seenActive != NULL)
            {
                int sIdx = findStationIdx(stations, nStations, sid);
                if (sIdx >= 0 && !seenActive[sIdx])
                {
                    seenActive[sIdx] = 1;
                    busyStations++;
                }
            }
        }
    }
    if (tres) PQclear(tres);
    free(seenActive);
    pgUnlock();
    unlockCanteen();

    if (!stations || !orders)
    {
        free(stations);
        canteenFreeOrders(orders, nOrders);
        return NULL;
    }

    long long now = (long long)time(NULL);
    int waitSamples = 0, completedLast24h = 0, cancelledCnt = 0;
    double waitSum = 0.0;
    for (size_t i = 0; i < nOrders; i++)
    {
        if (strcmp(orders[i].status, "cancelled") == 0) cancelledCnt++;
        if ((strcmp(orders[i].status, "ready") == 0 || strcmp(orders[i].status, "served") == 0) &&
            orders[i].actualReadyAt > 0 && orders[i].placedAt > 0)
        {
            waitSum += (double)(orders[i].actualReadyAt - orders[i].placedAt) / 60.0;
            waitSamples++;
            if (now - orders[i].actualReadyAt <= 86400) completedLast24h++;
        }
    }

    int availStations = 0;
    for (size_t i = 0; i < nStations; i++)
        if (stations[i].available) availStations++;

    double avgWait = waitSamples > 0 ? waitSum / (double)waitSamples : -1.0;
    double avgPrep = predSamples > 0 ? actualPrepSum / (double)predSamples : -1.0;
    double mae = predSamples > 0 ? absErrSum / (double)predSamples : -1.0;
    double avgDelay = predSamples > 0 ? signedErrSum / (double)predSamples : 0.0;
    double within2Pct = predSamples > 0 ? ((double)within2Min / (double)predSamples) * 100.0 : -1.0;
    double accuracyPct = mae >= 0.0 && avgPrep >= 0.0
                             ? fmax(0.0, (1.0 - mae / fmax(avgPrep, 1.0)) * 100.0)
                             : -1.0;
    double batchEffPct = naiveSum > 0.0 ? (savedSum / naiveSum) * 100.0 : 0.0;
    double avgBatchSize = batchTasks > 0 ? (double)batchQtySum / (double)batchTasks : 0.0;
    double ordersPerHour = (double)completedLast24h / 24.0;
    double stationUtilPct = availStations > 0 ? ((double)busyStations / (double)availStations) * 100.0 : 0.0;
    double cancelRatePct = nOrders > 0 ? ((double)cancelledCnt / (double)nOrders) * 100.0 : 0.0;

    CJson json;
    if (!cjsonInit(&json, 1024))
    {
        free(stations); canteenFreeOrders(orders, nOrders);
        return NULL;
    }

    cjsonAppendf(&json,
                 "{\"success\":true,\"totalOrders\":%lu,\"waitSamples\":%d,\"predictionSamples\":%d,"
                 "\"avgWaitMinutes\":",
                 (unsigned long)nOrders, waitSamples, predSamples);
    if (avgWait >= 0.0) cjsonAppendf(&json, "%.2f", avgWait); else cjsonAppendf(&json, "null");
    cjsonAppendf(&json, ",\"avgPrepMinutes\":");
    if (avgPrep >= 0.0) cjsonAppendf(&json, "%.2f", avgPrep); else cjsonAppendf(&json, "null");
    cjsonAppendf(&json, ",\"etaAccuracyPct\":");
    if (accuracyPct >= 0.0) cjsonAppendf(&json, "%.1f", accuracyPct); else cjsonAppendf(&json, "null");
    cjsonAppendf(&json, ",\"maeMinutes\":");
    if (mae >= 0.0) cjsonAppendf(&json, "%.2f", mae); else cjsonAppendf(&json, "null");
    cjsonAppendf(&json, ",\"avgPredictionDelayMin\":");
    if (predSamples > 0) cjsonAppendf(&json, "%.2f", avgDelay); else cjsonAppendf(&json, "null");
    cjsonAppendf(&json, ",\"within2MinPct\":");
    if (within2Pct >= 0.0) cjsonAppendf(&json, "%.1f", within2Pct); else cjsonAppendf(&json, "null");
    cjsonAppendf(&json,
                 ",\"batchEfficiencyPct\":%.1f,\"totalBatchSavedMin\":%.1f,"
                 "\"avgBatchSize\":%.2f,\"ordersPerHour\":%.2f,"
                 "\"stationUtilizationPct\":%.1f,\"cancellationRatePct\":%.1f}",
                 batchEffPct, savedSum, avgBatchSize, ordersPerHour,
                 stationUtilPct, cancelRatePct);

    free(stations); canteenFreeOrders(orders, nOrders);
    if (json.failed) { free(json.data); return NULL; }
    return json.data;
}

/* ---------- Backend Configuration Updates ---------- */
int canteenUpdateStationAvailability(int stationId, int available,
                                     char *outError, size_t outErrorSize)
{
    char aBuf[4], idBuf[16];
    snprintf(aBuf, sizeof(aBuf), "%d", available ? 1 : 0);
    snprintf(idBuf, sizeof(idBuf), "%d", stationId);
    const char *params[2] = { aBuf, idBuf };

    lockCanteen();
    pgLock();
    PGresult *res = pgExecParamsLocked(
        "UPDATE canteen_stations SET available = $1 WHERE id = $2;",
        2, params);
    int changed = pgResultOk(res, PGRES_COMMAND_OK) ? pgAffectedRows(res) : 0;
    if (res) PQclear(res);
    pgUnlock();

    if (changed == 1) recalculateWithCanteenLock();
    unlockCanteen();

    if (changed != 1 && outError)
        snprintf(outError, outErrorSize, "Station not found.");
    return changed == 1 ? 200 : 404;
}

int canteenUpdateChef(int chefId, int available, int stationId,
                      char *outError, size_t outErrorSize)
{
    char aBuf[4], sBuf[16], idBuf[16];
    snprintf(aBuf, sizeof(aBuf), "%d", available ? 1 : 0);
    snprintf(sBuf, sizeof(sBuf), "%d", stationId);
    snprintf(idBuf, sizeof(idBuf), "%d", chefId);

    lockCanteen();
    pgLock();
    PGresult *res = NULL;
    if (stationId >= 0)
    {
        const char *params[3] = { aBuf, sBuf, idBuf };
        res = pgExecParamsLocked(
            "UPDATE canteen_chefs SET available = $1, station_id = $2 WHERE id = $3;",
            3, params);
    }
    else
    {
        const char *params[2] = { aBuf, idBuf };
        res = pgExecParamsLocked(
            "UPDATE canteen_chefs SET available = $1 WHERE id = $2;",
            2, params);
    }
    int changed = pgResultOk(res, PGRES_COMMAND_OK) ? pgAffectedRows(res) : 0;
    if (res) PQclear(res);
    pgUnlock();

    if (changed == 1) recalculateWithCanteenLock();
    unlockCanteen();

    if (changed != 1 && outError)
        snprintf(outError, outErrorSize, "Chef not found.");
    return changed == 1 ? 200 : 404;
}

int canteenUpdateMenuItem(const CanteenMenuItem *u,
                          int hasAvailable, int hasPrice,
                          int hasIndiv, int hasBatch,
                          int hasMaxBatch, int hasExtra,
                          int hasMaxHold,
                          char *outError, size_t outErrorSize)
{
    if (!u || u->id <= 0)
    {
        if (outError) snprintf(outError, outErrorSize, "Invalid menu item id.");
        return 400;
    }

    lockCanteen();
    pgLock();
    size_t nMenu = 0;
    CanteenMenuItem *menu = loadMenuLocked(&nMenu);
    if (!menu)
    {
        pgUnlock();
        unlockCanteen();
        if (outError) snprintf(outError, outErrorSize, "Database unavailable.");
        return 500;
    }

    int idx = findMenuIdx(menu, nMenu, u->id);
    if (idx < 0)
    {
        free(menu);
        pgUnlock();
        unlockCanteen();
        if (outError) snprintf(outError, outErrorSize, "Menu item not found.");
        return 404;
    }

    CanteenMenuItem cur = menu[idx];
    free(menu);

    if (hasAvailable) cur.available = u->available ? 1 : 0;
    if (hasPrice && u->price >= 0.0 && u->price <= 10000.0) cur.price = u->price;
    if (hasIndiv && u->individualPrepMin >= 0.5 && u->individualPrepMin <= 120.0) cur.individualPrepMin = u->individualPrepMin;
    if (hasBatch && u->batchPrepMin >= 0.5 && u->batchPrepMin <= 180.0) cur.batchPrepMin = u->batchPrepMin;
    if (hasMaxBatch && u->maxBatchCapacity >= 1 && u->maxBatchCapacity <= 20) cur.maxBatchCapacity = u->maxBatchCapacity;
    if (hasExtra && u->extraQtyMin >= 0.0 && u->extraQtyMin <= 60.0) cur.extraQtyMin = u->extraQtyMin;
    if (hasMaxHold && u->maxBatchHoldMin >= 0.0 && u->maxBatchHoldMin <= 30.0) cur.maxBatchHoldMin = u->maxBatchHoldMin;

    char aBuf[4], pBuf[32], iBuf[32], bBuf[32], capBuf[16], exBuf[32], hBuf[32], idBuf[16];
    snprintf(aBuf, sizeof(aBuf), "%d", cur.available);
    snprintf(pBuf, sizeof(pBuf), "%.6f", cur.price);
    snprintf(iBuf, sizeof(iBuf), "%.6f", cur.individualPrepMin);
    snprintf(bBuf, sizeof(bBuf), "%.6f", cur.batchPrepMin);
    snprintf(capBuf, sizeof(capBuf), "%d", cur.maxBatchCapacity);
    snprintf(exBuf, sizeof(exBuf), "%.6f", cur.extraQtyMin);
    snprintf(hBuf, sizeof(hBuf), "%.6f", cur.maxBatchHoldMin);
    snprintf(idBuf, sizeof(idBuf), "%d", cur.id);

    const char *params[8] = { aBuf, pBuf, iBuf, bBuf, capBuf, exBuf, hBuf, idBuf };
    PGresult *res = pgExecParamsLocked(
        "UPDATE canteen_menu SET available = $1, price = $2, individual_prep_min = $3, "
        "batch_prep_min = $4, max_batch_capacity = $5, extra_qty_min = $6, max_batch_hold_min = $7 "
        "WHERE id = $8;",
        8, params);
    int ok = pgResultOk(res, PGRES_COMMAND_OK);
    if (res) PQclear(res);
    pgUnlock();

    if (ok) recalculateWithCanteenLock();
    unlockCanteen();
    return ok ? 200 : 500;
}
