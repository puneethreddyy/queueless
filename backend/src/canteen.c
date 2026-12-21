/*
 * QueueLess — Smart Canteen Waiting-Time & Scheduling Engine
 *
 * Small-college-canteen queue engine (Campus Canteen / CNxxx ONLY).
 * Single ordering workflow — no dine-in/takeaway split, no table management.
 *
 * Features:
 *   - Controlled menu catalogue with configurable prep & batch parameters
 *   - Quantity-aware prep durations (within-order bulk efficiency)
 *   - Cross-order batching bounded by max_batch_capacity & max_batch_hold_min
 *   - Strict station-level FCFS fairness (no later order jumps ahead on same station)
 *   - Parallel scheduling across cooking stations & chefs
 *   - Drift-free timestamps (placedAt / prepStartedAt) for live MM:SS countdown
 *   - Read-only status/dashboard queries so polling never resets countdowns
 *   - Dynamic memory allocation (malloc, calloc, realloc, free) throughout
 *   - Predicted vs. actual prep history for real MAE & accuracy tracking
 *
 * All other 4 QueueLess services (general, xerox, admin, library) remain untouched.
 */

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sqlite3.h>

#include "canteen.h"
#include "database.h"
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

/* ---------- SQLite helpers ---------- */
static int openDb(sqlite3 **db)
{
    *db = NULL;
    if (sqlite3_open(getDatabasePath(), db) != SQLITE_OK)
    {
        if (*db) { sqlite3_close(*db); *db = NULL; }
        return 0;
    }
    sqlite3_busy_timeout(*db, 3000);
    sqlite3_exec(*db, "PRAGMA journal_mode = WAL;", NULL, NULL, NULL);
    sqlite3_exec(*db, "PRAGMA synchronous = NORMAL;", NULL, NULL, NULL);
    sqlite3_exec(*db, "PRAGMA foreign_keys = ON;", NULL, NULL, NULL);
    return 1;
}

static int execSql(sqlite3 *db, const char *sql, const char *label)
{
    char *err = NULL;
    if (sqlite3_exec(db, sql, NULL, NULL, &err) != SQLITE_OK)
    {
        printf("Canteen SQL error (%s): %s\n", label, err ? err : "unknown");
        sqlite3_free(err);
        return 0;
    }
    return 1;
}

static const char *colText(sqlite3_stmt *stmt, int col)
{
    const unsigned char *txt = sqlite3_column_text(stmt, col);
    return txt ? (const char *)txt : "";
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

/* ---------- Schema creation & realistic default seeding ---------- */
static int seedCanteenDefaults(sqlite3 *db)
{
    sqlite3_stmt *stmt = NULL;

    /* 1. Cooking stations */
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM canteen_stations;", -1, &stmt, NULL) == SQLITE_OK)
    {
        int cnt = 0;
        if (sqlite3_step(stmt) == SQLITE_ROW) cnt = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);

        if (cnt == 0)
        {
            execSql(db,
                    "INSERT INTO canteen_stations (name, code, available) VALUES "
                    "('Snacks', 'SNK', 1),"
                    "('Noodles', 'NDL', 1),"
                    "('Rice & Biryani', 'RCE', 1),"
                    "('Beverages', 'BEV', 1);",
                    "seed stations");
        }
    }

    int snkId = 1, ndlId = 2, rceId = 3, bevId = 4;
    if (sqlite3_prepare_v2(db, "SELECT id, code FROM canteen_stations;", -1, &stmt, NULL) == SQLITE_OK)
    {
        while (sqlite3_step(stmt) == SQLITE_ROW)
        {
            int sid = sqlite3_column_int(stmt, 0);
            const char *code = colText(stmt, 1);
            if (strcmp(code, "SNK") == 0) snkId = sid;
            else if (strcmp(code, "NDL") == 0) ndlId = sid;
            else if (strcmp(code, "RCE") == 0) rceId = sid;
            else if (strcmp(code, "BEV") == 0) bevId = sid;
        }
        sqlite3_finalize(stmt);
    }

    /* 2. Chefs */
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM canteen_chefs;", -1, &stmt, NULL) == SQLITE_OK)
    {
        int cnt = 0;
        if (sqlite3_step(stmt) == SQLITE_ROW) cnt = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);

        if (cnt == 0)
        {
            char sql[512];
            snprintf(sql, sizeof(sql),
                     "INSERT INTO canteen_chefs (name, station_id, available) VALUES "
                     "('Chef Ravi', %d, 1),"
                     "('Chef Meera', %d, 1),"
                     "('Chef Arjun', %d, 1),"
                     "('Chef Priya', %d, 1);",
                     snkId, ndlId, rceId, bevId);
            execSql(db, sql, "seed chefs");
        }
    }

    /* 3. Controlled menu catalogue */
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM canteen_menu;", -1, &stmt, NULL) == SQLITE_OK)
    {
        int cnt = 0;
        if (sqlite3_step(stmt) == SQLITE_ROW) cnt = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);

        if (cnt == 0)
        {
            char sql[2048];
            snprintf(sql, sizeof(sql),
                     "INSERT INTO canteen_menu "
                     "(name, category, price, available, station_id, individual_prep_min, batch_prep_min, max_batch_capacity, extra_qty_min, max_batch_hold_min) VALUES "
                     "('Egg Puff', 'Snacks', 25, 1, %d, 2.0, 4.0, 5, 0.5, 2.0),"
                     "('Samosa (2 pcs)', 'Snacks', 20, 1, %d, 2.0, 4.0, 6, 0.4, 2.0),"
                     "('Veg Sandwich', 'Snacks', 45, 1, %d, 4.0, 7.0, 3, 1.5, 2.5),"
                     "('Veg Noodles', 'Noodles', 70, 1, %d, 7.0, 10.0, 3, 1.5, 3.0),"
                     "('Chicken Noodles', 'Noodles', 90, 1, %d, 8.0, 11.5, 3, 1.75, 3.0),"
                     "('Veg Biryani', 'Rice & Biryani', 110, 1, %d, 12.0, 16.0, 4, 1.5, 4.0),"
                     "('Chicken Biryani', 'Rice & Biryani', 140, 1, %d, 12.0, 16.5, 4, 1.5, 4.0),"
                     "('Masala Chai', 'Beverages', 15, 1, %d, 2.0, 3.5, 6, 0.3, 2.0),"
                     "('Cold Coffee', 'Beverages', 50, 1, %d, 3.0, 5.0, 4, 0.7, 2.0);",
                     snkId, snkId, snkId, ndlId, ndlId, rceId, rceId, bevId, bevId);
            execSql(db, sql, "seed menu");
        }
    }

    return 1;
}

int initCanteenModule(void)
{
    initCanteenLock();

    sqlite3 *db = NULL;
    if (!openDb(&db)) return 0;

    int ok =
        execSql(db,
                "CREATE TABLE IF NOT EXISTS canteen_stations ("
                "id INTEGER PRIMARY KEY AUTOINCREMENT,"
                "name TEXT NOT NULL UNIQUE,"
                "code TEXT NOT NULL UNIQUE,"
                "available INTEGER NOT NULL DEFAULT 1);",
                "canteen_stations") &&
        execSql(db,
                "CREATE TABLE IF NOT EXISTS canteen_chefs ("
                "id INTEGER PRIMARY KEY AUTOINCREMENT,"
                "name TEXT NOT NULL UNIQUE,"
                "station_id INTEGER NOT NULL DEFAULT 0,"
                "available INTEGER NOT NULL DEFAULT 1,"
                "FOREIGN KEY (station_id) REFERENCES canteen_stations(id));",
                "canteen_chefs") &&
        execSql(db,
                "CREATE TABLE IF NOT EXISTS canteen_menu ("
                "id INTEGER PRIMARY KEY AUTOINCREMENT,"
                "name TEXT NOT NULL UNIQUE,"
                "category TEXT NOT NULL,"
                "price REAL NOT NULL,"
                "available INTEGER NOT NULL DEFAULT 1,"
                "station_id INTEGER NOT NULL,"
                "individual_prep_min REAL NOT NULL,"
                "batch_prep_min REAL NOT NULL,"
                "max_batch_capacity INTEGER NOT NULL DEFAULT 1,"
                "extra_qty_min REAL NOT NULL DEFAULT 1.0,"
                "max_batch_hold_min REAL NOT NULL DEFAULT 3.0,"
                "FOREIGN KEY (station_id) REFERENCES canteen_stations(id));",
                "canteen_menu") &&
        execSql(db,
                "CREATE TABLE IF NOT EXISTS canteen_orders ("
                "id INTEGER PRIMARY KEY AUTOINCREMENT,"
                "token TEXT NOT NULL UNIQUE,"
                "service_seq INTEGER NOT NULL,"
                "status TEXT NOT NULL DEFAULT 'waiting',"
                "total_price REAL NOT NULL DEFAULT 0,"
                "placed_at INTEGER NOT NULL,"
                "prep_started_at INTEGER NOT NULL DEFAULT 0,"
                "actual_ready_at INTEGER NOT NULL DEFAULT 0,"
                "served_at INTEGER NOT NULL DEFAULT 0,"
                "predicted_prep_min REAL NOT NULL DEFAULT 0,"
                "predicted_food_ready_at INTEGER NOT NULL DEFAULT 0,"
                "batch_savings_min REAL NOT NULL DEFAULT 0,"
                "blocked_reason TEXT NOT NULL DEFAULT '');",
                "canteen_orders") &&
        execSql(db,
                "CREATE TABLE IF NOT EXISTS canteen_order_items ("
                "id INTEGER PRIMARY KEY AUTOINCREMENT,"
                "order_id INTEGER NOT NULL,"
                "menu_item_id INTEGER NOT NULL,"
                "item_name TEXT NOT NULL,"
                "category TEXT NOT NULL,"
                "unit_price REAL NOT NULL,"
                "quantity INTEGER NOT NULL,"
                "station_id INTEGER NOT NULL,"
                "FOREIGN KEY (order_id) REFERENCES canteen_orders(id) ON DELETE CASCADE,"
                "FOREIGN KEY (menu_item_id) REFERENCES canteen_menu(id));",
                "canteen_order_items") &&
        execSql(db,
                "CREATE TABLE IF NOT EXISTS canteen_tasks ("
                "id INTEGER PRIMARY KEY AUTOINCREMENT,"
                "station_id INTEGER NOT NULL,"
                "chef_id INTEGER NOT NULL DEFAULT 0,"
                "menu_item_id INTEGER NOT NULL,"
                "item_name TEXT NOT NULL,"
                "tokens_csv TEXT NOT NULL,"
                "total_quantity INTEGER NOT NULL,"
                "is_batch INTEGER NOT NULL DEFAULT 0,"
                "naive_duration_min REAL NOT NULL,"
                "planned_duration_min REAL NOT NULL,"
                "batch_savings_min REAL NOT NULL DEFAULT 0,"
                "start_at INTEGER NOT NULL,"
                "end_at INTEGER NOT NULL,"
                "task_status TEXT NOT NULL DEFAULT 'upcoming');",
                "canteen_tasks") &&
        execSql(db,
                "CREATE TABLE IF NOT EXISTS canteen_status_history ("
                "id INTEGER PRIMARY KEY AUTOINCREMENT,"
                "order_id INTEGER NOT NULL,"
                "token TEXT NOT NULL,"
                "from_status TEXT NOT NULL,"
                "to_status TEXT NOT NULL,"
                "changed_by TEXT NOT NULL,"
                "changed_at INTEGER NOT NULL,"
                "FOREIGN KEY (order_id) REFERENCES canteen_orders(id) ON DELETE CASCADE);",
                "canteen_status_history") &&
        execSql(db,
                "CREATE TABLE IF NOT EXISTS canteen_prep_history ("
                "id INTEGER PRIMARY KEY AUTOINCREMENT,"
                "order_id INTEGER NOT NULL,"
                "token TEXT NOT NULL,"
                "menu_item_id INTEGER NOT NULL,"
                "item_name TEXT NOT NULL,"
                "station_id INTEGER NOT NULL,"
                "quantity INTEGER NOT NULL,"
                "is_batch INTEGER NOT NULL DEFAULT 0,"
                "predicted_prep_min REAL NOT NULL,"
                "actual_prep_min REAL NOT NULL,"
                "error_min REAL NOT NULL,"
                "recorded_at INTEGER NOT NULL);",
                "canteen_prep_history");

    if (ok) ok = seedCanteenDefaults(db);
    sqlite3_close(db);

    if (ok)
    {
        canteenRecalculateSchedule();
        printf("Smart canteen waiting-time engine initialized.\n");
    }
    return ok;
}

/* ---------- Dynamic loaders (caller owns and frees returned buffers) ---------- */
static CanteenStation *loadStations(sqlite3 *db, size_t *outCount)
{
    *outCount = 0;
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, "SELECT id, name, code, available FROM canteen_stations ORDER BY id;", -1, &stmt, NULL) != SQLITE_OK)
        return NULL;

    size_t cap = 8;
    CanteenStation *arr = (CanteenStation *)calloc(cap, sizeof(CanteenStation));
    if (!arr) { sqlite3_finalize(stmt); return NULL; }

    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        if (*outCount >= cap)
        {
            size_t newCap = cap * 2;
            CanteenStation *tmp = (CanteenStation *)realloc(arr, newCap * sizeof(CanteenStation));
            if (!tmp) { free(arr); sqlite3_finalize(stmt); *outCount = 0; return NULL; }
            memset(tmp + cap, 0, (newCap - cap) * sizeof(CanteenStation));
            arr = tmp;
            cap = newCap;
        }
        CanteenStation *s = &arr[*outCount];
        s->id = sqlite3_column_int(stmt, 0);
        snprintf(s->name, sizeof(s->name), "%s", colText(stmt, 1));
        snprintf(s->code, sizeof(s->code), "%s", colText(stmt, 2));
        s->available = sqlite3_column_int(stmt, 3) ? 1 : 0;
        (*outCount)++;
    }
    sqlite3_finalize(stmt);
    return arr;
}

static CanteenChef *loadChefs(sqlite3 *db, size_t *outCount)
{
    *outCount = 0;
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, "SELECT id, name, station_id, available FROM canteen_chefs ORDER BY id;", -1, &stmt, NULL) != SQLITE_OK)
        return NULL;

    size_t cap = 8;
    CanteenChef *arr = (CanteenChef *)calloc(cap, sizeof(CanteenChef));
    if (!arr) { sqlite3_finalize(stmt); return NULL; }

    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        if (*outCount >= cap)
        {
            size_t newCap = cap * 2;
            CanteenChef *tmp = (CanteenChef *)realloc(arr, newCap * sizeof(CanteenChef));
            if (!tmp) { free(arr); sqlite3_finalize(stmt); *outCount = 0; return NULL; }
            memset(tmp + cap, 0, (newCap - cap) * sizeof(CanteenChef));
            arr = tmp;
            cap = newCap;
        }
        CanteenChef *c = &arr[*outCount];
        c->id = sqlite3_column_int(stmt, 0);
        snprintf(c->name, sizeof(c->name), "%s", colText(stmt, 1));
        c->stationId = sqlite3_column_int(stmt, 2);
        c->available = sqlite3_column_int(stmt, 3) ? 1 : 0;
        (*outCount)++;
    }
    sqlite3_finalize(stmt);
    return arr;
}

static CanteenMenuItem *loadMenu(sqlite3 *db, size_t *outCount)
{
    *outCount = 0;
    sqlite3_stmt *stmt = NULL;
    const char *sql =
        "SELECT id, name, category, price, available, station_id, "
        "individual_prep_min, batch_prep_min, max_batch_capacity, extra_qty_min, max_batch_hold_min "
        "FROM canteen_menu ORDER BY id;";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK)
        return NULL;

    size_t cap = 16;
    CanteenMenuItem *arr = (CanteenMenuItem *)calloc(cap, sizeof(CanteenMenuItem));
    if (!arr) { sqlite3_finalize(stmt); return NULL; }

    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        if (*outCount >= cap)
        {
            size_t newCap = cap * 2;
            CanteenMenuItem *tmp = (CanteenMenuItem *)realloc(arr, newCap * sizeof(CanteenMenuItem));
            if (!tmp) { free(arr); sqlite3_finalize(stmt); *outCount = 0; return NULL; }
            memset(tmp + cap, 0, (newCap - cap) * sizeof(CanteenMenuItem));
            arr = tmp;
            cap = newCap;
        }
        CanteenMenuItem *m = &arr[*outCount];
        m->id = sqlite3_column_int(stmt, 0);
        snprintf(m->name, sizeof(m->name), "%s", colText(stmt, 1));
        snprintf(m->category, sizeof(m->category), "%s", colText(stmt, 2));
        m->price = sqlite3_column_double(stmt, 3);
        m->available = sqlite3_column_int(stmt, 4) ? 1 : 0;
        m->stationId = sqlite3_column_int(stmt, 5);
        m->individualPrepMin = sqlite3_column_double(stmt, 6);
        m->batchPrepMin = sqlite3_column_double(stmt, 7);
        m->maxBatchCapacity = sqlite3_column_int(stmt, 8);
        m->extraQtyMin = sqlite3_column_double(stmt, 9);
        m->maxBatchHoldMin = sqlite3_column_double(stmt, 10);
        if (m->maxBatchCapacity < 1) m->maxBatchCapacity = 1;
        (*outCount)++;
    }
    sqlite3_finalize(stmt);
    return arr;
}

static CanteenOrder *loadOrders(sqlite3 *db, int onlyActive, size_t *outCount)
{
    *outCount = 0;
    sqlite3_stmt *stmt = NULL;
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

    if (sqlite3_prepare_v2(db, onlyActive ? sqlActive : sqlAll, -1, &stmt, NULL) != SQLITE_OK)
        return NULL;

    size_t cap = 16;
    CanteenOrder *arr = (CanteenOrder *)calloc(cap, sizeof(CanteenOrder));
    if (!arr) { sqlite3_finalize(stmt); return NULL; }

    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        if (*outCount >= cap)
        {
            size_t newCap = cap * 2;
            CanteenOrder *tmp = (CanteenOrder *)realloc(arr, newCap * sizeof(CanteenOrder));
            if (!tmp) { canteenFreeOrders(arr, *outCount); sqlite3_finalize(stmt); *outCount = 0; return NULL; }
            memset(tmp + cap, 0, (newCap - cap) * sizeof(CanteenOrder));
            arr = tmp;
            cap = newCap;
        }
        CanteenOrder *o = &arr[*outCount];
        o->id = sqlite3_column_int(stmt, 0);
        snprintf(o->token, sizeof(o->token), "%s", colText(stmt, 1));
        o->serviceSeq = sqlite3_column_int(stmt, 2);
        snprintf(o->status, sizeof(o->status), "%s", colText(stmt, 3));
        o->totalPrice = sqlite3_column_double(stmt, 4);
        o->placedAt = (long long)sqlite3_column_int64(stmt, 5);
        o->prepStartedAt = (long long)sqlite3_column_int64(stmt, 6);
        o->actualReadyAt = (long long)sqlite3_column_int64(stmt, 7);
        o->servedAt = (long long)sqlite3_column_int64(stmt, 8);
        o->predictedPrepMin = sqlite3_column_double(stmt, 9);
        o->predictedReadyAt = (long long)sqlite3_column_int64(stmt, 10);
        o->batchSavingsMin = sqlite3_column_double(stmt, 11);
        snprintf(o->blockedReason, sizeof(o->blockedReason), "%s", colText(stmt, 12));
        (*outCount)++;
    }
    sqlite3_finalize(stmt);

    /* Load items dynamically per order */
    const char *itemSql =
        "SELECT id, order_id, menu_item_id, item_name, category, unit_price, quantity, station_id "
        "FROM canteen_order_items WHERE order_id = ? ORDER BY id ASC;";
    if (sqlite3_prepare_v2(db, itemSql, -1, &stmt, NULL) == SQLITE_OK)
    {
        for (size_t i = 0; i < *outCount; i++)
        {
            sqlite3_reset(stmt);
            sqlite3_bind_int(stmt, 1, arr[i].id);
            while (sqlite3_step(stmt) == SQLITE_ROW)
            {
                CanteenOrderItem it;
                memset(&it, 0, sizeof(it));
                it.id = sqlite3_column_int(stmt, 0);
                it.orderId = sqlite3_column_int(stmt, 1);
                it.menuItemId = sqlite3_column_int(stmt, 2);
                snprintf(it.itemName, sizeof(it.itemName), "%s", colText(stmt, 3));
                snprintf(it.category, sizeof(it.category), "%s", colText(stmt, 4));
                it.unitPrice = sqlite3_column_double(stmt, 5);
                it.quantity = sqlite3_column_int(stmt, 6);
                it.stationId = sqlite3_column_int(stmt, 7);
                pushOrderItem(&arr[i], &it);
            }
        }
        sqlite3_finalize(stmt);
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

/* ---------- Deterministic Resource-Aware Scheduler ---------- */
static int recalculateLocked(sqlite3 *db)
{
    long long now = (long long)time(NULL);
    size_t nStations = 0, nChefs = 0, nMenu = 0, nOrders = 0;

    CanteenStation *stations = loadStations(db, &nStations);
    CanteenChef *chefs = loadChefs(db, &nChefs);
    CanteenMenuItem *menu = loadMenu(db, &nMenu);
    CanteenOrder *orders = loadOrders(db, 1, &nOrders); /* waiting + preparing */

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
                taskCap *= 2;
                CanteenTask *tmp = (CanteenTask *)realloc(tasks, taskCap * sizeof(CanteenTask));
                if (!tmp) break;
                tasks = tmp;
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
                    taskCap *= 2;
                    CanteenTask *tmp = (CanteenTask *)realloc(tasks, taskCap * sizeof(CanteenTask));
                    if (!tmp) break;
                    tasks = tmp;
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
                taskCap *= 2;
                CanteenTask *tmp = (CanteenTask *)realloc(tasks, taskCap * sizeof(CanteenTask));
                if (tmp) tasks = tmp;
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

    /* Persist predictions and task snapshot atomically */
    execSql(db, "BEGIN TRANSACTION;", "begin schedule");
    execSql(db, "DELETE FROM canteen_tasks;", "clear tasks");

    sqlite3_stmt *updOrder = NULL;
    const char *updSql =
        "UPDATE canteen_orders SET predicted_prep_min = ?, predicted_food_ready_at = ?, "
        "batch_savings_min = ?, blocked_reason = ? WHERE id = ?;";
    if (sqlite3_prepare_v2(db, updSql, -1, &updOrder, NULL) == SQLITE_OK)
    {
        for (size_t i = 0; i < nOrders; i++)
        {
            sqlite3_reset(updOrder);
            sqlite3_bind_double(updOrder, 1, orders[i].predictedPrepMin);
            sqlite3_bind_int64(updOrder, 2, (sqlite3_int64)orders[i].predictedReadyAt);
            sqlite3_bind_double(updOrder, 3, orders[i].batchSavingsMin);
            sqlite3_bind_text(updOrder, 4, orders[i].blockedReason, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(updOrder, 5, orders[i].id);
            sqlite3_step(updOrder);
        }
        sqlite3_finalize(updOrder);
    }

    sqlite3_stmt *insTask = NULL;
    const char *taskSql =
        "INSERT INTO canteen_tasks "
        "(station_id, chef_id, menu_item_id, item_name, tokens_csv, total_quantity, "
        "is_batch, naive_duration_min, planned_duration_min, batch_savings_min, start_at, end_at, task_status) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);";
    if (sqlite3_prepare_v2(db, taskSql, -1, &insTask, NULL) == SQLITE_OK)
    {
        for (size_t i = 0; i < taskCount; i++)
        {
            const CanteenTask *tk = &tasks[i];
            sqlite3_reset(insTask);
            sqlite3_bind_int(insTask, 1, tk->stationId);
            sqlite3_bind_int(insTask, 2, tk->chefId);
            sqlite3_bind_int(insTask, 3, tk->menuItemId);
            sqlite3_bind_text(insTask, 4, tk->itemName, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(insTask, 5, tk->tokensCsv, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(insTask, 6, tk->totalQuantity);
            sqlite3_bind_int(insTask, 7, tk->isBatch);
            sqlite3_bind_double(insTask, 8, tk->naiveDurationMin);
            sqlite3_bind_double(insTask, 9, tk->plannedDurationMin);
            sqlite3_bind_double(insTask, 10, tk->batchSavingsMin);
            sqlite3_bind_int64(insTask, 11, (sqlite3_int64)tk->startAt);
            sqlite3_bind_int64(insTask, 12, (sqlite3_int64)tk->endAt);
            sqlite3_bind_text(insTask, 13, tk->taskStatus, -1, SQLITE_TRANSIENT);
            sqlite3_step(insTask);
        }
        sqlite3_finalize(insTask);
    }

    execSql(db, "COMMIT;", "commit schedule");

    free(stations);
    free(chefs);
    free(menu);
    canteenFreeOrders(orders, nOrders);
    free(stationFreeAt);
    free(chefFreeAt);
    free(hadBlocked);
    free(tasks);
    return 1;
}

int canteenRecalculateSchedule(void)
{
    lockCanteen();
    sqlite3 *db = NULL;
    int ok = 0;
    if (openDb(&db))
    {
        ok = recalculateLocked(db);
        sqlite3_close(db);
    }
    unlockCanteen();
    return ok;
}

/* ---------- Public Menu JSON ---------- */
char *canteenBuildMenuJson(int includeUnavailableParams)
{
    lockCanteen();
    sqlite3 *db = NULL;
    if (!openDb(&db)) { unlockCanteen(); return NULL; }

    size_t nStations = 0, nMenu = 0;
    CanteenStation *stations = loadStations(db, &nStations);
    CanteenMenuItem *menu = loadMenu(db, &nMenu);
    sqlite3_close(db);
    unlockCanteen();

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
    sqlite3 *db = NULL;
    if (!openDb(&db))
    {
        unlockCanteen();
        snprintf(outError, outErrorSize, "Database unavailable.");
        return 500;
    }

    size_t nMenu = 0;
    CanteenMenuItem *menu = loadMenu(db, &nMenu);

    /* Validate every requested menuItemId & quantity against DB catalogue */
    double totalPrice = 0.0;
    for (size_t i = 0; i < reqCount; i++)
    {
        if (reqItems[i].quantity < 1 || reqItems[i].quantity > 50)
        {
            free(menu); sqlite3_close(db); unlockCanteen();
            snprintf(outError, outErrorSize, "Quantity must be between 1 and 50.");
            return 400;
        }
        int mIdx = findMenuIdx(menu, nMenu, reqItems[i].menuItemId);
        if (mIdx < 0)
        {
            free(menu); sqlite3_close(db); unlockCanteen();
            snprintf(outError, outErrorSize, "Unknown menu item selected.");
            return 400;
        }
        if (!menu[mIdx].available)
        {
            snprintf(outError, outErrorSize, "%s is temporarily unavailable.", menu[mIdx].name);
            free(menu); sqlite3_close(db); unlockCanteen();
            return 409;
        }
        totalPrice += menu[mIdx].price * (double)reqItems[i].quantity;
    }

    /* Generate the real CNxxx token via the existing queue engine */
    Student created;
    int ahead = 0, waitDummy = 0;
    int qRc = createServiceTokenWithOwner("canteen", ownerUserId, &created, &ahead, &waitDummy, NULL);
    if (qRc == QUEUE_PAUSED)
    {
        free(menu); sqlite3_close(db); unlockCanteen();
        snprintf(outError, outErrorSize, "Campus Canteen queue is currently paused.");
        return 503;
    }
    if (qRc != QUEUE_OK)
    {
        free(menu); sqlite3_close(db); unlockCanteen();
        snprintf(outError, outErrorSize, "Could not generate canteen token.");
        return 500;
    }

    long long now = (long long)time(NULL);
    sqlite3_stmt *stmt = NULL;
    int orderId = 0;

    execSql(db, "BEGIN TRANSACTION;", "begin place order");

    const char *insOrderSql =
        "INSERT INTO canteen_orders (token, service_seq, status, total_price, placed_at) "
        "VALUES (?, ?, 'waiting', ?, ?);";
    if (sqlite3_prepare_v2(db, insOrderSql, -1, &stmt, NULL) == SQLITE_OK)
    {
        sqlite3_bind_text(stmt, 1, created.token, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 2, created.serviceSeq);
        sqlite3_bind_double(stmt, 3, totalPrice);
        sqlite3_bind_int64(stmt, 4, (sqlite3_int64)now);
        if (sqlite3_step(stmt) == SQLITE_DONE)
            orderId = (int)sqlite3_last_insert_rowid(db);
        sqlite3_finalize(stmt);
    }

    if (orderId > 0)
    {
        const char *insItemSql =
            "INSERT INTO canteen_order_items (order_id, menu_item_id, item_name, category, unit_price, quantity, station_id) "
            "VALUES (?, ?, ?, ?, ?, ?, ?);";
        if (sqlite3_prepare_v2(db, insItemSql, -1, &stmt, NULL) == SQLITE_OK)
        {
            for (size_t i = 0; i < reqCount; i++)
            {
                int mIdx = findMenuIdx(menu, nMenu, reqItems[i].menuItemId);
                if (mIdx < 0) continue;
                sqlite3_reset(stmt);
                sqlite3_bind_int(stmt, 1, orderId);
                sqlite3_bind_int(stmt, 2, menu[mIdx].id);
                sqlite3_bind_text(stmt, 3, menu[mIdx].name, -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(stmt, 4, menu[mIdx].category, -1, SQLITE_TRANSIENT);
                sqlite3_bind_double(stmt, 5, menu[mIdx].price);
                sqlite3_bind_int(stmt, 6, reqItems[i].quantity);
                sqlite3_bind_int(stmt, 7, menu[mIdx].stationId);
                sqlite3_step(stmt);
            }
            sqlite3_finalize(stmt);
        }

        const char *histSql =
            "INSERT INTO canteen_status_history (order_id, token, from_status, to_status, changed_by, changed_at) "
            "VALUES (?, ?, '', 'waiting', 'student_guest', ?);";
        if (sqlite3_prepare_v2(db, histSql, -1, &stmt, NULL) == SQLITE_OK)
        {
            sqlite3_bind_int(stmt, 1, orderId);
            sqlite3_bind_text(stmt, 2, created.token, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(stmt, 3, (sqlite3_int64)now);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }
    }

    execSql(db, "COMMIT;", "commit place order");

    recalculateLocked(db);

    free(menu);
    sqlite3_close(db);
    unlockCanteen();

    snprintf(outToken, outTokenSize, "%s", created.token);
    return 200;
}

/* ---------- Student Order Status JSON (READ-ONLY: zero countdown drift!) ---------- */
char *canteenBuildOrderStatusJson(const char *token, const char *verifyCode)
{
    lockCanteen();
    sqlite3 *db = NULL;
    if (!openDb(&db)) { unlockCanteen(); return NULL; }

    size_t nOrders = 0;
    CanteenOrder *orders = loadOrders(db, 0, &nOrders);
    sqlite3_close(db);
    unlockCanteen();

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
    sqlite3 *db = NULL;
    if (!openDb(&db))
    {
        unlockCanteen();
        if (outError) snprintf(outError, outErrorSize, "Database unavailable.");
        return 500;
    }

    size_t nOrders = 0;
    CanteenOrder *orders = loadOrders(db, 0, &nOrders);
    int idx = -1;
    for (size_t i = 0; i < nOrders; i++)
    {
        if (strcmp(orders[i].token, token) == 0) { idx = (int)i; break; }
    }

    if (idx < 0)
    {
        canteenFreeOrders(orders, nOrders);
        sqlite3_close(db);
        unlockCanteen();
        return 404;
    }

    CanteenOrder *o = &orders[idx];
    if (strcmp(o->status, "served") == 0 || strcmp(o->status, "cancelled") == 0)
    {
        if (outError) snprintf(outError, outErrorSize, "Order is already %s.", o->status);
        canteenFreeOrders(orders, nOrders);
        sqlite3_close(db);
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

    /* Update core queue engine status in lockstep */
    if (strcmp(newStatus, "served") == 0)
        serveServiceToken("canteen", o->serviceSeq, 1, NULL);
    else if (strcmp(newStatus, "cancelled") == 0)
        cancelServiceToken("canteen", o->serviceSeq, NULL);
    else if (strcmp(newStatus, "skipped") == 0)
        skipServiceToken("canteen", o->serviceSeq, NULL);

    sqlite3_stmt *stmt = NULL;
    const char *updSql =
        "UPDATE canteen_orders SET status = ?, prep_started_at = ?, actual_ready_at = ?, served_at = ? "
        "WHERE id = ?;";
    if (sqlite3_prepare_v2(db, updSql, -1, &stmt, NULL) == SQLITE_OK)
    {
        sqlite3_bind_text(stmt, 1, newStatus, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 2, (sqlite3_int64)prepStart);
        sqlite3_bind_int64(stmt, 3, (sqlite3_int64)readyAt);
        sqlite3_bind_int64(stmt, 4, (sqlite3_int64)servedAt);
        sqlite3_bind_int(stmt, 5, o->id);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    const char *histSql =
        "INSERT INTO canteen_status_history (order_id, token, from_status, to_status, changed_by, changed_at) "
        "VALUES (?, ?, ?, ?, ?, ?);";
    if (sqlite3_prepare_v2(db, histSql, -1, &stmt, NULL) == SQLITE_OK)
    {
        sqlite3_bind_int(stmt, 1, o->id);
        sqlite3_bind_text(stmt, 2, o->token, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, o->status, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, newStatus, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 5, actor ? actor : "staff", -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 6, (sqlite3_int64)now);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    /* Record predicted vs. actual prep time when food preparation completes */
    if ((strcmp(newStatus, "ready") == 0 || strcmp(newStatus, "served") == 0) &&
        prepStart > 0 && o->actualReadyAt == 0 && o->itemCount > 0)
    {
        double actualMin = (double)(readyAt - prepStart) / 60.0;
        if (actualMin < 0.0) actualMin = 0.0;
        double predMin = o->predictedPrepMin > 0.0 ? o->predictedPrepMin : 1.0;
        double errMin = actualMin - predMin;
        int isBatch = o->batchSavingsMin > 0.05 ? 1 : 0;

        const char *pSql =
            "INSERT INTO canteen_prep_history "
            "(order_id, token, menu_item_id, item_name, station_id, quantity, is_batch, predicted_prep_min, actual_prep_min, error_min, recorded_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);";
        if (sqlite3_prepare_v2(db, pSql, -1, &stmt, NULL) == SQLITE_OK)
        {
            sqlite3_bind_int(stmt, 1, o->id);
            sqlite3_bind_text(stmt, 2, o->token, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(stmt, 3, o->items[0].menuItemId);
            sqlite3_bind_text(stmt, 4, o->items[0].itemName, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(stmt, 5, o->items[0].stationId);
            sqlite3_bind_int(stmt, 6, o->items[0].quantity);
            sqlite3_bind_int(stmt, 7, isBatch);
            sqlite3_bind_double(stmt, 8, predMin);
            sqlite3_bind_double(stmt, 9, actualMin);
            sqlite3_bind_double(stmt, 10, errMin);
            sqlite3_bind_int64(stmt, 11, (sqlite3_int64)now);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }
    }

    recalculateLocked(db);

    canteenFreeOrders(orders, nOrders);
    sqlite3_close(db);
    unlockCanteen();
    return 200;
}

/* ---------- Live Orders Snapshot JSON (READ-ONLY: zero countdown drift!) ---------- */
char *canteenBuildDashboardJson(void)
{
    lockCanteen();
    sqlite3 *db = NULL;
    if (!openDb(&db)) { unlockCanteen(); return NULL; }

    long long now = (long long)time(NULL);
    size_t nStations = 0, nChefs = 0, nMenu = 0, nOrders = 0;
    CanteenStation *stations = loadStations(db, &nStations);
    CanteenChef *chefs = loadChefs(db, &nChefs);
    CanteenMenuItem *menu = loadMenu(db, &nMenu);
    CanteenOrder *orders = loadOrders(db, 0, &nOrders);

    /* Load scheduled tasks (for backend intelligence visibility / tests) */
    size_t nTasks = 0, capTasks = 16;
    CanteenTask *tasks = (CanteenTask *)calloc(capTasks, sizeof(CanteenTask));
    sqlite3_stmt *stmt = NULL;
    if (tasks && sqlite3_prepare_v2(
            db,
            "SELECT id, station_id, chef_id, menu_item_id, item_name, tokens_csv, "
            "total_quantity, is_batch, naive_duration_min, planned_duration_min, "
            "batch_savings_min, start_at, end_at, task_status "
            "FROM canteen_tasks ORDER BY id ASC;",
            -1, &stmt, NULL) == SQLITE_OK)
    {
        while (sqlite3_step(stmt) == SQLITE_ROW)
        {
            if (nTasks >= capTasks)
            {
                capTasks *= 2;
                CanteenTask *tmp = (CanteenTask *)realloc(tasks, capTasks * sizeof(CanteenTask));
                if (!tmp) break;
                tasks = tmp;
            }
            CanteenTask *t = &tasks[nTasks++];
            t->id = sqlite3_column_int(stmt, 0);
            t->stationId = sqlite3_column_int(stmt, 1);
            t->chefId = sqlite3_column_int(stmt, 2);
            t->menuItemId = sqlite3_column_int(stmt, 3);
            snprintf(t->itemName, sizeof(t->itemName), "%s", colText(stmt, 4));
            snprintf(t->tokensCsv, sizeof(t->tokensCsv), "%s", colText(stmt, 5));
            t->totalQuantity = sqlite3_column_int(stmt, 6);
            t->isBatch = sqlite3_column_int(stmt, 7);
            t->naiveDurationMin = sqlite3_column_double(stmt, 8);
            t->plannedDurationMin = sqlite3_column_double(stmt, 9);
            t->batchSavingsMin = sqlite3_column_double(stmt, 10);
            t->startAt = (long long)sqlite3_column_int64(stmt, 11);
            t->endAt = (long long)sqlite3_column_int64(stmt, 12);
            snprintf(t->taskStatus, sizeof(t->taskStatus), "%s", colText(stmt, 13));
        }
        sqlite3_finalize(stmt);
    }

    sqlite3_close(db);
    unlockCanteen();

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

/* ---------- Backend Prediction Accuracy & Efficiency Metrics (real SQLite data only) ---------- */
char *canteenBuildMetricsJson(void)
{
    lockCanteen();
    sqlite3 *db = NULL;
    if (!openDb(&db)) { unlockCanteen(); return NULL; }

    size_t nStations = 0, nOrders = 0;
    CanteenStation *stations = loadStations(db, &nStations);
    CanteenOrder *orders = loadOrders(db, 0, &nOrders);

    int predSamples = 0, within2Min = 0;
    double absErrSum = 0.0, signedErrSum = 0.0, actualPrepSum = 0.0;
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, "SELECT predicted_prep_min, actual_prep_min, error_min FROM canteen_prep_history;", -1, &stmt, NULL) == SQLITE_OK)
    {
        while (sqlite3_step(stmt) == SQLITE_ROW)
        {
            double act = sqlite3_column_double(stmt, 1);
            double signedErr = sqlite3_column_double(stmt, 2);
            double err = fabs(signedErr);
            actualPrepSum += act;
            absErrSum += err;
            signedErrSum += signedErr;
            if (err <= 2.0) within2Min++;
            predSamples++;
        }
        sqlite3_finalize(stmt);
    }

    int batchTasks = 0, batchQtySum = 0;
    double naiveSum = 0.0, savedSum = 0.0;
    int busyStations = 0;
    if (sqlite3_prepare_v2(db, "SELECT station_id, total_quantity, is_batch, naive_duration_min, batch_savings_min, task_status FROM canteen_tasks;", -1, &stmt, NULL) == SQLITE_OK)
    {
        int seenActive[32] = {0};
        while (sqlite3_step(stmt) == SQLITE_ROW)
        {
            int sid = sqlite3_column_int(stmt, 0);
            int tq = sqlite3_column_int(stmt, 1);
            int isB = sqlite3_column_int(stmt, 2);
            double nv = sqlite3_column_double(stmt, 3);
            double sv = sqlite3_column_double(stmt, 4);
            const char *st = colText(stmt, 5);
            if (isB) { batchTasks++; batchQtySum += tq; }
            naiveSum += nv;
            savedSum += sv;
            if (strcmp(st, "active") == 0 && sid > 0 && sid < 32 && !seenActive[sid])
            {
                seenActive[sid] = 1;
                busyStations++;
            }
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    unlockCanteen();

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
    lockCanteen();
    sqlite3 *db = NULL;
    if (!openDb(&db)) { unlockCanteen(); return 500; }

    sqlite3_stmt *stmt = NULL;
    int changed = 0;
    if (sqlite3_prepare_v2(db, "UPDATE canteen_stations SET available = ? WHERE id = ?;", -1, &stmt, NULL) == SQLITE_OK)
    {
        sqlite3_bind_int(stmt, 1, available ? 1 : 0);
        sqlite3_bind_int(stmt, 2, stationId);
        if (sqlite3_step(stmt) == SQLITE_DONE) changed = sqlite3_changes(db);
        sqlite3_finalize(stmt);
    }

    if (changed == 1) recalculateLocked(db);
    sqlite3_close(db);
    unlockCanteen();

    if (changed != 1 && outError)
        snprintf(outError, outErrorSize, "Station not found.");
    return changed == 1 ? 200 : 404;
}

int canteenUpdateChef(int chefId, int available, int stationId,
                      char *outError, size_t outErrorSize)
{
    lockCanteen();
    sqlite3 *db = NULL;
    if (!openDb(&db)) { unlockCanteen(); return 500; }

    sqlite3_stmt *stmt = NULL;
    int changed = 0;
    if (stationId >= 0)
    {
        if (sqlite3_prepare_v2(db, "UPDATE canteen_chefs SET available = ?, station_id = ? WHERE id = ?;", -1, &stmt, NULL) == SQLITE_OK)
        {
            sqlite3_bind_int(stmt, 1, available ? 1 : 0);
            sqlite3_bind_int(stmt, 2, stationId);
            sqlite3_bind_int(stmt, 3, chefId);
            if (sqlite3_step(stmt) == SQLITE_DONE) changed = sqlite3_changes(db);
            sqlite3_finalize(stmt);
        }
    }
    else
    {
        if (sqlite3_prepare_v2(db, "UPDATE canteen_chefs SET available = ? WHERE id = ?;", -1, &stmt, NULL) == SQLITE_OK)
        {
            sqlite3_bind_int(stmt, 1, available ? 1 : 0);
            sqlite3_bind_int(stmt, 2, chefId);
            if (sqlite3_step(stmt) == SQLITE_DONE) changed = sqlite3_changes(db);
            sqlite3_finalize(stmt);
        }
    }

    if (changed == 1) recalculateLocked(db);
    sqlite3_close(db);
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
    sqlite3 *db = NULL;
    if (!openDb(&db)) { unlockCanteen(); return 500; }

    size_t nMenu = 0;
    CanteenMenuItem *menu = loadMenu(db, &nMenu);
    int idx = findMenuIdx(menu, nMenu, u->id);
    if (idx < 0)
    {
        free(menu); sqlite3_close(db); unlockCanteen();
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

    sqlite3_stmt *stmt = NULL;
    int ok = 0;
    const char *sql =
        "UPDATE canteen_menu SET available = ?, price = ?, individual_prep_min = ?, "
        "batch_prep_min = ?, max_batch_capacity = ?, extra_qty_min = ?, max_batch_hold_min = ? "
        "WHERE id = ?;";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK)
    {
        sqlite3_bind_int(stmt, 1, cur.available);
        sqlite3_bind_double(stmt, 2, cur.price);
        sqlite3_bind_double(stmt, 3, cur.individualPrepMin);
        sqlite3_bind_double(stmt, 4, cur.batchPrepMin);
        sqlite3_bind_int(stmt, 5, cur.maxBatchCapacity);
        sqlite3_bind_double(stmt, 6, cur.extraQtyMin);
        sqlite3_bind_double(stmt, 7, cur.maxBatchHoldMin);
        sqlite3_bind_int(stmt, 8, cur.id);
        ok = sqlite3_step(stmt) == SQLITE_DONE;
        sqlite3_finalize(stmt);
    }

    if (ok) recalculateLocked(db);
    sqlite3_close(db);
    unlockCanteen();
    return ok ? 200 : 500;
}
