
#include <stdio.h>
#include "queue.h"
#include "token.h"
#include "database.h"

Student students[MAX_STUDENTS];
int totalStudents = 0;
int nextNumber = 1;

/* Initialize queue and load saved records */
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

/* Generate a new token and save it */
int createQueueToken(Student *created)
{
    if (totalStudents >= MAX_STUDENTS)
        return 0;

    Student newStudent;

    newStudent.number = nextNumber;
    newStudent.active = 1;

    generateToken(newStudent.number, newStudent.token);

    if (!saveStudentToDatabase(newStudent))
        return 0;

    nextNumber++;

    students[totalStudents++] = newStudent;

    *created = newStudent;

    return 1;
}

/* Get token status and people ahead */
int getQueueStatus(int tokenNumber, Student *result, int *peopleAhead)
{
    *peopleAhead = 0;

    for (int i = 0; i < totalStudents; i++)
    {
        if (students[i].number == tokenNumber)
        {
            *result = students[i];

            if (students[i].active == 0)
                return 2;

            for (int j = 0; j < i; j++)
            {
                if (students[j].active == 1)
                    (*peopleAhead)++;
            }

            return 1;
        }
    }

    return 0;
}

/* Join queue using console */
void joinQueue(void)
{
    Student newStudent;

    if (!createQueueToken(&newStudent))
    {
        printf("Could not create token. Queue may be full or database unavailable!\n");
        return;
    }

    printf("\nYour token is: %s\n", newStudent.token);
}

/* Display active queue */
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

/* Call next student */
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

/* Cancel token */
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

/* Estimate waiting time */
void estimateWaitingTime(void)
{
    int tokenNumber;

    printf("\nEnter token number (example: 3): ");

    if (scanf("%d", &tokenNumber) != 1)
    {
        printf("Invalid input!\n");
        return;
    }

    int peopleAhead = 0;
    Student result;

    int status = getQueueStatus(tokenNumber, &result, &peopleAhead);

    if (status == 0)
    {
        printf("Token not found!\n");
        return;
    }

    if (status == 2)
    {
        printf("Token already served or cancelled!\n");
        return;
    }

    printf("\n===== WAITING TIME ESTIMATE =====\n");
    printf("Your Token: %s\n", result.token);
    printf("People Ahead: %d\n", peopleAhead);
    printf("Average Service Time: %d minutes\n", AVG_SERVICE_TIME);
    printf("Estimated Waiting Time: %d minutes\n",
           peopleAhead * AVG_SERVICE_TIME);
}
