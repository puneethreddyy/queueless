
#ifndef QUEUE_H
#define QUEUE_H

#define MAX_STUDENTS 100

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

#endif
