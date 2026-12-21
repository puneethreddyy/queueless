#ifndef QUEUE_H
#define QUEUE_H

#define MAX_STUDENTS 100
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

typedef struct
{
    int number;
    char token[16];
    int active;
} Student;

/* Existing console queue functions */
void joinQueue(void);
void displayQueue(void);
void callNext(void);
void cancelToken(void);
void estimateWaitingTime(void);

/* Queue initialization */
int initializeQueue(void);

/* Shared core functions (used by both console app and HTTP API) */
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
