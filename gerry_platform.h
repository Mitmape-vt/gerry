#ifndef GERRY_PLATFORM_H
#define GERRY_PLATFORM_H

#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef CRITICAL_SECTION GerryMutex;
typedef CONDITION_VARIABLE GerryCondition;
typedef HANDLE GerryThreadHandle;
#else
#include <pthread.h>
typedef pthread_mutex_t GerryMutex;
typedef pthread_cond_t GerryCondition;
typedef pthread_t GerryThreadHandle;
#endif

typedef struct GerryThread {
    GerryThreadHandle handle;
    void (*run)(void *);
    void *argument;
    int started;
} GerryThread;

int gerry_mutex_init(GerryMutex *mutex);
void gerry_mutex_lock(GerryMutex *mutex);
void gerry_mutex_unlock(GerryMutex *mutex);
void gerry_mutex_destroy(GerryMutex *mutex);
int gerry_condition_init(GerryCondition *condition);
int gerry_condition_wait(GerryCondition *condition, GerryMutex *mutex);
void gerry_condition_broadcast(GerryCondition *condition);
void gerry_condition_destroy(GerryCondition *condition);

int gerry_thread_start(GerryThread *thread, void (*run)(void *), void *argument);
void gerry_thread_join(GerryThread *thread);
unsigned int gerry_thread_id(void);
double gerry_thread_cpu_ms(void);
int gerry_thread_cycles(uint64_t *cycles);

int gerry_executable_path(char *path, size_t capacity);
int gerry_make_directory(const char *directory);
int gerry_same_file(const char *a, const char *b);
int gerry_compare_nocase(const char *a, const char *b);

#endif
