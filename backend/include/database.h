#ifndef DATABASE_H
#define DATABASE_H

#include "queue.h"

const char *getDatabasePath(void);
int initDatabase(void);
int saveStudentToDatabase(Student student);
int updateStudentInDatabase(int number, int active);
int loadStudentsFromDatabase(Student students[], int maxStudents,
                             int *totalStudents, int *nextNumber);
int saveQueuePausedState(int paused);
int loadQueuePausedState(int *paused);

#endif
