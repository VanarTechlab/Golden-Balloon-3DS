/*
 * Capa de plataforma de Golden Balloon para Nintendo 3DS.
 *
 * Sustituye a platform/platform_sdl_min.c (ventana SDL, mandos SDL, ritmo de
 * frames, telemetría del port de PC). Aquí solo hay lo que el juego necesita:
 *
 *   - Salida y estado del programa (aptMainLoop).
 *   - Reloj monotónico y ritmo de frames (30 fps original sobre campos de 60 Hz,
 *     con el mismo reloj de pacing_policy.c que usa el PC).
 *   - Entrada: botones de la 3DS -> mando N64 en el puerto 0.
 *   - Funciones de presentación/diagnóstico del PC devueltas como "desactivado".
 *
 * Sin interpolación de movimiento ("motion smoothing"): una imagen por tick.
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "platform_os.h"
#include "pacing_policy.h"
#include "video_config.h"

#ifdef __3DS__
#include <3ds.h>
#else
#include <time.h>
#endif

/* ===== Globales que el resto del port espera encontrar ================== */
int g_headlessFrames = -1;
int g_headlessTicks  = -1;
int g_frameCounter   = 0;
uint64_t g_surfaceFrameCounter = 0;
const char *g_dumpFramesDir = NULL;
int g_viLastFields     = 1;
int g_viLastWallFields = 1;

/* ===== Reloj ============================================================ */
uint64_t platform_perf_monotonic_ns(void) {
#ifdef __3DS__
    /* svcGetSystemTick cuenta a SYSCLOCK_ARM11 (268.111.856 Hz). Se divide en
     * dos partes para no desbordar 64 bits al multiplicar por 1e9. */
    const uint64_t t = svcGetSystemTick();
    const uint64_t hz = (uint64_t)SYSCLOCK_ARM11;
    return (t / hz) * UINT64_C(1000000000) +
           ((t % hz) * UINT64_C(1000000000)) / hz;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
#endif
}

static void p3ds_sleep_ns(uint64_t ns) {
#ifdef __3DS__
    svcSleepThread((s64)ns);
#else
    struct timespec ts = { (time_t)(ns / 1000000000u), (long)(ns % 1000000000u) };
    nanosleep(&ts, NULL);
#endif
}

/* ===== Salida =========================================================== */
static int s_exitRequested = 0;
static int s_exitCode = 0;

/* 08/12 (multijugador): en builds con LOGS=1 se apunta en
 * sdmc:/3ds/dkr/errores.txt quién pidió salir (dirección de la llamada, se
 * traduce con addr2line sobre el .elf) y con qué código. */
void p3ds_errores_log(const char *fmt, ...);
void platform_request_exit(int code) {
    if (!s_exitRequested) {
        s_exitRequested = 1;
        s_exitCode = code;
        p3ds_errores_log("SALIDA pedida: codigo=%d desde=0x%08lX",
                         code, (unsigned long)(uintptr_t)__builtin_return_address(0));
    }
}
int platform_exit_requested(void) { return s_exitRequested; }
int platform_exit_code(void)      { return s_exitCode; }

/* ===== Trazas =========================================================== */
static int s_traceLevel = -1;

int mdkr_trace_level(void) {
    if (s_traceLevel < 0) {
        const char *e = getenv("MDKR_TRACE");
        s_traceLevel = e ? atoi(e) : 0;
    }
    return s_traceLevel;
}
int mdkr_trace_enabled(void)          { return mdkr_trace_level() > 0; }
int mdkr_resource_trace_enabled(void) { return 0; }
void mdkr_trace(const char *fmt, ...) {
    va_list ap;
    if (!mdkr_trace_enabled()) return;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
}

/* En 3DS solo hay un renderer (citro3d). Se anuncia como "GL" porque es la
 * rama del frontend sin las rutas exclusivas de WebGPU. */
int mdkr_render_backend(void)              { return MDKR_BACKEND_GL; }
int mdkr_render_backend_available(void)    { return 1; }
const char *mdkr_render_backend_name(void) { return "citro3d"; }

/* ===== Entrada ========================================================== */
/* Bits del mando de N64 (PR/os_cont.h). Se copian aquí para no mezclar los
 * tipos de libultra con los de libctru en este archivo. */
#define N64_A_BUTTON 0x8000
#define N64_B_BUTTON 0x4000
#define N64_Z_TRIG   0x2000
#define N64_START    0x1000
#define N64_U_JPAD   0x0800
#define N64_D_JPAD   0x0400
#define N64_L_JPAD   0x0200
#define N64_R_JPAD   0x0100
#define N64_L_TRIG   0x0020
#define N64_R_TRIG   0x0010
#define N64_U_CBTN   0x0008
#define N64_D_CBTN   0x0004
#define N64_L_CBTN   0x0002
#define N64_R_CBTN   0x0001

static unsigned int s_padButtons = 0;
static int s_cstickReady = 0; /* irrst iniciado (C-Stick del New 3DS) */
static int s_padStickX = 0;
static int s_padStickY = 0;

#ifdef __3DS__
/* Modos de prueba del renderer (gfx_citro3d.c). */
extern int g_c3dViewportMode;
extern int g_c3dScissorMode;
extern int g_c3dScissorOff;
extern void gfx_citro3d_debug_reapply(void);

/*
 * Tocar la pantalla inferior activa/desactiva el modo nítido de texturas
 * (filtrado "vecino más cercano"), para comparar la legibilidad del texto.
 */
extern int g_c3dForceNearest;
extern int g_d3BatchLots; /* gfx_pc_dkr.c: juntar lotes de triángulos */
/* Distancia de dibujo (solo lo que se ve; la partida no cambia, vale en red):
 *   0 = como el original
 *   1 = objetos al 80 %, escenario hasta 9000
 *   2 = objetos al 65 %, escenario hasta 6500
 *   3 = objetos al 50 %, escenario hasta 4500
 * Lo leen platform/enh_draw_distance.c (objetos) y game/src/tracks.c
 * (segmentos del escenario). Cruceta abajo + tocar en modo técnico. */
int g_d3DrawLevel = 0;
float g_p3dsRacerLod = 1.0f;   /* Old: multiplicador de distancia para el detalle de los karts IA (L + A + tocar) */
unsigned g_p3dsAudDmaOut, g_p3dsAudDmaMax;
int g_p3dsAudSub = 0;          /* trozo máximo de sonido (0 = sin partir); main_3ds.c pone el de la Old */
unsigned g_p3dsAudBlkMax;      /* bloque de sonido más largo pedido (medidor "blq") */   /* medidor "dmafalta"/"dmamax" (audiomgr.c) */
unsigned g_p3dsLoopTicks, g_p3dsLoopElided;              /* medidor "juego" */
unsigned long long g_p3dsModeTk, g_p3dsObjTk, g_p3dsSceneTk;
static void p3ds_debug_touch(void) {
    if (!(hidKeysDown() & KEY_TOUCH)) return;
    /* Combinaciones de dos botones primero (si no, gana el botón suelto). */
    if ((hidKeysHeld() & (KEY_L | KEY_X)) == (KEY_L | KEY_X)) {
        /* L + X + tocar: dibujo en el núcleo 1 SI/NO (solo Old 3DS). */
        extern int g_p3dsRenderThr, p3ds_rthr_state;
        g_p3dsRenderThr ^= 1;
        printf("\n\x1b[33m== Dibujo en nucleo 1: %s ==\x1b[0m\n",
               g_p3dsRenderThr ? (p3ds_rthr_state == 0 ? "SI (no se pudo: New 3DS o sin nucleo 1)" : "SI")
                               : "NO (como antes)");
        return;
    }
    if ((hidKeysHeld() & (KEY_L | KEY_A)) == (KEY_L | KEY_A)) {
        /* L + A + tocar: detalle de los karts de la IA: x1 (original) /
         * x1,5 / x2 / x3 (cambian antes a modelos más simples). */
        extern float g_p3dsRacerLod;
        g_p3dsRacerLod = g_p3dsRacerLod < 1.25f ? 1.5f : g_p3dsRacerLod < 1.75f ? 2.0f :
                         g_p3dsRacerLod < 2.5f ? 3.0f : 1.0f;
        printf("\n\x1b[33m== Detalle karts IA: x%.1f ==\x1b[0m\n", (double)g_p3dsRacerLod);
        return;
    }
    if ((hidKeysHeld() & (KEY_L | KEY_DRIGHT)) == (KEY_L | KEY_DRIGHT)) {
        /* L + Derecha + tocar: tope de 20 fps en la Old SI/NO. */
        extern int g_p3dsCap20;
        g_p3dsCap20 ^= 1;
        printf("\n\x1b[33m== Tope 20 fps: %s ==\x1b[0m\n", g_p3dsCap20 ? "SI" : "NO");
        return;
    }
    if ((hidKeysHeld() & (KEY_L | KEY_DDOWN)) == (KEY_L | KEY_DDOWN)) {
        /* L + Abajo + tocar: tabla de enlaces de textura SI/NO. */
        extern int g_d3BindTable;
        g_d3BindTable ^= 1;
        printf("\n\x1b[33m== Tabla de texturas: %s ==\x1b[0m\n", g_d3BindTable ? "SI" : "NO");
        return;
    }
    if ((hidKeysHeld() & (KEY_L | KEY_DUP)) == (KEY_L | KEY_DUP)) {
        /* L + Arriba + tocar: % del núcleo 1 para el juego 80/70/60/50. */
        extern int p3ds_core1_set(int pct);
        extern int p3ds_audthr_limit;
        const int cur = p3ds_audthr_limit;
        const int want = cur >= 80 ? 70 : cur >= 70 ? 60 : cur >= 60 ? 50 : 80;
        printf("\n\x1b[33m== Nucleo 1 para el juego: %d %% ==\x1b[0m\n", p3ds_core1_set(want));
        return;
    }
    if ((hidKeysHeld() & (KEY_L | KEY_B)) == (KEY_L | KEY_B)) {
        /* L + B + tocar: trozo máximo de sonido 0 (sin partir) / 736 / 368. */
        extern int g_p3dsAudSub;
        g_p3dsAudSub = g_p3dsAudSub == 0 ? 736 : g_p3dsAudSub == 736 ? 368 : 0;
        printf("\n\x1b[33m== Trozo de sonido: %d ==\x1b[0m\n", g_p3dsAudSub);
        return;
    }
    if ((hidKeysHeld() & (KEY_L | KEY_DLEFT)) == (KEY_L | KEY_DLEFT)) {
        /* L + Izquierda + tocar: sonido de la carrera en red en el hilo SI/NO.
         * Se aplica al empezar la siguiente carrera en red. */
        extern int g_p3dsNetAudThr;
        g_p3dsNetAudThr = g_p3dsNetAudThr == 0 ? 20 : g_p3dsNetAudThr == 20 ? 30 :
                          g_p3dsNetAudThr == 30 ? 40 : 0;
        if (g_p3dsNetAudThr)
            printf("\n\x1b[33m== Sonido en red: HILO, nucleo 1 al %d %% ==\x1b[0m\n", g_p3dsNetAudThr);
        else
            printf("\n\x1b[33m== Sonido en red: BUCLE, nucleo 1 al 10 %% (como antes) ==\x1b[0m\n");
        return;
    }
    if ((hidKeysHeld() & (KEY_L | KEY_Y)) == (KEY_L | KEY_Y)) {
        /* L + Y + tocar: paso variable (como la N64) SI/NO. */
        extern int g_p3dsVarStep;
        g_p3dsVarStep = g_p3dsVarStep > 0 ? 0 : 1;
        printf("\n\x1b[33m== Paso variable: %s ==\x1b[0m\n",
               g_p3dsVarStep ? "SI (1 paso por imagen, como N64)" : "NO (pasos fijos, como antes)");
        return;
    }
    if (hidKeysHeld() & KEY_DDOWN) {
        g_d3DrawLevel = (g_d3DrawLevel + 1) % 5;
        printf("\n\x1b[33m== Distancia: %s ==\x1b[0m\n",
               g_d3DrawLevel == 0 ? "0 ORIGINAL" :
               g_d3DrawLevel == 1 ? "1 obj 75% / esc 8000" :
               g_d3DrawLevel == 2 ? "2 obj 65% / esc 6500" :
               g_d3DrawLevel == 3 ? "3 obj 50% / esc 4500" :
                                    "4 obj 40% / esc 3600");
        return;
    }
    if (hidKeysHeld() & KEY_DRIGHT) {
        /* Derecha + tocar: sonido en otro núcleo SI/NO (comparar en Old). */
        extern int g_p3dsAudThrUse;
        g_p3dsAudThrUse = (g_p3dsAudThrUse + 1) % 3;
        printf("\n\x1b[33m== Hilo sonido: %s ==\x1b[0m\n",
               g_p3dsAudThrUse == 0 ? "0 NO (en el bucle)" :
               g_p3dsAudThrUse == 1 ? "1 SI (como antes)" : "2 SI + diferido");
        return;
    }
    if (hidKeysHeld() & KEY_DLEFT) {
        /* Izquierda + tocar: eco del sonido (reverb) sí/no. */
        extern u8 alFXEnabled;
        alFXEnabled = alFXEnabled ? 0 : 1;
        printf("\n\x1b[33m== Eco sonido: %s ==\x1b[0m\n",
               alFXEnabled ? "SI" : "NO (ahorra CPU)");
        return;
    }
    if (hidKeysHeld() & KEY_DUP) {
        /* Arriba + tocar: recorte por los lados (triángulos gigantes). */
        extern int g_d3GuardClip;
        g_d3GuardClip ^= 1;
        printf("\n\x1b[33m== Recorte lados: %s ==\x1b[0m\n",
               g_d3GuardClip ? "SI" : "NO (como antes)");
        return;
    }
    if (hidKeysHeld() & KEY_B) {
        /* B + tocar: cortina del vacío: detrás -> apagada -> como antes. */
        extern int g_dkr3dsVoidBg;
        g_dkr3dsVoidBg = (g_dkr3dsVoidBg + 1) % 3;
        printf("\n\x1b[33m== Vacio: %s ==\x1b[0m\n",
               g_dkr3dsVoidBg == 1 ? "1 DETRAS" :
               g_dkr3dsVoidBg == 2 ? "2 APAGADO" : "0 COMO ANTES");
        return;
    }
    if (hidKeysHeld() & KEY_Y) {
        /* Y + tocar: camino rápido de triángulos (descartar de espaldas sin
         * copias ni divisiones) SI/NO. */
        extern int g_d3FastTri;
        g_d3FastTri ^= 1;
        printf("\n\x1b[33m== Triangulos rapidos: %s ==\x1b[0m\n",
               g_d3FastTri ? "SI (nuevo)" : "NO (como antes)");
        return;
    }
    if (hidKeysHeld() & KEY_A) {
        /* A + tocar: niebla 0 no / 1 x1 / 2 x1.5 / 3 x2. */
        extern int g_d3Fog;
        g_d3Fog = (g_d3Fog + 1) % 4;
        printf("\n\x1b[33m== Niebla: %s ==\x1b[0m\n",
               g_d3Fog == 0 ? "0 NO" : g_d3Fog == 1 ? "1 normal (x1)" :
               g_d3Fog == 2 ? "2 fuerte (x1.5)" : "3 muy fuerte (x2)");
        return;
    }
    if (hidKeysHeld() & KEY_X) {
        /* X + tocar: aplastar lo que pasa del plano lejano SI/NO. */
        extern int g_d3FarClamp;
        g_d3FarClamp ^= 1;
        printf("\n\x1b[33m== Aplastar lejano: %s ==\x1b[0m\n",
               g_d3FarClamp ? "SI" : "NO");
        return;
    }
    if ((hidKeysHeld() & (KEY_L | KEY_R)) == (KEY_L | KEY_R)) {
        /* L + R + tocar: quitar triángulos muy pequeños (0/1/2/3). */
        extern int g_d3TinyCull;
        g_d3TinyCull = (g_d3TinyCull + 1) % 4;
        printf("\n\x1b[33m== Triangulos chicos: %s ==\x1b[0m\n",
               g_d3TinyCull == 0 ? "0 NO (todos)" : g_d3TinyCull == 1 ? "1 quitar < 0,5 px" :
               g_d3TinyCull == 2 ? "2 quitar < 1 px" : "3 quitar < 2 px");
        return;
    }
    if (hidKeysHeld() & KEY_R) {
        /* R + tocar: activar/desactivar la escritura directa. */
        extern int g_d3Direct;
        g_d3Direct ^= 1;
        printf("\n\x1b[33m== Escritura directa: %s ==\x1b[0m\n",
               g_d3Direct ? "SI (nuevo)" : "NO (como antes)");
        return;
    }
    if (hidKeysHeld() & KEY_L) {
        /* L + tocar: activar/desactivar juntar lotes (para comparar fallos). */
        g_d3BatchLots ^= 1;
        printf("\n\x1b[33m== Juntar lotes: %s ==\x1b[0m\n",
               g_d3BatchLots ? "SI (nuevo)" : "NO (como antes)");
        return;
    }
    g_c3dForceNearest ^= 1;
    {   /* no tocar citro3d mientras el otro núcleo dibuja */
        extern void p3ds_render_async_finish(void);
        p3ds_render_async_finish();
    }
    gfx_citro3d_debug_reapply();
    printf("\n\x1b[33m== Texturas: %s ==\x1b[0m\n",
           g_c3dForceNearest ? "NITIDAS" : "suavizadas (original)");
}
#endif

extern int g_p3dsDebugMode; /* main_3ds.c */
extern int g_p3dsShowFps;   /* gfx_citro3d.c: contador de fps abajo */
#include "netui_3ds.h"

static int p3ds_scale_stick(int v) {
    /* Circle Pad: aprox. ±156. Stick N64 real: aprox. ±80. */
    int s = (v * 80) / 150;
    if (s > 80) s = 80;
    if (s < -80) s = -80;
    if (s > -6 && s < 6) s = 0; /* zona muerta */
    return s;
}

static void p3ds_input_pump(void) {
#ifdef __3DS__
    u32 held;
    circlePosition cp;
    circlePosition cs;
    unsigned int b = 0;

    hidScanInput();
    held = hidKeysHeld();
    hidCircleRead(&cp);
    memset(&cs, 0, sizeof(cs));
    if (s_cstickReady) {
        irrstScanInput();
        hidCstickRead(&cs); /* New 3DS: C-Stick. En 3DS normal queda a 0. */
    }

    /*
     * Controles (Diddy Kong Racing):
     *   A = acelerar (A)       B = frenar (B)       L = usar objeto (Z)
     *   R = saltar/derrapar (R)                     ZL = L (mapa/HUD)
     *   START = pausa          X/Y = C-arriba/C-izquierda
     *   Cruceta = cruceta N64 (menús)   ZR = C-abajo
     *   C-Stick (New 3DS) = botones C
     */
    if (held & KEY_A)      b |= N64_A_BUTTON;
    if (held & KEY_B)      b |= N64_B_BUTTON;
    if (held & KEY_L)      b |= N64_Z_TRIG;
    if (held & KEY_R)      b |= N64_R_TRIG;
    if (held & KEY_ZL)     b |= N64_L_TRIG;
    if (held & KEY_START)  b |= N64_START;
    if (held & KEY_SELECT) b |= N64_START;
    if (held & KEY_X)      b |= N64_U_CBTN;
    if (held & KEY_Y)      b |= N64_L_CBTN;
    if (held & KEY_ZR)     b |= N64_D_CBTN;
    if (held & KEY_DUP)    b |= N64_U_JPAD;
    if (held & KEY_DDOWN)  b |= N64_D_JPAD;
    if (held & KEY_DLEFT)  b |= N64_L_JPAD;
    if (held & KEY_DRIGHT) b |= N64_R_JPAD;
    if (cs.dy >  40) b |= N64_U_CBTN;
    if (cs.dy < -40) b |= N64_D_CBTN;
    if (cs.dx < -40) b |= N64_L_CBTN;
    if (cs.dx >  40) b |= N64_R_CBTN;

    {
        /* Botón/ventana del multijugador inalámbrico (pantalla de abajo).
         * Esta función se llama dos veces por imagen: la ventana solo una. */
        static u64 lastUi;
        u64 nowUi = svcGetSystemTick();
        int touchDown = (hidKeysDown() & KEY_TOUCH) != 0;
        int used = 0;
        if (nowUi - lastUi > SYSCLOCK_ARM11 / 125 || touchDown) {
            touchPosition tp;
            hidTouchRead(&tp);
            lastUi = nowUi;
            used = p3ds_netui_input(touchDown, tp.px, tp.py);
        }
        if (g_p3dsNetUi.modal) {
            b = 0; /* con la ventana abierta, el menú del juego no se mueve */
            cp.dx = cp.dy = 0;
        }
        if (used) {
            /* el toque era para la ventana de red */
        } else if (g_p3dsDebugMode) {
            p3ds_debug_touch();
        } else if (touchDown) {
            /* Modo normal: el contador de fps no se usa (v0.90). */
        }
    }

    s_padButtons = b;
    s_padStickX = p3ds_scale_stick(cp.dx);
    s_padStickY = p3ds_scale_stick(cp.dy);
#endif
}

void platform_input_init(void) {
#ifdef __3DS__
    /* El C-Stick y ZL/ZR del New 3DS se leen a través del servicio ir:rst. */
    if (!s_cstickReady && R_SUCCEEDED(irrstInit())) {
        s_cstickReady = 1;
    }
#endif
    p3ds_input_pump();
}
void platform_input_pump(void)                 { p3ds_input_pump(); }
void platform_input_sample_late(void)          { p3ds_input_pump(); }
void platform_input_commit_tick(uint64_t t)    { (void)t; }
void platform_input_latency_summary(void)      { }
void platform_input_queue_summary(void)        { }
int  platform_input_load_script(const char *p) { (void)p; return -1; }

int platform_pad_present(int port)            { return port == 0; }
int platform_pad_rumble_supported(int port)   { (void)port; return 0; }
int platform_pad_rumble(int port, int enabled) { (void)port; (void)enabled; return 0; }
void platform_pad_rumble_preferences_changed(void) { }
unsigned int platform_pad_buttons(int port)   { return port == 0 ? s_padButtons : 0u; }
void platform_pad_stick(int port, int *sx, int *sy) {
    if (sx) *sx = port == 0 ? s_padStickX : 0;
    if (sy) *sy = port == 0 ? s_padStickY : 0;
}

/* ===== Ritmo de frames ================================================== */
static int s_paceReady = 0;
static int s_fieldHz = 60;
static int s_minFields = 2;            /* 2 campos de 60 Hz = 30 fps original */
static int s_viLastPaceRebased = 0;
static MdkrPacingClock s_paceClock;

static void p3ds_pace_init(void) {
    const MdkrVideoConfig *vc;
    const char *cadence = "original";
    if (s_paceReady) return;
    s_paceReady = 1;
    vc = mdkr_video_config_current();
    if (vc != NULL &&
        vc->values[MDKR_VIDEO_SIMULATION_CADENCE].text[0] != '\0') {
        cadence = vc->values[MDKR_VIDEO_SIMULATION_CADENCE].text;
    }
    s_minFields = mdkr_pacing_min_fields(cadence);
    s_fieldHz = 60;
    if (!mdkr_pacing_clock_init(&s_paceClock, s_fieldHz, s_minFields,
                                MDKR_PACING_MAX_FIELDS)) {
        s_minFields = 2;
        (void)mdkr_pacing_clock_init(&s_paceClock, s_fieldHz, s_minFields,
                                     MDKR_PACING_MAX_FIELDS);
    }
    printf("[3DS] ritmo: %d Hz, %d campos por tick (cadencia %s)\n",
           s_fieldHz, s_minFields, cadence);
}

static uint64_t s_statSleepNs; /* tiempo dormido esperando el siguiente tick */

static uint64_t p3ds_sleep_until(uint64_t target_ns) {
    uint64_t start = platform_perf_monotonic_ns();
    uint64_t now = start;
    while (now < target_ns) {
        uint64_t rem = target_ns - now;
        p3ds_sleep_ns(rem > 1000000u ? rem - 500000u : 100000u);
        now = platform_perf_monotonic_ns();
    }
    s_statSleepNs += now - start;
    return now;
}

int platform_vi_pace_measure(void) {
    uint64_t now;
    uint64_t target;
    int rebased = 0;
    int wall;

    p3ds_pace_init();
    s_viLastPaceRebased = 0;
    now = platform_perf_monotonic_ns();
    target = mdkr_pacing_clock_target(&s_paceClock, now);
    if (now < target) {
        now = p3ds_sleep_until(target);
    }
    wall = mdkr_pacing_clock_commit(&s_paceClock, now, &rebased);
    if (rebased) {
        /* Pausa larga (menú HOME, tapa cerrada): no recuperar el tiempo. */
        wall = s_minFields;
        s_viLastPaceRebased = 1;
    }
    g_viLastWallFields = wall;
    g_viLastFields = wall;
    return wall;
}

int platform_pace_is_synthetic(void)    { return 0; }
int platform_pace_field_hz(void)        { p3ds_pace_init(); return s_fieldHz; }
int platform_sim_tick_fields(void)      { p3ds_pace_init(); return s_minFields; }
int platform_vi_pace_rebased(void)      { return s_viLastPaceRebased; }
int platform_vi_pace_compensating(void) { return 1; }
bool platform_sim_cadence_is_enhanced(void) { p3ds_pace_init(); return s_minFields == 1; }

static uint64_t s_simCumFields = 0;
void platform_vi_tick_clock_commit(unsigned tick_fields) { s_simCumFields += tick_fields; }
uint64_t platform_sim_field_count(void) { return s_simCumFields; }

/* Sin bucle de presentación extra: estas rutas solo se usan con interpolación. */
uint64_t platform_vi_present_pace_units(void) { return 0u; }
/* 07/12 (Old 3DS): "paso variable", como la N64. Golden Balloon avanza el
 * juego en pasos fijos de 2 campos (30/s) y, si la consola va lenta, hace
 * varios pasos seguidos por imagen sin dibujar (MEDIDO 2DS: 2,3-2,8 pasos por
 * imagen, 29-39 ms de lógica). La N64 hacía UN paso más largo (updateRate 2..6
 * campos). Aquí se usa la ruta "oracle" de stubs_dkr.c: un solo paso por
 * imagen con los campos que pasaron de verdad (2..6; más de 6 = el juego va
 * más lento, como en la N64 por debajo de 10 fps). El sonido y el reloj
 * avanzan con esos mismos campos. Nunca en red ni en New 3DS.
 * L + Y + tocar en modo técnico lo cambia. */
int g_p3dsVarStep = -1;            /* -1 = según consola (Old 1, New 0) */
int g_p3dsCap20 = 1;               /* Old: tope de 20 fps (L + Derecha + tocar) */
int g_p3dsVarStepLast;             /* campos del último paso (medidor) */
int platform_oracle_update_fields(uint64_t tick, int *fields) {
    extern int g_p3dsIsNew3DS, g_p3dsNetMatch;
    int f;
    (void)tick;
    if (fields) *fields = 0;
    if (g_p3dsVarStep < 0) g_p3dsVarStep = g_p3dsIsNew3DS ? 0 : 1;
    if (!g_p3dsVarStep || g_p3dsNetMatch || fields == NULL) return 0;
    /* 08/12: tope de 20 fps en la Old (como la N64): cada paso dura al
     * menos 3 campos (50 ms). Si la imagen salió antes, se espera aquí. Más
     * estable que saltar entre 20 y 30. L + Derecha + tocar lo quita. */
    if (g_p3dsCap20 && !g_p3dsIsNew3DS) {
        static uint64_t s_lastStep;
        const uint64_t now = platform_perf_monotonic_ns();
        const uint64_t want = s_lastStep + 50000000ull - 1500000ull; /* 50 ms (margen 1,5 ms) */
        if (s_lastStep != 0 && now < want && want - now < 60000000ull) {
            p3ds_sleep_until(want);
        }
        s_lastStep = platform_perf_monotonic_ns();
    }
    f = platform_vi_pace_measure();   /* duerme hasta 2 campos si va sobrado */
    if (g_p3dsCap20 && !g_p3dsIsNew3DS && f < 3) f = 3;
    if (f < 2) f = 2;
    if (f > 6) f = 6;
    g_p3dsVarStepLast = f;
    *fields = f;
    return 1;
}
int platform_oracle_update_fields_finish(void) { return 1; }

/* ===== Presentación ===================================================== */
/*
 * La imagen ya se ha enviado a la pantalla en gfx_citro3d.c (C3D_FrameEnd).
 * Aquí solo se lee la entrada y se comprueba si el sistema pide salir.
 */
#ifdef __3DS__
extern uint64_t g_c3dTicksBegin, g_c3dTicksRender, g_c3dTicksEnd;
extern uint32_t g_c3dDraws, g_c3dTris;
extern uint64_t g_c3dTicksDraw;
extern uint32_t g_c3dFrames, g_c3dTevBuilds;
extern uint64_t g_dkr3dsTicksVtx, g_dkr3dsTicksPoly, g_dkr3dsTicksBind;
extern uint32_t g_dkr3dsVtxCount, g_dkr3dsBinds;
extern uint64_t g_dkr3dsTicksAudio;
extern uint64_t g_dkr3dsTicksAudioCore;   /* hilo de sonido (otro núcleo) */
extern int p3ds_audthr_core;
extern unsigned g_p3dsAudThrDropped;
extern unsigned g_p3dsAudThrHelped;
extern int p3ds_audthr_limit;
extern unsigned dkr_audio_out_3ds_underruns(void);
extern uint64_t g_d3TkSetup, g_d3TkEmit, g_d3TkFlush, g_d3TkClip;
extern uint32_t g_d3PolyCalls, g_d3TriIn, g_d3TriOut, g_d3TriClip;
extern uint64_t g_d3TkRun, g_d3TkMtx, g_d3TkLoad;
extern uint32_t g_d3NMtx, g_d3NLoad;

/*
 * Medidor de rendimiento: cada 2 segundos, una línea en la pantalla inferior.
 *   fps   imágenes por segundo (el juego original va a 30)
 *   cpu   ms por imagen de juego + preparar el dibujo (lo que hay que bajar)
 *   gfx   ms por imagen preparando el dibujo para la GPU (parte de cpu)
 *   gpu   ms por imagen esperando a la GPU
 *   dorm  ms por imagen sobrantes (dormido esperando): >0 = hay margen
 *   tri   triángulos por imagen      cortes  cortes de sonido acumulados
 */
/* En modo técnico el medidor sale en la pantalla de abajo; en una carrera
 * en red sin modo técnico se apunta en tirones.txt (sin colores). */
extern int g_p3dsNetMatch;
void p3ds_tirones_log(const char *fmt, ...);
static void p3ds_perf_out(const char *fmt, ...) {
    char buf[256], clean[256];
    va_list ap;
    int i, j = 0;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (g_p3dsDebugMode) {
        fputs(buf, stdout);   /* pantalla de abajo, y ademas en tirones.txt */
    }
    for (i = 0; buf[i] && j < (int)sizeof(clean) - 1; i++) {
        if (buf[i] == '\x1b') {          /* saltar "\x1b[..m" */
            while (buf[i] && buf[i] != 'm') i++;
            if (!buf[i]) break;
            continue;
        }
        if (buf[i] == '\n') continue;
        clean[j++] = buf[i];
    }
    clean[j] = 0;
    {
        extern int g_p3dsNetHost;
        if (g_p3dsNetMatch)
            p3ds_tirones_log("medidor[%s]:%s", g_p3dsNetHost ? "ANF" : "INV", clean);
        else
            p3ds_tirones_log("medidor:%s", clean);
    }
}
#define printf p3ds_perf_out
static void p3ds_perf_report(void) {
    static uint64_t lastNs;
    static uint32_t frames;
    uint64_t now = platform_perf_monotonic_ns();
    frames++;
    if (lastNs == 0) { lastNs = now; frames = 0; return; }
    if (now - lastNs >= 2000000000ull && frames > 0) {
        const double tickMs = 1000.0 / (double)SYSCLOCK_ARM11;
        double elapsedMs = (double)(now - lastNs) / 1e6;
        double perFrame = elapsedMs / frames;
        double gpu = (double)(g_c3dTicksBegin + g_c3dTicksEnd) * tickMs / frames;
        double gfx = (double)g_c3dTicksRender * tickMs / frames;
        double sleepMs = (double)s_statSleepNs / 1e6 / frames;
        double cpu = perFrame - gpu - sleepMs;
        double mine = (double)g_c3dTicksDraw * tickMs / frames;
        printf("\x1b[36mfps=%.1f cpu=%.1f gfx=%.1f gpu=%.1f dorm=%.1f tri=%lu cortes=%u\x1b[0m\n"
               "\x1b[33m  mio=%.1f front=%.1f dib=%lu tev=%lu dl=%.2f\x1b[0m\n",
               frames * 1000.0 / elapsedMs, cpu, gfx, gpu, sleepMs,
               (unsigned long)(g_c3dTris / frames), dkr_audio_out_3ds_underruns(),
               mine, gfx - mine, (unsigned long)(g_c3dDraws / frames),
               (unsigned long)(g_c3dTevBuilds / frames),
               (double)g_c3dFrames / frames);
        /* Fases del frontend (ms por imagen). "poli" incluye "tex" y parte de
         * "mio" (los dibujos que se envían mientras se procesan triángulos). */
        printf("\x1b[32m  vtx=%.1f(%lu) poli=%.1f tex=%.1f(%lu) aud=%.1f\x1b[0m\n",
               (double)g_dkr3dsTicksVtx * tickMs / frames,
               (unsigned long)(g_dkr3dsVtxCount / frames),
               (double)g_dkr3dsTicksPoly * tickMs / frames,
               (double)g_dkr3dsTicksBind * tickMs / frames,
               (unsigned long)(g_dkr3dsBinds / frames),
               (double)g_dkr3dsTicksAudio * tickMs / frames);
        /* Hilo de sonido en otro núcleo: ms de ese núcleo por imagen (aud2),
         * núcleo usado (-1 = sin hilo, sonido en el bucle) y bloques saltados
         * por ir atrasado. */
        {
            extern int g_d3DrawLevel;
            extern int g_p3dsAudThrUse;
            extern uint64_t g_p3dsIntWaitTicks, g_p3dsDspTicks;
            extern unsigned g_p3dsDeferOverflow, g_p3dsDeferMaxCmds;
            extern int g_p3dsNetAudThr;
            printf("\x1b[32m  aud2=%.1f esp=%.1f dsp=%.1f cmd=%u/%u hilo=%d%s nucleo=%d lim=%d ayuda=%u saltos=%u dist=%d\x1b[0m\n",
                   (double)g_dkr3dsTicksAudioCore * tickMs / frames,
                   (double)g_p3dsIntWaitTicks * tickMs / frames,
                   (double)g_p3dsDspTicks * tickMs / frames,
                   g_p3dsDeferMaxCmds, g_p3dsDeferOverflow, g_p3dsAudThrUse,
                   g_p3dsNetAudThr ? "+red" : "", p3ds_audthr_core, p3ds_audthr_limit, g_p3dsAudThrHelped,
                   g_p3dsAudThrDropped, g_d3DrawLevel);
        }
        {   /* sonido (07/12, chasquidos): acumulados desde el arranque.
             * ovf = veces que llegó demasiado sonido y se tiró (tir = muestras),
             * ocu = huecos rellenados (cortes cortos que no cuentan en "cortes"). */
            extern void dkr_audio_out_3ds_extra(unsigned *ovf, unsigned *conc, unsigned *evicted);
            unsigned ovf, conc, ev;
            dkr_audio_out_3ds_extra(&ovf, &conc, &ev);
            extern unsigned g_p3dsNdspEmpty, g_p3dsNdspLow, g_p3dsAudDmaOut, g_p3dsAudDmaMax;
            printf("\x1b[36m  sonido: ovf=%u ocu=%u dspvacio=%u dmafalta=%u blq=%u trozo=%d\x1b[0m\n",
                   ovf, conc, g_p3dsNdspEmpty, g_p3dsAudDmaOut, g_p3dsAudBlkMax, g_p3dsAudSub);
            g_p3dsAudBlkMax = 0;
            {
                extern void dkr_audio_out_3ds_extra2(unsigned *, unsigned *, unsigned *, unsigned *);
                unsigned dr, sk, mf, fl;
                dkr_audio_out_3ds_extra2(&dr, &sk, &mf, &fl);
                printf("\x1b[36m  cola: tirados=%u saltos=%u minimo=%u ahora=%u\x1b[0m\n", dr, sk, mf, fl);
            }
            (void)ev; (void)g_p3dsNdspLow;
        }
        {   /* juego (07/12): pasadas del bucle por imagen dibujada (ticks),
             * de ellas sin dibujo (sin=), ms de mode_game, obj_update y
             * render_scene (armar la lista de dibujo) por imagen. */
            extern unsigned g_p3dsLoopTicks, g_p3dsLoopElided;
            extern unsigned long long g_p3dsModeTk, g_p3dsObjTk, g_p3dsSceneTk;
            extern int g_p3dsVarStep, g_p3dsVarStepLast;
            printf("\x1b[36m  juego: var=%d(%d) ticks=%.2f sin=%.2f modo=%.1f obj=%.1f esc=%.1f\x1b[0m\n",
                   g_p3dsVarStep, g_p3dsVarStepLast,
                   (double)g_p3dsLoopTicks / frames, (double)g_p3dsLoopElided / frames,
                   (double)g_p3dsModeTk * tickMs / frames, (double)g_p3dsObjTk * tickMs / frames,
                   (double)g_p3dsSceneTk * tickMs / frames);
            g_p3dsLoopTicks = g_p3dsLoopElided = 0;
            g_p3dsModeTk = g_p3dsObjTk = g_p3dsSceneTk = 0;
        }
        {   /* Dibujo en el núcleo 1: dibu = ms del hilo de dibujo por imagen,
             * espd = ms que el juego esperó al dibujo (gfxtask_wait). */
            extern int g_p3dsRenderThr, p3ds_rthr_state;
            extern uint64_t g_p3dsRenderWaitTicks, g_p3dsRenderBusyTicks;
            printf("\x1b[32m  nuc1dib=%d(%d) dibu=%.1f espd=%.1f\x1b[0m\n",
                   g_p3dsRenderThr, p3ds_rthr_state,
                   (double)g_p3dsRenderBusyTicks * tickMs / frames,
                   (double)g_p3dsRenderWaitTicks * tickMs / frames);
            g_p3dsRenderBusyTicks = g_p3dsRenderWaitTicks = 0;
        }
        /* Desglose del sonido (ms por imagen): descomprimir, cambiar
         * velocidad, volumen/paneo, mezclas, filtros. */
        {
            extern unsigned long long g_p3dsMixTicks[5];
            extern u8 alFXEnabled;
            printf("\x1b[32m  audx: adpcm=%.1f res=%.1f env=%.1f mez=%.1f fil=%.1f eco=%d\x1b[0m\n",
                   (double)g_p3dsMixTicks[0] * tickMs / frames,
                   (double)g_p3dsMixTicks[1] * tickMs / frames,
                   (double)g_p3dsMixTicks[2] * tickMs / frames,
                   (double)g_p3dsMixTicks[3] * tickMs / frames,
                   (double)g_p3dsMixTicks[4] * tickMs / frames,
                   alFXEnabled ? 1 : 0);
            for (int k = 0; k < 5; k++) g_p3dsMixTicks[k] = 0;
        }
        /* Desglose de "poli" (ms y cuentas por imagen):
         *   prep  preparar el estado antes de cada lote
         *   tri   pasar cada triángulo al búfer (incluye vac)
         *   vac   vaciar el búfer hacia mi renderer ("mio" va dentro)
         *   rec   recortar triángulos que cruzan el plano cercano
         *   lot   lotes   ent/sal  triángulos que entran/salen
         *   cor   triángulos por el camino lento de recorte */
        printf("\x1b[35m  prep=%.1f tri=%.1f vac=%.1f rec=%.1f\n"
               "  lot=%lu ent=%lu sal=%lu cor=%lu\x1b[0m\n",
               (double)g_d3TkSetup * tickMs / frames,
               (double)g_d3TkEmit * tickMs / frames,
               (double)g_d3TkFlush * tickMs / frames,
               (double)g_d3TkClip * tickMs / frames,
               (unsigned long)(g_d3PolyCalls / frames),
               (unsigned long)(g_d3TriIn / frames),
               (unsigned long)(g_d3TriOut / frames),
               (unsigned long)(g_d3TriClip / frames));
        {
            {
                extern uint64_t g_d3PrepA, g_d3PrepB, g_d3PrepC, g_d3PrepD, g_d3PrepE;
                printf("\x1b[35m  prep: modos=%.1f comb=%.1f tex=%.1f resto=%.1f lote=%.1f\x1b[0m\n",
                       (double)g_d3PrepA * tickMs / frames, (double)g_d3PrepB * tickMs / frames,
                       (double)g_d3PrepC * tickMs / frames, (double)g_d3PrepD * tickMs / frames,
                       (double)g_d3PrepE * tickMs / frames);
                g_d3PrepA = g_d3PrepB = g_d3PrepC = g_d3PrepD = g_d3PrepE = 0;
            }
            extern uint32_t g_d3GuardTris, g_d3TinyCulled;
            extern int g_d3TinyCull;
            printf("\x1b[35m  lados=%lu chicos=%lu (nivel %d)\x1b[0m\n", (unsigned long)(g_d3GuardTris / frames),
                   (unsigned long)(g_d3TinyCulled / frames), g_d3TinyCull);
            {   /* texm: enlaces de textura por imagen: memo / acierto rápido /
                 * búsqueda completa (ms) / nueva; subidas (ms) */
                extern uint32_t g_d3BindMemo, g_d3BindAccel, g_d3BindScan, g_d3BindNew, g_d3BindUps;
                extern uint64_t g_d3BindScanTk, g_d3BindUpTk;
                printf("\x1b[35m  texm: memo=%lu rap=%lu bus=%lu(%.1f) nue=%lu sub=%lu(%.1f)\x1b[0m\n",
                       (unsigned long)(g_d3BindMemo / frames), (unsigned long)(g_d3BindAccel / frames),
                       (unsigned long)(g_d3BindScan / frames), (double)g_d3BindScanTk * tickMs / frames,
                       (unsigned long)(g_d3BindNew / frames), (unsigned long)(g_d3BindUps / frames),
                       (double)g_d3BindUpTk * tickMs / frames);
                g_d3BindMemo = g_d3BindAccel = g_d3BindScan = g_d3BindNew = g_d3BindUps = 0;
                g_d3BindScanTk = g_d3BindUpTk = 0;
                {
                    extern uint64_t g_d3BindKeyTk, g_d3BindLookTk, g_d3BindAfterTk;
                    extern uint32_t g_d3BindTabHit;
                    extern int g_d3BindTable;
                    printf("\x1b[35m  bind: clave=%.1f busca=%.1f despues=%.1f tabla=%d(%lu)\x1b[0m\n",
                           (double)g_d3BindKeyTk * tickMs / frames, (double)g_d3BindLookTk * tickMs / frames,
                           (double)g_d3BindAfterTk * tickMs / frames, g_d3BindTable,
                           (unsigned long)(g_d3BindTabHit / frames));
                    g_d3BindTabHit = 0;
                    g_d3BindKeyTk = g_d3BindLookTk = g_d3BindAfterTk = 0;
                }
            }
            g_d3GuardTris = 0;
            g_d3TinyCulled = 0;
        }
        /* Lectura de la lista de dibujo (ms y cuentas por imagen):
         *   run  todo el recorrido de la lista (incluye vtx y poli)
         *   mat  cargar matrices        car  cargar texturas en TMEM
         *   dl   lo que queda: interpretar comandos y demás */
        {
            double run = (double)g_d3TkRun * tickMs / frames;
            double vtxMs = (double)g_dkr3dsTicksVtx * tickMs / frames;
            double poliMs = (double)g_dkr3dsTicksPoly * tickMs / frames;
            double mat = (double)g_d3TkMtx * tickMs / frames;
            double car = (double)g_d3TkLoad * tickMs / frames;
            printf("\x1b[37m  run=%.1f mat=%.1f(%lu) car=%.1f(%lu) dl=%.1f\x1b[0m\n",
                   run, mat, (unsigned long)(g_d3NMtx / frames),
                   car, (unsigned long)(g_d3NLoad / frames),
                   run - vtxMs - poliMs - mat - car);
        }
        g_d3TkRun = g_d3TkMtx = g_d3TkLoad = 0;
        g_d3NMtx = g_d3NLoad = 0;
        g_d3TkSetup = g_d3TkEmit = g_d3TkFlush = g_d3TkClip = 0;
        g_d3PolyCalls = g_d3TriIn = g_d3TriOut = g_d3TriClip = 0;
        lastNs = now;
        frames = 0;
        s_statSleepNs = 0;
        g_c3dTicksBegin = g_c3dTicksRender = g_c3dTicksEnd = 0;
        g_c3dDraws = 0;
        g_c3dTris = 0;
        g_c3dTicksDraw = 0;
        g_c3dFrames = 0;
        g_c3dTevBuilds = 0;
        g_dkr3dsTicksVtx = g_dkr3dsTicksPoly = g_dkr3dsTicksBind = 0;
        g_dkr3dsVtxCount = g_dkr3dsBinds = 0;
        g_dkr3dsTicksAudio = 0;
        g_dkr3dsTicksAudioCore = 0;
        { extern uint64_t g_p3dsIntWaitTicks, g_p3dsDspTicks; g_p3dsIntWaitTicks = 0; g_p3dsDspTicks = 0; }
    }
}
#undef printf
#endif

#ifdef __3DS__
/*
 * Medidor de tirones: si entre dos imágenes pasan más de 34 ms, se apunta una
 * línea en sdmc:/3ds/dkr/tirones.txt con en qué se fue el tiempo (ms):
 *   total    tiempo entre las dos imágenes
 *   unzip    descomprimiendo datos del juego (gzip/rzip)
 *   fuente   redibujando letras a 4x
 *   subir    convirtiendo/subiendo texturas a la GPU
 *   tex      todo el trabajo de texturas del frontend (incluye fuente y subir)
 *   aud      sintetizando sonido        cortes  cortes de sonido nuevos
 *   resto    lo demás (lógica del juego, carga de objetos, dibujo...)
 */
uint64_t g_p3dsTicksInflate;
extern uint64_t g_p3dsTicksOutline, g_p3dsTicksUpload;
/* ===== Guardado de partida en segundo plano =============================
 * stubs_dkr.c deja la partida en memoria y pide aquí que se escriba. El hilo
 * espera 300 ms (el juego suele guardar varias veces seguidas), escribe en la
 * SD y apunta cuánto tardó en tirones.txt. Prioridad más baja que el juego:
 * solo usa la CPU cuando el juego está esperando la siguiente imagen. */
extern int dkr_eeprom_flush_now_3ds(void);
void p3ds_tirones_log(const char *fmt, ...);
static LightLock s_saveLock;
static LightEvent s_saveEvent;
static Thread s_saveThread;
static volatile int s_saveDirty, s_saveQuit, s_saveReady;

void p3ds_save_lock(void)   { if (s_saveReady) LightLock_Lock(&s_saveLock); }
void p3ds_save_unlock(void) { if (s_saveReady) LightLock_Unlock(&s_saveLock); }

static void p3ds_log_flush(void);
static void p3ds_saver_main(void *arg) {
    (void)arg;
    for (;;) {
        /* Despierta al pedir un guardado o cada 3 s para volcar el registro. */
        LightEvent_WaitTimeout(&s_saveEvent, 3000000000LL);
        p3ds_log_flush();
        while (s_saveDirty) {
            uint64_t t0;
            int ok;
            if (!s_saveQuit) svcSleepThread(300000000LL);
            s_saveDirty = 0;
            t0 = svcGetSystemTick();
            ok = dkr_eeprom_flush_now_3ds();
            p3ds_tirones_log("guardado en SD (hilo de fondo): %.0f ms%s",
                             (double)(svcGetSystemTick() - t0) / 268111.856,
                             ok ? "" : " (FALLO)");
        }
        if (s_saveQuit) {
            p3ds_log_flush();
            break;
        }
    }
}

static void p3ds_saver_ensure(void) {
    if (!s_saveReady) {
        s32 prio = 0x30;
        LightLock_Init(&s_saveLock);
        LightEvent_Init(&s_saveEvent, RESET_ONESHOT);
        s_saveReady = 1;
        svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
        prio = prio + 2 > 0x3F ? 0x3F : prio + 2;
        s_saveThread = threadCreate(p3ds_saver_main, NULL, 64 * 1024, prio, -2, false);
        if (s_saveThread == NULL) {
            /* Sin hilo: guardar aquí mismo, como antes. */
            s_saveReady = 0;
            return;
        }
    }
}

void p3ds_saver_request(void) {
    p3ds_saver_ensure();
    if (!s_saveReady) {
        /* Sin hilo: guardar aquí mismo, como antes. */
        dkr_eeprom_flush_now_3ds();
        return;
    }
    s_saveDirty = 1;
    LightEvent_Signal(&s_saveEvent);
}

/* Al salir: escribir lo pendiente y esperar al hilo. */
void p3ds_saver_shutdown(void) {
    if (!s_saveReady || s_saveThread == NULL) return;
    s_saveQuit = 1;
    LightEvent_Signal(&s_saveEvent);
    threadJoin(s_saveThread, U64_MAX);
    threadFree(s_saveThread);
    s_saveThread = NULL;
}

/* Añade una línea a tirones.txt. Escribir en la SD en cada imagen lenta
 * frenaba el juego, así que las líneas se guardan en memoria (64 KB) y el hilo
 * de fondo las escribe cada 3 s y al salir. */
#define P3DS_LOG_CAP (64 * 1024)
static char s_logBuf[P3DS_LOG_CAP];
static size_t s_logLen;
static int s_logFull;
static LightLock s_logLock;
static int s_logLockReady;

/* Registros en la SD (tirones.txt, red_*.txt, arranque_cia.txt): solo en
 * builds de prueba (make LOGS=1). En la versión para distribuir no se escribe
 * nada en la SD. */
#ifndef P3DS_LOGS
#define P3DS_LOGS 0
#endif
static void p3ds_saver_ensure(void);
void p3ds_tirones_log(const char *fmt, ...) {
    va_list ap;
    char line[256];
    int n;
    /* Registro (tirones.txt) solo en modo técnico: en modo normal no se
     * escribe nada en la SD. */
    if (!P3DS_LOGS || !g_p3dsDebugMode) return;
    va_start(ap, fmt);
    n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof(line) - 2) n = (int)sizeof(line) - 2;
    line[n++] = '\n';
    if (!s_logLockReady) { LightLock_Init(&s_logLock); s_logLockReady = 1; }
    LightLock_Lock(&s_logLock);
    if (s_logLen + (size_t)n <= P3DS_LOG_CAP) {
        memcpy(s_logBuf + s_logLen, line, (size_t)n);
        s_logLen += (size_t)n;
    } else {
        s_logFull = 1;
    }
    LightLock_Unlock(&s_logLock);
    p3ds_saver_ensure();
}
/* Lo llama el hilo de fondo: vuelca lo acumulado a la SD. */
static void p3ds_log_flush(void) {
    static char out[P3DS_LOG_CAP];
    size_t len;
    int full;
    FILE *f;
    if (!s_logLockReady) return;
    LightLock_Lock(&s_logLock);
    len = s_logLen;
    full = s_logFull;
    memcpy(out, s_logBuf, len);
    s_logLen = 0;
    s_logFull = 0;
    LightLock_Unlock(&s_logLock);
    if (len == 0 && !full) return;
    f = fopen("sdmc:/3ds/dkr/tirones.txt", "a");
    if (f == NULL) return;
    fwrite(out, 1, len, f);
    if (full) fputs("(... lineas perdidas: memoria llena)\n", f);
    fclose(f);
}

static void p3ds_hitch_check(void) {
    static uint64_t lastNs, pInf, pOut, pUp, pBind, pAud;
    static unsigned pCut, lines;
    const double tickMs = 1000.0 / (double)SYSCLOCK_ARM11;
    uint64_t now = platform_perf_monotonic_ns();
    uint64_t inf = g_p3dsTicksInflate, out = g_p3dsTicksOutline;
    uint64_t up = g_p3dsTicksUpload, bind = g_dkr3dsTicksBind;
    uint64_t aud = g_dkr3dsTicksAudio;
    unsigned cut = dkr_audio_out_3ds_underruns();
    if (lastNs == 0) {
        p3ds_tirones_log("--- sesion iniciada (se apuntan imagenes de mas de 34 ms) ---");
        now = platform_perf_monotonic_ns();
    } else {
        double total = (double)(now - lastNs) / 1e6;
        if (total > 34.0) {
            /* bind y aud los pone a 0 el medidor del modo técnico. */
            double dInf = (double)(inf - pInf) * tickMs;
            double dOut = (double)(out - pOut) * tickMs;
            double dUp = (double)(up - pUp) * tickMs;
            double dTex = (double)(bind >= pBind ? bind - pBind : bind) * tickMs;
            double dAud = (double)(aud >= pAud ? aud - pAud : aud) * tickMs;
            double rest = total - dInf - dTex - dAud;
            p3ds_tirones_log("img %lu: total=%.0f unzip=%.0f fuente=%.0f subir=%.0f "
                             "tex=%.0f aud=%.0f resto=%.0f cortes=+%u",
                             (unsigned long)g_frameCounter, total, dInf, dOut, dUp,
                             dTex, dAud, rest < 0 ? 0.0 : rest, cut - pCut);
            lines++;
            /* Escribir en la SD también tarda: no contarlo en la siguiente. */
            now = platform_perf_monotonic_ns();
        }
    }
    lastNs = now;
    pInf = inf; pOut = out; pUp = up; pBind = bind; pAud = aud; pCut = cut;
}
#endif

static void p3ds_frame_boundary(int counted) {
#ifdef __3DS__
    if (!aptMainLoop()) {
        platform_request_exit(0);
    }
    if ((hidKeysHeld() & (KEY_START | KEY_SELECT)) == (KEY_START | KEY_SELECT)) {
        /* START + SELECT a la vez = salir al Homebrew Launcher. */
        platform_request_exit(0);
    }
#endif
    p3ds_input_pump();
    if (counted) {
#ifdef __3DS__
        p3ds_hitch_check();
        if (g_p3dsDebugMode) p3ds_perf_report();
#endif
        g_frameCounter++;
        g_surfaceFrameCounter++;
    }
    if (g_headlessFrames >= 0 && g_frameCounter >= g_headlessFrames) {
        platform_request_exit(0);
    }
}

void platform_frame_sync(void)         { p3ds_frame_boundary(1); }
void platform_frame_sync_no_swap(void) { p3ds_frame_boundary(1); }
void platform_frame_service(void)      { p3ds_frame_boundary(0); }

void platform_headless_tick_complete(int tick_count) {
    if (g_headlessTicks >= 0 && tick_count >= g_headlessTicks) {
        platform_request_exit(0);
    }
}

void platform_sdl_present(void) { }

unsigned platform_present_display_rate(void)             { return 60u; }
uint64_t platform_present_display_quantum_units(void)    { return 0u; }
int platform_present_subloop_fields(void)                { return 0; }
int platform_present_slot_alpha_active(void)             { return 0; }
void platform_present_endpoint_gate(void)                { }
void platform_present_config_apply(void)                 { }
int platform_present_occlusion_visible_bit_honest(void)  { return 1; }
int platform_present_occlusion_visible_bit(void)         { return 1; }
int platform_app_active_honest(void)                     { return 1; }
uint64_t platform_present_quantum_variance_ppm(void)     { return 0u; }
unsigned platform_present_quantum_sample_count(void)     { return 0u; }
uint64_t platform_present_quantum_transition_count(void) { return 0u; }
const char *platform_present_quantum_timing_name(void)   { return "3ds-vblank"; }

/* ===== Capturas / contenido extra (no disponibles en 3DS) =============== */
int platform_capture_active(void) { return 0; }
void platform_capture_toggle(void) { }

int platform_frame_capture_request_once(const char *png_path,
                                        char *error, size_t error_size) {
    (void)png_path;
    if (error && error_size) snprintf(error, error_size, "no disponible en 3DS");
    return 0;
}
int platform_frame_capture_pending(void) { return 0; }

int platform_modern_character_capture_request_once(
    const char *png_path, char *error, size_t error_size) {
    (void)png_path;
    if (error && error_size) snprintf(error, error_size, "no disponible en 3DS");
    return 0;
}
int platform_modern_character_capture_pending(void)         { return 0; }
int platform_modern_character_visibility_request_once(void) { return 0; }
int platform_modern_character_visibility_requested(void)    { return 0; }
int platform_modern_character_visibility_pending(void)      { return 0; }
int platform_modern_character_visibility_diagnostics(
    MdkrModernCharacterVisibilityDiagnostics *diagnostics) {
    if (diagnostics) memset(diagnostics, 0, sizeof(*diagnostics));
    return 0;
}

/* Los content packs (mods) no se cargan en 3DS. */
void platform_content_packs_init(void)        { }
void platform_content_packs_models_init(void) { }
void platform_content_packs_shutdown(void)    { }
void platform_content_packs_toggle(void)      { }
const struct MdkrModRegistry *platform_content_packs_registry(void) { return NULL; }

/* ===== Sondas de telemetría del PC: sin efecto ========================== */
void mdkr_pace_probe_racer(int playerIndex, float x, float y, float z, int clockFrames) {
    (void)playerIndex; (void)x; (void)y; (void)z; (void)clockFrames;
}
void mdkr_pace_probe_vehicle(int playerIndex, int vehicleID) { (void)playerIndex; (void)vehicleID; }
void mdkr_pace_probe_progress(int playerIndex, int checkpoint, int lap) {
    (void)playerIndex; (void)checkpoint; (void)lap;
}
void mdkr_pace_probe_finish(int lap, int raceFinished, int finishPosition,
                            int racerIndex, int playerIndex,
                            int racePosition, int racerCount, int lapCount,
                            int itemQuantity, int itemType) {
    (void)lap; (void)raceFinished; (void)finishPosition; (void)racerIndex;
    (void)playerIndex; (void)racePosition; (void)racerCount; (void)lapCount;
    (void)itemQuantity; (void)itemType;
}
void mdkr_pace_probe_ghost(int ghostBank) { (void)ghostBank; }
void mdkr_phone_party_publish_race_state(
    int port, int racing, int itemType, int itemLevel, int itemQuantity,
    int lap, int lapTotal, int position, int fieldSize, int countdown,
    int finished, int finishPosition) {
    (void)port; (void)racing; (void)itemType; (void)itemLevel; (void)itemQuantity;
    (void)lap; (void)lapTotal; (void)position; (void)fieldSize; (void)countdown;
    (void)finished; (void)finishPosition;
}
void mdkr_ground_probe(int playerIndex, int racerIndex, int groundedWheels,
                       int s0, int s1, int s2, int s3,
                       int xrot, int zrot, int inputBlocked) {
    (void)playerIndex; (void)racerIndex; (void)groundedWheels; (void)s0; (void)s1;
    (void)s2; (void)s3; (void)xrot; (void)zrot; (void)inputBlocked;
}
