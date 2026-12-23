/*
 * audio_thread_3ds.c — sonido en otro núcleo (Golden Balloon 3DS).
 *
 * En PC y en la primera versión de 3DS el sonido se calculaba en el bucle del
 * juego, justo después de cada paso (dkr_audio_service_tick). En la 3DS vieja
 * eso se llevaba ~1/3 del procesador. Aquí ese cálculo se hace en un hilo
 * propio que corre en otro núcleo:
 *   - 3DS vieja: núcleo 1 (el del sistema), pidiendo hasta el 80 % de su tiempo.
 *   - New 3DS:   núcleo 2 (libre para los juegos).
 * El bucle del juego solo avisa "toca un bloque" (p3ds_audthr_post) y sigue.
 *
 * Seguridad entre hilos: el juego y el sintetizador se hablan por la cola de
 * eventos de libultra, que se protege con osSetIntMask (en la N64 eso apagaba
 * las interrupciones para que el hilo de sonido no entrara a mitad). Aquí
 * osSetIntMask / __osDisableInt toman un candado de verdad (p3ds_intmask_*).
 *
 * Carrera en red: el sonido decide cosas del juego (voces), así que ahí se
 * sigue calculando en el bucle, un bloque fijo por paso (p3ds_audthr_run_sync).
 */
#include <3ds.h>
#include <stdint.h>

extern int g_p3dsIsNew3DS;

/* ---- candado de "interrupciones" (osSetIntMask) ------------------------- */
static RecursiveLock s_intLock;
static int s_intLockReady;

static void intlock_init(void) {
    if (!s_intLockReady) {
        RecursiveLock_Init(&s_intLock);
        s_intLockReady = 1;
    }
}

static Thread s_thread;                 /* (definido más abajo) */
uint64_t g_p3dsIntWaitTicks;            /* medidor "esp": el juego esperando al hilo de sonido */
/* Derecha + tocar (modo técnico): 0 = sonido en el bucle; 1 = hilo, todo el
 * bloque con el candado; 2 = hilo + "RSP diferido" (lo caro sin candado).
 * Old 3DS arranca en 2; New 3DS en 1 (como v0.90, ver p3ds_audthr_start). */
int g_p3dsAudThrUse = 2;
void p3ds_intmask_lock(void) {
    intlock_init();
    if (RecursiveLock_TryLock(&s_intLock) == 0) return;   /* libre: ya es nuestro */
    if (s_thread != NULL && threadGetCurrent() == s_thread) {
        RecursiveLock_Lock(&s_intLock);                  /* hilo de sonido: espera sin medir */
        return;
    }
    /* Ocupado por el hilo de sonido (a mitad de un bloque): el juego espera.
     * Se mide cuánto (medidor "esp"). */
    {
        const uint64_t t0 = svcGetSystemTick();
        RecursiveLock_Lock(&s_intLock);
        g_p3dsIntWaitTicks += svcGetSystemTick() - t0;
    }
}

void p3ds_intmask_unlock(void) {
    intlock_init();
    RecursiveLock_Unlock(&s_intLock);
}

/* ---- hilo de sonido ------------------------------------------------------ */
static Thread s_thread;
static LightEvent s_wake;
static LightLock s_synthLock;           /* solo un hilo sintetiza a la vez */
static volatile int s_pending;          /* bloques que tocan y faltan */
static volatile int s_quit;
static int s_active;                    /* 1 = el hilo está en marcha */
static int s_tried;
static void (*s_quantum)(void);

/* MEDIDO 25/11 (tercer tirones de Old 3DS): lim=30 y el bucle del juego se
 * quedaba esperando al hilo del núcleo 1 hasta 3-5 s por imagen (~1-3 fps).
 * En Old 3DS el núcleo 1 no sirve para el sonido: queda apagado. */
/* 07/12: CAUSA encontrada (lección de Hellspawn 3DS, medida en 2DS): el .rsf
 * tenía MaxCpu 0x9E (máx. 30 % del núcleo 1) y AffinityMask 1. Con
 * MaxCpu 0xD0 + AffinityMask 3 Hellspawn consiguió el 80 % (pct=80, hilo=1)
 * en el .cia. Se vuelve a probar el hilo en Old 3DS, solo con >= 50 %. */
int g_p3dsNetAudThr = 0;              /* 08/12: sonido en red en el hilo: 0 = no (bucle, núcleo 1 al 10 %), si no = % del núcleo 1 para el juego */
int g_p3dsAudThrOld = 1;               /* 1 = hilo también en Old 3DS */
static int s_netLow;                    /* 1 = núcleo 1 bajado al 10 % por la red */
int p3ds_audthr_limit = 0;              /* % del núcleo 1 concedido (Old 3DS) */
unsigned g_p3dsAudThrHelped;            /* bloques que hizo el bucle del juego */
int p3ds_audthr_core = -1;              /* núcleo usado (-1 = ninguno) */
uint64_t g_dkr3dsTicksAudioCore;        /* tiempo del hilo (medidor "aud2") */
unsigned g_p3dsAudThrDropped;           /* bloques descartados por ir atrasado */

#define AUDTHR_MAX_PENDING 5   /* 07/12: con paso variable llegan 2-3 bloques juntos (antes 3: el bucle "ayudaba" de más) */

static void audthr_drain_locked(void) {
    while (__atomic_load_n(&s_pending, __ATOMIC_ACQUIRE) > 0 && !s_quit) {
        /* v0.90b: en la N64 el hilo de sonido tenía más prioridad que el
         * juego, así que el juego NUNCA corría en mitad de un bloque de
         * sonido. Aquí el hilo va en otro núcleo, en paralelo: si el juego
         * cambia una voz (empezar/parar un sonido, tono, volumen) justo
         * mientras se calcula el bloque, el estado de las voces se puede
         * estropear (sonido del kart que desaparece o cambia, música que
         * suena mal). Se toma el mismo candado que usa el juego
         * (osSetIntMask) durante cada bloque: el juego espera a que acabe. */
        p3ds_intmask_lock();
        s_quantum();
        p3ds_intmask_unlock();
        __atomic_sub_fetch(&s_pending, 1, __ATOMIC_ACQ_REL);
    }
}

static void audthr_main(void *arg) {
    (void)arg;
    while (!s_quit) {
        LightEvent_Wait(&s_wake);
        if (s_quit) break;
        {
            const uint64_t t0 = svcGetSystemTick();
            LightLock_Lock(&s_synthLock);
            audthr_drain_locked();
            LightLock_Unlock(&s_synthLock);
            g_dkr3dsTicksAudioCore += svcGetSystemTick() - t0;
        }
    }
}

/* Arranca el hilo. Devuelve 1 si queda en marcha (si no, todo sigue como
 * antes: sonido en el bucle del juego). Solo se intenta una vez. */
/* Old 3DS: pide para el juego hasta el 80 % del núcleo 1 (una sola vez; lo
 * usan el hilo de sonido y el de dibujo). Devuelve el % conseguido o 0. */
int p3ds_core1_reserve(void) {
    static int tried;
    if (tried) return p3ds_audthr_limit;
    tried = 1;
    /* 08/12: 65 % y no 80 %. MEDIDO en la 2DS: con el juego al 80 % del
     * núcleo 1 el sonido tenía chasquidos seguidos (los servicios del
     * sistema que alimentan el chip de sonido se quedaban sin tiempo); desde
     * 65 % bajan mucho. Elegido por Vanar: 70 % (equilibrio sonido/fps).
     * L + Arriba + tocar lo cambia en modo técnico. */
    if (R_SUCCEEDED(APT_SetAppCpuTimeLimit(70))) p3ds_audthr_limit = 70;
    else if (R_SUCCEEDED(APT_SetAppCpuTimeLimit(65))) p3ds_audthr_limit = 65;
    else if (R_SUCCEEDED(APT_SetAppCpuTimeLimit(60))) p3ds_audthr_limit = 60;
    else if (R_SUCCEEDED(APT_SetAppCpuTimeLimit(50))) p3ds_audthr_limit = 50;
    else p3ds_audthr_limit = 0;
    return p3ds_audthr_limit;
}

/* 08/12 (chasquidos en Old): el núcleo 1 también lo usan servicios del
 * sistema (en Hellspawn la radio se quedaba sin tiempo). Probar a darle menos
 * al juego. Devuelve el % que quedó. */
int p3ds_core1_set(int pct) {
    if (g_p3dsIsNew3DS || p3ds_audthr_limit <= 0) return p3ds_audthr_limit;
    if (R_SUCCEEDED(APT_SetAppCpuTimeLimit((u32)pct))) p3ds_audthr_limit = pct;
    return p3ds_audthr_limit;
}

int p3ds_audthr_start(void (*quantum)(void)) {
    s32 prio = 0x30;
    int core;
    if (s_tried) return s_active;
    s_tried = 1;
    s_quantum = quantum;
    intlock_init();
    LightEvent_Init(&s_wake, RESET_ONESHOT);
    LightLock_Init(&s_synthLock);
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (g_p3dsIsNew3DS) {
        if (g_p3dsAudThrUse == 2) g_p3dsAudThrUse = 1;   /* New: sin cambios */
        core = 2;
    } else {
        /* MEDIDO en una Old 3DS (tirones.txt del 25/11): en el núcleo 1 el
         * hilo casi no recibe tiempo (aud2=0, ~2 bloques saltados por
         * imagen, miles de cortes de sonido) y los fps no mejoraron. En la
         * 3DS vieja el sonido vuelve al bucle del juego, como antes. */
        if (!g_p3dsAudThrOld) return 0;
        core = 1;
        /* El núcleo 1 es del sistema: el juego solo puede usar una parte.
         * Segunda prueba (25/11): si el hilo no llega, el bucle del juego
         * hace los bloques atrasados (p3ds_audthr_post), así no hay cortes y
         * se gana lo que el núcleo 1 alcance a hacer. */
        if (!p3ds_core1_reserve()) return 0;   /* con < 50 % el hilo frena más que ayuda */
    }
    s_quit = 0;
    s_pending = 0;
    /* Un poco más de prioridad que el bucle del juego (número menor = más). */
    s_thread = threadCreate(audthr_main, NULL, 256 * 1024,
                            prio > 0x19 ? prio - 1 : prio, core, false);
    if (s_thread == NULL) {
        return 0;
    }
    p3ds_audthr_core = core;
    s_active = 1;
    return 1;
}

int p3ds_audthr_active(void) { return s_active; }
/* 19/12: para fps.txt (núcleo 1 bajado por la red). */
int p3ds_audthr_netlow(void) { return s_netLow; }
/* 19/12 vigía (imagen pegada): estado de los candados del sonido. */
#include <stdio.h>
void p3ds_audthr_state(char *out, int n) {
    snprintf(out, (size_t)n,
             "sonido: hilo=%d pendientes=%d candadoJuego{lock=%ld duenio=%08lX veces=%lu} candadoSintesis=%ld actual=%08lX hiloSonido=%08lX",
             s_active, (int)s_pending, (long)s_intLock.lock, (unsigned long)s_intLock.thread_tag,
             (unsigned long)s_intLock.counter, (long)s_synthLock,
             (unsigned long)(uintptr_t)threadGetCurrent(), (unsigned long)(uintptr_t)s_thread);
}

/* RSP diferido: solo en el hilo de sonido, en modo 2, y si el candado del
 * juego lo tiene este hilo una sola vez (el de audthr_drain_locked). */
extern void mixerDeferBegin(void);
extern void mixerDeferRun(void);
uint64_t g_p3dsDspTicks;                /* medidor "dsp": ms ejecutados sin candado */
int p3ds_audthr_dsp_begin(void) {
    if (g_p3dsAudThrUse != 2 || !s_active || threadGetCurrent() != s_thread) return 0;
    if (s_intLock.counter != 1) return 0;
    mixerDeferBegin();
    return 1;
}
void p3ds_audthr_dsp_end(void) {
    const uint64_t t0 = svcGetSystemTick();
    p3ds_intmask_unlock();          /* el juego ya puede seguir */
    mixerDeferRun();                /* ADPCM, cambio de tono, volumen, mezcla */
    p3ds_intmask_lock();
    g_p3dsDspTicks += svcGetSystemTick() - t0;
}

/* Un bloque de sonido toca: se lo pasa al hilo. */
void p3ds_audthr_post(void) {
    int p;
    if (s_netLow) {   /* fin de la carrera en red: el núcleo 1 vuelve al hilo */
        if (R_SUCCEEDED(APT_SetAppCpuTimeLimit((u32)p3ds_audthr_limit))) s_netLow = 0;
    }
    p = __atomic_add_fetch(&s_pending, 1, __ATOMIC_ACQ_REL);
    if (p >= AUDTHR_MAX_PENDING) {
        /* El hilo va atrasado: en vez de saltar bloques (cortes de sonido),
         * el bucle del juego los hace. Si el hilo está a mitad de un bloque,
         * no se espera (se deja para la próxima), salvo que el atraso sea
         * grande. */
        if (p >= AUDTHR_MAX_PENDING * 2) {
            LightLock_Lock(&s_synthLock);
        } else if (LightLock_TryLock(&s_synthLock) != 0) {
            LightEvent_Signal(&s_wake);
            return;
        }
        {
            int before = __atomic_load_n(&s_pending, __ATOMIC_ACQUIRE);
            audthr_drain_locked();
            g_p3dsAudThrHelped += (unsigned)(before > 0 ? before : 0);
        }
        LightLock_Unlock(&s_synthLock);
        return;
    }
    LightEvent_Signal(&s_wake);
}

/* Carrera en red: calcular aquí mismo (primero lo que el hilo tuviera
 * pendiente, para que el total de bloques sea el mismo que sin hilo). */
void p3ds_audthr_run_sync(void (*quantum)(void)) {
    if (!s_active) {
        quantum();
        return;
    }
    /* Old 3DS en red: el servicio de la radio (UDS) corre en el núcleo 1.
     * MEDIDO en Hellspawn (2DS): con el juego al 80 % del núcleo 1, cada
     * udsSendTo tardaba ~23 ms. En red el sonido va aquí, así que el núcleo 1
     * se devuelve al sistema (10 %) hasta volver a 1 jugador. */
    if (p3ds_audthr_core == 1 && !s_netLow) {
        if (R_SUCCEEDED(APT_SetAppCpuTimeLimit(10))) s_netLow = 1;
    }
    LightLock_Lock(&s_synthLock);
    audthr_drain_locked();
    quantum();
    LightLock_Unlock(&s_synthLock);
}

/* 08/12 (red en Old): el sonido de la carrera en red va en el hilo. Antes de
 * la lógica de cada imagen (nm_drain) se espera a que el hilo termine los
 * bloques pedidos: así la lógica ve el sonido en el mismo punto en las dos
 * consolas (una voz solo se sortea si la anterior terminó). El hilo trabaja
 * mientras el juego dibuja y espera la red. */
/* 08/12: carrera en red con el sonido en el hilo (Old): el núcleo 1 queda al
 * % elegido (MEDIDO: al 70 % la radio se ahoga, 1 fps y "SIN SENAL"). */
static int s_netPct;
void p3ds_audthr_net_pct(int pct) {
    if (p3ds_audthr_core != 1 || pct <= 0 || s_netPct == pct) return;
    if (R_SUCCEEDED(APT_SetAppCpuTimeLimit((u32)pct))) {
        s_netPct = pct;
        s_netLow = 0;
    }
}

void p3ds_audthr_wait_idle(void) {
    if (!s_active) return;
    if (__atomic_load_n(&s_pending, __ATOMIC_ACQUIRE) <= 0) {
        /* nada pendiente, pero el hilo puede estar a mitad de un bloque */
        LightLock_Lock(&s_synthLock);
        LightLock_Unlock(&s_synthLock);
        return;
    }
    LightLock_Lock(&s_synthLock);
    audthr_drain_locked();
    LightLock_Unlock(&s_synthLock);
}

void p3ds_audthr_stop(void) {
    if (!s_active) return;
    s_quit = 1;
    LightEvent_Signal(&s_wake);
    threadJoin(s_thread, U64_MAX);
    threadFree(s_thread);
    s_thread = NULL;
    s_active = 0;
}
