/*
 * render_thread_3ds.c — dibujo en otro núcleo (Golden Balloon 3DS, Old 3DS).
 *
 * En la N64 el juego mandaba la lista de dibujo de la imagen N al RSP/RDP y,
 * mientras estos la dibujaban, el CPU ya preparaba la imagen N+1; solo al
 * final esperaba (gfxtask_wait) a que el dibujo terminara. El port lo hacía
 * todo seguido en el mismo núcleo (sched_dispatch_task en stubs_dkr.c).
 *
 * Aquí, en la 3DS vieja, el recorrido de la lista (gfx_start_frame +
 * gfx_run + gfx_end_frame, todo el frontend y citro3d) va en un hilo del
 * núcleo 1. El juego sigue con la imagen siguiente y espera en gfxtask_wait,
 * igual que en la N64. El aviso de "terminado" a la cola del juego se hace
 * en el hilo principal (stubs_dkr.c), no aquí.
 *
 * Interruptor (modo técnico): L + X + tocar. Solo Old 3DS, nunca en red.
 */
#include <3ds.h>
#include <stdint.h>

extern int g_p3dsIsNew3DS;
extern int g_p3dsNetMatch;
extern int p3ds_core1_reserve(void);

int g_p3dsRenderThr = 0;          /* 1 = dibujo en el núcleo 1 (L + X + tocar) */
int p3ds_rthr_state = -1;         /* -1 sin probar, 0 no se pudo, 1 en marcha */
uint64_t g_p3dsRenderWaitTicks;   /* medidor "espd": el juego esperando al dibujo */
uint64_t g_p3dsRenderBusyTicks;   /* medidor "dibu": tiempo del hilo de dibujo */

static Thread s_thread;
static LightEvent s_go, s_done;
static void (*volatile s_fn)(void *);
static void *volatile s_arg;
static volatile int s_busy;

static void rthr_main(void *unused) {
    (void)unused;
    for (;;) {
        LightEvent_Wait(&s_go);
        {
            const uint64_t t0 = svcGetSystemTick();
            void (*fn)(void *) = s_fn;
            if (fn) fn(s_arg);
            g_p3dsRenderBusyTicks += svcGetSystemTick() - t0;
        }
        __atomic_store_n(&s_busy, 0, __ATOMIC_RELEASE);
        LightEvent_Signal(&s_done);
    }
}

static int rthr_start(void) {
    s32 prio = 0x30;
    if (p3ds_rthr_state >= 0) return p3ds_rthr_state;
    p3ds_rthr_state = 0;
    if (g_p3dsIsNew3DS) return 0;
    if (!p3ds_core1_reserve()) return 0;
    LightEvent_Init(&s_go, RESET_ONESHOT);
    LightEvent_Init(&s_done, RESET_ONESHOT);
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    /* Menos prioridad que el hilo de sonido (prio-1) y que el juego. El
     * frontend usa bastante pila (el principal necesitó 4 MB): 2 MB. */
    s_thread = threadCreate(rthr_main, NULL, 2 * 1024 * 1024,
                            prio < 0x3F ? prio + 1 : prio, 1, true);
    if (s_thread == NULL) return 0;
    p3ds_rthr_state = 1;
    return 1;
}

/* ¿Se puede mandar este dibujo al otro núcleo? Si devuelve 1, fn(arg) se
 * ejecutará allí; el que llama debe esperar con p3ds_rthr_wait() antes de
 * tocar el dibujo otra vez. */
int p3ds_rthr_submit(void (*fn)(void *), void *arg) {
    if (!g_p3dsRenderThr || g_p3dsIsNew3DS || g_p3dsNetMatch) return 0;
    if (rthr_start() != 1) return 0;
    if (__atomic_load_n(&s_busy, __ATOMIC_ACQUIRE)) return 0;   /* no debería pasar */
    s_fn = fn;
    s_arg = arg;
    __atomic_store_n(&s_busy, 1, __ATOMIC_RELEASE);
    LightEvent_Signal(&s_go);
    return 1;
}

int p3ds_rthr_busy(void) { return __atomic_load_n(&s_busy, __ATOMIC_ACQUIRE); }

/* Espera a que termine el dibujo en curso (si hay). */
void p3ds_rthr_wait(void) {
    if (!__atomic_load_n(&s_busy, __ATOMIC_ACQUIRE)) return;
    {
        const uint64_t t0 = svcGetSystemTick();
        while (__atomic_load_n(&s_busy, __ATOMIC_ACQUIRE)) {
            LightEvent_WaitTimeout(&s_done, 2000000LL);   /* 2 ms, por si acaso */
        }
        g_p3dsRenderWaitTicks += svcGetSystemTick() - t0;
    }
}
