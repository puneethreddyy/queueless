#ifndef _WIN32
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pg_util.h"

#ifdef _WIN32
#include <windows.h>
static CRITICAL_SECTION gPgLock;
static int gPgLockInit = 0;
#else
#include <pthread.h>
static pthread_mutex_t gPgLock = PTHREAD_MUTEX_INITIALIZER;
#endif

static PGconn *gConn = NULL;
static int gInTx = 0;

static void ensureLockInit(void)
{
#ifdef _WIN32
    if (!gPgLockInit)
    {
        InitializeCriticalSection(&gPgLock);
        gPgLockInit = 1;
    }
#endif
}

void pgLock(void)
{
    ensureLockInit();
#ifdef _WIN32
    EnterCriticalSection(&gPgLock);
#else
    pthread_mutex_lock(&gPgLock);
#endif
}

void pgUnlock(void)
{
    ensureLockInit();
#ifdef _WIN32
    LeaveCriticalSection(&gPgLock);
#else
    pthread_mutex_unlock(&gPgLock);
#endif
}

static int hasSslMode(const char *url)
{
    return url != NULL && strstr(url, "sslmode=") != NULL;
}

static PGconn *connectFresh(void)
{
    const char *url = getenv("DATABASE_URL");
    if (url == NULL || url[0] == '\0')
    {
        fprintf(stderr, "PostgreSQL error: DATABASE_URL environment variable is not set.\n");
        return NULL;
    }

    if (!hasSslMode(url))
    {
        fprintf(stderr,
                "PostgreSQL warning: DATABASE_URL has no sslmode parameter; "
                "use sslmode=require for Supabase.\n");
    }

    PGconn *conn = PQconnectdb(url);
    if (conn == NULL)
    {
        fprintf(stderr, "PostgreSQL error: out of memory allocating PGconn.\n");
        return NULL;
    }

    if (PQstatus(conn) != CONNECTION_OK)
    {
        /* Log libpq message without printing DATABASE_URL credentials */
        fprintf(stderr, "PostgreSQL connection failed: %s\n", PQerrorMessage(conn));
        PQfinish(conn);
        return NULL;
    }

    return conn;
}

PGconn *pgGetConnLocked(void)
{
    if (gConn != NULL && PQstatus(gConn) == CONNECTION_OK)
        return gConn;

    if (gConn != NULL)
    {
        PQfinish(gConn);
        gConn = NULL;
        gInTx = 0;
    }

    gConn = connectFresh();
    return gConn;
}

PGresult *pgExecLocked(const char *sql)
{
    if (!sql) return NULL;
    PGconn *conn = pgGetConnLocked();
    if (!conn) return NULL;

    PGresult *res = PQexec(conn, sql);
    if (PQstatus(conn) == CONNECTION_BAD)
    {
        int wasInTx = gInTx;
        gInTx = 0;
        if (wasInTx)
            return res;
        if (res) PQclear(res);
        PQfinish(conn);
        gConn = NULL;
        conn = pgGetConnLocked();
        if (!conn) return NULL;
        res = PQexec(conn, sql);
    }
    return res;
}

PGresult *pgExecParamsLocked(const char *sql, int nParams,
                             const char *const *paramValues)
{
    if (!sql) return NULL;
    PGconn *conn = pgGetConnLocked();
    if (!conn) return NULL;

    PGresult *res = PQexecParams(conn, sql, nParams, NULL, paramValues, NULL, NULL, 0);
    if (PQstatus(conn) == CONNECTION_BAD)
    {
        int wasInTx = gInTx;
        gInTx = 0;
        if (wasInTx)
            return res;
        if (res) PQclear(res);
        PQfinish(conn);
        gConn = NULL;
        conn = pgGetConnLocked();
        if (!conn) return NULL;
        res = PQexecParams(conn, sql, nParams, NULL, paramValues, NULL, NULL, 0);
    }
    return res;
}

int pgBeginLocked(void)
{
    PGresult *res = pgExecLocked("BEGIN;");
    int ok = pgResultOk(res, PGRES_COMMAND_OK);
    if (res) PQclear(res);
    gInTx = ok ? 1 : 0;
    return ok;
}

int pgCommitLocked(void)
{
    PGresult *res = pgExecLocked("COMMIT;");
    int ok = pgResultOk(res, PGRES_COMMAND_OK);
    if (res) PQclear(res);
    gInTx = 0;
    return ok;
}

void pgRollbackLocked(void)
{
    if (gConn != NULL && PQstatus(gConn) == CONNECTION_OK)
    {
        PGresult *res = PQexec(gConn, "ROLLBACK;");
        if (res) PQclear(res);
    }
    gInTx = 0;
}

const char *pgStr(const PGresult *res, int row, int col)
{
    if (!res || PQgetisnull(res, row, col)) return "";
    const char *v = PQgetvalue(res, row, col);
    return v ? v : "";
}

int pgInt(const PGresult *res, int row, int col)
{
    if (!res || PQgetisnull(res, row, col)) return 0;
    return atoi(PQgetvalue(res, row, col));
}

long long pgInt64(const PGresult *res, int row, int col)
{
    if (!res || PQgetisnull(res, row, col)) return 0;
    return strtoll(PQgetvalue(res, row, col), NULL, 10);
}

double pgDouble(const PGresult *res, int row, int col)
{
    if (!res || PQgetisnull(res, row, col)) return 0.0;
    return strtod(PQgetvalue(res, row, col), NULL);
}

int pgAffectedRows(PGresult *res)
{
    if (!res) return 0;
    const char *t = PQcmdTuples(res);
    return (t && t[0] != '\0') ? atoi(t) : 0;
}

int pgResultOk(const PGresult *res, ExecStatusType expected)
{
    return res != NULL && PQresultStatus(res) == expected;
}

int pgPing(void)
{
    pgLock();
    PGresult *res = pgExecLocked("SELECT 1;");
    int ok = pgResultOk(res, PGRES_TUPLES_OK) && PQntuples(res) == 1;
    if (res) PQclear(res);
    pgUnlock();
    return ok;
}

void pgClose(void)
{
    pgLock();
    if (gConn != NULL)
    {
        PQfinish(gConn);
        gConn = NULL;
        gInTx = 0;
    }
    pgUnlock();
}
