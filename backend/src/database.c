#include <stdio.h>
#include <stdlib.h>
#include <sqlite3.h>
#include "database.h"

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
        "INSERT INTO students (number, token, active) VALUES (?, ?, ?);";

    if (sqlite3_prepare_v2(db, sql, -1, &statement, NULL) != SQLITE_OK)
    {
        printf("Prepare error (insert): %s\n", sqlite3_errmsg(db));
        sqlite3_close(db);
        return 0;
    }

    sqlite3_bind_int(statement, 1, student.number);
    sqlite3_bind_text(statement, 2, student.token, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(statement, 3, student.active);

    int stepResult = sqlite3_step(statement);
    if (stepResult != SQLITE_DONE)
    {
        printf("Step error (insert): %s\n", sqlite3_errmsg(db));
    }

    sqlite3_finalize(statement);
    sqlite3_close(db);
    return stepResult == SQLITE_DONE;
}

int updateStudentInDatabase(int number, int active)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *statement = NULL;

    if (!openDatabase(&db))
        return 0;

    const char *sql =
        "UPDATE students SET active = ? WHERE number = ?;";

    if (sqlite3_prepare_v2(db, sql, -1, &statement, NULL) != SQLITE_OK)
    {
        printf("Prepare error (update): %s\n", sqlite3_errmsg(db));
        sqlite3_close(db);
        return 0;
    }

    sqlite3_bind_int(statement, 1, active);
    sqlite3_bind_int(statement, 2, number);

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
                             int *totalStudents, int *nextNumber)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *statement = NULL;

    if (students == NULL || totalStudents == NULL || nextNumber == NULL ||
        maxStudents <= 0)
    {
        return 0;
    }

    *totalStudents = 0;
    *nextNumber = 1;

    if (!openDatabase(&db))
        return 0;

    const char *sql =
        "SELECT number, token, active FROM students ORDER BY number;";

    if (sqlite3_prepare_v2(db, sql, -1, &statement, NULL) != SQLITE_OK)
    {
        printf("Prepare error (select): %s\n", sqlite3_errmsg(db));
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

        (*totalStudents)++;
    }

    if (rc != SQLITE_DONE)
    {
        printf("Step error (select): %s\n", sqlite3_errmsg(db));
        sqlite3_finalize(statement);
        sqlite3_close(db);
        return 0;
    }

    if (truncated)
    {
        printf("Warning: Database has more than %d records; only the first %d were loaded.\n",
               maxStudents, maxStudents);
    }

    *nextNumber = largestNumber + 1;

    sqlite3_finalize(statement);
    sqlite3_close(db);
    return 1;
}

int saveQueuePausedState(int paused)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *statement = NULL;

    if (!openDatabase(&db))
        return 0;

    const char *sql =
        "INSERT INTO queue_settings (key, value) VALUES ('paused', ?) "
        "ON CONFLICT(key) DO UPDATE SET value = excluded.value;";

    if (sqlite3_prepare_v2(db, sql, -1, &statement, NULL) != SQLITE_OK)
    {
        printf("Prepare error (save paused): %s\n", sqlite3_errmsg(db));
        sqlite3_close(db);
        return 0;
    }

    sqlite3_bind_text(statement, 1, paused ? "1" : "0", -1, SQLITE_STATIC);

    int stepResult = sqlite3_step(statement);
    if (stepResult != SQLITE_DONE)
    {
        printf("Step error (save paused): %s\n", sqlite3_errmsg(db));
    }

    sqlite3_finalize(statement);
    sqlite3_close(db);
    return stepResult == SQLITE_DONE;
}

int loadQueuePausedState(int *paused)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *statement = NULL;

    if (paused == NULL)
        return 0;

    *paused = 0;

    if (!openDatabase(&db))
        return 0;

    const char *sql =
        "SELECT value FROM queue_settings WHERE key = 'paused';";

    if (sqlite3_prepare_v2(db, sql, -1, &statement, NULL) != SQLITE_OK)
    {
        printf("Prepare error (load paused): %s\n", sqlite3_errmsg(db));
        sqlite3_close(db);
        return 0;
    }

    int rc = sqlite3_step(statement);
    if (rc == SQLITE_ROW)
    {
        const unsigned char *value = sqlite3_column_text(statement, 0);
        if (value != NULL && value[0] == '1')
            *paused = 1;
    }
    else if (rc != SQLITE_DONE)
    {
        printf("Step error (load paused): %s\n", sqlite3_errmsg(db));
        sqlite3_finalize(statement);
        sqlite3_close(db);
        return 0;
    }

    sqlite3_finalize(statement);
    sqlite3_close(db);
    return 1;
}
