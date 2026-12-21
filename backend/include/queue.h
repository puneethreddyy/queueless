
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

void joinQueue();
void displayQueue();
void callNext();
void cancelToken();
void estimateWaitingTime();

#endif
