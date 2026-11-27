/* SPDX-License-Identifier: Apache-2.0 */
/* MaiRaw: fils d'execution portables (Win32 ou pthreads), horloge. Aucune dependance externe. */
#ifndef A2_PLAT_H
#define A2_PLAT_H
#include <stdint.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
typedef HANDLE a2_thread;
#else
#include <pthread.h>
#include <sched.h>
#include <time.h>
typedef pthread_t a2_thread;
#endif

typedef void (*a2_fn)(void *arg);
#ifndef _WIN32
/* v7 : pile de 16 Mo pour tous les fils (musl : 128 Ko par defaut, macOS : 512 Ko ; les MC utilisent ~200 Ko) */
static pthread_attr_t a2_at;
static pthread_once_t a2_at_once = PTHREAD_ONCE_INIT;
static void a2_at_init(void) { pthread_attr_init(&a2_at); pthread_attr_setstacksize(&a2_at, (size_t)16 << 20); }
static inline pthread_attr_t *a2_attr(void) { pthread_once(&a2_at_once, a2_at_init); return &a2_at; }
#endif

typedef struct { a2_fn fn; void *arg; } a2_tstart;
#ifdef _WIN32
static DWORD WINAPI a2_tramp(LPVOID p) { a2_tstart s = *(a2_tstart *)p; free(p); s.fn(s.arg); return 0; }
#else
static void *a2_tramp(void *p) { a2_tstart s = *(a2_tstart *)p; free(p); s.fn(s.arg); return NULL; }
#endif
/* lance fn(arg) dans un nouveau fil ; retourne 0 si echec (fn est alors executee dans le fil courant) */
static int a2_start(a2_thread *t, a2_fn fn, void *arg) {
    a2_tstart *s = malloc(sizeof *s);
    if (s) {
        s->fn = fn; s->arg = arg;
#ifdef _WIN32
        *t = CreateThread(NULL, 0, a2_tramp, s, 0, NULL);
        if (*t) return 1;
#else
        if (pthread_create(t, a2_attr(), a2_tramp, s) == 0) return 1;
#endif
        free(s);
    }
    fn(arg);
    return 0;
}
static void a2_join(a2_thread t) {
#ifdef _WIN32
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
#else
    pthread_join(t, NULL);
#endif
}
static inline long a2_next(volatile long *p) {
#ifdef _WIN32
    return InterlockedIncrement(p) - 1;
#else
    return __sync_fetch_and_add(p, 1);
#endif
}

/* boucle parallele : f(arg, i) pour i dans [0, n), repartition dynamique sur nt fils */
typedef void (*a2_ifn)(void *arg, int i);
typedef struct { a2_ifn f; void *arg; int n; volatile long next; } a2_pfor;
static void a2_pfor_work(void *p) {
    a2_pfor *P = p;
    for (;;) { long i = a2_next(&P->next); if (i >= P->n) break; P->f(P->arg, (int)i); }
}
static void a2_parallel(int n, int nt, a2_ifn f, void *arg) {
    a2_pfor P = {f, arg, n, 0};
    if (nt > n) nt = n;
    if (nt > 64) nt = 64;
    if (nt <= 1) { a2_pfor_work(&P); return; }
    a2_thread th[64];
    int ok[64];
    for (int i = 1; i < nt; i++) ok[i] = a2_start(&th[i], a2_pfor_work, &P);
    a2_pfor_work(&P);
    for (int i = 1; i < nt; i++) if (ok[i]) a2_join(th[i]);
}

static double a2_now(void) {
#ifdef _WIN32
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
#endif
}
#endif
