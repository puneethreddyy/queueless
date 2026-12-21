
#include <stdio.h>
#include "queue.h"
#include "token.h"
#include "database.h"

Student students[MAX_STUDENTS];
int totalStudents = 0;
int nextNumber = 1;

int initializeQueue(void)
{
    if (!initDatabase())
        return 0;

    if (!loadStudentsFromDatabase(students, MAX_STUDENTS,
                                  &totalStudents, &nextNumber))
        return 0;

    printf("Loaded %d previous queue records.\n", totalStudents);
    return 1;
}

void joinQueue(void)
{
    if (totalStudents >= MAX_STUDENTS)
    {
        printf("Queue storage is full!\n");
        return;
    }

    Student newStudent;
    newStudent.number = nextNumber++;
    newStudent.active = 1;

    generateToken(newStudent.number, newStudent.token);

    if (!saveStudentToDatabase(newStudent))
    {
        printf("Could not save token to database!\n");
        nextNumber--;
        return;
    }

    students[totalStudents++] = newStudent;

    printf("\nYour token is: %s\n", newStudent.token);
}

void displayQueue(void)
{
    printf("\n===== CURRENT QUEUE =====\n");

    int position = 1;

    for (int i = 0; i < totalStudents; i++)
    {
        if (students[i].active == 1)
        {
            printf("Position %d: %s\n", position, students[i].token);
            position++;
        }
    }

    if (position == 1)
        printf("Queue is empty!\n");
}

void callNext(void)
{
    for (int i = 0; i < totalStudents; i++)
    {
        if (students[i].active == 1)
        {
            if (!updateStudentInDatabase(students[i].number, 0))
            {
                printf("Database update failed!\n");
                return;
            }

            students[i].active = 0;
            printf("\nNow serving: %s\n", students[i].token);
            return;
        }
    }

    printf("\nNo students in queue!\n");
}

void cancelToken(void)
{
    int tokenNumber;

    printf("\nEnter token number to cancel (example: 3): ");

    if (scanf("%d", &tokenNumber) != 1)
    {
        printf("Invalid input!\n");
        return;
    }

    for (int i = 0; i < totalStudents; i++)
    {
        if (students[i].number == tokenNumber)
        {
            if (students[i].active == 0)
            {
                printf("Token already served or cancelled!\n");
                return;
            }

            if (!updateStudentInDatabase(tokenNumber, 0))
            {
                printf("Database update failed!\n");
                return;
            }

            students[i].active = 0;
            printf("Token QL%03d cancelled successfully!\n", tokenNumber);
            return;
        }
    }

    printf("Token not found!\n");
}

void estimateWaitingTime(void)
{
    int tokenNumber;
    int peopleAhead = 0;

    printf("\nEnter token number (example: 3): ");

    if (scanf("%d", &tokenNumber) != 1)
    {
        printf("Invalid input!\n");
        return;
    }

    for (int i = 0; i < totalStudents; i++)
    {
        if (students[i].number == tokenNumber)
        {
            if (students[i].active == 0)
            {
                printf("Token already served or cancelled!\n");
                return;
            }

            for (int j = 0; j < i; j++)
            {
                if (students[j].active == 1)
                    peopleAhead++;
            }

            printf("\n===== WAITING TIME ESTIMATE =====\n");
            printf("Your Token: %s\n", students[i].token);
            printf("People Ahead: %d\n", peopleAhead);
            printf("Average Service Time: %d minutes\n",
                   AVG_SERVICE_TIME);
            printf("Estimated Waiting Time: %d minutes\n",
                   peopleAhead * AVG_SERVICE_TIME);
            return;
        }
    }

    printf("Token not found!\n");
}
