#ifndef DATABASE_H
#define DATABASE_H

#include "queue.h"

const char *getDatabasePath(void);
int initDatabase(void);
int saveStudentToDatabase(Student student);
int updateStudentInDatabase(int number, int active,
                            long long servedAt, int counterId);
int loadStudentsFromDatabase(Student students[], int maxStudents,
                             int *totalStudents, int *nextGlobalNumber);
int loadServicesFromDatabase(ServiceInfo services[], int maxServices,
                             int *totalServices);
int updateServicePausedInDatabase(const char *serviceCode, int paused);
int updateServiceCountersInDatabase(const char *serviceCode,
                                    int activeCounters);

#endif
