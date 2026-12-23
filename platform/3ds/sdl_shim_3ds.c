/*
 * Implementación de la mini-SDL (platform/3ds/sdl_shim/SDL.h).
 *
 *  - En 3DS (__3DS__, lo define devkitARM con -D__3DS__): libctru.
 *      mutex      -> LightLock
 *      condición  -> CondVar
 *      hilos      -> threadCreate / threadJoin
 *      tiempo     -> svcGetSystemTick (SYSCLOCK_ARM11)
 *      audio      -> NDSP, canal 0, PCM16 estéreo, búferes rellenados desde
 *                    el callback de NDSP llamando al callback "SDL" del juego
 *  - En PC (solo para comprobar que todo enlaza): pthreads, sin audio real.
 */
#include "SDL.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ======================================================================== */
#ifdef __3DS__
/* ======================================================================== */
#include <3ds.h>
#include <sys/stat.h>
#include <errno.h>

static char s_lastError[128] = "";

static void shim_set_error(const char *msg) {
    snprintf(s_lastError, sizeof(s_lastError), "%s", msg);
}

/* ---- Init / errores / hints -------------------------------------------- */
int  SDL_Init(Uint32 flags)          { return SDL_InitSubSystem(flags); }
void SDL_QuitSubSystem(Uint32 flags) { (void)flags; }
void SDL_Quit(void)                  { }
const char *SDL_GetError(void)       { return s_lastError; }
const char *SDL_GetHint(const char *name) { (void)name; return NULL; }
void SDL_SetMainReady(void)          { }

/* ---- Memoria / rutas --------------------------------------------------- */
void SDL_free(void *mem) { free(mem); }

#define MDKR_3DS_DATA_DIR "sdmc:/3ds/dkr/"

char *SDL_GetPrefPath(const char *org, const char *app) {
    (void)org; (void)app;
    mkdir("sdmc:/3ds", 0777);
    mkdir("sdmc:/3ds/dkr", 0777);
    {
        size_t n = strlen(MDKR_3DS_DATA_DIR) + 1;
        char *p = (char *)malloc(n);
        if (p != NULL) memcpy(p, MDKR_3DS_DATA_DIR, n);
        return p;
    }
}

/* ---- Tiempo ------------------------------------------------------------ */
static u64 s_tickBase = 0;

static u64 shim_ticks(void) {
    u64 now = svcGetSystemTick();
    if (s_tickBase == 0) s_tickBase = now;
    return now - s_tickBase;
}

Uint64 SDL_GetTicks64(void) {
    return (Uint64)(shim_ticks() / (u64)CPU_TICKS_PER_MSEC);
}
Uint32 SDL_GetTicks(void)              { return (Uint32)SDL_GetTicks64(); }
Uint64 SDL_GetPerformanceCounter(void) { return (Uint64)svcGetSystemTick(); }
Uint64 SDL_GetPerformanceFrequency(void) { return (Uint64)SYSCLOCK_ARM11; }
void   SDL_Delay(Uint32 ms)            { svcSleepThread((s64)ms * 1000000LL); }

/* ---- Mutex / condiciones ----------------------------------------------- */
struct SDL_mutex { LightLock lock; };
struct SDL_cond  { CondVar cv; };

SDL_mutex *SDL_CreateMutex(void) {
    SDL_mutex *m = (SDL_mutex *)calloc(1, sizeof(*m));
    if (m == NULL) { shim_set_error("SDL_CreateMutex: sin memoria"); return NULL; }
    LightLock_Init(&m->lock);
    return m;
}
void SDL_DestroyMutex(SDL_mutex *m) { free(m); }
int  SDL_LockMutex(SDL_mutex *m)    { if (m) LightLock_Lock(&m->lock);   return 0; }
int  SDL_UnlockMutex(SDL_mutex *m)  { if (m) LightLock_Unlock(&m->lock); return 0; }

SDL_cond *SDL_CreateCond(void) {
    SDL_cond *c = (SDL_cond *)calloc(1, sizeof(*c));
    if (c == NULL) { shim_set_error("SDL_CreateCond: sin memoria"); return NULL; }
    CondVar_Init(&c->cv);
    return c;
}
void SDL_DestroyCond(SDL_cond *c)   { free(c); }
int  SDL_CondSignal(SDL_cond *c)    { if (c) CondVar_Signal(&c->cv);    return 0; }
int  SDL_CondBroadcast(SDL_cond *c) { if (c) CondVar_Broadcast(&c->cv); return 0; }
int  SDL_CondWait(SDL_cond *c, SDL_mutex *m) {
    CondVar_Wait(&c->cv, &m->lock);
    return 0;
}
int SDL_CondWaitTimeout(SDL_cond *c, SDL_mutex *m, Uint32 ms) {
    if (ms == SDL_MUTEX_MAXWAIT) return SDL_CondWait(c, m);
    /* CondVar_WaitTimeout devuelve distinto de 0 si se agotó el tiempo. */
    return CondVar_WaitTimeout(&c->cv, &m->lock, (s64)ms * 1000000LL)
               ? SDL_MUTEX_TIMEDOUT : 0;
}

/* ---- Hilos ------------------------------------------------------------- */
struct SDL_Thread {
    Thread             handle;
    SDL_ThreadFunction fn;
    void              *data;
    int                status;
};

static void shim_thread_entry(void *arg) {
    struct SDL_Thread *t = (struct SDL_Thread *)arg;
    t->status = t->fn(t->data);
}

SDL_Thread *SDL_CreateThread(SDL_ThreadFunction fn, const char *name, void *data) {
    struct SDL_Thread *t;
    s32 prio = 0x30;
    (void)name;
    t = (struct SDL_Thread *)calloc(1, sizeof(*t));
    if (t == NULL) { shim_set_error("SDL_CreateThread: sin memoria"); return NULL; }
    t->fn = fn;
    t->data = data;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    /* Un poco menos prioritario que el hilo principal (número mayor = menos). */
    if (prio < 0x3F) prio++;
    t->handle = threadCreate(shim_thread_entry, t, 512 * 1024, prio, -2, false);
    if (t->handle == NULL) {
        shim_set_error("SDL_CreateThread: threadCreate falló");
        free(t);
        return NULL;
    }
    return t;
}

void SDL_WaitThread(SDL_Thread *t, int *status) {
    if (t == NULL) return;
    threadJoin(t->handle, U64_MAX);
    threadFree(t->handle);
    if (status) *status = t->status;
    free(t);
}

/* ---- Audio: NDSP ------------------------------------------------------- */
/* 07/12: 4 -> 8 búferes de 256 muestras (46 -> 93 ms en el DSP). Chasquidos en
 * la Old 3DS: si el hilo de NDSP no llega a tiempo, el DSP se queda sin nada
 * que tocar (hueco = "clic") sin que el búfer del port lo note. */
#define SHIM_AUDIO_BUFS 8
unsigned g_p3dsNdspEmpty;   /* veces que el DSP se quedó con TODOS los búferes vacíos */
unsigned g_p3dsNdspLow;     /* veces que le quedaba 1 solo búfer */

static bool              s_ndspReady   = false;
static bool              s_audioPaused = true;
static SDL_AudioSpec     s_audioSpec;
static ndspWaveBuf       s_waveBuf[SHIM_AUDIO_BUFS];
static u8               *s_audioMem    = NULL;
static u32               s_bufBytes    = 0;
static LightLock         s_audioLock;

static void shim_fill(ndspWaveBuf *wb) {
    u8 *dst = (u8 *)wb->data_pcm16;
    if (!s_audioPaused && s_audioSpec.callback != NULL) {
        LightLock_Lock(&s_audioLock);
        s_audioSpec.callback(s_audioSpec.userdata, dst, (int)s_bufBytes);
        LightLock_Unlock(&s_audioLock);
    } else {
        memset(dst, 0, s_bufBytes);
    }
    DSP_FlushDataCache(dst, s_bufBytes);
    ndspChnWaveBufAdd(0, wb);
}

/* Lo llama NDSP desde su propio hilo cada vez que procesa un frame de audio. */
static void shim_ndsp_callback(void *unused) {
    int i;
    (void)unused;
    int done = 0;
    if (!s_ndspReady) return;
    for (i = 0; i < SHIM_AUDIO_BUFS; i++) {
        if (s_waveBuf[i].status == NDSP_WBUF_DONE) done++;
    }
    if (done == SHIM_AUDIO_BUFS) g_p3dsNdspEmpty++;
    else if (done == SHIM_AUDIO_BUFS - 1) g_p3dsNdspLow++;
    for (i = 0; i < SHIM_AUDIO_BUFS; i++) {
        if (s_waveBuf[i].status == NDSP_WBUF_DONE) {
            shim_fill(&s_waveBuf[i]);
        }
    }
}

int SDL_InitSubSystem(Uint32 flags) {
    (void)flags;
    return 0;
}

SDL_AudioDeviceID SDL_OpenAudioDevice(const char *device, int iscapture,
                                      const SDL_AudioSpec *desired,
                                      SDL_AudioSpec *obtained,
                                      int allowed_changes) {
    int i;
    float mix[12];
    (void)device; (void)allowed_changes;
    if (iscapture || desired == NULL) {
        shim_set_error("SDL_OpenAudioDevice: solo salida");
        return 0;
    }
    if (desired->channels != 2 || desired->format != AUDIO_S16SYS) {
        shim_set_error("SDL_OpenAudioDevice: solo S16 estéreo");
        return 0;
    }
    if (R_FAILED(ndspInit())) {
        shim_set_error("ndspInit falló (¿falta sdmc:/3ds/dspfirm.cdc?)");
        return 0;
    }
    LightLock_Init(&s_audioLock);
    s_audioSpec = *desired;
    if (s_audioSpec.samples == 0) s_audioSpec.samples = 256;
    s_bufBytes = (u32)s_audioSpec.samples * 2u /*canales*/ * 2u /*bytes*/;
    s_audioSpec.size = s_bufBytes;
    s_audioSpec.silence = 0;

    s_audioMem = (u8 *)linearAlloc(s_bufBytes * SHIM_AUDIO_BUFS);
    if (s_audioMem == NULL) {
        ndspExit();
        shim_set_error("linearAlloc para audio falló");
        return 0;
    }
    memset(s_audioMem, 0, s_bufBytes * SHIM_AUDIO_BUFS);

    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspChnReset(0);
    ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
    ndspChnSetRate(0, (float)s_audioSpec.freq);
    ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
    memset(mix, 0, sizeof(mix));
    mix[0] = 1.0f;
    mix[1] = 1.0f;
    ndspChnSetMix(0, mix);

    memset(s_waveBuf, 0, sizeof(s_waveBuf));
    for (i = 0; i < SHIM_AUDIO_BUFS; i++) {
        s_waveBuf[i].data_vaddr = s_audioMem + (u32)i * s_bufBytes;
        s_waveBuf[i].nsamples   = s_audioSpec.samples;
    }
    s_ndspReady = true;
    /* Arranca con silencio; el callback de NDSP irá rellenando. */
    for (i = 0; i < SHIM_AUDIO_BUFS; i++) shim_fill(&s_waveBuf[i]);
    ndspSetCallback(shim_ndsp_callback, NULL);

    if (obtained) *obtained = s_audioSpec;
    return 1;
}

void SDL_PauseAudioDevice(SDL_AudioDeviceID dev, int pause_on) {
    (void)dev;
    s_audioPaused = pause_on != 0;
}

/* 19/12 vigía: estado del candado del audio (1 = libre). */
int p3ds_shim_audio_lock_state(void) { return (int)s_audioLock; }
void SDL_LockAudioDevice(SDL_AudioDeviceID dev)   { (void)dev; LightLock_Lock(&s_audioLock); }
void SDL_UnlockAudioDevice(SDL_AudioDeviceID dev) { (void)dev; LightLock_Unlock(&s_audioLock); }

void SDL_CloseAudioDevice(SDL_AudioDeviceID dev) {
    (void)dev;
    if (!s_ndspReady) return;
    s_ndspReady = false;
    ndspSetCallback(NULL, NULL);
    ndspChnWaveBufClear(0);
    ndspExit();
    if (s_audioMem) { linearFree(s_audioMem); s_audioMem = NULL; }
}

int    SDL_QueueAudio(SDL_AudioDeviceID d, const void *p, Uint32 n) { (void)d; (void)p; (void)n; return -1; }
Uint32 SDL_GetQueuedAudioSize(SDL_AudioDeviceID d) { (void)d; return 0; }
void   SDL_ClearQueuedAudio(SDL_AudioDeviceID d)   { (void)d; }

int SDL_GL_SetSwapInterval(int interval) { (void)interval; return 0; }
int SDL_GL_GetSwapInterval(void)         { return 1; }

/* ======================================================================== */
#else  /* PC: solo para comprobar el enlace */
/* ======================================================================== */
#include <pthread.h>
#include <time.h>
#include <errno.h>

int  SDL_Init(Uint32 f)              { (void)f; return 0; }
int  SDL_InitSubSystem(Uint32 f)     { (void)f; return 0; }
void SDL_QuitSubSystem(Uint32 f)     { (void)f; }
void SDL_Quit(void)                  { }
const char *SDL_GetError(void)       { return ""; }
const char *SDL_GetHint(const char *n) { (void)n; return NULL; }
void SDL_SetMainReady(void)          { }
void SDL_free(void *m)               { free(m); }
char *SDL_GetPrefPath(const char *o, const char *a) {
    (void)o; (void)a;
    char *p = malloc(8); if (p) strcpy(p, "./"); return p;
}
static Uint64 host_ns(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (Uint64)ts.tv_sec * 1000000000ull + (Uint64)ts.tv_nsec;
}
Uint64 SDL_GetTicks64(void)              { return host_ns() / 1000000ull; }
Uint32 SDL_GetTicks(void)                { return (Uint32)SDL_GetTicks64(); }
Uint64 SDL_GetPerformanceCounter(void)   { return host_ns(); }
Uint64 SDL_GetPerformanceFrequency(void) { return 1000000000ull; }
void   SDL_Delay(Uint32 ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
struct SDL_mutex { pthread_mutex_t m; };
struct SDL_cond  { pthread_cond_t c; };
SDL_mutex *SDL_CreateMutex(void) {
    SDL_mutex *m = calloc(1, sizeof(*m)); pthread_mutex_init(&m->m, NULL); return m;
}
void SDL_DestroyMutex(SDL_mutex *m) { if (m) { pthread_mutex_destroy(&m->m); free(m); } }
int  SDL_LockMutex(SDL_mutex *m)    { return pthread_mutex_lock(&m->m); }
int  SDL_UnlockMutex(SDL_mutex *m)  { return pthread_mutex_unlock(&m->m); }
SDL_cond *SDL_CreateCond(void) {
    SDL_cond *c = calloc(1, sizeof(*c)); pthread_cond_init(&c->c, NULL); return c;
}
void SDL_DestroyCond(SDL_cond *c)   { if (c) { pthread_cond_destroy(&c->c); free(c); } }
int  SDL_CondSignal(SDL_cond *c)    { return pthread_cond_signal(&c->c); }
int  SDL_CondBroadcast(SDL_cond *c) { return pthread_cond_broadcast(&c->c); }
int  SDL_CondWait(SDL_cond *c, SDL_mutex *m) { return pthread_cond_wait(&c->c, &m->m); }
int  SDL_CondWaitTimeout(SDL_cond *c, SDL_mutex *m, Uint32 ms) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000; ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    return pthread_cond_timedwait(&c->c, &m->m, &ts) == ETIMEDOUT ? SDL_MUTEX_TIMEDOUT : 0;
}
struct SDL_Thread { pthread_t t; SDL_ThreadFunction fn; void *data; int status; };
static void *host_entry(void *a) { struct SDL_Thread *t = a; t->status = t->fn(t->data); return NULL; }
SDL_Thread *SDL_CreateThread(SDL_ThreadFunction fn, const char *n, void *d) {
    struct SDL_Thread *t = calloc(1, sizeof(*t)); (void)n;
    t->fn = fn; t->data = d; pthread_create(&t->t, NULL, host_entry, t); return t;
}
void SDL_WaitThread(SDL_Thread *t, int *s) {
    if (!t) return; pthread_join(t->t, NULL); if (s) *s = t->status; free(t);
}
SDL_AudioDeviceID SDL_OpenAudioDevice(const char *d, int c, const SDL_AudioSpec *w,
                                      SDL_AudioSpec *h, int a) {
    (void)d; (void)c; (void)a; if (h && w) *h = *w; return 1;
}
void SDL_PauseAudioDevice(SDL_AudioDeviceID d, int p) { (void)d; (void)p; }
void SDL_CloseAudioDevice(SDL_AudioDeviceID d)        { (void)d; }
void SDL_LockAudioDevice(SDL_AudioDeviceID d)         { (void)d; }
void SDL_UnlockAudioDevice(SDL_AudioDeviceID d)       { (void)d; }
int    SDL_QueueAudio(SDL_AudioDeviceID d, const void *p, Uint32 n) { (void)d; (void)p; (void)n; return 0; }
Uint32 SDL_GetQueuedAudioSize(SDL_AudioDeviceID d) { (void)d; return 0; }
void   SDL_ClearQueuedAudio(SDL_AudioDeviceID d)   { (void)d; }
int SDL_GL_SetSwapInterval(int i) { (void)i; return 0; }
int SDL_GL_GetSwapInterval(void)  { return 1; }

#endif
