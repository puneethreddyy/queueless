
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
        printf("\nQueue is full!\n");
        return;
    }

    students[totalStudents].number = nextNumber;

    generateToken(nextNumber, students[totalStudents].token);

    students[totalStudents].active = 1;

    printf("\nYour token is: %s\n",
           students[totalStudents].token);

    nextNumber++;
    totalStudents++;
}

void displayQueue()
{
    printf("\n===== CURRENT QUEUE =====\n");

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

    if (position == 1)
    {
        printf("No students waiting!\n");
    }
}

void callNext()
{
    for (int i = 0; i < totalStudents; i++)
    {
        if (students[i].active == 1)
        {
            printf("\nNow serving: %s\n",
                   students[i].token);

            students[i].active = 0;
            return;
        }
    }

    printf("\nNo students waiting!\n");
}

void cancelToken()
{
    int tokenNumber;
    int found = 0;

    printf("\nEnter token number to cancel (example: 2): ");

    if (scanf("%d", &tokenNumber) != 1)
    {
        printf("Invalid input!\n");
        return;
    }

    for (int i = 0; i < totalStudents; i++)
    {
        if (students[i].number == tokenNumber)
        {
            found = 1;

            if (students[i].active == 1)
            {
                students[i].active = 0;

                printf("\nToken %s cancelled successfully!\n",
                       students[i].token);
            }
            else
            {
                printf("\nThis token is already served or cancelled.\n");
            }

            break;
        }
    }

    if (found == 0)
    {
        printf("\nToken not found!\n");
    }
}

void estimateWaitingTime()
{
    int tokenNumber;
    int found = 0;
    int peopleAhead = 0;

    printf("\nEnter your token number (example: 3): ");

    if (scanf("%d", &tokenNumber) != 1)
    {
        printf("Invalid input!\n");
        return;
    }

    for (int i = 0; i < totalStudents; i++)
    {
        if (students[i].number == tokenNumber)
        {
            found = 1;

            if (students[i].active == 0)
            {
                printf("\nThis token is already served or cancelled.\n");
                return;
            }

            for (int j = 0; j < i; j++)
            {
                if (students[j].active == 1)
                {
                    peopleAhead++;
                }
            }

            int waitingTime = peopleAhead * AVG_SERVICE_TIME;

            printf("\n===== WAITING TIME ESTIMATE =====\n");
            printf("Your Token: %s\n", students[i].token);
            printf("People Ahead: %d\n", peopleAhead);
            printf("Average Service Time: %d minutes\n",
                   AVG_SERVICE_TIME);
            printf("Estimated Waiting Time: %d minutes\n",
                   waitingTime);

            return;
        }
    }

    if (found == 0)
    {
        printf("\nToken not found!\n");
    }
}
