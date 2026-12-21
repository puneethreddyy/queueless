#ifndef CANTEEN_H
#define CANTEEN_H

#include <stddef.h>

typedef struct
{
    int id;
    char name[64];
    char code[16];
    int available;
} CanteenStation;

typedef struct
{
    int id;
    char name[64];
    int stationId;      /* 0 = cross-trained (can work any station) */
    int available;
} CanteenChef;

typedef struct
{
    int id;
    char name[64];
    char category[32];
    double price;
    int available;
    int stationId;
    double individualPrepMin;
    double batchPrepMin;
    int maxBatchCapacity;
    double extraQtyMin;
    double maxBatchHoldMin;
} CanteenMenuItem;

typedef struct
{
    int menuItemId;
    int quantity;
} CanteenOrderRequestItem;

typedef struct
{
    int id;
    int orderId;
    int menuItemId;
    char itemName[64];
    char category[32];
    double unitPrice;
    int quantity;
    int stationId;
    double individualSumMin;
    double singleOrderPrepMin;
    double qtyExtraMin;
    double batchSavingsMin;
    double stationWorkloadMin;
    int scheduled;
} CanteenOrderItem;

typedef struct
{
    int id;
    char token[16];
    int serviceSeq;
    char status[16];         /* "waiting" | "preparing" | "ready" | "served" | "skipped" | "cancelled" */
    double totalPrice;
    long long placedAt;
    long long prepStartedAt;
    long long actualReadyAt;
    long long servedAt;
    double predictedPrepMin;
    long long predictedReadyAt;
    double batchSavingsMin;
    char blockedReason[128];

    /* Runtime dynamic item array (owned by caller, freed via canteenFreeOrders) */
    CanteenOrderItem *items;
    size_t itemCount;
    size_t itemCap;

    /* Runtime scheduler fields */
    int queuePosition;
    double basePrepMin;
    double qtyExtraMin;
    double stationWorkloadMin;
} CanteenOrder;

typedef struct
{
    int id;
    int stationId;
    int chefId;
    int menuItemId;
    char itemName[64];
    char tokensCsv[192];
    int totalQuantity;
    int isBatch;
    double naiveDurationMin;
    double plannedDurationMin;
    double batchSavingsMin;
    long long startAt;
    long long endAt;
    char taskStatus[16];     /* "active" | "upcoming" | "blocked" */
} CanteenTask;

/* Initialization & dynamic memory cleanup */
int initCanteenModule(void);
void canteenFreeOrders(CanteenOrder *orders, size_t count);

/* Deterministic prep duration helpers */
double canteenCalcSingleOrderPrep(const CanteenMenuItem *item, int quantity);
double canteenCalcBatchPrep(const CanteenMenuItem *item, int totalQuantity);

/* Scheduler */
int canteenRecalculateSchedule(void);

/* Public / Student operations */
char *canteenBuildMenuJson(int includeUnavailableParams);
int canteenPlaceOrder(int ownerUserId,
                      const CanteenOrderRequestItem *reqItems,
                      size_t reqCount,
                      char *outToken, size_t outTokenSize,
                      char *outError, size_t outErrorSize);
char *canteenBuildOrderStatusJson(const char *token, const char *verifyCode);
int canteenSyncOrderStatusByToken(const char *token,
                                  const char *newStatus,
                                  const char *actor,
                                  char *outError, size_t outErrorSize);

/* Staff & backend intelligence APIs */
char *canteenBuildDashboardJson(void);
char *canteenBuildMetricsJson(void);
int canteenUpdateStationAvailability(int stationId, int available,
                                     char *outError, size_t outErrorSize);
int canteenUpdateChef(int chefId, int available, int stationId,
                      char *outError, size_t outErrorSize);
int canteenUpdateMenuItem(const CanteenMenuItem *update,
                          int hasAvailable, int hasPrice,
                          int hasIndiv, int hasBatch,
                          int hasMaxBatch, int hasExtra,
                          int hasMaxHold,
                          char *outError, size_t outErrorSize);

#endif
