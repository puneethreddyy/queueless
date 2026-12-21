#include <stdio.h>
#include "queue.h"

int main()
{
    int choice;

    while (1)
    {
        printf("\n===== QUEUELESS SYSTEM =====\n");
        printf("1. Join Queue\n");
        printf("2. Display Queue\n");
        printf("3. Call Next Student\n");
        printf("4. Exit\n");

        printf("Enter your choice: ");
        scanf("%d", &choice);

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
                printf("Thank you for using QueueLess!\n");
                return 0;

            default:
                printf("Invalid choice!\n");
        }
    }
}