#ifndef QUEUE_H
#define QUEUE_H

#define MAX_STUDENTS 1000
#define MAX_SERVICES 16
#define AVG_SERVICE_TIME 3

/* Token lifecycle states stored in SQLite `students.active` column */
#define TOKEN_CANCELLED 0
#define TOKEN_WAITING   1
#define TOKEN_SERVED    2
#define TOKEN_SKIPPED   3

/* Queue lookup and action result codes */
#define QUEUE_ERROR            -1
#define QUEUE_NOT_FOUND         0
#define QUEUE_OK                1
#define QUEUE_ALREADY_SERVED    2
#define QUEUE_ALREADY_CANCELLED 3
#define QUEUE_FULL              4
#define QUEUE_EMPTY             5
#define QUEUE_ALREADY_SKIPPED   6
#define QUEUE_PAUSED            7
#define QUEUE_INVALID_SERVICE   8

typedef struct
{
    char code[24];
    char prefix[8];
    char name[64];
    char description[160];
    int baseAvgMinutes;
    int activeCounters;
    int paused;
} ServiceInfo;

typedef struct
{
    int number;              /* Global unique SQLite PRIMARY KEY */
    char token[16];          /* e.g. QL001, CN001, XR001 */
    int active;              /* TOKEN_CANCELLED / WAITING / SERVED / SKIPPED */
    char serviceCode[24];    /* e.g. general, canteen, xerox, admin, library */
    int serviceSeq;          /* Per-service sequence number */
    long long joinedAt;      /* Unix timestamp (seconds) */
    long long servedAt;      /* Unix timestamp (seconds), 0 if not served */
    int counterId;           /* Counter number that served token (1..N) */
    int ownerUserId;         /* Owning user id (0 = anonymous/legacy local) */
} Student;

typedef struct
{
    double avgMinutes;       /* Effective average minutes per person */
    int sampleCount;         /* Number of valid inter-service samples used */
    int isHistorical;        /* 1 = measured from served history, 0 = baseline */
    int activeCounters;
    int baseAvgMinutes;
} WaitEstimateInfo;

/* Existing console queue functions (operate on default "general" service) */
void joinQueue(void);
void displayQueue(void);
void callNext(void);
void cancelToken(void);
void estimateWaitingTime(void);

/* Queue initialization */
int initializeQueue(void);

/* Service discovery and configuration */
int getServiceList(ServiceInfo outServices[], int maxOut, int *outCount);
int findServiceByCode(const char *code, ServiceInfo *outService);
int findServiceByPrefix(const char *prefix, ServiceInfo *outService);
int setServiceCounters(const char *serviceCode, int activeCounters);

/* Multi-service core functions */
int createServiceTokenWithOwner(const char *serviceCode, int ownerUserId,
                                Student *created, int *peopleAhead,
                                int *estimatedWait,
                                WaitEstimateInfo *estimateInfo);
int createServiceToken(const char *serviceCode, Student *created,
                       int *peopleAhead, int *estimatedWait,
                       WaitEstimateInfo *estimateInfo);
int getTokenStatusByCode(const char *serviceCode, int serviceSeq,
                         Student *result, int *peopleAhead,
                         int *estimatedWait, WaitEstimateInfo *estimateInfo);
int cancelServiceToken(const char *serviceCode, int serviceSeq,
                       Student *cancelled);
int callNextForService(const char *serviceCode, int counterId,
                       Student *called);
int serveServiceToken(const char *serviceCode, int serviceSeq,
                      int counterId, Student *served);
int skipServiceToken(const char *serviceCode, int serviceSeq,
                     Student *skipped);
int setServicePaused(const char *serviceCode, int paused);
int isServicePaused(const char *serviceCode);
int getServiceWaitEstimate(const char *serviceCode,
                           WaitEstimateInfo *outInfo);
int computeEstimatedWaitMinutes(int peopleAhead, const WaitEstimateInfo *info);
int getServiceQueueSnapshot(const char *serviceCode,
                            Student outStudents[], int maxOut,
                            int *outCount, int *outPaused,
                            ServiceInfo *outService,
                            WaitEstimateInfo *outEstimate);

/* Legacy "general" wrappers kept for console app and backward compatibility */
int createQueueToken(Student *created, int *peopleAhead);
int getQueueStatus(int tokenNumber, Student *result, int *peopleAhead);
int cancelQueueToken(int tokenNumber, Student *cancelled);
int callNextToken(Student *called);
int serveQueueToken(int tokenNumber, Student *served);
int skipQueueToken(int tokenNumber, Student *skipped);
int setQueuePaused(int paused);
int isQueuePaused(void);
int getQueueSnapshot(Student outStudents[], int maxOut,
                     int *outCount, int *outPaused);

#endif
