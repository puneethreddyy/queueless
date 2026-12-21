#include <stdio.h>
#include "queue.h"
#include "token.h"
#include "database.h"

#ifdef _WIN32
#include <windows.h>
static CRITICAL_SECTION queueLock;
#else
#include <pthread.h>
static pthread_mutex_t queueLock = PTHREAD_MUTEX_INITIALIZER;
#endif

static int lockInitialized = 0;

static Student students[MAX_STUDENTS];
static int totalStudents = 0;
static int nextNumber = 1;
static int queuePaused = 0;

static void initQueueLock(void)
{
    if (!lockInitialized)
    {
#ifdef _WIN32
        InitializeCriticalSection(&queueLock);
#endif
        lockInitialized = 1;
    }
}

static void lockQueue(void)
{
    if (!lockInitialized)
        return;

#ifdef _WIN32
    EnterCriticalSection(&queueLock);
#else
    pthread_mutex_lock(&queueLock);
#endif
}

static void unlockQueue(void)
{
    if (!lockInitialized)
        return;

#ifdef _WIN32
    LeaveCriticalSection(&queueLock);
#else
    pthread_mutex_unlock(&queueLock);
#endif
}

static void clearInputBuffer(void)
{
    int ch;
    while ((ch = getchar()) != '\n' && ch != EOF)
    {
    }
}

/* Caller must hold queueLock. Counts waiting tokens strictly before index. */
static int countWaitingAheadLocked(int index)
{
    int count = 0;

    for (int j = 0; j < index; j++)
    {
        if (students[j].active == TOKEN_WAITING)
            count++;
    }

    return count;
}

/* Initialize queue and load saved records and pause state */
int initializeQueue(void)
{
    initQueueLock();

    if (!initDatabase())
        return 0;

    lockQueue();
    int loaded = loadStudentsFromDatabase(students, MAX_STUDENTS,
                                          &totalStudents, &nextNumber);
    int pausedOk = loadQueuePausedState(&queuePaused);
    int loadedCount = totalStudents;
    int pausedState = queuePaused;
    unlockQueue();

    if (!loaded || !pausedOk)
        return 0;

    printf("Loaded %d previous queue records. Queue state: %s.\n",
           loadedCount, pausedState ? "PAUSED" : "OPEN");
    return 1;
}

/* Generate a new token, save it to SQLite, and return people ahead */
int createQueueToken(Student *created, int *peopleAhead)
{
    if (created == NULL)
        return QUEUE_ERROR;

    lockQueue();

    if (queuePaused)
    {
        unlockQueue();
        return QUEUE_PAUSED;
    }

    if (totalStudents >= MAX_STUDENTS)
    {
        unlockQueue();
        return QUEUE_FULL;
    }

    Student newStudent;
    newStudent.number = nextNumber;
    newStudent.active = TOKEN_WAITING;

    generateToken(newStudent.number, newStudent.token,
                  sizeof(newStudent.token));

    if (!saveStudentToDatabase(newStudent))
    {
        unlockQueue();
        return QUEUE_ERROR;
    }

    int ahead = countWaitingAheadLocked(totalStudents);

    students[totalStudents++] = newStudent;
    nextNumber++;

    *created = newStudent;
    if (peopleAhead != NULL)
        *peopleAhead = ahead;

    unlockQueue();
    return QUEUE_OK;
}

/* Get token status and count active (waiting) tokens ahead */
int getQueueStatus(int tokenNumber, Student *result, int *peopleAhead)
{
    if (result == NULL || peopleAhead == NULL || tokenNumber <= 0)
        return QUEUE_ERROR;

    *peopleAhead = 0;

    lockQueue();

    for (int i = 0; i < totalStudents; i++)
    {
        if (students[i].number == tokenNumber)
        {
            *result = students[i];

            if (students[i].active == TOKEN_SERVED)
            {
                unlockQueue();
                return QUEUE_ALREADY_SERVED;
            }

            if (students[i].active == TOKEN_CANCELLED)
            {
                unlockQueue();
                return QUEUE_ALREADY_CANCELLED;
            }

            if (students[i].active == TOKEN_SKIPPED)
            {
                unlockQueue();
                return QUEUE_ALREADY_SKIPPED;
            }

            if (students[i].active == TOKEN_WAITING)
            {
                *peopleAhead = countWaitingAheadLocked(i);
                unlockQueue();
                return QUEUE_OK;
            }

            unlockQueue();
            return QUEUE_ERROR;
        }
    }

    unlockQueue();
    return QUEUE_NOT_FOUND;
}

/* Cancel a waiting or skipped token and persist TOKEN_CANCELLED in SQLite */
int cancelQueueToken(int tokenNumber, Student *cancelled)
{
    if (tokenNumber <= 0)
        return QUEUE_ERROR;

    lockQueue();

    for (int i = 0; i < totalStudents; i++)
    {
        if (students[i].number == tokenNumber)
        {
            if (students[i].active == TOKEN_SERVED)
            {
                if (cancelled != NULL)
                    *cancelled = students[i];
                unlockQueue();
                return QUEUE_ALREADY_SERVED;
            }

            if (students[i].active == TOKEN_CANCELLED)
            {
                if (cancelled != NULL)
                    *cancelled = students[i];
                unlockQueue();
                return QUEUE_ALREADY_CANCELLED;
            }

            if (students[i].active != TOKEN_WAITING &&
                students[i].active != TOKEN_SKIPPED)
            {
                unlockQueue();
                return QUEUE_ERROR;
            }

            if (!updateStudentInDatabase(tokenNumber, TOKEN_CANCELLED))
            {
                unlockQueue();
                return QUEUE_ERROR;
            }

            students[i].active = TOKEN_CANCELLED;

            if (cancelled != NULL)
                *cancelled = students[i];

            unlockQueue();
            return QUEUE_OK;
        }
    }

    unlockQueue();
    return QUEUE_NOT_FOUND;
}

/* Call the first waiting token and mark it TOKEN_SERVED in SQLite */
int callNextToken(Student *called)
{
    if (called == NULL)
        return QUEUE_ERROR;

    lockQueue();

    for (int i = 0; i < totalStudents; i++)
    {
        if (students[i].active == TOKEN_WAITING)
        {
            if (!updateStudentInDatabase(students[i].number, TOKEN_SERVED))
            {
                unlockQueue();
                return QUEUE_ERROR;
            }

            students[i].active = TOKEN_SERVED;
            *called = students[i];

            unlockQueue();
            return QUEUE_OK;
        }
    }

    unlockQueue();
    return QUEUE_EMPTY;
}

/* Serve a specific waiting or skipped token */
int serveQueueToken(int tokenNumber, Student *served)
{
    if (tokenNumber <= 0)
        return QUEUE_ERROR;

    lockQueue();

    for (int i = 0; i < totalStudents; i++)
    {
        if (students[i].number == tokenNumber)
        {
            if (students[i].active == TOKEN_SERVED)
            {
                if (served != NULL)
                    *served = students[i];
                unlockQueue();
                return QUEUE_ALREADY_SERVED;
            }

            if (students[i].active == TOKEN_CANCELLED)
            {
                if (served != NULL)
                    *served = students[i];
                unlockQueue();
                return QUEUE_ALREADY_CANCELLED;
            }

            if (students[i].active != TOKEN_WAITING &&
                students[i].active != TOKEN_SKIPPED)
            {
                unlockQueue();
                return QUEUE_ERROR;
            }

            if (!updateStudentInDatabase(tokenNumber, TOKEN_SERVED))
            {
                unlockQueue();
                return QUEUE_ERROR;
            }

            students[i].active = TOKEN_SERVED;

            if (served != NULL)
                *served = students[i];

            unlockQueue();
            return QUEUE_OK;
        }
    }

    unlockQueue();
    return QUEUE_NOT_FOUND;
}

/* Skip a waiting token so the next student moves forward */
int skipQueueToken(int tokenNumber, Student *skipped)
{
    if (tokenNumber <= 0)
        return QUEUE_ERROR;

    lockQueue();

    for (int i = 0; i < totalStudents; i++)
    {
        if (students[i].number == tokenNumber)
        {
            if (students[i].active == TOKEN_SERVED)
            {
                if (skipped != NULL)
                    *skipped = students[i];
                unlockQueue();
                return QUEUE_ALREADY_SERVED;
            }

            if (students[i].active == TOKEN_CANCELLED)
            {
                if (skipped != NULL)
                    *skipped = students[i];
                unlockQueue();
                return QUEUE_ALREADY_CANCELLED;
            }

            if (students[i].active == TOKEN_SKIPPED)
            {
                if (skipped != NULL)
                    *skipped = students[i];
                unlockQueue();
                return QUEUE_ALREADY_SKIPPED;
            }

            if (students[i].active != TOKEN_WAITING)
            {
                unlockQueue();
                return QUEUE_ERROR;
            }

            if (!updateStudentInDatabase(tokenNumber, TOKEN_SKIPPED))
            {
                unlockQueue();
                return QUEUE_ERROR;
            }

            students[i].active = TOKEN_SKIPPED;

            if (skipped != NULL)
                *skipped = students[i];

            unlockQueue();
            return QUEUE_OK;
        }
    }

    unlockQueue();
    return QUEUE_NOT_FOUND;
}

/* Pause or resume accepting new queue tokens (persisted in SQLite) */
int setQueuePaused(int paused)
{
    int normalized = paused ? 1 : 0;

    lockQueue();
    if (!saveQueuePausedState(normalized))
    {
        unlockQueue();
        return QUEUE_ERROR;
    }

    queuePaused = normalized;
    unlockQueue();
    return QUEUE_OK;
}

int isQueuePaused(void)
{
    lockQueue();
    int state = queuePaused;
    unlockQueue();
    return state;
}

/* Copy current queue records safely under lock for API responses */
int getQueueSnapshot(Student outStudents[], int maxOut,
                     int *outCount, int *outPaused)
{
    if (outStudents == NULL || outCount == NULL || outPaused == NULL ||
        maxOut <= 0)
    {
        return QUEUE_ERROR;
    }

    lockQueue();
    int count = totalStudents < maxOut ? totalStudents : maxOut;
    for (int i = 0; i < count; i++)
    {
        outStudents[i] = students[i];
    }
    *outCount = count;
    *outPaused = queuePaused;
    unlockQueue();

    return QUEUE_OK;
}

/* Join queue using console */
void joinQueue(void)
{
    Student newStudent;
    int peopleAhead = 0;

    int rc = createQueueToken(&newStudent, &peopleAhead);
    if (rc == QUEUE_PAUSED)
    {
        printf("Queue is currently paused by staff.\n");
        return;
    }

    if (rc == QUEUE_FULL)
    {
        printf("Queue is full! Please try again later.\n");
        return;
    }

    if (rc != QUEUE_OK)
    {
        printf("Could not create token. Database may be unavailable!\n");
        return;
    }

    printf("\nYour token is: %s\n", newStudent.token);
    printf("People Ahead: %d\n", peopleAhead);
    printf("Estimated Waiting Time: %d minutes\n",
           peopleAhead * AVG_SERVICE_TIME);
}

/* Display active queue */
void displayQueue(void)
{
    printf("\n===== CURRENT QUEUE =====\n");

    int position = 1;

    lockQueue();
    if (queuePaused)
        printf("[QUEUE IS PAUSED]\n");

    for (int i = 0; i < totalStudents; i++)
    {
        if (students[i].active == TOKEN_WAITING)
        {
            printf("Position %d: %s\n", position, students[i].token);
            position++;
        }
    }
    unlockQueue();

    if (position == 1)
        printf("Queue is empty!\n");
}

/* Call next student using console */
void callNext(void)
{
    Student called;
    int rc = callNextToken(&called);

    if (rc == QUEUE_EMPTY)
    {
        printf("\nNo students in queue!\n");
        return;
    }

    if (rc != QUEUE_OK)
    {
        printf("\nDatabase update failed!\n");
        return;
    }

    printf("\nNow serving: %s (status updated to served)\n", called.token);
}

/* Cancel token using console */
void cancelToken(void)
{
    int tokenNumber;

    printf("\nEnter token number to cancel (example: 3): ");

    if (scanf("%d", &tokenNumber) != 1 || tokenNumber <= 0)
    {
        printf("Invalid input!\n");
        clearInputBuffer();
        return;
    }

    Student cancelled;
    int rc = cancelQueueToken(tokenNumber, &cancelled);

    if (rc == QUEUE_NOT_FOUND)
        printf("Token not found!\n");
    else if (rc == QUEUE_ALREADY_SERVED)
        printf("Token %s has already been served!\n", cancelled.token);
    else if (rc == QUEUE_ALREADY_CANCELLED)
        printf("Token %s is already cancelled!\n", cancelled.token);
    else if (rc == QUEUE_ERROR)
        printf("Database update failed!\n");
    else
        printf("Token %s cancelled successfully!\n", cancelled.token);
}

/* Estimate waiting time using console */
void estimateWaitingTime(void)
{
    int tokenNumber;

    printf("\nEnter token number (example: 3): ");

    if (scanf("%d", &tokenNumber) != 1 || tokenNumber <= 0)
    {
        printf("Invalid input!\n");
        clearInputBuffer();
        return;
    }

    int peopleAhead = 0;
    Student result;

    int status = getQueueStatus(tokenNumber, &result, &peopleAhead);

    if (status == QUEUE_NOT_FOUND)
    {
        printf("Token not found!\n");
        return;
    }

    if (status == QUEUE_ALREADY_SERVED)
    {
        printf("Token %s has already been served!\n", result.token);
        return;
    }

    if (status == QUEUE_ALREADY_CANCELLED)
    {
        printf("Token %s has already been cancelled!\n", result.token);
        return;
    }

    if (status == QUEUE_ALREADY_SKIPPED)
    {
        printf("Token %s was skipped by staff. Please check at the counter!\n",
               result.token);
        return;
    }

    if (status != QUEUE_OK)
    {
        printf("Could not read token status!\n");
        return;
    }

    printf("\n===== WAITING TIME ESTIMATE =====\n");
    printf("Your Token: %s\n", result.token);
    printf("People Ahead: %d\n", peopleAhead);
    printf("Average Service Time: %d minutes\n", AVG_SERVICE_TIME);
    printf("Estimated Waiting Time: %d minutes\n",
           peopleAhead * AVG_SERVICE_TIME);
}
