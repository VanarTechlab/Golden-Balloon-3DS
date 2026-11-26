/*
 * Mini-SDL para el port de Golden Balloon a Nintendo 3DS.
 *
 * NO es SDL. Solo declara el pequeño subconjunto de SDL2 que usan los archivos
 * de platform/ que se reutilizan sin cambios en 3DS (hilos, mutex, condiciones,
 * atómicos, tiempo, ruta de preferencias y salida de audio por callback).
 *
 * La implementación está en platform/3ds/sdl_shim_3ds.c (libctru en 3DS; una
 * versión con pthreads para comprobar el enlace en PC).
 *
 * Lo que NO está aquí (ventana, GL, eventos, mandos) no se usa en 3DS: esa
 * parte la reemplaza platform/3ds/platform_3ds.c.
 */
#ifndef MDKR_3DS_SDL_SHIM_H
#define MDKR_3DS_SDL_SHIM_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Tipos básicos ----------------------------------------------------- */
typedef uint8_t  Uint8;
typedef int8_t   Sint8;
typedef uint16_t Uint16;
typedef int16_t  Sint16;
typedef uint32_t Uint32;
typedef int32_t  Sint32;
typedef uint64_t Uint64;
typedef int64_t  Sint64;

typedef enum { SDL_FALSE = 0, SDL_TRUE = 1 } SDL_bool;

#define SDLCALL
#define SDL_INLINE inline

#define SDL_MAJOR_VERSION 2
#define SDL_MINOR_VERSION 30
#define SDL_PATCHLEVEL    0
#define SDL_VERSIONNUM(X, Y, Z) ((X) * 1000 + (Y) * 100 + (Z))
#define SDL_COMPILEDVERSION \
    SDL_VERSIONNUM(SDL_MAJOR_VERSION, SDL_MINOR_VERSION, SDL_PATCHLEVEL)
#define SDL_VERSION_ATLEAST(X, Y, Z) \
    (SDL_COMPILEDVERSION >= SDL_VERSIONNUM(X, Y, Z))

/* ---- Inicialización / errores / hints ---------------------------------- */
#define SDL_INIT_TIMER  0x00000001u
#define SDL_INIT_AUDIO  0x00000010u
#define SDL_INIT_VIDEO  0x00000020u

#ifndef SDL_HINT_AUDIODRIVER
#define SDL_HINT_AUDIODRIVER "SDL_AUDIODRIVER"
#endif

int         SDL_Init(Uint32 flags);
int         SDL_InitSubSystem(Uint32 flags);
void        SDL_QuitSubSystem(Uint32 flags);
void        SDL_Quit(void);
const char *SDL_GetError(void);
const char *SDL_GetHint(const char *name);
void        SDL_SetMainReady(void);

/* ---- Memoria / rutas --------------------------------------------------- */
void  SDL_free(void *mem);
char *SDL_GetPrefPath(const char *org, const char *app);

/* ---- Tiempo ------------------------------------------------------------ */
Uint32 SDL_GetTicks(void);
Uint64 SDL_GetTicks64(void);
Uint64 SDL_GetPerformanceCounter(void);
Uint64 SDL_GetPerformanceFrequency(void);
void   SDL_Delay(Uint32 ms);

/* ---- Atómicos ---------------------------------------------------------- */
typedef struct SDL_atomic_t { volatile int value; } SDL_atomic_t;

static inline int SDL_AtomicGet(SDL_atomic_t *a) {
    return __atomic_load_n(&a->value, __ATOMIC_SEQ_CST);
}
static inline int SDL_AtomicSet(SDL_atomic_t *a, int v) {
    return __atomic_exchange_n(&a->value, v, __ATOMIC_SEQ_CST);
}
static inline int SDL_AtomicAdd(SDL_atomic_t *a, int v) {
    return __atomic_fetch_add(&a->value, v, __ATOMIC_SEQ_CST);
}
static inline SDL_bool SDL_AtomicCAS(SDL_atomic_t *a, int oldval, int newval) {
    return __atomic_compare_exchange_n(&a->value, &oldval, newval, 0,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)
               ? SDL_TRUE : SDL_FALSE;
}
#define SDL_MemoryBarrierRelease() __atomic_thread_fence(__ATOMIC_RELEASE)
#define SDL_MemoryBarrierAcquire() __atomic_thread_fence(__ATOMIC_ACQUIRE)
#define SDL_CompilerBarrier()      __atomic_signal_fence(__ATOMIC_SEQ_CST)

/* ---- Mutex / condiciones ----------------------------------------------- */
typedef struct SDL_mutex SDL_mutex;
typedef struct SDL_cond  SDL_cond;

#define SDL_MUTEX_TIMEDOUT 1
#define SDL_MUTEX_MAXWAIT  (~(Uint32)0)

SDL_mutex *SDL_CreateMutex(void);
void       SDL_DestroyMutex(SDL_mutex *m);
int        SDL_LockMutex(SDL_mutex *m);
int        SDL_UnlockMutex(SDL_mutex *m);

SDL_cond *SDL_CreateCond(void);
void      SDL_DestroyCond(SDL_cond *c);
int       SDL_CondSignal(SDL_cond *c);
int       SDL_CondBroadcast(SDL_cond *c);
int       SDL_CondWait(SDL_cond *c, SDL_mutex *m);
int       SDL_CondWaitTimeout(SDL_cond *c, SDL_mutex *m, Uint32 ms);

/* ---- Hilos ------------------------------------------------------------- */
typedef struct SDL_Thread SDL_Thread;
typedef int (SDLCALL *SDL_ThreadFunction)(void *data);

SDL_Thread *SDL_CreateThread(SDL_ThreadFunction fn, const char *name, void *data);
void        SDL_WaitThread(SDL_Thread *t, int *status);

/* ---- Audio (solo modo callback, S16 estéreo) --------------------------- */
typedef Uint16 SDL_AudioFormat;
typedef Uint32 SDL_AudioDeviceID;
typedef void (SDLCALL *SDL_AudioCallback)(void *userdata, Uint8 *stream, int len);

#define AUDIO_S16LSB 0x8010
#define AUDIO_S16SYS AUDIO_S16LSB
#define AUDIO_S16    AUDIO_S16LSB

#define SDL_AUDIO_ALLOW_FREQUENCY_CHANGE 0x00000001
#define SDL_AUDIO_ALLOW_FORMAT_CHANGE    0x00000002
#define SDL_AUDIO_ALLOW_CHANNELS_CHANGE  0x00000004
#define SDL_AUDIO_ALLOW_SAMPLES_CHANGE   0x00000008

typedef struct SDL_AudioSpec {
    int               freq;
    SDL_AudioFormat   format;
    Uint8             channels;
    Uint8             silence;
    Uint16            samples;
    Uint16            padding;
    Uint32            size;
    SDL_AudioCallback callback;
    void             *userdata;
} SDL_AudioSpec;

SDL_AudioDeviceID SDL_OpenAudioDevice(const char *device, int iscapture,
                                      const SDL_AudioSpec *desired,
                                      SDL_AudioSpec *obtained,
                                      int allowed_changes);
void   SDL_PauseAudioDevice(SDL_AudioDeviceID dev, int pause_on);
void   SDL_CloseAudioDevice(SDL_AudioDeviceID dev);
void   SDL_LockAudioDevice(SDL_AudioDeviceID dev);
void   SDL_UnlockAudioDevice(SDL_AudioDeviceID dev);
/* Modo cola: no lo usa el port (va por callback), existe solo para enlazar. */
int    SDL_QueueAudio(SDL_AudioDeviceID dev, const void *data, Uint32 len);
Uint32 SDL_GetQueuedAudioSize(SDL_AudioDeviceID dev);
void   SDL_ClearQueuedAudio(SDL_AudioDeviceID dev);

/* ---- GL (una sola llamada en video_config.c, sin efecto en 3DS) -------- */
int SDL_GL_SetSwapInterval(int interval);
int SDL_GL_GetSwapInterval(void);

#ifdef __cplusplus
}
#endif

#endif /* MDKR_3DS_SDL_SHIM_H */
