#include <stdio.h>
#include "queue.h"
#include "token.h"

Student students[MAX_STUDENTS];

int totalStudents = 0;
int nextNumber = 1;

void joinQueue()
{
    if (totalStudents >= MAX_STUDENTS)
    {
        printf("Queue is full!\n");
        return;
    }

    students[totalStudents].number = nextNumber;

    generateToken(nextNumber, students[totalStudents].token);

    students[totalStudents].active = 1;

    printf("\nYour token is: %s\n", students[totalStudents].token);

    nextNumber++;
    totalStudents++;
}

void displayQueue()
{
    printf("\n----- CURRENT QUEUE -----\n");

    int position = 1;

    for (int i = 0; i < totalStudents; i++)
    {
        if (students[i].active == 1)
        {
            printf("%s - Position: %d\n",
                   students[i].token, position);

            position++;
        }
    }
}

void callNext()
{
    for (int i = 0; i < totalStudents; i++)
    {
        if (students[i].active == 1)
        {
            printf("\nNow serving: %s\n", students[i].token);

            students[i].active = 0;
            return;
        }
    }

    printf("\nNo students waiting!\n");
}