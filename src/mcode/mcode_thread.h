#ifndef MCODE_THREAD_H
#define MCODE_THREAD_H

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

typedef void *(*mcode_thread_fn)(void *arg);

#ifdef _WIN32

#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0600
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

typedef CRITICAL_SECTION mcode_mutex;
typedef CONDITION_VARIABLE mcode_cond;
typedef HANDLE mcode_thread_handle;

typedef struct { mcode_thread_fn fn; void *arg; } mcode_win32_thread_trampoline;

static inline DWORD WINAPI mcode_win32_thread_entry(LPVOID param) {
    mcode_win32_thread_trampoline t = *(mcode_win32_thread_trampoline *)param;
    free(param);
    (void)t.fn(t.arg);
    return 0;
}

static inline int  mcode_mutex_init(mcode_mutex *m)    { InitializeCriticalSection(m); return 0; }
static inline void mcode_mutex_destroy(mcode_mutex *m) { DeleteCriticalSection(m); }
static inline void mcode_mutex_lock(mcode_mutex *m)    { EnterCriticalSection(m); }
static inline void mcode_mutex_unlock(mcode_mutex *m)  { LeaveCriticalSection(m); }

static inline int  mcode_cond_init(mcode_cond *c)      { InitializeConditionVariable(c); return 0; }
static inline void mcode_cond_destroy(mcode_cond *c)   { (void)c; }
static inline void mcode_cond_signal(mcode_cond *c)    { WakeConditionVariable(c); }
static inline void mcode_cond_broadcast(mcode_cond *c) { WakeAllConditionVariable(c); }
static inline bool mcode_cond_timedwait_ms(mcode_cond *c, mcode_mutex *m, int timeout_ms) {
    return SleepConditionVariableCS(c, m, timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms) != 0;
}

static inline bool mcode_thread_create(mcode_thread_handle *out, mcode_thread_fn fn, void *arg) {
    mcode_win32_thread_trampoline *t = (mcode_win32_thread_trampoline *)malloc(sizeof *t);
    if (!t) return false;
    *t = (mcode_win32_thread_trampoline){ .fn = fn, .arg = arg };
    HANDLE h = CreateThread(NULL, 0, mcode_win32_thread_entry, t, 0, NULL);
    if (!h) { free(t); if (out) *out = NULL; return false; }
    if (out) *out = h;
    else CloseHandle(h);
    return true;
}
static inline void mcode_thread_join(mcode_thread_handle h)   { if (h) { WaitForSingleObject(h, INFINITE); CloseHandle(h); } }
static inline void mcode_thread_detach(mcode_thread_handle h) { if (h) CloseHandle(h); }
static inline void mcode_sleep_ms(int ms)                     { if (ms > 0) Sleep((DWORD)ms); }

#else

#include <errno.h>
#include <pthread.h>
#include <time.h>

typedef pthread_mutex_t mcode_mutex;
typedef pthread_cond_t mcode_cond;
typedef pthread_t mcode_thread_handle;

static inline int  mcode_mutex_init(mcode_mutex *m)    { return pthread_mutex_init(m, NULL); }
static inline void mcode_mutex_destroy(mcode_mutex *m) { pthread_mutex_destroy(m); }
static inline void mcode_mutex_lock(mcode_mutex *m)    { pthread_mutex_lock(m); }
static inline void mcode_mutex_unlock(mcode_mutex *m)  { pthread_mutex_unlock(m); }

static inline int  mcode_cond_init(mcode_cond *c)      { return pthread_cond_init(c, NULL); }
static inline void mcode_cond_destroy(mcode_cond *c)   { pthread_cond_destroy(c); }
static inline void mcode_cond_signal(mcode_cond *c)    { pthread_cond_signal(c); }
static inline void mcode_cond_broadcast(mcode_cond *c) { pthread_cond_broadcast(c); }
static inline bool mcode_cond_timedwait_ms(mcode_cond *c, mcode_mutex *m, int timeout_ms) {
    if (timeout_ms < 0) return pthread_cond_wait(c, m) == 0;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += 1; ts.tv_nsec -= 1000000000L; }
    return pthread_cond_timedwait(c, m, &ts) == 0;
}

static inline bool mcode_thread_create(mcode_thread_handle *out, mcode_thread_fn fn, void *arg) {
    pthread_t tid;
    if (pthread_create(&tid, NULL, fn, arg) != 0) return false;
    if (out) *out = tid;
    else pthread_detach(tid);
    return true;
}
static inline void mcode_thread_join(mcode_thread_handle h)   { pthread_join(h, NULL); }
static inline void mcode_thread_detach(mcode_thread_handle h) { pthread_detach(h); }
static inline void mcode_sleep_ms(int ms) {
    if (ms <= 0) return;
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    (void)nanosleep(&ts, NULL);
}

#endif

#endif /* MCODE_THREAD_H */
