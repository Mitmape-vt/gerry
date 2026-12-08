#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#else
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif

#include "gerry_platform.h"
#include <stdlib.h>

#ifdef _WIN32
#include <process.h>
#include <string.h>
#else
#include <strings.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#endif

int gerry_mutex_init(GerryMutex *mutex)
{
#ifdef _WIN32
    return InitializeCriticalSectionAndSpinCount(mutex, 0) != 0;
#else
    return pthread_mutex_init(mutex, NULL) == 0;
#endif
}

void gerry_mutex_lock(GerryMutex *mutex)
{
#ifdef _WIN32
    EnterCriticalSection(mutex);
#else
    pthread_mutex_lock(mutex);
#endif
}

void gerry_mutex_unlock(GerryMutex *mutex)
{
#ifdef _WIN32
    LeaveCriticalSection(mutex);
#else
    pthread_mutex_unlock(mutex);
#endif
}

void gerry_mutex_destroy(GerryMutex *mutex)
{
#ifdef _WIN32
    DeleteCriticalSection(mutex);
#else
    pthread_mutex_destroy(mutex);
#endif
}

int gerry_condition_init(GerryCondition *condition)
{
#ifdef _WIN32
    InitializeConditionVariable(condition);
    return 1;
#else
    return pthread_cond_init(condition, NULL) == 0;
#endif
}

int gerry_condition_wait(GerryCondition *condition, GerryMutex *mutex)
{
#ifdef _WIN32
    return SleepConditionVariableCS(condition, mutex, INFINITE) != 0;
#else
    return pthread_cond_wait(condition, mutex) == 0;
#endif
}

void gerry_condition_broadcast(GerryCondition *condition)
{
#ifdef _WIN32
    WakeAllConditionVariable(condition);
#else
    pthread_cond_broadcast(condition);
#endif
}

void gerry_condition_destroy(GerryCondition *condition)
{
#ifdef _WIN32
    (void)condition;
#else
    pthread_cond_destroy(condition);
#endif
}

#ifdef _WIN32
static unsigned int __stdcall thread_entry(void *argument)
#else
static void *thread_entry(void *argument)
#endif
{
    GerryThread *thread = argument;
    thread->run(thread->argument);
    return 0;
}

int gerry_thread_start(GerryThread *thread, void (*run)(void *), void *argument)
{
    thread->run = run;
    thread->argument = argument;
#ifdef _WIN32
    thread->handle = (HANDLE)_beginthreadex(NULL, 0, thread_entry, thread, 0, NULL);
    thread->started = thread->handle != NULL;
#else
    thread->started = pthread_create(&thread->handle, NULL, thread_entry, thread) == 0;
#endif
    return thread->started;
}

void gerry_thread_join(GerryThread *thread)
{
    if (!thread->started)
        return;
#ifdef _WIN32
    WaitForSingleObject(thread->handle, INFINITE);
    CloseHandle(thread->handle);
#else
    pthread_join(thread->handle, NULL);
#endif
    thread->started = 0;
}

unsigned int gerry_thread_id(void)
{
#ifdef _WIN32
    return GetCurrentThreadId();
#else
    return (unsigned int)syscall(SYS_gettid);
#endif
}

double gerry_thread_cpu_ms(void)
{
#ifdef _WIN32
    FILETIME created, ended, kernel, user;
    if (!GetThreadTimes(GetCurrentThread(), &created, &ended, &kernel, &user))
        return -1;
    uint64_t kernel_ticks = ((uint64_t)kernel.dwHighDateTime << 32) | kernel.dwLowDateTime;
    uint64_t user_ticks = ((uint64_t)user.dwHighDateTime << 32) | user.dwLowDateTime;
    return (double)(kernel_ticks + user_ticks) / 10000.0;
#else
    struct timespec now;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now) != 0)
        return -1;
    return (double)now.tv_sec * 1000.0 + (double)now.tv_nsec / 1000000.0;
#endif
}

int gerry_thread_cycles(uint64_t *cycles)
{
#ifdef _WIN32
    ULONG64 count;
    if (!QueryThreadCycleTime(GetCurrentThread(), &count))
        return 0;
    *cycles = count;
    return 1;
#else
    (void)cycles;
    /* Keep CPU time and raw hardware cycles distinct in the trace. */
    return 0;
#endif
}

int gerry_executable_path(char *path, size_t capacity)
{
    if (capacity < 2)
        return 0;
#ifdef _WIN32
    DWORD length = GetModuleFileNameA(NULL, path, (DWORD)capacity);
    return length > 0 && length < capacity;
#else
    ssize_t length = readlink("/proc/self/exe", path, capacity - 1);
    if (length < 0 || (size_t)length >= capacity - 1)
        return 0;
    path[length] = '\0';
    return 1;
#endif
}

int gerry_make_directory(const char *directory)
{
#ifdef _WIN32
    if (CreateDirectoryA(directory, NULL))
        return 1;
    DWORD attributes = GetFileAttributesA(directory);
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
#else
    if (mkdir(directory, 0777) == 0)
        return 1;
    struct stat info;
    return stat(directory, &info) == 0 && S_ISDIR(info.st_mode);
#endif
}

int gerry_same_file(const char *a, const char *b)
{
    if (!a || !b)
        return 0;
#ifdef _WIN32
    char absolute_a[32768], absolute_b[32768];
    return _fullpath(absolute_a, a, sizeof(absolute_a)) &&
           _fullpath(absolute_b, b, sizeof(absolute_b)) &&
           gerry_compare_nocase(absolute_a, absolute_b) == 0;
#else
    struct stat first, second;
    return stat(a, &first) == 0 && stat(b, &second) == 0 &&
           first.st_dev == second.st_dev && first.st_ino == second.st_ino;
#endif
}

int gerry_compare_nocase(const char *a, const char *b)
{
#ifdef _WIN32
    return _stricmp(a, b);
#else
    return strcasecmp(a, b);
#endif
}
