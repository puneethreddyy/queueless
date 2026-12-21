
#include <stdio.h>
#include <sqlite3.h>
#include "database.h"

#define DATABASE_PATH "database/queueless.db"

int initDatabase(void)
{
    sqlite3 *db;
    char *errorMessage = NULL;

    if (sqlite3_open(DATABASE_PATH, &db) != SQLITE_OK)
    {
        printf("Database error: %s\n", sqlite3_errmsg(db));
        sqlite3_close(db);
        return 0;
    }

    const char *sql =
        "CREATE TABLE IF NOT EXISTS students ("
        "number INTEGER PRIMARY KEY,"
        "token TEXT NOT NULL,"
        "active INTEGER NOT NULL);";

    if (sqlite3_exec(db, sql, NULL, NULL, &errorMessage) != SQLITE_OK)
    {
        printf("SQL error: %s\n", errorMessage);
        sqlite3_free(errorMessage);
        sqlite3_close(db);
        return 0;
    }

    sqlite3_close(db);
    printf("Database connected successfully!\n");
    return 1;
}

int saveStudentToDatabase(Student student)
{
    sqlite3 *db;
    sqlite3_stmt *statement;

    if (sqlite3_open(DATABASE_PATH, &db) != SQLITE_OK)
        return 0;

    const char *sql =
        "INSERT INTO students (number, token, active) VALUES (?, ?, ?);";

    sqlite3_prepare_v2(db, sql, -1, &statement, NULL);
    sqlite3_bind_int(statement, 1, student.number);
    sqlite3_bind_text(statement, 2, student.token, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(statement, 3, student.active);

    int result = sqlite3_step(statement) == SQLITE_DONE;

    sqlite3_finalize(statement);
    sqlite3_close(db);
    return result;
}

int updateStudentInDatabase(int number, int active)
{
    sqlite3 *db;
    sqlite3_stmt *statement;

    if (sqlite3_open(DATABASE_PATH, &db) != SQLITE_OK)
        return 0;

    const char *sql =
        "UPDATE students SET active = ? WHERE number = ?;";

    sqlite3_prepare_v2(db, sql, -1, &statement, NULL);
    sqlite3_bind_int(statement, 1, active);
    sqlite3_bind_int(statement, 2, number);

    int result = sqlite3_step(statement) == SQLITE_DONE;

    sqlite3_finalize(statement);
    sqlite3_close(db);
    return result;
}

int loadStudentsFromDatabase(Student students[], int maxStudents,
                             int *totalStudents, int *nextNumber)
{
    sqlite3 *db;
    sqlite3_stmt *statement;

    *totalStudents = 0;
    *nextNumber = 1;

    if (sqlite3_open(DATABASE_PATH, &db) != SQLITE_OK)
        return 0;

    const char *sql =
        "SELECT number, token, active FROM students ORDER BY number;";

    if (sqlite3_prepare_v2(db, sql, -1, &statement, NULL) != SQLITE_OK)
    {
        sqlite3_close(db);
        return 0;
    }

    int largestNumber = 0;

    while (sqlite3_step(statement) == SQLITE_ROW &&
           *totalStudents < maxStudents)
    {
        Student *student = &students[*totalStudents];

        student->number = sqlite3_column_int(statement, 0);

        const unsigned char *token = sqlite3_column_text(statement, 1);
        snprintf(student->token, sizeof(student->token), "%s",
                 token ? (const char *)token : "");

        student->active = sqlite3_column_int(statement, 2);

        if (student->number > largestNumber)
            largestNumber = student->number;

        (*totalStudents)++;
    }

    *nextNumber = largestNumber + 1;

    sqlite3_finalize(statement);
    sqlite3_close(db);
    return 1;
}
data