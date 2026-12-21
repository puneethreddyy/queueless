#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sqlite3.h>
#include "database.h"
#include "crypto.h"

#define DEFAULT_DATABASE_PATH "database/queueless.db"
#define SQLITE_BUSY_TIMEOUT_MS 3000

const char *getDatabasePath(void)
{
    const char *envPath = getenv("QUEUELESS_DB_PATH");
    if (envPath != NULL && envPath[0] != '\0')
        return envPath;

    return DEFAULT_DATABASE_PATH;
}

static int openDatabase(sqlite3 **db)
{
    const char *path = getDatabasePath();

    *db = NULL;

    if (sqlite3_open(path, db) != SQLITE_OK)
    {
        printf("Database error (%s): %s\n", path,
               *db ? sqlite3_errmsg(*db) : "out of memory");
        if (*db != NULL)
        {
            sqlite3_close(*db);
            *db = NULL;
        }
        return 0;
    }

    sqlite3_busy_timeout(*db, SQLITE_BUSY_TIMEOUT_MS);
    sqlite3_exec(*db, "PRAGMA journal_mode = WAL;", NULL, NULL, NULL);
    sqlite3_exec(*db, "PRAGMA synchronous = NORMAL;", NULL, NULL, NULL);
    return 1;
}

int isDatabaseHealthy(void)
{
    sqlite3 *db = NULL;
    if (!openDatabase(&db))
        return 0;

    sqlite3_stmt *stmt = NULL;
    int ok = 0;
    if (sqlite3_prepare_v2(db, "SELECT 1;", -1, &stmt, NULL) == SQLITE_OK)
    {
        if (sqlite3_step(stmt) == SQLITE_ROW)
            ok = 1;
        sqlite3_finalize(stmt);
    }

    sqlite3_close(db);
    return ok;
}

static int tableHasColumn(sqlite3 *db, const char *tableName,
                          const char *columnName)
{
    char sql[128];
    snprintf(sql, sizeof(sql), "PRAGMA table_info(%s);", tableName);

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK)
        return 0;

    int found = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        const unsigned char *col = sqlite3_column_text(stmt, 1);
        if (col != NULL && strcmp((const char *)col, columnName) == 0)
        {
            found = 1;
            break;
        }
    }

    sqlite3_finalize(stmt);
    return found;
}

static int addColumnIfMissing(sqlite3 *db, const char *tableName,
                              const char *columnName, const char *definition)
{
    if (tableHasColumn(db, tableName, columnName))
        return 1;

    char sql[256];
    char *errMsg = NULL;
    snprintf(sql, sizeof(sql), "ALTER TABLE %s ADD COLUMN %s %s;",
             tableName, columnName, definition);

    if (sqlite3_exec(db, sql, NULL, NULL, &errMsg) != SQLITE_OK)
    {
        printf("Migration error (%s.%s): %s\n", tableName, columnName,
               errMsg ? errMsg : "unknown");
        sqlite3_free(errMsg);
        return 0;
    }

    return 1;
}

static int seedDefaultServices(sqlite3 *db)
{
    static const ServiceInfo defaults[] = {
        { "general", "QL", "General Campus Queue",
          "Unified queue for legacy QL tokens and quick requests.", 3, 1, 0 },
        { "canteen", "CN", "Campus Canteen",
          "Order pickup and food counter queue.", 2, 2, 0 },
        { "xerox", "XR", "Xerox & Printing Shop",
          "Document printing, binding, and photocopy desk.", 4, 1, 0 },
        { "admin", "AD", "Admin Office",
          "Certificates, ID cards, and student inquiries.", 5, 1, 0 },
        { "library", "LB", "Library Desk",
          "Book issue, return, and clearance counter.", 2, 1, 0 }
    };

    const char *sql =
        "INSERT OR IGNORE INTO services "
        "(code, prefix, name, description, base_avg_minutes, active_counters, paused) "
        "VALUES (?, ?, ?, ?, ?, ?, ?);";

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK)
    {
        printf("Prepare error (seed services): %s\n", sqlite3_errmsg(db));
        return 0;
    }

    size_t count = sizeof(defaults) / sizeof(defaults[0]);
    for (size_t i = 0; i < count; i++)
    {
        sqlite3_reset(stmt);
        sqlite3_bind_text(stmt, 1, defaults[i].code, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, defaults[i].prefix, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 3, defaults[i].name, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 4, defaults[i].description, -1, SQLITE_STATIC);
        sqlite3_bind_int(stmt, 5, defaults[i].baseAvgMinutes);
        sqlite3_bind_int(stmt, 6, defaults[i].activeCounters);
        sqlite3_bind_int(stmt, 7, defaults[i].paused);

        if (sqlite3_step(stmt) != SQLITE_DONE)
        {
            printf("Step error (seed service %s): %s\n",
                   defaults[i].code, sqlite3_errmsg(db));
            sqlite3_finalize(stmt);
            return 0;
        }
    }

    sqlite3_finalize(stmt);

    /* Migrate legacy queue_settings paused flag into general service once */
    const char *syncSql =
        "UPDATE services SET paused = 1 "
        "WHERE code = 'general' AND EXISTS ("
        "SELECT 1 FROM queue_settings WHERE key = 'paused' AND value = '1');";
    sqlite3_exec(db, syncSql, NULL, NULL, NULL);

    return 1;
}

int initDatabase(void)
{
    sqlite3 *db = NULL;
    char *errorMessage = NULL;

    if (!openDatabase(&db))
        return 0;

    const char *studentsSql =
        "CREATE TABLE IF NOT EXISTS students ("
        "number INTEGER PRIMARY KEY,"
        "token TEXT NOT NULL,"
        "active INTEGER NOT NULL);";

    if (sqlite3_exec(db, studentsSql, NULL, NULL, &errorMessage) != SQLITE_OK)
    {
        printf("SQL error (students): %s\n",
               errorMessage ? errorMessage : "unknown");
        sqlite3_free(errorMessage);
        sqlite3_close(db);
        return 0;
    }

    const char *settingsSql =
        "CREATE TABLE IF NOT EXISTS queue_settings ("
        "key TEXT PRIMARY KEY,"
        "value TEXT NOT NULL);";

    if (sqlite3_exec(db, settingsSql, NULL, NULL, &errorMessage) != SQLITE_OK)
    {
        printf("SQL error (queue_settings): %s\n",
               errorMessage ? errorMessage : "unknown");
        sqlite3_free(errorMessage);
        sqlite3_close(db);
        return 0;
    }

    const char *servicesSql =
        "CREATE TABLE IF NOT EXISTS services ("
        "code TEXT PRIMARY KEY,"
        "prefix TEXT NOT NULL UNIQUE,"
        "name TEXT NOT NULL,"
        "description TEXT NOT NULL,"
        "base_avg_minutes INTEGER NOT NULL DEFAULT 3,"
        "active_counters INTEGER NOT NULL DEFAULT 1,"
        "paused INTEGER NOT NULL DEFAULT 0);";

    if (sqlite3_exec(db, servicesSql, NULL, NULL, &errorMessage) != SQLITE_OK)
    {
        printf("SQL error (services): %s\n",
               errorMessage ? errorMessage : "unknown");
        sqlite3_free(errorMessage);
        sqlite3_close(db);
        return 0;
    }

    const char *usersSql =
        "CREATE TABLE IF NOT EXISTS users ("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "name TEXT NOT NULL,"
        "email TEXT NOT NULL UNIQUE,"
        "password_hash TEXT NOT NULL,"
        "role TEXT NOT NULL DEFAULT 'student',"
        "created_at INTEGER NOT NULL);";

    if (sqlite3_exec(db, usersSql, NULL, NULL, &errorMessage) != SQLITE_OK)
    {
        printf("SQL error (users): %s\n",
               errorMessage ? errorMessage : "unknown");
        sqlite3_free(errorMessage);
        sqlite3_close(db);
        return 0;
    }

    const char *sessionsSql =
        "CREATE TABLE IF NOT EXISTS sessions ("
        "token_hash TEXT PRIMARY KEY,"
        "user_id INTEGER NOT NULL,"
        "created_at INTEGER NOT NULL,"
        "expires_at INTEGER NOT NULL,"
        "FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE);";

    if (sqlite3_exec(db, sessionsSql, NULL, NULL, &errorMessage) != SQLITE_OK)
    {
        printf("SQL error (sessions): %s\n",
               errorMessage ? errorMessage : "unknown");
        sqlite3_free(errorMessage);
        sqlite3_close(db);
        return 0;
    }

    const char *auditSql =
        "CREATE TABLE IF NOT EXISTS audit_logs ("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "created_at INTEGER NOT NULL,"
        "actor TEXT NOT NULL,"
        "action TEXT NOT NULL,"
        "service_code TEXT NOT NULL DEFAULT '',"
        "token TEXT NOT NULL DEFAULT '',"
        "details TEXT NOT NULL DEFAULT '');";

    if (sqlite3_exec(db, auditSql, NULL, NULL, &errorMessage) != SQLITE_OK)
    {
        printf("SQL error (audit_logs): %s\n",
               errorMessage ? errorMessage : "unknown");
        sqlite3_free(errorMessage);
        sqlite3_close(db);
        return 0;
    }

    /* Non-destructive column migrations (preserves all existing QL rows) */
    if (!addColumnIfMissing(db, "students", "service_code",
                            "TEXT NOT NULL DEFAULT 'general'") ||
        !addColumnIfMissing(db, "students", "service_seq",
                            "INTEGER NOT NULL DEFAULT 0") ||
        !addColumnIfMissing(db, "students", "joined_at",
                            "INTEGER NOT NULL DEFAULT 0") ||
        !addColumnIfMissing(db, "students", "served_at",
                            "INTEGER NOT NULL DEFAULT 0") ||
        !addColumnIfMissing(db, "students", "counter_id",
                            "INTEGER NOT NULL DEFAULT 0") ||
        !addColumnIfMissing(db, "students", "owner_user_id",
                            "INTEGER NOT NULL DEFAULT 0"))
    {
        sqlite3_close(db);
        return 0;
    }

    /* Backfill service_seq = number for legacy rows created before Phase 5 */
    if (sqlite3_exec(db,
                     "UPDATE students SET service_seq = number "
                     "WHERE service_seq = 0;",
                     NULL, NULL, &errorMessage) != SQLITE_OK)
    {
        printf("Backfill error (service_seq): %s\n",
               errorMessage ? errorMessage : "unknown");
        sqlite3_free(errorMessage);
        sqlite3_close(db);
        return 0;
    }

    if (!seedDefaultServices(db))
    {
        sqlite3_close(db);
        return 0;
    }

    sqlite3_close(db);
    printf("Database connected successfully! (%s)\n", getDatabasePath());
    return 1;
}

int saveStudentToDatabase(Student student)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *statement = NULL;

    if (!openDatabase(&db))
        return 0;

    const char *sql =
        "INSERT INTO students "
        "(number, token, active, service_code, service_seq, joined_at, served_at, counter_id, owner_user_id) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?);";

    if (sqlite3_prepare_v2(db, sql, -1, &statement, NULL) != SQLITE_OK)
    {
        printf("Prepare error (insert): %s\n", sqlite3_errmsg(db));
        sqlite3_close(db);
        return 0;
    }

    sqlite3_bind_int(statement, 1, student.number);
    sqlite3_bind_text(statement, 2, student.token, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(statement, 3, student.active);
    sqlite3_bind_text(statement, 4, student.serviceCode, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(statement, 5, student.serviceSeq);
    sqlite3_bind_int64(statement, 6, (sqlite3_int64)student.joinedAt);
    sqlite3_bind_int64(statement, 7, (sqlite3_int64)student.servedAt);
    sqlite3_bind_int(statement, 8, student.counterId);
    sqlite3_bind_int(statement, 9, student.ownerUserId);

    int stepResult = sqlite3_step(statement);
    if (stepResult != SQLITE_DONE)
    {
        printf("Step error (insert): %s\n", sqlite3_errmsg(db));
    }

    sqlite3_finalize(statement);
    sqlite3_close(db);
    return stepResult == SQLITE_DONE;
}

int updateStudentInDatabase(int number, int active,
                            long long servedAt, int counterId)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *statement = NULL;

    if (!openDatabase(&db))
        return 0;

    const char *sql =
        "UPDATE students SET active = ?, served_at = ?, counter_id = ? "
        "WHERE number = ?;";

    if (sqlite3_prepare_v2(db, sql, -1, &statement, NULL) != SQLITE_OK)
    {
        printf("Prepare error (update): %s\n", sqlite3_errmsg(db));
        sqlite3_close(db);
        return 0;
    }

    sqlite3_bind_int(statement, 1, active);
    sqlite3_bind_int64(statement, 2, (sqlite3_int64)servedAt);
    sqlite3_bind_int(statement, 3, counterId);
    sqlite3_bind_int(statement, 4, number);

    int stepResult = sqlite3_step(statement);
    int rowsChanged = 0;

    if (stepResult != SQLITE_DONE)
    {
        printf("Step error (update): %s\n", sqlite3_errmsg(db));
    }
    else
    {
        rowsChanged = sqlite3_changes(db);
    }

    sqlite3_finalize(statement);
    sqlite3_close(db);
    return stepResult == SQLITE_DONE && rowsChanged == 1;
}

int loadStudentsFromDatabase(Student students[], int maxStudents,
                             int *totalStudents, int *nextGlobalNumber)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *statement = NULL;

    if (students == NULL || totalStudents == NULL || nextGlobalNumber == NULL ||
        maxStudents <= 0)
    {
        return 0;
    }

    *totalStudents = 0;
    *nextGlobalNumber = 1;

    if (!openDatabase(&db))
        return 0;

    const char *sql =
        "SELECT number, token, active, service_code, service_seq, "
        "joined_at, served_at, counter_id, owner_user_id FROM students ORDER BY number;";

    if (sqlite3_prepare_v2(db, sql, -1, &statement, NULL) != SQLITE_OK)
    {
        printf("Prepare error (select students): %s\n", sqlite3_errmsg(db));
        sqlite3_close(db);
        return 0;
    }

    int largestNumber = 0;
    int truncated = 0;
    int rc;

    while ((rc = sqlite3_step(statement)) == SQLITE_ROW)
    {
        int rowNumber = sqlite3_column_int(statement, 0);

        if (rowNumber > largestNumber)
            largestNumber = rowNumber;

        if (*totalStudents >= maxStudents)
        {
            truncated = 1;
            continue;
        }

        Student *student = &students[*totalStudents];

        student->number = rowNumber;

        const unsigned char *token = sqlite3_column_text(statement, 1);
        snprintf(student->token, sizeof(student->token), "%s",
                 token ? (const char *)token : "");

        student->active = sqlite3_column_int(statement, 2);

        const unsigned char *svc = sqlite3_column_text(statement, 3);
        snprintf(student->serviceCode, sizeof(student->serviceCode), "%s",
                 svc && svc[0] != '\0' ? (const char *)svc : "general");

        int seq = sqlite3_column_int(statement, 4);
        student->serviceSeq = seq > 0 ? seq : rowNumber;

        student->joinedAt = (long long)sqlite3_column_int64(statement, 5);
        student->servedAt = (long long)sqlite3_column_int64(statement, 6);
        student->counterId = sqlite3_column_int(statement, 7);
        student->ownerUserId = sqlite3_column_int(statement, 8);

        (*totalStudents)++;
    }

    if (rc != SQLITE_DONE)
    {
        printf("Step error (select students): %s\n", sqlite3_errmsg(db));
        sqlite3_finalize(statement);
        sqlite3_close(db);
        return 0;
    }

    if (truncated)
    {
        printf("Warning: Database has more than %d records; only the first %d were loaded.\n",
               maxStudents, maxStudents);
    }

    *nextGlobalNumber = largestNumber + 1;

    sqlite3_finalize(statement);
    sqlite3_close(db);
    return 1;
}

int loadServicesFromDatabase(ServiceInfo services[], int maxServices,
                             int *totalServices)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *statement = NULL;

    if (services == NULL || totalServices == NULL || maxServices <= 0)
        return 0;

    *totalServices = 0;

    if (!openDatabase(&db))
        return 0;

    const char *sql =
        "SELECT code, prefix, name, description, base_avg_minutes, "
        "active_counters, paused FROM services "
        "ORDER BY CASE code "
        "WHEN 'general' THEN 1 "
        "WHEN 'canteen' THEN 2 "
        "WHEN 'xerox' THEN 3 "
        "WHEN 'admin' THEN 4 "
        "WHEN 'library' THEN 5 "
        "ELSE 99 END, code;";

    if (sqlite3_prepare_v2(db, sql, -1, &statement, NULL) != SQLITE_OK)
    {
        printf("Prepare error (select services): %s\n", sqlite3_errmsg(db));
        sqlite3_close(db);
        return 0;
    }

    int rc;
    while ((rc = sqlite3_step(statement)) == SQLITE_ROW &&
           *totalServices < maxServices)
    {
        ServiceInfo *s = &services[*totalServices];

        const unsigned char *code = sqlite3_column_text(statement, 0);
        const unsigned char *prefix = sqlite3_column_text(statement, 1);
        const unsigned char *name = sqlite3_column_text(statement, 2);
        const unsigned char *desc = sqlite3_column_text(statement, 3);

        snprintf(s->code, sizeof(s->code), "%s", code ? (const char *)code : "");
        snprintf(s->prefix, sizeof(s->prefix), "%s", prefix ? (const char *)prefix : "");
        snprintf(s->name, sizeof(s->name), "%s", name ? (const char *)name : "");
        snprintf(s->description, sizeof(s->description), "%s", desc ? (const char *)desc : "");
        s->baseAvgMinutes = sqlite3_column_int(statement, 4);
        s->activeCounters = sqlite3_column_int(statement, 5);
        s->paused = sqlite3_column_int(statement, 6) ? 1 : 0;

        if (s->baseAvgMinutes < 1) s->baseAvgMinutes = 3;
        if (s->activeCounters < 1) s->activeCounters = 1;

        (*totalServices)++;
    }

    if (rc != SQLITE_DONE && rc != SQLITE_ROW)
    {
        printf("Step error (select services): %s\n", sqlite3_errmsg(db));
        sqlite3_finalize(statement);
        sqlite3_close(db);
        return 0;
    }

    sqlite3_finalize(statement);
    sqlite3_close(db);
    return 1;
}

int updateServicePausedInDatabase(const char *serviceCode, int paused)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *statement = NULL;

    if (serviceCode == NULL || !openDatabase(&db))
        return 0;

    const char *sql = "UPDATE services SET paused = ? WHERE code = ?;";

    if (sqlite3_prepare_v2(db, sql, -1, &statement, NULL) != SQLITE_OK)
    {
        printf("Prepare error (update service paused): %s\n", sqlite3_errmsg(db));
        sqlite3_close(db);
        return 0;
    }

    sqlite3_bind_int(statement, 1, paused ? 1 : 0);
    sqlite3_bind_text(statement, 2, serviceCode, -1, SQLITE_TRANSIENT);

    int stepResult = sqlite3_step(statement);
    int rowsChanged = (stepResult == SQLITE_DONE) ? sqlite3_changes(db) : 0;

    sqlite3_finalize(statement);
    sqlite3_close(db);

    /* Keep legacy queue_settings row in sync for general service */
    if (stepResult == SQLITE_DONE && rowsChanged == 1 &&
        strcmp(serviceCode, "general") == 0)
    {
        if (openDatabase(&db))
        {
            sqlite3_stmt *st = NULL;
            const char *legacySql =
                "INSERT INTO queue_settings (key, value) VALUES ('paused', ?) "
                "ON CONFLICT(key) DO UPDATE SET value = excluded.value;";
            if (sqlite3_prepare_v2(db, legacySql, -1, &st, NULL) == SQLITE_OK)
            {
                sqlite3_bind_text(st, 1, paused ? "1" : "0", -1, SQLITE_STATIC);
                sqlite3_step(st);
                sqlite3_finalize(st);
            }
            sqlite3_close(db);
        }
    }

    return stepResult == SQLITE_DONE && rowsChanged == 1;
}

int updateServiceCountersInDatabase(const char *serviceCode,
                                    int activeCounters)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *statement = NULL;

    if (serviceCode == NULL || activeCounters < 1 || activeCounters > 10 ||
        !openDatabase(&db))
    {
        return 0;
    }

    const char *sql =
        "UPDATE services SET active_counters = ? WHERE code = ?;";

    if (sqlite3_prepare_v2(db, sql, -1, &statement, NULL) != SQLITE_OK)
    {
        printf("Prepare error (update counters): %s\n", sqlite3_errmsg(db));
        sqlite3_close(db);
        return 0;
    }

    sqlite3_bind_int(statement, 1, activeCounters);
    sqlite3_bind_text(statement, 2, serviceCode, -1, SQLITE_TRANSIENT);

    int stepResult = sqlite3_step(statement);
    int rowsChanged = (stepResult == SQLITE_DONE) ? sqlite3_changes(db) : 0;

    sqlite3_finalize(statement);
    sqlite3_close(db);
    return stepResult == SQLITE_DONE && rowsChanged == 1;
}

/* ---------- Persistent ticket signing secret ---------- */
int loadOrCreateSigningSecret(char *outHex, size_t outSize)
{
    if (outHex == NULL || outSize < 65)
        return 0;

    const char *envSecret = getenv("QUEUELESS_SIGNING_KEY");
    if (envSecret != NULL && envSecret[0] != '\0')
    {
        snprintf(outHex, outSize, "%s", envSecret);
        return 1;
    }

    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;
    if (!openDatabase(&db))
        return 0;

    const char *selSql =
        "SELECT value FROM queue_settings WHERE key = 'signing_secret';";
    if (sqlite3_prepare_v2(db, selSql, -1, &stmt, NULL) == SQLITE_OK)
    {
        if (sqlite3_step(stmt) == SQLITE_ROW)
        {
            const unsigned char *val = sqlite3_column_text(stmt, 0);
            if (val != NULL && val[0] != '\0')
            {
                snprintf(outHex, outSize, "%s", (const char *)val);
                sqlite3_finalize(stmt);
                sqlite3_close(db);
                return 1;
            }
        }
        sqlite3_finalize(stmt);
    }

    uint8_t raw[32];
    if (!ql_random_bytes(raw, sizeof(raw)))
    {
        sqlite3_close(db);
        return 0;
    }
    ql_hex_encode(raw, sizeof(raw), outHex, outSize);
    memset(raw, 0, sizeof(raw));

    const char *insSql =
        "INSERT INTO queue_settings (key, value) VALUES ('signing_secret', ?) "
        "ON CONFLICT(key) DO UPDATE SET value = excluded.value;";
    int ok = 0;
    if (sqlite3_prepare_v2(db, insSql, -1, &stmt, NULL) == SQLITE_OK)
    {
        sqlite3_bind_text(stmt, 1, outHex, -1, SQLITE_TRANSIENT);
        ok = sqlite3_step(stmt) == SQLITE_DONE;
        sqlite3_finalize(stmt);
    }

    sqlite3_close(db);
    return ok;
}

/* ---------- Users & sessions ---------- */
int createUserInDatabase(const char *name, const char *email,
                         const char *passwordHash, const char *role,
                         long long createdAt, int *outUserId)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;

    if (name == NULL || email == NULL || passwordHash == NULL || role == NULL)
        return 0;

    if (!openDatabase(&db))
        return 0;

    const char *sql =
        "INSERT INTO users (name, email, password_hash, role, created_at) "
        "VALUES (?, ?, ?, ?, ?);";

    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK)
    {
        sqlite3_close(db);
        return 0;
    }

    sqlite3_bind_text(stmt, 1, name, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, email, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, passwordHash, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, role, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 5, (sqlite3_int64)createdAt);

    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE && outUserId != NULL)
        *outUserId = (int)sqlite3_last_insert_rowid(db);

    sqlite3_finalize(stmt);
    sqlite3_close(db);

    if (rc == SQLITE_CONSTRAINT)
        return -1; /* Duplicate email */
    return rc == SQLITE_DONE ? 1 : 0;
}

int findUserByEmailInDatabase(const char *email, UserRecord *outUser,
                              char *outPasswordHash, size_t outHashSize)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;

    if (email == NULL || outUser == NULL)
        return 0;

    if (!openDatabase(&db))
        return 0;

    const char *sql =
        "SELECT id, name, email, role, created_at, password_hash "
        "FROM users WHERE email = ?;";

    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK)
    {
        sqlite3_close(db);
        return 0;
    }

    sqlite3_bind_text(stmt, 1, email, -1, SQLITE_TRANSIENT);

    int found = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW)
    {
        outUser->id = sqlite3_column_int(stmt, 0);
        const unsigned char *name = sqlite3_column_text(stmt, 1);
        const unsigned char *mail = sqlite3_column_text(stmt, 2);
        const unsigned char *role = sqlite3_column_text(stmt, 3);
        const unsigned char *hash = sqlite3_column_text(stmt, 5);

        snprintf(outUser->name, sizeof(outUser->name), "%s",
                 name ? (const char *)name : "");
        snprintf(outUser->email, sizeof(outUser->email), "%s",
                 mail ? (const char *)mail : "");
        snprintf(outUser->role, sizeof(outUser->role), "%s",
                 role ? (const char *)role : "student");
        outUser->createdAt = (long long)sqlite3_column_int64(stmt, 4);

        if (outPasswordHash != NULL && outHashSize > 0)
        {
            snprintf(outPasswordHash, outHashSize, "%s",
                     hash ? (const char *)hash : "");
        }
        found = 1;
    }

    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return found;
}

int createSessionInDatabase(const char *tokenHashHex, int userId,
                            long long createdAt, long long expiresAt)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;

    if (tokenHashHex == NULL || userId <= 0 || !openDatabase(&db))
        return 0;

    const char *sql =
        "INSERT INTO sessions (token_hash, user_id, created_at, expires_at) "
        "VALUES (?, ?, ?, ?);";

    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK)
    {
        sqlite3_close(db);
        return 0;
    }

    sqlite3_bind_text(stmt, 1, tokenHashHex, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 2, userId);
    sqlite3_bind_int64(stmt, 3, (sqlite3_int64)createdAt);
    sqlite3_bind_int64(stmt, 4, (sqlite3_int64)expiresAt);

    int ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return ok;
}

int findUserBySessionHashInDatabase(const char *tokenHashHex,
                                    long long nowTs, UserRecord *outUser)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;

    if (tokenHashHex == NULL || outUser == NULL || !openDatabase(&db))
        return 0;

    const char *sql =
        "SELECT u.id, u.name, u.email, u.role, u.created_at "
        "FROM sessions s JOIN users u ON s.user_id = u.id "
        "WHERE s.token_hash = ? AND s.expires_at > ?;";

    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK)
    {
        sqlite3_close(db);
        return 0;
    }

    sqlite3_bind_text(stmt, 1, tokenHashHex, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, (sqlite3_int64)nowTs);

    int found = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW)
    {
        outUser->id = sqlite3_column_int(stmt, 0);
        const unsigned char *name = sqlite3_column_text(stmt, 1);
        const unsigned char *mail = sqlite3_column_text(stmt, 2);
        const unsigned char *role = sqlite3_column_text(stmt, 3);
        snprintf(outUser->name, sizeof(outUser->name), "%s",
                 name ? (const char *)name : "");
        snprintf(outUser->email, sizeof(outUser->email), "%s",
                 mail ? (const char *)mail : "");
        snprintf(outUser->role, sizeof(outUser->role), "%s",
                 role ? (const char *)role : "student");
        outUser->createdAt = (long long)sqlite3_column_int64(stmt, 4);
        found = 1;
    }

    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return found;
}

int deleteSessionInDatabase(const char *tokenHashHex)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;

    if (tokenHashHex == NULL || !openDatabase(&db))
        return 0;

    const char *sql = "DELETE FROM sessions WHERE token_hash = ?;";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK)
    {
        sqlite3_close(db);
        return 0;
    }

    sqlite3_bind_text(stmt, 1, tokenHashHex, -1, SQLITE_TRANSIENT);
    int ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return ok;
}

int deleteExpiredSessionsInDatabase(long long nowTs)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;

    if (!openDatabase(&db))
        return 0;

    const char *sql = "DELETE FROM sessions WHERE expires_at <= ?;";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK)
    {
        sqlite3_close(db);
        return 0;
    }

    sqlite3_bind_int64(stmt, 1, (sqlite3_int64)nowTs);
    int ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return ok;
}

int countStaffUsersInDatabase(void)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;

    if (!openDatabase(&db))
        return 0;

    const char *sql = "SELECT COUNT(*) FROM users WHERE role = 'staff';";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK)
    {
        sqlite3_close(db);
        return 0;
    }

    int count = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        count = sqlite3_column_int(stmt, 0);

    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return count;
}

/* ---------- Audit logs ---------- */
int appendAuditLog(const char *actor, const char *action,
                   const char *serviceCode, const char *token,
                   const char *details)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;

    if (action == NULL || !openDatabase(&db))
        return 0;

    const char *sql =
        "INSERT INTO audit_logs (created_at, actor, action, service_code, token, details) "
        "VALUES (?, ?, ?, ?, ?, ?);";

    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK)
    {
        sqlite3_close(db);
        return 0;
    }

    sqlite3_bind_int64(stmt, 1, (sqlite3_int64)time(NULL));
    sqlite3_bind_text(stmt, 2, actor && actor[0] ? actor : "anonymous", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, action, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, serviceCode ? serviceCode : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, token ? token : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, details ? details : "", -1, SQLITE_TRANSIENT);

    int ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return ok;
}

int loadAuditLogs(const char *actionFilter, AuditEntry outEntries[],
                  int maxOut, int *outCount)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;

    if (outEntries == NULL || outCount == NULL || maxOut <= 0)
        return 0;

    *outCount = 0;
    if (!openDatabase(&db))
        return 0;

    int hasFilter = (actionFilter != NULL && actionFilter[0] != '\0' &&
                     strcmp(actionFilter, "all") != 0);

    const char *sqlAll =
        "SELECT id, created_at, actor, action, service_code, token, details "
        "FROM audit_logs ORDER BY id DESC LIMIT ?;";
    const char *sqlFiltered =
        "SELECT id, created_at, actor, action, service_code, token, details "
        "FROM audit_logs WHERE action = ? ORDER BY id DESC LIMIT ?;";

    if (sqlite3_prepare_v2(db, hasFilter ? sqlFiltered : sqlAll, -1, &stmt, NULL) != SQLITE_OK)
    {
        sqlite3_close(db);
        return 0;
    }

    if (hasFilter)
    {
        sqlite3_bind_text(stmt, 1, actionFilter, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 2, maxOut);
    }
    else
    {
        sqlite3_bind_int(stmt, 1, maxOut);
    }

    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW && *outCount < maxOut)
    {
        AuditEntry *e = &outEntries[*outCount];
        e->id = sqlite3_column_int(stmt, 0);
        e->createdAt = (long long)sqlite3_column_int64(stmt, 1);

        const unsigned char *actor = sqlite3_column_text(stmt, 2);
        const unsigned char *action = sqlite3_column_text(stmt, 3);
        const unsigned char *svc = sqlite3_column_text(stmt, 4);
        const unsigned char *tok = sqlite3_column_text(stmt, 5);
        const unsigned char *det = sqlite3_column_text(stmt, 6);

        snprintf(e->actor, sizeof(e->actor), "%s", actor ? (const char *)actor : "");
        snprintf(e->action, sizeof(e->action), "%s", action ? (const char *)action : "");
        snprintf(e->serviceCode, sizeof(e->serviceCode), "%s", svc ? (const char *)svc : "");
        snprintf(e->token, sizeof(e->token), "%s", tok ? (const char *)tok : "");
        snprintf(e->details, sizeof(e->details), "%s", det ? (const char *)det : "");
        (*outCount)++;
    }

    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return rc == SQLITE_DONE || rc == SQLITE_ROW;
}
