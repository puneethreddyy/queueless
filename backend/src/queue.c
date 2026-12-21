#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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

#define MIN_SAMPLE_SECONDS 30
#define MAX_SAMPLE_SECONDS 1800
#define MAX_ETA_SAMPLES    10

static int lockInitialized = 0;

static Student students[MAX_STUDENTS];
static int totalStudents = 0;
static int nextGlobalNumber = 1;

static ServiceInfo services[MAX_SERVICES];
static int totalServices = 0;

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

static const char *normalizeServiceCode(const char *code)
{
    if (code == NULL || code[0] == '\0')
        return "general";
    return code;
}

/* Caller must hold queueLock */
static int findServiceIndexLocked(const char *code)
{
    const char *target = normalizeServiceCode(code);
    for (int i = 0; i < totalServices; i++)
    {
        if (strcmp(services[i].code, target) == 0)
            return i;
    }
    return -1;
}

/* Caller must hold queueLock */
static int getNextServiceSeqLocked(const char *serviceCode)
{
    int maxSeq = 0;
    for (int i = 0; i < totalStudents; i++)
    {
        if (strcmp(students[i].serviceCode, serviceCode) == 0 &&
            students[i].serviceSeq > maxSeq)
        {
            maxSeq = students[i].serviceSeq;
        }
    }
    return maxSeq + 1;
}

/* Caller must hold queueLock. Counts waiting tokens in same service before index. */
static int countWaitingAheadLocked(const char *serviceCode, int index)
{
    int count = 0;
    for (int j = 0; j < index; j++)
    {
        if (strcmp(students[j].serviceCode, serviceCode) == 0 &&
            students[j].active == TOKEN_WAITING)
        {
            count++;
        }
    }
    return count;
}

static int compareLongLongAsc(const void *a, const void *b)
{
    long long va = *(const long long *)a;
    long long vb = *(const long long *)b;
    if (va < vb) return -1;
    if (va > vb) return 1;
    return 0;
}

/*
 * Caller must hold queueLock.
 * Smart waiting-time estimator (Phase 6):
 *   - Uses measured inter-service completion gaps (30s..30m) from this service.
 *   - Takes up to the 10 most recent valid gaps.
 *   - Falls back cleanly to baseAvgMinutes when fewer than 2 valid samples exist.
 *   - Accounts for activeCounters when computing final estimated wait.
 */
static void computeWaitEstimateLocked(int serviceIdx, WaitEstimateInfo *out)
{
    const ServiceInfo *svc = &services[serviceIdx];

    out->baseAvgMinutes = svc->baseAvgMinutes;
    out->activeCounters = svc->activeCounters > 0 ? svc->activeCounters : 1;
    out->avgMinutes = (double)svc->baseAvgMinutes;
    out->sampleCount = 0;
    out->isHistorical = 0;

    long long servedTimes[MAX_STUDENTS];
    int servedCount = 0;

    for (int i = 0; i < totalStudents; i++)
    {
        if (strcmp(students[i].serviceCode, svc->code) == 0 &&
            students[i].active == TOKEN_SERVED &&
            students[i].servedAt > 0)
        {
            servedTimes[servedCount++] = students[i].servedAt;
        }
    }

    if (servedCount < 2)
        return;

    qsort(servedTimes, (size_t)servedCount, sizeof(long long), compareLongLongAsc);

    double recentGaps[MAX_ETA_SAMPLES];
    int gapCount = 0;

    for (int i = servedCount - 1; i > 0 && gapCount < MAX_ETA_SAMPLES; i--)
    {
        long long diff = servedTimes[i] - servedTimes[i - 1];
        if (diff >= MIN_SAMPLE_SECONDS && diff <= MAX_SAMPLE_SECONDS)
        {
            recentGaps[gapCount++] = (double)diff / 60.0;
        }
    }

    if (gapCount < 2)
        return;

    double sum = 0.0;
    for (int i = 0; i < gapCount; i++)
        sum += recentGaps[i];

    /* Effective per-person pace already reflects parallel counter throughput */
    double observedMinutesPerToken = sum / (double)gapCount;
    out->avgMinutes = observedMinutesPerToken * (double)out->activeCounters;
    out->sampleCount = gapCount;
    out->isHistorical = 1;
}

int computeEstimatedWaitMinutes(int peopleAhead, const WaitEstimateInfo *info)
{
    if (peopleAhead <= 0 || info == NULL)
        return 0;

    int counters = info->activeCounters > 0 ? info->activeCounters : 1;
    double rawMinutes = ((double)peopleAhead * info->avgMinutes) / (double)counters;
    int rounded = (int)ceil(rawMinutes);
    return rounded < 1 ? 1 : rounded;
}

/* Initialize queue, services, and saved records */
int initializeQueue(void)
{
    initQueueLock();

    if (!initDatabase())
        return 0;

    lockQueue();
    int svcOk = loadServicesFromDatabase(services, MAX_SERVICES, &totalServices);
    int stuOk = loadStudentsFromDatabase(students, MAX_STUDENTS,
                                         &totalStudents, &nextGlobalNumber);
    int svcCount = totalServices;
    int stuCount = totalStudents;
    unlockQueue();

    if (!svcOk || !stuOk)
        return 0;

    printf("Loaded %d services and %d previous queue records.\n",
           svcCount, stuCount);
    return 1;
}

/* ---------- Service helpers ---------- */
int getServiceList(ServiceInfo outServices[], int maxOut, int *outCount)
{
    if (outServices == NULL || outCount == NULL || maxOut <= 0)
        return QUEUE_ERROR;

    lockQueue();
    int count = totalServices < maxOut ? totalServices : maxOut;
    for (int i = 0; i < count; i++)
        outServices[i] = services[i];
    *outCount = count;
    unlockQueue();

    return QUEUE_OK;
}

int findServiceByCode(const char *code, ServiceInfo *outService)
{
    if (outService == NULL)
        return 0;

    lockQueue();
    int idx = findServiceIndexLocked(code);
    if (idx >= 0)
        *outService = services[idx];
    unlockQueue();

    return idx >= 0;
}

int findServiceByPrefix(const char *prefix, ServiceInfo *outService)
{
    if (prefix == NULL || outService == NULL)
        return 0;

    int found = 0;
    lockQueue();
    for (int i = 0; i < totalServices; i++)
    {
        if (strcmp(services[i].prefix, prefix) == 0)
        {
            *outService = services[i];
            found = 1;
            break;
        }
    }
    unlockQueue();

    return found;
}

int setServiceCounters(const char *serviceCode, int activeCounters)
{
    if (activeCounters < 1 || activeCounters > 10)
        return QUEUE_ERROR;

    lockQueue();
    int idx = findServiceIndexLocked(serviceCode);
    if (idx < 0)
    {
        unlockQueue();
        return QUEUE_INVALID_SERVICE;
    }

    if (!updateServiceCountersInDatabase(services[idx].code, activeCounters))
    {
        unlockQueue();
        return QUEUE_ERROR;
    }

    services[idx].activeCounters = activeCounters;
    unlockQueue();
    return QUEUE_OK;
}

int getServiceWaitEstimate(const char *serviceCode, WaitEstimateInfo *outInfo)
{
    if (outInfo == NULL)
        return QUEUE_ERROR;

    lockQueue();
    int idx = findServiceIndexLocked(serviceCode);
    if (idx < 0)
    {
        unlockQueue();
        return QUEUE_INVALID_SERVICE;
    }
    computeWaitEstimateLocked(idx, outInfo);
    unlockQueue();
    return QUEUE_OK;
}

/* ---------- Core multi-service queue operations ---------- */
int createServiceTokenWithOwner(const char *serviceCode, int ownerUserId,
                                Student *created, int *peopleAhead,
                                int *estimatedWait,
                                WaitEstimateInfo *estimateInfo)
{
    if (created == NULL)
        return QUEUE_ERROR;

    lockQueue();

    int svcIdx = findServiceIndexLocked(serviceCode);
    if (svcIdx < 0)
    {
        unlockQueue();
        return QUEUE_INVALID_SERVICE;
    }

    if (services[svcIdx].paused)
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
    memset(&newStudent, 0, sizeof(newStudent));
    newStudent.number = nextGlobalNumber;
    newStudent.active = TOKEN_WAITING;
    snprintf(newStudent.serviceCode, sizeof(newStudent.serviceCode),
             "%s", services[svcIdx].code);
    newStudent.serviceSeq = getNextServiceSeqLocked(services[svcIdx].code);
    newStudent.joinedAt = (long long)time(NULL);
    newStudent.servedAt = 0;
    newStudent.counterId = 0;
    newStudent.ownerUserId = ownerUserId > 0 ? ownerUserId : 0;

    generateServiceToken(services[svcIdx].prefix, newStudent.serviceSeq,
                         newStudent.token, sizeof(newStudent.token));

    if (!saveStudentToDatabase(newStudent))
    {
        unlockQueue();
        return QUEUE_ERROR;
    }

    int ahead = countWaitingAheadLocked(services[svcIdx].code, totalStudents);

    WaitEstimateInfo est;
    computeWaitEstimateLocked(svcIdx, &est);

    students[totalStudents++] = newStudent;
    nextGlobalNumber++;

    *created = newStudent;
    if (peopleAhead != NULL)
        *peopleAhead = ahead;
    if (estimatedWait != NULL)
        *estimatedWait = computeEstimatedWaitMinutes(ahead, &est);
    if (estimateInfo != NULL)
        *estimateInfo = est;

    unlockQueue();
    return QUEUE_OK;
}

int createServiceToken(const char *serviceCode, Student *created,
                       int *peopleAhead, int *estimatedWait,
                       WaitEstimateInfo *estimateInfo)
{
    return createServiceTokenWithOwner(serviceCode, 0, created, peopleAhead,
                                       estimatedWait, estimateInfo);
}

int getTokenStatusByCode(const char *serviceCode, int serviceSeq,
                         Student *result, int *peopleAhead,
                         int *estimatedWait, WaitEstimateInfo *estimateInfo)
{
    if (result == NULL || peopleAhead == NULL || serviceSeq <= 0)
        return QUEUE_ERROR;

    *peopleAhead = 0;
    if (estimatedWait != NULL)
        *estimatedWait = 0;

    lockQueue();

    int svcIdx = findServiceIndexLocked(serviceCode);
    if (svcIdx < 0)
    {
        unlockQueue();
        return QUEUE_INVALID_SERVICE;
    }

    WaitEstimateInfo est;
    computeWaitEstimateLocked(svcIdx, &est);
    if (estimateInfo != NULL)
        *estimateInfo = est;

    const char *targetCode = services[svcIdx].code;

    for (int i = 0; i < totalStudents; i++)
    {
        if (strcmp(students[i].serviceCode, targetCode) == 0 &&
            students[i].serviceSeq == serviceSeq)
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
                int ahead = countWaitingAheadLocked(targetCode, i);
                *peopleAhead = ahead;
                if (estimatedWait != NULL)
                    *estimatedWait = computeEstimatedWaitMinutes(ahead, &est);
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

int cancelServiceToken(const char *serviceCode, int serviceSeq,
                       Student *cancelled)
{
    if (serviceSeq <= 0)
        return QUEUE_ERROR;

    lockQueue();

    int svcIdx = findServiceIndexLocked(serviceCode);
    if (svcIdx < 0)
    {
        unlockQueue();
        return QUEUE_INVALID_SERVICE;
    }

    const char *targetCode = services[svcIdx].code;

    for (int i = 0; i < totalStudents; i++)
    {
        if (strcmp(students[i].serviceCode, targetCode) == 0 &&
            students[i].serviceSeq == serviceSeq)
        {
            if (students[i].active == TOKEN_SERVED)
            {
                if (cancelled != NULL) *cancelled = students[i];
                unlockQueue();
                return QUEUE_ALREADY_SERVED;
            }
            if (students[i].active == TOKEN_CANCELLED)
            {
                if (cancelled != NULL) *cancelled = students[i];
                unlockQueue();
                return QUEUE_ALREADY_CANCELLED;
            }
            if (students[i].active != TOKEN_WAITING &&
                students[i].active != TOKEN_SKIPPED)
            {
                unlockQueue();
                return QUEUE_ERROR;
            }

            if (!updateStudentInDatabase(students[i].number, TOKEN_CANCELLED,
                                         0, 0))
            {
                unlockQueue();
                return QUEUE_ERROR;
            }

            students[i].active = TOKEN_CANCELLED;
            students[i].servedAt = 0;
            students[i].counterId = 0;
            if (cancelled != NULL)
                *cancelled = students[i];

            unlockQueue();
            return QUEUE_OK;
        }
    }

    unlockQueue();
    return QUEUE_NOT_FOUND;
}

int callNextForService(const char *serviceCode, int counterId, Student *called)
{
    if (called == NULL)
        return QUEUE_ERROR;

    lockQueue();

    int svcIdx = findServiceIndexLocked(serviceCode);
    if (svcIdx < 0)
    {
        unlockQueue();
        return QUEUE_INVALID_SERVICE;
    }

    int safeCounter = counterId;
    if (safeCounter < 1 || safeCounter > services[svcIdx].activeCounters)
        safeCounter = 1;

    const char *targetCode = services[svcIdx].code;
    long long now = (long long)time(NULL);

    for (int i = 0; i < totalStudents; i++)
    {
        if (strcmp(students[i].serviceCode, targetCode) == 0 &&
            students[i].active == TOKEN_WAITING)
        {
            if (!updateStudentInDatabase(students[i].number, TOKEN_SERVED,
                                         now, safeCounter))
            {
                unlockQueue();
                return QUEUE_ERROR;
            }

            students[i].active = TOKEN_SERVED;
            students[i].servedAt = now;
            students[i].counterId = safeCounter;
            *called = students[i];

            unlockQueue();
            return QUEUE_OK;
        }
    }

    unlockQueue();
    return QUEUE_EMPTY;
}

int serveServiceToken(const char *serviceCode, int serviceSeq,
                      int counterId, Student *served)
{
    if (serviceSeq <= 0)
        return QUEUE_ERROR;

    lockQueue();

    int svcIdx = findServiceIndexLocked(serviceCode);
    if (svcIdx < 0)
    {
        unlockQueue();
        return QUEUE_INVALID_SERVICE;
    }

    int safeCounter = counterId;
    if (safeCounter < 1 || safeCounter > services[svcIdx].activeCounters)
        safeCounter = 1;

    const char *targetCode = services[svcIdx].code;
    long long now = (long long)time(NULL);

    for (int i = 0; i < totalStudents; i++)
    {
        if (strcmp(students[i].serviceCode, targetCode) == 0 &&
            students[i].serviceSeq == serviceSeq)
        {
            if (students[i].active == TOKEN_SERVED)
            {
                if (served != NULL) *served = students[i];
                unlockQueue();
                return QUEUE_ALREADY_SERVED;
            }
            if (students[i].active == TOKEN_CANCELLED)
            {
                if (served != NULL) *served = students[i];
                unlockQueue();
                return QUEUE_ALREADY_CANCELLED;
            }
            if (students[i].active != TOKEN_WAITING &&
                students[i].active != TOKEN_SKIPPED)
            {
                unlockQueue();
                return QUEUE_ERROR;
            }

            if (!updateStudentInDatabase(students[i].number, TOKEN_SERVED,
                                         now, safeCounter))
            {
                unlockQueue();
                return QUEUE_ERROR;
            }

            students[i].active = TOKEN_SERVED;
            students[i].servedAt = now;
            students[i].counterId = safeCounter;
            if (served != NULL)
                *served = students[i];

            unlockQueue();
            return QUEUE_OK;
        }
    }

    unlockQueue();
    return QUEUE_NOT_FOUND;
}

int skipServiceToken(const char *serviceCode, int serviceSeq, Student *skipped)
{
    if (serviceSeq <= 0)
        return QUEUE_ERROR;

    lockQueue();

    int svcIdx = findServiceIndexLocked(serviceCode);
    if (svcIdx < 0)
    {
        unlockQueue();
        return QUEUE_INVALID_SERVICE;
    }

    const char *targetCode = services[svcIdx].code;

    for (int i = 0; i < totalStudents; i++)
    {
        if (strcmp(students[i].serviceCode, targetCode) == 0 &&
            students[i].serviceSeq == serviceSeq)
        {
            if (students[i].active == TOKEN_SERVED)
            {
                if (skipped != NULL) *skipped = students[i];
                unlockQueue();
                return QUEUE_ALREADY_SERVED;
            }
            if (students[i].active == TOKEN_CANCELLED)
            {
                if (skipped != NULL) *skipped = students[i];
                unlockQueue();
                return QUEUE_ALREADY_CANCELLED;
            }
            if (students[i].active == TOKEN_SKIPPED)
            {
                if (skipped != NULL) *skipped = students[i];
                unlockQueue();
                return QUEUE_ALREADY_SKIPPED;
            }
            if (students[i].active != TOKEN_WAITING)
            {
                unlockQueue();
                return QUEUE_ERROR;
            }

            if (!updateStudentInDatabase(students[i].number, TOKEN_SKIPPED,
                                         0, 0))
            {
                unlockQueue();
                return QUEUE_ERROR;
            }

            students[i].active = TOKEN_SKIPPED;
            students[i].servedAt = 0;
            students[i].counterId = 0;
            if (skipped != NULL)
                *skipped = students[i];

            unlockQueue();
            return QUEUE_OK;
        }
    }

    unlockQueue();
    return QUEUE_NOT_FOUND;
}

int setServicePaused(const char *serviceCode, int paused)
{
    int normalized = paused ? 1 : 0;

    lockQueue();
    int idx = findServiceIndexLocked(serviceCode);
    if (idx < 0)
    {
        unlockQueue();
        return QUEUE_INVALID_SERVICE;
    }

    if (!updateServicePausedInDatabase(services[idx].code, normalized))
    {
        unlockQueue();
        return QUEUE_ERROR;
    }

    services[idx].paused = normalized;
    unlockQueue();
    return QUEUE_OK;
}

int isServicePaused(const char *serviceCode)
{
    lockQueue();
    int idx = findServiceIndexLocked(serviceCode);
    int state = idx >= 0 ? services[idx].paused : 0;
    unlockQueue();
    return state;
}

int getServiceQueueSnapshot(const char *serviceCode,
                            Student outStudents[], int maxOut,
                            int *outCount, int *outPaused,
                            ServiceInfo *outService,
                            WaitEstimateInfo *outEstimate)
{
    if (outStudents == NULL || outCount == NULL || outPaused == NULL ||
        maxOut <= 0)
    {
        return QUEUE_ERROR;
    }

    lockQueue();
    int svcIdx = findServiceIndexLocked(serviceCode);
    if (svcIdx < 0)
    {
        unlockQueue();
        return QUEUE_INVALID_SERVICE;
    }

    const char *targetCode = services[svcIdx].code;
    int copied = 0;

    for (int i = 0; i < totalStudents && copied < maxOut; i++)
    {
        if (strcmp(students[i].serviceCode, targetCode) == 0)
        {
            outStudents[copied++] = students[i];
        }
    }

    *outCount = copied;
    *outPaused = services[svcIdx].paused;
    if (outService != NULL)
        *outService = services[svcIdx];
    if (outEstimate != NULL)
        computeWaitEstimateLocked(svcIdx, outEstimate);

    unlockQueue();
    return QUEUE_OK;
}

/* ---------- Legacy "general" wrappers ---------- */
int createQueueToken(Student *created, int *peopleAhead)
{
    return createServiceToken("general", created, peopleAhead, NULL, NULL);
}

int getQueueStatus(int tokenNumber, Student *result, int *peopleAhead)
{
    return getTokenStatusByCode("general", tokenNumber, result,
                                peopleAhead, NULL, NULL);
}

int cancelQueueToken(int tokenNumber, Student *cancelled)
{
    return cancelServiceToken("general", tokenNumber, cancelled);
}

int callNextToken(Student *called)
{
    return callNextForService("general", 1, called);
}

int serveQueueToken(int tokenNumber, Student *served)
{
    return serveServiceToken("general", tokenNumber, 1, served);
}

int skipQueueToken(int tokenNumber, Student *skipped)
{
    return skipServiceToken("general", tokenNumber, skipped);
}

int setQueuePaused(int paused)
{
    return setServicePaused("general", paused);
}

int isQueuePaused(void)
{
    return isServicePaused("general");
}

int getQueueSnapshot(Student outStudents[], int maxOut,
                     int *outCount, int *outPaused)
{
    return getServiceQueueSnapshot("general", outStudents, maxOut,
                                   outCount, outPaused, NULL, NULL);
}

/* ---------- Console App Functions ---------- */
void joinQueue(void)
{
    Student newStudent;
    int peopleAhead = 0;
    int waitMinutes = 0;

    int rc = createServiceToken("general", &newStudent, &peopleAhead,
                                &waitMinutes, NULL);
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
    printf("Estimated Waiting Time: %d minutes\n", waitMinutes);
}

void displayQueue(void)
{
    printf("\n===== CURRENT QUEUE (General) =====\n");

    int position = 1;

    lockQueue();
    int idx = findServiceIndexLocked("general");
    if (idx >= 0 && services[idx].paused)
        printf("[QUEUE IS PAUSED]\n");

    for (int i = 0; i < totalStudents; i++)
    {
        if (strcmp(students[i].serviceCode, "general") == 0 &&
            students[i].active == TOKEN_WAITING)
        {
            printf("Position %d: %s\n", position, students[i].token);
            position++;
        }
    }
    unlockQueue();

    if (position == 1)
        printf("Queue is empty!\n");
}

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

    printf("\nNow serving: %s (Counter %d, status updated to served)\n",
           called.token, called.counterId);
}

void cancelToken(void)
{
    int tokenNumber;

    printf("\nEnter QL token number to cancel (example: 3): ");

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

void estimateWaitingTime(void)
{
    int tokenNumber;

    printf("\nEnter QL token number (example: 3): ");

    if (scanf("%d", &tokenNumber) != 1 || tokenNumber <= 0)
    {
        printf("Invalid input!\n");
        clearInputBuffer();
        return;
    }

    int peopleAhead = 0;
    int waitMinutes = 0;
    Student result;
    WaitEstimateInfo est;

    int status = getTokenStatusByCode("general", tokenNumber, &result,
                                      &peopleAhead, &waitMinutes, &est);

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
    printf("Active Counters: %d\n", est.activeCounters);
    printf("Avg Service Time: %.1f minutes (%s)\n",
           est.avgMinutes, est.isHistorical ? "historical" : "baseline");
    printf("Estimated Waiting Time: %d minutes\n", waitMinutes);
}
