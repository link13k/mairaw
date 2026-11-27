/* SPDX-License-Identifier: Apache-2.0 */
/* MaiRaw: carte graphique (toutes marques) via OpenCL charge dynamiquement a l'execution.
 * Aucun en-tete ni bibliotheque du SDK : types et constantes OpenCL redeclares ici (ABI C stable d'OpenCL 1.2).
 * Seul usage : sommes de produits ENTIERES EXACTES des moindres carres par bloc (encodeur seulement) ; l'ordre des
 * additions est indifferent en entiers, le resultat est donc identique au calcul sur processeur, et un bloc par
 * bande est recalcule sur processeur et compare (incoherence -> carte abandonnee).  A2_GPU=0 : jamais de carte. */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "gpu.h"
#ifdef _WIN32
#include <windows.h>
#define CLAPI __stdcall
#else
#include <dlfcn.h>
#include <time.h>
#include <pthread.h>
#define CLAPI
#endif

typedef int32_t cl_int;
typedef uint32_t cl_uint;
typedef uint64_t cl_bitfield;
typedef void *cl_obj;
#define CL_DEVICE_TYPE_GPU (1u << 2)
#define CL_MEM_READ_WRITE (1u << 0)
#define CL_MEM_WRITE_ONLY (1u << 1)
#define CL_MEM_READ_ONLY (1u << 2)
#define CL_PROGRAM_BUILD_LOG 0x1183
#define CL_DEVICE_NAME 0x102B

static struct {
    cl_int(CLAPI *GetPlatformIDs)(cl_uint, cl_obj *, cl_uint *);
    cl_int(CLAPI *GetDeviceIDs)(cl_obj, cl_bitfield, cl_uint, cl_obj *, cl_uint *);
    cl_int(CLAPI *GetDeviceInfo)(cl_obj, cl_uint, size_t, void *, size_t *);
    cl_obj(CLAPI *CreateContext)(const intptr_t *, cl_uint, const cl_obj *, void *, void *, cl_int *);
    cl_obj(CLAPI *CreateCommandQueue)(cl_obj, cl_obj, cl_bitfield, cl_int *);
    cl_obj(CLAPI *CreateBuffer)(cl_obj, cl_bitfield, size_t, void *, cl_int *);
    cl_obj(CLAPI *CreateProgramWithSource)(cl_obj, cl_uint, const char **, const size_t *, cl_int *);
    cl_int(CLAPI *BuildProgram)(cl_obj, cl_uint, const cl_obj *, const char *, void *, void *);
    cl_int(CLAPI *GetProgramBuildInfo)(cl_obj, cl_obj, cl_uint, size_t, void *, size_t *);
    cl_obj(CLAPI *CreateKernel)(cl_obj, const char *, cl_int *);
    cl_int(CLAPI *SetKernelArg)(cl_obj, cl_uint, size_t, const void *);
    cl_int(CLAPI *EnqueueWriteBuffer)(cl_obj, cl_obj, cl_uint, size_t, size_t, const void *, cl_uint, const void *, void *);
    cl_int(CLAPI *EnqueueReadBuffer)(cl_obj, cl_obj, cl_uint, size_t, size_t, void *, cl_uint, const void *, void *);
    cl_int(CLAPI *EnqueueNDRangeKernel)(cl_obj, cl_obj, cl_uint, const size_t *, const size_t *, const size_t *, cl_uint, const void *, void *);
    cl_int(CLAPI *Finish)(cl_obj);
    cl_int(CLAPI *ReleaseMemObject)(cl_obj);
    cl_int(CLAPI *ReleaseKernel)(cl_obj);
    cl_int(CLAPI *ReleaseCommandQueue)(cl_obj);
} cl;

static int g_state = 0;        /* 0 : pas essaye ; 1 : pret ; -1 : indisponible */
static cl_obj g_ctx, g_dev, g_prog;
static char g_name[256];
int gpu_trace = 0;
static double gpu_now(void) {
#ifdef _WIN32
    LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return (double)c.QuadPart / (double)f.QuadPart;
#else
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec + ts.tv_nsec * 1e-9;
#endif
}

static const char *KSRC =
    "#pragma OPENCL EXTENSION cl_khr_int64_base_atomics : enable\n"
    "#define PAD 3\n"
    "#define TP 64\n"
    "#define MAXF4 100\n"
    "short vc(__global const short *V, int pw, int y, int x) {\n"
    "  if (y < 0) y = 0;\n"
    "  if (x < 0) return y == 0 ? V[0] : V[(y - 1) * pw];\n"
    "  if (x >= pw) return V[y * pw + pw - 1];\n"
    "  return V[y * pw + x];\n"
    "}\n"
    "short vf(__global const short *V, int pw, int bh, int y, int x) {\n"
    "  y = y < 0 ? 0 : y >= bh ? bh - 1 : y; x = x < 0 ? 0 : x >= pw ? pw - 1 : x;\n"
    "  return V[y * pw + x];\n"
    "}\n"
    "/* un groupe = (bloc, tranche de pixels) ; chaque fil : un carreau 4x4 de couples (i, j), cumul 64 bits, puis ajout\n"
    " * atomique entier (exact, ordre indifferent) dans le Gram du bloc */\n"
    "__kernel void gram(__global const short *V, __global const short *GD, int pw, int bh, int S, int gsz,\n"
    "                   __global const int *ft, __global const int *blk, __global long *out) {\n"
    "  int g = get_group_id(0), lid = get_local_id(0), ls = get_local_size(0);\n"
    "  __global const int *e = blk + g * 8;\n"
    "  int p = e[0], x0 = e[1], m = e[2], y0 = e[3], oo = e[5], ps = e[6], pe = e[7];\n"
    "  __global const int *F = ft + p * 128;\n"
    "  int n = F[0], nf = n + 1, nfp = (nf + 3) & ~3, nb4 = nfp >> 2, npb = nb4 * (nb4 + 1) / 2;\n"
    "  __global const short *Vp = V + (size_t)p * pw * bh, *G = GD + (size_t)p * gsz;\n"
    "  __local int T[MAXF4 * TP];\n"
    "  int I = 0, J = 0;\n"
    "  if (lid < npb) { while ((I + 1) * (I + 2) / 2 <= lid) I++; J = lid - I * (I + 1) / 2; }\n"
    "  long acc[16];\n"
    "  for (int c = 0; c < 16; c++) acc[c] = 0;\n"
    "  for (int base = ps; base < pe; base += TP) {\n"
    "    for (int q = lid; q < nfp * TP; q += ls) {\n"
    "      int k = q / TP, t = q - k * TP, pix = base + t, val = 0;\n"
    "      if (pix < pe && k < nf) {\n"
    "        int y = y0 + pix / m, x = x0 + pix % m;\n"
    "        int N = vc(Vp, pw, y - 1, x);\n"
    "        if (k == n) val = vc(Vp, pw, y, x) - N;\n"
    "        else {\n"
    "          int d = F[1 + k], ty = (d >> 24) & 255, qq = (d >> 16) & 255, dy = ((d >> 8) & 255) - 8, dx = (d & 255) - 8;\n"
    "          if (ty == 2) val = G[(y + dy + PAD) * S + x + dx + PAD] - G[(y - 1 + PAD) * S + x + PAD];\n"
    "          else if (qq == p) val = vc(Vp, pw, y + dy, x + dx) - N;\n"
    "          else val = vf(V + (size_t)qq * pw * bh, pw, bh, y + dy, x + dx) - N;\n"
    "        }\n"
    "        val = val > 16383 ? 16383 : val < -16383 ? -16383 : val;\n"
    "      }\n"
    "      T[k * TP + t] = val;\n"
    "    }\n"
    "    barrier(CLK_LOCAL_MEM_FENCE);\n"
    "    if (lid < npb) {\n"
    "      __local const int *A = T + 4 * I * TP, *B = T + 4 * J * TP;\n"
    "      for (int t = 0; t < TP; t += 2) {\n"
    "        int a0 = A[t], a1 = A[TP + t], a2 = A[2 * TP + t], a3 = A[3 * TP + t];\n"
    "        int c0 = A[t + 1], c1 = A[TP + t + 1], c2 = A[2 * TP + t + 1], c3 = A[3 * TP + t + 1];\n"
    "        int b0 = B[t], b1 = B[TP + t], b2 = B[2 * TP + t], b3 = B[3 * TP + t];\n"
    "        int d0 = B[t + 1], d1 = B[TP + t + 1], d2 = B[2 * TP + t + 1], d3 = B[3 * TP + t + 1];\n"
    "        acc[0] += a0 * b0 + c0 * d0; acc[1] += a0 * b1 + c0 * d1; acc[2] += a0 * b2 + c0 * d2; acc[3] += a0 * b3 + c0 * d3;\n"
    "        acc[4] += a1 * b0 + c1 * d0; acc[5] += a1 * b1 + c1 * d1; acc[6] += a1 * b2 + c1 * d2; acc[7] += a1 * b3 + c1 * d3;\n"
    "        acc[8] += a2 * b0 + c2 * d0; acc[9] += a2 * b1 + c2 * d1; acc[10] += a2 * b2 + c2 * d2; acc[11] += a2 * b3 + c2 * d3;\n"
    "        acc[12] += a3 * b0 + c3 * d0; acc[13] += a3 * b1 + c3 * d1; acc[14] += a3 * b2 + c3 * d2; acc[15] += a3 * b3 + c3 * d3;\n"
    "      }\n"
    "    }\n"
    "    barrier(CLK_LOCAL_MEM_FENCE);\n"
    "  }\n"
    "  if (lid < npb)\n"
    "    for (int r = 0; r < 4; r++)\n"
    "      for (int c = 0; c < 4; c++) {\n"
    "        int i = 4 * I + r, j = 4 * J + c;\n"
    "        if (i < nf && j <= i && acc[r * 4 + c]) atom_add(&out[oo + i * (i + 1) / 2 + j], acc[r * 4 + c]);\n"
    "      }\n"
    "}\n";

#ifdef _WIN32
static CRITICAL_SECTION g_cs;
static INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK cs_init(PINIT_ONCE o, PVOID p, PVOID *c) { (void)o; (void)p; (void)c; InitializeCriticalSection(&g_cs); return TRUE; }
static void lock(void) { InitOnceExecuteOnce(&g_once, cs_init, NULL, NULL); EnterCriticalSection(&g_cs); }
static void unlock(void) { LeaveCriticalSection(&g_cs); }
#else
static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static void lock(void) { pthread_mutex_lock(&g_mx); }
static void unlock(void) { pthread_mutex_unlock(&g_mx); }
#endif

static void *sym(void *lib, const char *n) {
#ifdef _WIN32
    return (void *)GetProcAddress((HMODULE)lib, n);
#else
    return dlsym(lib, n);
#endif
}
static int init_locked(void) {
    const char *e = getenv("A2_GPU");
    if (e && atoi(e) == 0) return -1;
#ifdef _WIN32
    void *lib = (void *)LoadLibraryA("OpenCL.dll");
#elif defined(__APPLE__)
    void *lib = NULL;            /* OpenCL deprecie sur macOS : processeur seulement */
#else
    void *lib = dlopen("libOpenCL.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) lib = dlopen("libOpenCL.so", RTLD_NOW | RTLD_LOCAL);
#endif
    if (!lib) return -1;
#define L(f) if (!(*(void **)&cl.f = sym(lib, "cl" #f))) return -1;
    L(GetPlatformIDs) L(GetDeviceIDs) L(GetDeviceInfo) L(CreateContext) L(CreateCommandQueue) L(CreateBuffer)
    L(CreateProgramWithSource) L(BuildProgram) L(GetProgramBuildInfo) L(CreateKernel) L(SetKernelArg)
    L(EnqueueWriteBuffer) L(EnqueueReadBuffer) L(EnqueueNDRangeKernel) L(Finish) L(ReleaseMemObject) L(ReleaseKernel)
    L(ReleaseCommandQueue)
#undef L
    cl_obj plat[8];
    cl_uint np = 0;
    if (cl.GetPlatformIDs(8, plat, &np) || !np) return -1;
    g_dev = NULL;
    for (cl_uint i = 0; i < np && i < 8 && !g_dev; i++) {
        cl_obj d;
        cl_uint nd = 0;
        if (!cl.GetDeviceIDs(plat[i], CL_DEVICE_TYPE_GPU, 1, &d, &nd) && nd) g_dev = d;
    }
    if (!g_dev) return -1;
    cl.GetDeviceInfo(g_dev, CL_DEVICE_NAME, sizeof g_name - 1, g_name, NULL);
    cl_int err;
    g_ctx = cl.CreateContext(NULL, 1, &g_dev, NULL, NULL, &err);
    if (!g_ctx || err) return -1;
    size_t len = strlen(KSRC);
    g_prog = cl.CreateProgramWithSource(g_ctx, 1, &KSRC, &len, &err);
    if (!g_prog || err) return -1;
    if (cl.BuildProgram(g_prog, 1, &g_dev, "", NULL, NULL)) {
        if (gpu_trace) {
            char log[4096] = {0};
            cl.GetProgramBuildInfo(g_prog, g_dev, CL_PROGRAM_BUILD_LOG, sizeof log - 1, log, NULL);
            fprintf(stderr, "gpu : compilation du noyau en echec : %s", log);
        }
        return -1;
    }
    return 0;
}
int gpu_ready(void) {
    lock();
    if (!g_state) {
        double t0 = gpu_now();
        g_state = init_locked() ? -1 : 1;
        if (gpu_trace) fprintf(stderr, "gpu : initialisation %.3f s ", gpu_now() - t0);
        if (gpu_trace) fprintf(stderr, "gpu : %s%s%c", g_state > 0 ? "carte " : "indisponible", g_state > 0 ? g_name : "", 10);
    }
    int s = g_state;
    unlock();
    return s > 0;
}
void gpu_disable(void) { lock(); g_state = -1; unlock(); }
/* v8 : initialisation en tache de fond des le debut du pack (0,1-0,15 s : chargement, contexte, compilation du noyau) ;
 * gpu_poll ne bloque jamais : tant que la carte n'est pas prete, les bandes calculent sur le processeur */
static volatile int g_async = 0;
#ifdef _WIN32
static DWORD WINAPI init_thr(LPVOID a) { (void)a; gpu_ready(); return 0; }
#else
static void *init_thr(void *a) { (void)a; gpu_ready(); return NULL; }
#endif
void gpu_start(void) {
    if (g_async) return;
    g_async = 1;
#ifdef _WIN32
    HANDLE h = CreateThread(NULL, 0, init_thr, NULL, 0, NULL);
    if (h) CloseHandle(h); else gpu_ready();
#else
    pthread_t t;
    if (pthread_create(&t, NULL, init_thr, NULL) == 0) pthread_detach(t); else gpu_ready();
#endif
}
int gpu_poll(void) { return __atomic_load_n(&g_state, __ATOMIC_ACQUIRE) > 0; }

int gpu_gram(const int16_t *V, const int16_t *GD, int pw, int bh, int S, int gsz, const int32_t *ft,
             const int32_t *blk, int nblk, int64_t *out, size_t nout) {
    if (!gpu_ready()) return -1;
    double t0 = gpu_now();
    cl_int err = 0;
    cl_obj q = cl.CreateCommandQueue(g_ctx, g_dev, 0, &err);
    if (!q || err) return -1;
    cl_obj k = cl.CreateKernel(g_prog, "gram", &err);
    int r = (!k || err) ? -1 : 0;
    size_t sV = (size_t)4 * pw * bh * 2, sG = (size_t)4 * gsz * 2, sF = 4 * 128 * 4, sB = (size_t)nblk * 8 * 4, sO = nout * 8;
    cl_obj bV = NULL, bG = NULL, bF = NULL, bB = NULL, bO = NULL;
    if (!r) {
        bV = cl.CreateBuffer(g_ctx, CL_MEM_READ_ONLY, sV, NULL, &err); r |= !bV || err;
        bG = cl.CreateBuffer(g_ctx, CL_MEM_READ_ONLY, sG, NULL, &err); r |= !bG || err;
        bF = cl.CreateBuffer(g_ctx, CL_MEM_READ_ONLY, sF, NULL, &err); r |= !bF || err;
        bB = cl.CreateBuffer(g_ctx, CL_MEM_READ_ONLY, sB, NULL, &err); r |= !bB || err;
        bO = cl.CreateBuffer(g_ctx, CL_MEM_READ_WRITE, sO, NULL, &err); r |= !bO || err;
    }
    if (!r) {
        r |= cl.EnqueueWriteBuffer(q, bV, 0, 0, sV, V, 0, NULL, NULL) != 0;
        r |= cl.EnqueueWriteBuffer(q, bG, 0, 0, sG, GD, 0, NULL, NULL) != 0;
        r |= cl.EnqueueWriteBuffer(q, bF, 0, 0, sF, ft, 0, NULL, NULL) != 0;
        r |= cl.EnqueueWriteBuffer(q, bB, 0, 0, sB, blk, 0, NULL, NULL) != 0;
        memset(out, 0, sO);
        r |= cl.EnqueueWriteBuffer(q, bO, 0, 0, sO, out, 0, NULL, NULL) != 0;
    }
    if (!r) {
        int a = 0;
        r |= cl.SetKernelArg(k, a++, sizeof(cl_obj), &bV) != 0;
        r |= cl.SetKernelArg(k, a++, sizeof(cl_obj), &bG) != 0;
        r |= cl.SetKernelArg(k, a++, sizeof(int), &pw) != 0;
        r |= cl.SetKernelArg(k, a++, sizeof(int), &bh) != 0;
        r |= cl.SetKernelArg(k, a++, sizeof(int), &S) != 0;
        r |= cl.SetKernelArg(k, a++, sizeof(int), &gsz) != 0;
        r |= cl.SetKernelArg(k, a++, sizeof(cl_obj), &bF) != 0;
        r |= cl.SetKernelArg(k, a++, sizeof(cl_obj), &bB) != 0;
        r |= cl.SetKernelArg(k, a++, sizeof(cl_obj), &bO) != 0;
    }
    if (!r && gpu_trace > 1) { cl.Finish(q); fprintf(stderr, "gpu : envoi %.3f s ", gpu_now() - t0); }
    if (!r) {
        size_t ls = 352, gs = (size_t)nblk * ls;
        r |= cl.EnqueueNDRangeKernel(q, k, 1, NULL, &gs, &ls, 0, NULL, NULL) != 0;
        r |= cl.EnqueueReadBuffer(q, bO, 1, 0, sO, out, 0, NULL, NULL) != 0;
    }
    cl.Finish(q);
    if (gpu_trace > 1) fprintf(stderr, "total %.3f s (%d blocs)%c", gpu_now() - t0, nblk, 10);
    cl_obj bs[5] = {bV, bG, bF, bB, bO};
    for (int i = 0; i < 5; i++) if (bs[i]) cl.ReleaseMemObject(bs[i]);
    if (k) cl.ReleaseKernel(k);
    cl.ReleaseCommandQueue(q);
    return r ? -1 : 0;
}
