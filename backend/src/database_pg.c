/*
 * QueueLess — PostgreSQL (libpq) implementation of database.h
 * Connects to Supabase Free PostgreSQL over TLS using DATABASE_URL.
 * Uses anonymous PQexecParams ($1, $2, ...) for Supavisor pooler safety.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "crypto.h"
#include "database.h"
#include "pg_util.h"

const char *getDatabasePath(void)
{
    /* Never expose raw DATABASE_URL credentials in logs or API responses */
    return "postgresql (DATABASE_URL)";
}

int isDatabaseHealthy(void)
{
    return pgPing();
}

static int execDdl(const char *sql, const char *label)
{
    PGresult *res = pgExecLocked(sql);
    int ok = pgResultOk(res, PGRES_COMMAND_OK);
    if (!ok)
    {
        fprintf(stderr, "PG DDL error (%s): %s\n",
                label, res ? PQresultErrorMessage(res) : "no connection or result");
    }
    if (res) PQclear(res);
    return ok;
}

static int seedDefaultServices(void)
{
    const char *sql =
        "INSERT INTO services (code, prefix, name, description, base_avg_minutes, active_counters, paused) VALUES "
        "('general', 'QL', 'General Campus Queue',  'Unified queue for legacy QL tokens and quick requests.', 3, 1, 0),"
        "('canteen', 'CN', 'Campus Canteen',        'Order pickup and food counter queue.',                  2, 2, 0),"
        "('xerox',   'XR', 'Xerox & Printing Shop', 'Document printing, binding, and photocopy desk.',       4, 1, 0),"
        "('admin',   'AD', 'Admin Office',          'Certificates, ID cards, and student inquiries.',        5, 1, 0),"
        "('library', 'LB', 'Library Desk',          'Book issue, return, and clearance counter.',            2, 1, 0) "
        "ON CONFLICT (code) DO NOTHING;";
    return execDdl(sql, "seed services");
}

int initDatabase(void)
{
    pgLock();

    if (pgGetConnLocked() == NULL)
    {
        pgUnlock();
        return 0;
    }

    int ok =
        execDdl("CREATE TABLE IF NOT EXISTS services ("
                "code TEXT PRIMARY KEY,"
                "prefix TEXT NOT NULL UNIQUE,"
                "name TEXT NOT NULL,"
                "description TEXT NOT NULL,"
                "base_avg_minutes INTEGER NOT NULL DEFAULT 3,"
                "active_counters INTEGER NOT NULL DEFAULT 1,"
                "paused INTEGER NOT NULL DEFAULT 0);",
                "services") &&
        execDdl("CREATE TABLE IF NOT EXISTS students ("
                "number INTEGER PRIMARY KEY,"
                "token TEXT NOT NULL UNIQUE,"
                "active INTEGER NOT NULL,"
                "service_code TEXT NOT NULL DEFAULT 'general' REFERENCES services(code),"
                "service_seq INTEGER NOT NULL DEFAULT 0,"
                "joined_at BIGINT NOT NULL DEFAULT 0,"
                "served_at BIGINT NOT NULL DEFAULT 0,"
                "counter_id INTEGER NOT NULL DEFAULT 0,"
                "owner_user_id INTEGER NOT NULL DEFAULT 0);",
                "students") &&
        execDdl("CREATE TABLE IF NOT EXISTS users ("
                "id BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,"
                "name TEXT NOT NULL,"
                "email TEXT NOT NULL UNIQUE,"
                "password_hash TEXT NOT NULL,"
                "role TEXT NOT NULL DEFAULT 'student',"
                "created_at BIGINT NOT NULL);",
                "users") &&
        execDdl("CREATE TABLE IF NOT EXISTS sessions ("
                "token_hash TEXT PRIMARY KEY,"
                "user_id BIGINT NOT NULL REFERENCES users(id) ON DELETE CASCADE,"
                "created_at BIGINT NOT NULL,"
                "expires_at BIGINT NOT NULL);",
                "sessions") &&
        execDdl("CREATE TABLE IF NOT EXISTS audit_logs ("
                "id BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,"
                "created_at BIGINT NOT NULL,"
                "actor TEXT NOT NULL,"
                "action TEXT NOT NULL,"
                "service_code TEXT NOT NULL DEFAULT '',"
                "token TEXT NOT NULL DEFAULT '',"
                "details TEXT NOT NULL DEFAULT '');",
                "audit_logs") &&
        execDdl("CREATE TABLE IF NOT EXISTS queue_settings ("
                "key TEXT PRIMARY KEY,"
                "value TEXT NOT NULL);",
                "queue_settings") &&
        seedDefaultServices();

    pgUnlock();

    if (ok)
        printf("PostgreSQL database connected successfully!\n");
    return ok;
}

int saveStudentToDatabase(Student student)
{
    char numBuf[16], actBuf[16], seqBuf[16], joinBuf[32], srvBuf[32], ctrBuf[16], ownBuf[16];
    snprintf(numBuf, sizeof(numBuf), "%d", student.number);
    snprintf(actBuf, sizeof(actBuf), "%d", student.active);
    snprintf(seqBuf, sizeof(seqBuf), "%d", student.serviceSeq);
    snprintf(joinBuf, sizeof(joinBuf), "%lld", student.joinedAt);
    snprintf(srvBuf, sizeof(srvBuf), "%lld", student.servedAt);
    snprintf(ctrBuf, sizeof(ctrBuf), "%d", student.counterId);
    snprintf(ownBuf, sizeof(ownBuf), "%d", student.ownerUserId);

    const char *params[9] = {
        numBuf, student.token, actBuf, student.serviceCode,
        seqBuf, joinBuf, srvBuf, ctrBuf, ownBuf
    };

    pgLock();
    PGresult *res = pgExecParamsLocked(
        "INSERT INTO students "
        "(number, token, active, service_code, service_seq, joined_at, served_at, counter_id, owner_user_id) "
        "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9);",
        9, params);
    int ok = pgResultOk(res, PGRES_COMMAND_OK);
    if (!ok)
        fprintf(stderr, "PG insert student error: %s\n", res ? PQresultErrorMessage(res) : "null");
    if (res) PQclear(res);
    pgUnlock();
    return ok;
}

int updateStudentInDatabase(int number, int active,
                            long long servedAt, int counterId)
{
    char actBuf[16], srvBuf[32], ctrBuf[16], numBuf[16];
    snprintf(actBuf, sizeof(actBuf), "%d", active);
    snprintf(srvBuf, sizeof(srvBuf), "%lld", servedAt);
    snprintf(ctrBuf, sizeof(ctrBuf), "%d", counterId);
    snprintf(numBuf, sizeof(numBuf), "%d", number);

    const char *params[4] = { actBuf, srvBuf, ctrBuf, numBuf };

    pgLock();
    PGresult *res = pgExecParamsLocked(
        "UPDATE students SET active = $1, served_at = $2, counter_id = $3 WHERE number = $4;",
        4, params);
    int ok = pgResultOk(res, PGRES_COMMAND_OK) && pgAffectedRows(res) == 1;
    if (res) PQclear(res);
    pgUnlock();
    return ok;
}

int loadStudentsFromDatabase(Student students[], int maxStudents,
                             int *totalStudents, int *nextGlobalNumber)
{
    if (students == NULL || totalStudents == NULL || nextGlobalNumber == NULL || maxStudents <= 0)
        return 0;

    *totalStudents = 0;
    *nextGlobalNumber = 1;

    pgLock();
    PGresult *res = pgExecLocked(
        "SELECT number, token, active, service_code, service_seq, "
        "joined_at, served_at, counter_id, owner_user_id FROM students ORDER BY number;");
    if (!pgResultOk(res, PGRES_TUPLES_OK))
    {
        if (res) PQclear(res);
        pgUnlock();
        return 0;
    }

    int rows = PQntuples(res);
    int largestNumber = 0;
    for (int i = 0; i < rows; i++)
    {
        int rowNumber = pgInt(res, i, 0);
        if (rowNumber > largestNumber) largestNumber = rowNumber;
        if (*totalStudents >= maxStudents) continue;

        Student *st = &students[*totalStudents];
        st->number = rowNumber;
        snprintf(st->token, sizeof(st->token), "%s", pgStr(res, i, 1));
        st->active = pgInt(res, i, 2);
        const char *svc = pgStr(res, i, 3);
        snprintf(st->serviceCode, sizeof(st->serviceCode), "%s", svc[0] ? svc : "general");
        int seq = pgInt(res, i, 4);
        st->serviceSeq = seq > 0 ? seq : rowNumber;
        st->joinedAt = pgInt64(res, i, 5);
        st->servedAt = pgInt64(res, i, 6);
        st->counterId = pgInt(res, i, 7);
        st->ownerUserId = pgInt(res, i, 8);
        (*totalStudents)++;
    }

    if (rows > maxStudents)
    {
        printf("Warning: Database has more than %d records; only the first %d were loaded.\n",
               maxStudents, maxStudents);
    }

    *nextGlobalNumber = largestNumber + 1;
    PQclear(res);
    pgUnlock();
    return 1;
}

int loadServicesFromDatabase(ServiceInfo services[], int maxServices,
                             int *totalServices)
{
    if (services == NULL || totalServices == NULL || maxServices <= 0)
        return 0;

    *totalServices = 0;

    pgLock();
    PGresult *res = pgExecLocked(
        "SELECT code, prefix, name, description, base_avg_minutes, active_counters, paused "
        "FROM services ORDER BY CASE code "
        "WHEN 'general' THEN 1 WHEN 'canteen' THEN 2 WHEN 'xerox' THEN 3 "
        "WHEN 'admin' THEN 4 WHEN 'library' THEN 5 ELSE 99 END, code;");
    if (!pgResultOk(res, PGRES_TUPLES_OK))
    {
        if (res) PQclear(res);
        pgUnlock();
        return 0;
    }

    int rows = PQntuples(res);
    for (int i = 0; i < rows && *totalServices < maxServices; i++)
    {
        ServiceInfo *s = &services[*totalServices];
        snprintf(s->code, sizeof(s->code), "%s", pgStr(res, i, 0));
        snprintf(s->prefix, sizeof(s->prefix), "%s", pgStr(res, i, 1));
        snprintf(s->name, sizeof(s->name), "%s", pgStr(res, i, 2));
        snprintf(s->description, sizeof(s->description), "%s", pgStr(res, i, 3));
        s->baseAvgMinutes = pgInt(res, i, 4);
        s->activeCounters = pgInt(res, i, 5);
        s->paused = pgInt(res, i, 6) ? 1 : 0;
        if (s->baseAvgMinutes < 1) s->baseAvgMinutes = 3;
        if (s->activeCounters < 1) s->activeCounters = 1;
        (*totalServices)++;
    }

    PQclear(res);
    pgUnlock();
    return 1;
}

int updateServicePausedInDatabase(const char *serviceCode, int paused)
{
    if (serviceCode == NULL) return 0;
    const char *pBuf = paused ? "1" : "0";
    const char *params[2] = { pBuf, serviceCode };

    pgLock();
    PGresult *res = pgExecParamsLocked(
        "UPDATE services SET paused = $1 WHERE code = $2;",
        2, params);
    int ok = pgResultOk(res, PGRES_COMMAND_OK) && pgAffectedRows(res) == 1;
    if (res) PQclear(res);

    if (ok && strcmp(serviceCode, "general") == 0)
    {
        const char *lParams[1] = { pBuf };
        PGresult *lres = pgExecParamsLocked(
            "INSERT INTO queue_settings (key, value) VALUES ('paused', $1) "
            "ON CONFLICT (key) DO UPDATE SET value = EXCLUDED.value;",
            1, lParams);
        if (lres) PQclear(lres);
    }
    pgUnlock();
    return ok;
}

int updateServiceCountersInDatabase(const char *serviceCode, int activeCounters)
{
    if (serviceCode == NULL || activeCounters < 1 || activeCounters > 10)
        return 0;

    char ctrBuf[16];
    snprintf(ctrBuf, sizeof(ctrBuf), "%d", activeCounters);
    const char *params[2] = { ctrBuf, serviceCode };

    pgLock();
    PGresult *res = pgExecParamsLocked(
        "UPDATE services SET active_counters = $1 WHERE code = $2;",
        2, params);
    int ok = pgResultOk(res, PGRES_COMMAND_OK) && pgAffectedRows(res) == 1;
    if (res) PQclear(res);
    pgUnlock();
    return ok;
}

int loadOrCreateSigningSecret(char *outHex, size_t outSize)
{
    if (outHex == NULL || outSize < 65) return 0;

    const char *envSecret = getenv("QUEUELESS_SIGNING_KEY");
    if (envSecret != NULL && envSecret[0] != '\0')
    {
        snprintf(outHex, outSize, "%s", envSecret);
        return 1;
    }

    pgLock();
    PGresult *res = pgExecLocked(
        "SELECT value FROM queue_settings WHERE key = 'signing_secret';");
    if (pgResultOk(res, PGRES_TUPLES_OK) && PQntuples(res) == 1)
    {
        const char *val = pgStr(res, 0, 0);
        if (val[0] != '\0')
        {
            snprintf(outHex, outSize, "%s", val);
            PQclear(res);
            pgUnlock();
            return 1;
        }
    }
    if (res) PQclear(res);

    uint8_t raw[32];
    if (!ql_random_bytes(raw, sizeof(raw)))
    {
        pgUnlock();
        return 0;
    }
    ql_hex_encode(raw, sizeof(raw), outHex, outSize);
    memset(raw, 0, sizeof(raw));

    const char *params[1] = { outHex };
    res = pgExecParamsLocked(
        "INSERT INTO queue_settings (key, value) VALUES ('signing_secret', $1) "
        "ON CONFLICT (key) DO UPDATE SET value = EXCLUDED.value;",
        1, params);
    int ok = pgResultOk(res, PGRES_COMMAND_OK);
    if (res) PQclear(res);
    pgUnlock();
    return ok;
}

int createUserInDatabase(const char *name, const char *email,
                         const char *passwordHash, const char *role,
                         long long createdAt, int *outUserId)
{
    if (!name || !email || !passwordHash || !role) return 0;

    char tsBuf[32];
    snprintf(tsBuf, sizeof(tsBuf), "%lld", createdAt);
    const char *params[5] = { name, email, passwordHash, role, tsBuf };

    pgLock();
    PGresult *res = pgExecParamsLocked(
        "INSERT INTO users (name, email, password_hash, role, created_at) "
        "VALUES ($1, $2, $3, $4, $5) RETURNING id;",
        5, params);
    int ok = pgResultOk(res, PGRES_TUPLES_OK) && PQntuples(res) == 1;
    int dup = 0;
    if (ok)
    {
        if (outUserId) *outUserId = pgInt(res, 0, 0);
    }
    else if (res)
    {
        const char *sqlState = PQresultErrorField(res, PG_DIAG_SQLSTATE);
        if (sqlState && strcmp(sqlState, "23505") == 0)
            dup = 1;
    }
    if (res) PQclear(res);
    pgUnlock();

    if (dup) return -1;
    return ok ? 1 : 0;
}

int findUserByEmailInDatabase(const char *email, UserRecord *outUser,
                              char *outPasswordHash, size_t outHashSize)
{
    if (!email || !outUser) return 0;
    const char *params[1] = { email };

    pgLock();
    PGresult *res = pgExecParamsLocked(
        "SELECT id, name, email, role, created_at, password_hash "
        "FROM users WHERE email = $1;",
        1, params);
    int found = 0;
    if (pgResultOk(res, PGRES_TUPLES_OK) && PQntuples(res) == 1)
    {
        outUser->id = pgInt(res, 0, 0);
        snprintf(outUser->name, sizeof(outUser->name), "%s", pgStr(res, 0, 1));
        snprintf(outUser->email, sizeof(outUser->email), "%s", pgStr(res, 0, 2));
        const char *role = pgStr(res, 0, 3);
        snprintf(outUser->role, sizeof(outUser->role), "%s", role[0] ? role : "student");
        outUser->createdAt = pgInt64(res, 0, 4);
        if (outPasswordHash && outHashSize > 0)
            snprintf(outPasswordHash, outHashSize, "%s", pgStr(res, 0, 5));
        found = 1;
    }
    if (res) PQclear(res);
    pgUnlock();
    return found;
}

int createSessionInDatabase(const char *tokenHashHex, int userId,
                            long long createdAt, long long expiresAt)
{
    if (!tokenHashHex || userId <= 0) return 0;

    char uidBuf[16], cBuf[32], eBuf[32];
    snprintf(uidBuf, sizeof(uidBuf), "%d", userId);
    snprintf(cBuf, sizeof(cBuf), "%lld", createdAt);
    snprintf(eBuf, sizeof(eBuf), "%lld", expiresAt);
    const char *params[4] = { tokenHashHex, uidBuf, cBuf, eBuf };

    pgLock();
    PGresult *res = pgExecParamsLocked(
        "INSERT INTO sessions (token_hash, user_id, created_at, expires_at) "
        "VALUES ($1, $2, $3, $4);",
        4, params);
    int ok = pgResultOk(res, PGRES_COMMAND_OK);
    if (res) PQclear(res);
    pgUnlock();
    return ok;
}

int findUserBySessionHashInDatabase(const char *tokenHashHex,
                                    long long nowTs, UserRecord *outUser)
{
    if (!tokenHashHex || !outUser) return 0;

    char nowBuf[32];
    snprintf(nowBuf, sizeof(nowBuf), "%lld", nowTs);
    const char *params[2] = { tokenHashHex, nowBuf };

    pgLock();
    PGresult *res = pgExecParamsLocked(
        "SELECT u.id, u.name, u.email, u.role, u.created_at "
        "FROM sessions s JOIN users u ON s.user_id = u.id "
        "WHERE s.token_hash = $1 AND s.expires_at > $2;",
        2, params);
    int found = 0;
    if (pgResultOk(res, PGRES_TUPLES_OK) && PQntuples(res) == 1)
    {
        outUser->id = pgInt(res, 0, 0);
        snprintf(outUser->name, sizeof(outUser->name), "%s", pgStr(res, 0, 1));
        snprintf(outUser->email, sizeof(outUser->email), "%s", pgStr(res, 0, 2));
        const char *role = pgStr(res, 0, 3);
        snprintf(outUser->role, sizeof(outUser->role), "%s", role[0] ? role : "student");
        outUser->createdAt = pgInt64(res, 0, 4);
        found = 1;
    }
    if (res) PQclear(res);
    pgUnlock();
    return found;
}

int deleteSessionInDatabase(const char *tokenHashHex)
{
    if (!tokenHashHex) return 0;
    const char *params[1] = { tokenHashHex };

    pgLock();
    PGresult *res = pgExecParamsLocked(
        "DELETE FROM sessions WHERE token_hash = $1;",
        1, params);
    int ok = pgResultOk(res, PGRES_COMMAND_OK);
    if (res) PQclear(res);
    pgUnlock();
    return ok;
}

int deleteExpiredSessionsInDatabase(long long nowTs)
{
    char nowBuf[32];
    snprintf(nowBuf, sizeof(nowBuf), "%lld", nowTs);
    const char *params[1] = { nowBuf };

    pgLock();
    PGresult *res = pgExecParamsLocked(
        "DELETE FROM sessions WHERE expires_at <= $1;",
        1, params);
    int ok = pgResultOk(res, PGRES_COMMAND_OK);
    if (res) PQclear(res);
    pgUnlock();
    return ok;
}

int countStaffUsersInDatabase(void)
{
    pgLock();
    PGresult *res = pgExecLocked("SELECT COUNT(*) FROM users WHERE role = 'staff';");
    int count = 0;
    if (pgResultOk(res, PGRES_TUPLES_OK) && PQntuples(res) == 1)
        count = pgInt(res, 0, 0);
    if (res) PQclear(res);
    pgUnlock();
    return count;
}

int appendAuditLog(const char *actor, const char *action,
                   const char *serviceCode, const char *token,
                   const char *details)
{
    if (!action) return 0;

    char tsBuf[32];
    snprintf(tsBuf, sizeof(tsBuf), "%lld", (long long)time(NULL));
    const char *params[6] = {
        tsBuf,
        (actor && actor[0]) ? actor : "anonymous",
        action,
        serviceCode ? serviceCode : "",
        token ? token : "",
        details ? details : ""
    };

    pgLock();
    PGresult *res = pgExecParamsLocked(
        "INSERT INTO audit_logs (created_at, actor, action, service_code, token, details) "
        "VALUES ($1, $2, $3, $4, $5, $6);",
        6, params);
    int ok = pgResultOk(res, PGRES_COMMAND_OK);
    if (res) PQclear(res);
    pgUnlock();
    return ok;
}

int loadAuditLogs(const char *actionFilter, AuditEntry outEntries[],
                  int maxOut, int *outCount)
{
    if (!outEntries || !outCount || maxOut <= 0) return 0;
    *outCount = 0;

    int hasFilter = (actionFilter && actionFilter[0] && strcmp(actionFilter, "all") != 0);
    char limBuf[16];
    snprintf(limBuf, sizeof(limBuf), "%d", maxOut);

    pgLock();
    PGresult *res = NULL;
    if (hasFilter)
    {
        const char *params[2] = { actionFilter, limBuf };
        res = pgExecParamsLocked(
            "SELECT id, created_at, actor, action, service_code, token, details "
            "FROM audit_logs WHERE action = $1 ORDER BY id DESC LIMIT $2;",
            2, params);
    }
    else
    {
        const char *params[1] = { limBuf };
        res = pgExecParamsLocked(
            "SELECT id, created_at, actor, action, service_code, token, details "
            "FROM audit_logs ORDER BY id DESC LIMIT $1;",
            1, params);
    }

    int ok = pgResultOk(res, PGRES_TUPLES_OK);
    if (ok)
    {
        int rows = PQntuples(res);
        for (int i = 0; i < rows && *outCount < maxOut; i++)
        {
            AuditEntry *e = &outEntries[*outCount];
            e->id = pgInt(res, i, 0);
            e->createdAt = pgInt64(res, i, 1);
            snprintf(e->actor, sizeof(e->actor), "%s", pgStr(res, i, 2));
            snprintf(e->action, sizeof(e->action), "%s", pgStr(res, i, 3));
            snprintf(e->serviceCode, sizeof(e->serviceCode), "%s", pgStr(res, i, 4));
            snprintf(e->token, sizeof(e->token), "%s", pgStr(res, i, 5));
            snprintf(e->details, sizeof(e->details), "%s", pgStr(res, i, 6));
            (*outCount)++;
        }
    }
    if (res) PQclear(res);
    pgUnlock();
    return ok;
}
