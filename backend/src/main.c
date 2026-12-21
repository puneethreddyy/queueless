
#include <stdio.h>
#include "queue.h"

int main()
{
    int choice;

    while (1)
    {
        printf("\n");
        printf("================================\n");
        printf("       QUEUELESS SYSTEM\n");
        printf("================================\n");

        printf("1. Join Queue\n");
        printf("2. Display Queue\n");
        printf("3. Call Next Student\n");
        printf("4. Cancel Token\n");
        printf("5. Estimate Waiting Time\n");
        printf("6. Exit\n");

        printf("--------------------------------\n");
        printf("Enter your choice: ");

        if (scanf("%d", &choice) != 1)
        {
            printf("\nInvalid input! Enter a number.\n");

            int ch;
            while ((ch = getchar()) != '\n' && ch != EOF)
            {
            }

            continue;
        }

        switch (choice)
        {
            case 1:
                joinQueue();
                break;

            case 2:
                displayQueue();
                break;

            case 3:
                callNext();
                break;

            case 4:
                cancelToken();
                break;

            case 5:
                estimateWaitingTime();
                break;

            case 6:
                printf("\nThank you for using QueueLess!\n");
                return 0;

            default:
                printf("\nInvalid choice! Try again.\n");
        }
    }

    return 0;
}
