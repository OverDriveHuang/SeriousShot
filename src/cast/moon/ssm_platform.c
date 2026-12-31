#include "Limelight-internal.h"
#include "ssm_internal.h"

#include <rs.h>

#ifdef LC_WINDOWS
static INIT_ONCE fec_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK initialize_fec(PINIT_ONCE once, PVOID param, PVOID *result) {
    (void)once;
    (void)param;
    (void)result;
    reed_solomon_init();
    return TRUE;
}

void ssm_fec_initialize(void) {
    InitOnceExecuteOnce(&fec_once, initialize_fec, NULL, NULL);
}

uint64_t PltGetMicroseconds(void) {
    LARGE_INTEGER counter;
    LARGE_INTEGER frequency;
    QueryPerformanceCounter(&counter);
    QueryPerformanceFrequency(&frequency);
    const uint64_t ticks = (uint64_t)counter.QuadPart;
    const uint64_t hz = (uint64_t)frequency.QuadPart;
    return (ticks / hz) * 1000000u + (ticks % hz) * 1000000u / hz;
}

int PltCreateMutex(PLT_MUTEX *mutex) {
    InitializeSRWLock(mutex);
    return 0;
}

void PltDeleteMutex(PLT_MUTEX *mutex) {
    (void)mutex;
}

void PltLockMutex(PLT_MUTEX *mutex) {
    AcquireSRWLockExclusive(mutex);
}

void PltUnlockMutex(PLT_MUTEX *mutex) {
    ReleaseSRWLockExclusive(mutex);
}

int PltCreateConditionVariable(PLT_COND *cond, PLT_MUTEX *mutex) {
    (void)mutex;
    InitializeConditionVariable(cond);
    return 0;
}

void PltDeleteConditionVariable(PLT_COND *cond) {
    (void)cond;
}

void PltSignalConditionVariable(PLT_COND *cond) {
    WakeConditionVariable(cond);
}

void PltBroadcastConditionVariable(PLT_COND *cond) {
    WakeAllConditionVariable(cond);
}

void PltWaitForConditionVariable(PLT_COND *cond, PLT_MUTEX *mutex) {
    SleepConditionVariableSRW(cond, mutex, INFINITE, 0);
}
#else
static pthread_once_t fec_once = PTHREAD_ONCE_INIT;

void ssm_fec_initialize(void) {
    pthread_once(&fec_once, reed_solomon_init);
}

uint64_t PltGetMicroseconds(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000u + (uint64_t)now.tv_nsec / 1000u;
}

int PltCreateMutex(PLT_MUTEX *mutex) {
    return pthread_mutex_init(mutex, NULL);
}

void PltDeleteMutex(PLT_MUTEX *mutex) {
    pthread_mutex_destroy(mutex);
}

void PltLockMutex(PLT_MUTEX *mutex) {
    pthread_mutex_lock(mutex);
}

void PltUnlockMutex(PLT_MUTEX *mutex) {
    pthread_mutex_unlock(mutex);
}

int PltCreateConditionVariable(PLT_COND *cond, PLT_MUTEX *mutex) {
    (void)mutex;
    return pthread_cond_init(cond, NULL);
}

void PltDeleteConditionVariable(PLT_COND *cond) {
    pthread_cond_destroy(cond);
}

void PltSignalConditionVariable(PLT_COND *cond) {
    pthread_cond_signal(cond);
}

void PltBroadcastConditionVariable(PLT_COND *cond) {
    pthread_cond_broadcast(cond);
}

void PltWaitForConditionVariable(PLT_COND *cond, PLT_MUTEX *mutex) {
    pthread_cond_wait(cond, mutex);
}
#endif
