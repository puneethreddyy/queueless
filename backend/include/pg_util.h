#ifndef PG_UTIL_H
#define PG_UTIL_H

#include <libpq-fe.h>

/*
 * Thread-safe persistent PostgreSQL connection wrapper (libpq).
 * Reads DATABASE_URL strictly from environment — never logs credentials.
 * Uses anonymous PQexecParams ($1, $2, ...) for compatibility with
 * Supabase's Supavisor IPv4 pooler (Session and Transaction modes).
 */

void pgLock(void);
void pgUnlock(void);

/* Caller must hold pgLock() for all *Locked functions */
PGconn *pgGetConnLocked(void);
PGresult *pgExecLocked(const char *sql);
PGresult *pgExecParamsLocked(const char *sql, int nParams,
                             const char *const *paramValues);
int pgBeginLocked(void);
int pgCommitLocked(void);
void pgRollbackLocked(void);

/* Safe helpers for extracting fields from PGresult */
const char *pgStr(const PGresult *res, int row, int col);
int pgInt(const PGresult *res, int row, int col);
long long pgInt64(const PGresult *res, int row, int col);
double pgDouble(const PGresult *res, int row, int col);
int pgAffectedRows(PGresult *res);
int pgResultOk(const PGresult *res, ExecStatusType expected);

/* Standalone helpers (acquire pgLock internally) */
int pgPing(void);
void pgClose(void);

#endif
