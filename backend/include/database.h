#ifndef DATABASE_H
#define DATABASE_H

#include "queue.h"

typedef struct
{
    int id;
    char name[80];
    char email[128];
    char role[16];     /* "student" or "staff" */
    long long createdAt;
} UserRecord;

typedef struct
{
    int id;
    long long createdAt;
    char actor[128];
    char action[32];
    char serviceCode[24];
    char token[16];
    char details[192];
} AuditEntry;

const char *getDatabasePath(void);
int isDatabaseHealthy(void);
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

/* Ticket signing secret */
int loadOrCreateSigningSecret(char *outHex, size_t outSize);

/* Users & sessions */
int createUserInDatabase(const char *name, const char *email,
                         const char *passwordHash, const char *role,
                         long long createdAt, int *outUserId);
int findUserByEmailInDatabase(const char *email, UserRecord *outUser,
                              char *outPasswordHash, size_t outHashSize);
int createSessionInDatabase(const char *tokenHashHex, int userId,
                            long long createdAt, long long expiresAt);
int findUserBySessionHashInDatabase(const char *tokenHashHex,
                                    long long nowTs, UserRecord *outUser);
int deleteSessionInDatabase(const char *tokenHashHex);
int deleteExpiredSessionsInDatabase(long long nowTs);
int countStaffUsersInDatabase(void);

/* Audit logs */
int appendAuditLog(const char *actor, const char *action,
                   const char *serviceCode, const char *token,
                   const char *details);
int loadAuditLogs(const char *actionFilter, AuditEntry outEntries[],
                  int maxOut, int *outCount);

#endif
