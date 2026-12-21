
#ifndef QUEUE_H
#define QUEUE_H

#define MAX_STUDENTS 100
#define AVG_SERVICE_TIME 3

typedef struct
{
    int number;
    char token[10];
    int active;
} Student;

/* Existing queue functions */
void joinQueue(void);
void displayQueue(void);
void callNext(void);
void cancelToken(void);
void estimateWaitingTime(void);

/* Queue initialization */
int initializeQueue(void);

/* New functions for website API */
int createQueueToken(Student *created);
int getQueueStatus(int tokenNumber, Student *result, int *peopleAhead);

#endif
