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
/* 15/12: en una partida en red, Golden Balloon pide salir del programa al
 * terminar (en PC el lanzador vuelve a la sala). En 3DS eso se convierte en
 * "volver al menú" (net_match_3ds.c + thread3_main.c). p3ds_request_exit_hard
 * (START + SELECT, cerrar desde HOME) sale siempre. */
extern int p3ds_net_soft_end(int code);
static void p3ds_request_exit_hard(int code) {
    if (!s_exitRequested) {
        s_exitRequested = 1;
        s_exitCode = code;
        p3ds_errores_log("SALIDA pedida (START+SELECT/HOME): codigo=%d", code);
    }
}
unsigned long g_p3dsExitFrom; /* 15/12: quién pidió salir (para online.txt) */
void platform_request_exit(int code) {
    g_p3dsExitFrom = (unsigned long)(uintptr_t)__builtin_return_address(0);
    if (!s_exitRequested && p3ds_net_soft_end(code)) {
        p3ds_errores_log("SALIDA en red -> volver al menu: codigo=%d desde=0x%08lX",
                         code, (unsigned long)(uintptr_t)__builtin_return_address(0));
        return;
    }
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
 *   3 = objetos al 52 %, escenario hasta 4500 (15/12; antes 50 %)
 * Lo leen platform/enh_draw_distance.c (objetos) y game/src/tracks.c
 * (segmentos del escenario). Cruceta abajo + tocar en modo técnico. */
int g_d3DrawLevel = 0;
unsigned g_p3dsDistCulled;   /* 15/12: objetos no dibujados por la distancia reducida (tracks.c) */
float g_p3dsRacerLod = 1.0f;   /* Old: multiplicador de distancia para el detalle de los karts IA (L + A + tocar) */
unsigned g_p3dsAudDmaOut, g_p3dsAudDmaMax;
int g_p3dsAudSub = 0;          /* trozo máximo de sonido (0 = sin partir); main_3ds.c pone el de la Old */
unsigned g_p3dsAudBlkMax;      /* bloque de sonido más largo pedido (medidor "blq") */   /* medidor "dmafalta"/"dmamax" (audiomgr.c) */
unsigned g_p3dsLoopTicks, g_p3dsLoopElided;              /* medidor "juego" */
unsigned long long g_p3dsModeTk, g_p3dsObjTk, g_p3dsSceneTk;
double g_p3dsJModo, g_p3dsJObj, g_p3dsJEsc, g_p3dsJTicks;   /* 14/12: línea ">> logica" */
unsigned long long g_p3dsRObjTk[2], g_p3dsRLvlTk, g_p3dsRHudTk;   /* 14/12: línea ">> esc" */
unsigned g_p3dsRObjN[2];
unsigned long long g_p3dsMG[10], g_p3dsR3dTk;
int g_p3dsCamObs = 1;   /* 14/12: medir choques de cámara (OBSERVE); la Old lo apaga (main_3ds.c) */   /* 14/12: líneas ">> modo" y modelo 3D de karts */
static void p3ds_debug_touch(void) {
    if (!(hidKeysDown() & KEY_TOUCH)) return;
    /* Combinaciones de dos botones primero (si no, gana el botón suelto). */
    if ((hidKeysHeld() & (KEY_R | KEY_Y)) == (KEY_R | KEY_Y)) {
        /* R + Y + tocar: karts compilados SI/NO (A2.2, gfx_pc_dkr.c g_d3ObjCompile). */
        extern int g_d3ObjCompile;
        g_d3ObjCompile ^= 1;
        printf("\n\x1b[33m== Karts compilados: %s ==\x1b[0m\n", g_d3ObjCompile ? "SI" : "NO (como antes)");
        return;
    }
    if ((hidKeysHeld() & (KEY_R | KEY_DRIGHT)) == (KEY_R | KEY_DRIGHT)) {
        /* 15/12 R + Derecha + tocar: no dibujar objetos fuera de la vista
         * SI/NO (g_p3dsObjCull, objects.c). (Antes: SHADE fijo de Taj, sin
         * ganancia medida; queda siempre en SI.) */
        extern int g_p3dsObjCull;
        g_p3dsObjCull ^= 1;
        printf("\n\x1b[33m== Quitar objetos fuera de la vista: %s ==\x1b[0m\n",
               g_p3dsObjCull ? "SI" : "NO (como antes)");
        return;
    }
    if ((hidKeysHeld() & (KEY_R | KEY_DLEFT)) == (KEY_R | KEY_DLEFT)) {
        /* 15/12 R + Izquierda + tocar: objetos compilados en la selección de
         * personaje SI/NO (g_d3ObjMenu, objects.c). */
        extern int g_d3ObjMenu;
        g_d3ObjMenu ^= 1;
        printf("\n\x1b[33m== Objetos compilados en seleccion de personaje: %s ==\x1b[0m\n",
               g_d3ObjMenu ? "SI" : "NO (como antes)");
        return;
    }
    if ((hidKeysHeld() & (KEY_R | KEY_DDOWN)) == (KEY_R | KEY_DDOWN)) {
        /* R + Abajo + tocar: medición de choques de cámara SI/NO (g_p3dsCamObs). */
        extern int g_p3dsCamObs;
        g_p3dsCamObs ^= 1;
        printf("\n\x1b[33m== Medir choques de camara: %s ==\x1b[0m\n", g_p3dsCamObs ? "SI" : "NO (Old)");
        return;
    }
    if ((hidKeysHeld() & (KEY_R | KEY_DUP)) == (KEY_R | KEY_DUP)) {
        /* R + Arriba + tocar: objetos guardados enteros (opción 1, g_d3KCache):
         * 0 no / 1 solo karts / 2 karts y otros objetos (15/12). */
        extern int g_d3KCache;
        g_d3KCache = (g_d3KCache + 1) % 3;
        printf("\n\x1b[33m== Guardados enteros: %s ==\x1b[0m\n",
               g_d3KCache == 0 ? "NO" : g_d3KCache == 1 ? "solo karts" : "karts y otros");
        return;
    }
    if ((hidKeysHeld() & (KEY_R | KEY_X)) == (KEY_R | KEY_X)) {
        /* R + X + tocar: sprites de karts grabados SI/NO (opción B, g_d3SprCompile). */
        extern int g_d3SprCompile;
        g_d3SprCompile ^= 1;
        printf("\n\x1b[33m== Sprites de karts grabados: %s ==\x1b[0m\n", g_d3SprCompile ? "SI" : "NO");
        return;
    }
    if ((hidKeysHeld() & (KEY_R | KEY_B)) == (KEY_R | KEY_B)) {
        /* R + B + tocar: escenario compilado SI/NO (gfx_pc_dkr.c g_d3SegCompile). */
        extern int g_d3SegCompile, g_c3dGpuVtxOk;
        g_d3SegCompile ^= 1;
        printf("\n\x1b[33m== Escenario compilado: %s%s ==\x1b[0m\n",
               g_d3SegCompile ? "SI" : "NO (como antes)",
               g_c3dGpuVtxOk ? "" : " (NO DISPONIBLE: shader viejo)");
        return;
    }
    if ((hidKeysHeld() & (KEY_R | KEY_A)) == (KEY_R | KEY_A)) {
        /* R + A + tocar: vértices por GPU 0 no / 1 sí / 2 sí con caras al
         * revés (prueba). gfx_pc_dkr.c g_d3GpuVtx. */
        extern int g_d3GpuVtx, g_c3dGpuVtxOk;
        g_d3GpuVtx = (g_d3GpuVtx + 1) % 3;
        printf("\n\x1b[33m== Vertices por GPU: %s%s ==\x1b[0m\n",
               g_d3GpuVtx == 0 ? "NO (como antes)" : g_d3GpuVtx == 1 ? "SI" : "SI, caras al reves",
               g_c3dGpuVtxOk ? "" : " (NO DISPONIBLE: shader viejo)");
        return;
    }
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
        /* L + Derecha + tocar: tope de la Old 25 -> 20 -> sin tope -> 25. */
        extern int g_p3dsCap20, g_p3dsCapFps;
        if (g_p3dsCap20 && g_p3dsCapFps >= 25) g_p3dsCapFps = 20;
        else if (g_p3dsCap20) g_p3dsCap20 = 0;
        else { g_p3dsCap20 = 1; g_p3dsCapFps = 25; }
        printf("\n\x1b[33m== Tope fps: %s ==\x1b[0m\n",
               !g_p3dsCap20 ? "SIN TOPE" : g_p3dsCapFps >= 25 ? "25" : "20");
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
               g_d3DrawLevel == 3 ? "3 obj 52% / esc 4500" :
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
            /* Modo normal: el contador de fps no se usa (v0.90), salvo en
             * builds FPS=1, donde tocar lo oculta/muestra. */
#if defined(P3DS_FPS) && P3DS_FPS
            g_p3dsShowFps ^= 1;
#endif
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
#ifndef P3DS_CAP
#define P3DS_CAP 30
#endif
/* 14/12: tope de la Old elegido al compilar (CAP=20/25/30; 30 = sin tope
 * extra, el juego no pasa de 30). L + Derecha + tocar en modo técnico. */
int g_p3dsCap20 = (P3DS_CAP < 30) ? 1 : 0;
int g_p3dsCapFps = (P3DS_CAP >= 25) ? 25 : 20;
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
        /* 14/12: 25 fps = 40 ms, 20 fps = 50 ms (margen 1,5 ms). */
        const uint64_t stepNs = g_p3dsCapFps >= 25 ? 40000000ull : 50000000ull;
        const uint64_t want = s_lastStep + stepNs - 1500000ull;
        if (s_lastStep != 0 && now < want && want - now < 60000000ull) {
            p3ds_sleep_until(want);
        }
        s_lastStep = platform_perf_monotonic_ns();
    }
    f = platform_vi_pace_measure();   /* duerme hasta 2 campos si va sobrado */
    /* Con tope 20 cada paso son 3 campos justos. Con tope 25 (40 ms = 2,4
     * campos) el reloj por rejilla de platform_vi_pace_measure da 2 o 3
     * campos y guarda el resto: el juego sigue a velocidad real. */
    if (g_p3dsCap20 && !g_p3dsIsNew3DS && g_p3dsCapFps < 25 && f < 3) f = 3;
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
/* 15/12 ">> run": copias de la ventana actual para imprimir al final. */
static double s_p3dsZone[5], s_p3dsZoneObj[5], s_p3dsKartsMs, s_p3dsOtrosMs, s_p3dsOtrosN, s_p3dsRunMs;
static double s_p3dsRep[6];
static double s_p3dsSpr[4];   /* 15/12: sprites grabados (rep grab fall desc) para ">> orep" */   /* 15/12 ">> orep": tot vtx tri env norm (ms), vértices cargados */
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
            {   /* 14/12: copia para la línea ">> logica" del final */
                extern double g_p3dsJModo, g_p3dsJObj, g_p3dsJEsc, g_p3dsJTicks;
                g_p3dsJModo = (double)g_p3dsModeTk * tickMs / frames;
                g_p3dsJObj = (double)g_p3dsObjTk * tickMs / frames;
                g_p3dsJEsc = (double)g_p3dsSceneTk * tickMs / frames;
                g_p3dsJTicks = (double)g_p3dsLoopTicks / frames;
            }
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
        {   /* Dentro de "mio" (14/12): combinadores nuevos / copiados de la
             * caché / C3D_DrawArrays (ms y cuentas por imagen). */
            extern uint64_t g_c3dTkBuild, g_c3dTkApply, g_c3dTkC3d;
            extern uint32_t g_c3dNApply, g_c3dNCollide;
            extern uint32_t g_c3dTexBinds, g_c3dTexBindSkip, g_c3dEnvWrites, g_c3dEnvSkip;
            printf("\x1b[33m  mio: comb=%.1f(%lu ocup %lu) aplic=%.1f(%lu) c3d=%.1f\x1b[0m\n",
                   (double)g_c3dTkBuild * tickMs / frames,
                   (unsigned long)(g_c3dTevBuilds / frames), (unsigned long)(g_c3dNCollide / frames),
                   (double)g_c3dTkApply * tickMs / frames, (unsigned long)(g_c3dNApply / frames),
                   (double)g_c3dTkC3d * tickMs / frames);
            /* enlaces de textura enviados/ahorrados, etapas TEV enviadas/ahorradas */
            printf("\x1b[33m  envio: tex=%lu(ahorro %lu) tev=%lu(ahorro %lu)\x1b[0m\n",
                   (unsigned long)(g_c3dTexBinds / frames), (unsigned long)(g_c3dTexBindSkip / frames),
                   (unsigned long)(g_c3dEnvWrites / frames), (unsigned long)(g_c3dEnvSkip / frames));
            g_c3dTkBuild = g_c3dTkApply = g_c3dTkC3d = 0;
            g_c3dNApply = g_c3dNCollide = 0;
            g_c3dTexBinds = g_c3dTexBindSkip = g_c3dEnvWrites = g_c3dEnvSkip = 0;
        }
        {   /* Escenario (14/12): ms del recorrido de la lista dentro de la
             * pista (opaco / transparente), lotes, triángulos y vértices. */
            extern uint64_t g_d3TrkTk[5], g_d3TrkObjTk[5];
            extern uint32_t g_d3TrkLots[2], g_d3TrkTris[2], g_d3TrkVtx[2];
            for (int z = 0; z < 5; z++) {
                s_p3dsZone[z] = (double)g_d3TrkTk[z] * tickMs / frames;
                s_p3dsZoneObj[z] = (double)g_d3TrkObjTk[z] * tickMs / frames;
            }
            printf("\x1b[36m  pista: op=%.1fms lot=%lu tri=%lu vtx=%lu  tr=%.1fms lot=%lu tri=%lu\x1b[0m\n",
                   (double)g_d3TrkTk[0] * tickMs / frames, (unsigned long)(g_d3TrkLots[0] / frames),
                   (unsigned long)(g_d3TrkTris[0] / frames), (unsigned long)(g_d3TrkVtx[0] / frames),
                   (double)g_d3TrkTk[1] * tickMs / frames, (unsigned long)(g_d3TrkLots[1] / frames),
                   (unsigned long)(g_d3TrkTris[1] / frames));
            memset(g_d3TrkTk, 0, sizeof(g_d3TrkTk));
            memset(g_d3TrkObjTk, 0, sizeof(g_d3TrkObjTk));
            g_d3TrkLots[0] = g_d3TrkLots[1] = g_d3TrkTris[0] = g_d3TrkTris[1] = 0;
            g_d3TrkVtx[0] = g_d3TrkVtx[1] = 0;
        }
        {   /* A2 (14/12): objetos por imagen (karts / otros): cuántos, cuántos
             * iguales a la imagen anterior sin contar matrices ni vértices,
             * lotes, órdenes y ms dentro de ellos. */
            extern uint32_t g_d3ObjN[2], g_d3ObjSame[2], g_d3ObjLots[2], g_d3ObjCmds[2];
            extern uint64_t g_d3ObjTk[2];
            printf("\x1b[36m  karts: n=%.1f igual=%.1f lot=%lu ord=%lu %.1fms  otros: n=%.1f igual=%.1f lot=%lu ord=%lu %.1fms\x1b[0m\n",
                   (double)g_d3ObjN[0] / frames, (double)g_d3ObjSame[0] / frames,
                   (unsigned long)(g_d3ObjLots[0] / frames), (unsigned long)(g_d3ObjCmds[0] / frames),
                   (double)g_d3ObjTk[0] * tickMs / frames,
                   (double)g_d3ObjN[1] / frames, (double)g_d3ObjSame[1] / frames,
                   (unsigned long)(g_d3ObjLots[1] / frames), (unsigned long)(g_d3ObjCmds[1] / frames),
                   (double)g_d3ObjTk[1] * tickMs / frames);
            s_p3dsKartsMs = (double)g_d3ObjTk[0] * tickMs / frames;
            s_p3dsOtrosMs = (double)g_d3ObjTk[1] * tickMs / frames;
            s_p3dsOtrosN = (double)g_d3ObjN[1] / frames;
            for (int k = 0; k < 2; k++) { g_d3ObjN[k] = g_d3ObjSame[k] = g_d3ObjLots[k] = g_d3ObjCmds[k] = 0; g_d3ObjTk[k] = 0; }
            {   /* Qué órdenes de los karts cambian entre imágenes: los 4
                 * códigos con más cambios (hex) y cuántas veces por imagen;
                 * largo = karts cuya lista cambió de tamaño. */
                extern uint32_t g_d3ObjDiffOp[256], g_d3ObjDiffLen;
                int top[4] = { -1, -1, -1, -1 };
                for (int op = 0; op < 256; op++) {
                    for (int t = 0; t < 4; t++) {
                        if (top[t] < 0 || g_d3ObjDiffOp[op] > g_d3ObjDiffOp[top[t]]) {
                            for (int u = 3; u > t; u--) top[u] = top[u - 1];
                            top[t] = op;
                            break;
                        }
                    }
                }
                printf("\x1b[36m  cambia:");
                for (int t = 0; t < 4; t++)
                    if (top[t] >= 0 && g_d3ObjDiffOp[top[t]] > 0)
                        printf(" %02X=%.1f", top[t], (double)g_d3ObjDiffOp[top[t]] / frames);
                printf(" largo=%.1f\x1b[0m\n", (double)g_d3ObjDiffLen / frames);
                memset(g_d3ObjDiffOp, 0, sizeof(g_d3ObjDiffOp));
                g_d3ObjDiffLen = 0;
            }
        }
        {   /* Karts compilados (A2.2): repetidos / grabados / fallidos / en
             * descanso por imagen y triángulos perdidos (acumulado). */
            extern int g_d3ObjCompile;
            extern uint32_t g_d3KRep, g_d3KRec, g_d3KFail, g_d3KCool, g_d3KLost;
            printf("\x1b[36m  kcomp=%d rep=%.1f grab=%.1f fall=%.1f desc=%.1f perd=%lu\x1b[0m\n",
                   g_d3ObjCompile, (double)g_d3KRep / frames, (double)g_d3KRec / frames,
                   (double)g_d3KFail / frames, (double)g_d3KCool / frames, (unsigned long)g_d3KLost);
            g_d3KRep = g_d3KRec = g_d3KFail = g_d3KCool = 0;
            {
                extern uint32_t g_d3KWhy[6];
                printf("\x1b[36m  kmotivo: mixto=%lu parte=%lu shade=%lu cuenta=%lu mapa=%lu c3d=%lu\x1b[0m\n",
                       (unsigned long)g_d3KWhy[0], (unsigned long)g_d3KWhy[1], (unsigned long)g_d3KWhy[2],
                       (unsigned long)g_d3KWhy[3], (unsigned long)g_d3KWhy[4], (unsigned long)g_d3KWhy[5]);
                {   /* Último fallo por "cuenta" (dibujos grabados / lotes / pista). */
                    extern int g_d3KCntRec, g_d3KCntLot, g_d3KCntSeg;
                    if (g_d3KWhy[3] > 0)
                        printf("\x1b[36m  kcuenta: dib=%d lotes=%d pista=%d\x1b[0m\n",
                               g_d3KCntRec, g_d3KCntLot, g_d3KCntSeg);
                }
                memset(g_d3KWhy, 0, sizeof(g_d3KWhy));   /* por ventana, no acumulado */
                {   /* krep: reparto del tiempo al REPETIR karts (ms por imagen). */
                    extern uint64_t g_d3KRtk[14];
                    extern uint32_t g_d3KRn[13];
                    extern uint64_t g_c3dcDynTk[3];
                    printf("\x1b[33m  krep: tot=%.1f mtx=%.1f vtx=%.1f mw=%.1f tri=%.1f(env %.1f) norm=%.1f resto=%.1f huella=%.1f\x1b[0m\n",
                           (double)g_d3KRtk[0] * tickMs / frames, (double)g_d3KRtk[1] * tickMs / frames,
                           (double)g_d3KRtk[2] * tickMs / frames, (double)g_d3KRtk[3] * tickMs / frames,
                           (double)g_d3KRtk[4] * tickMs / frames, (double)g_d3KRtk[7] * tickMs / frames,
                           (double)g_d3KRtk[5] * tickMs / frames, (double)g_d3KRtk[8] * tickMs / frames,
                           (double)g_d3KRtk[6] * tickMs / frames);
                    s_p3dsRep[0] = (double)g_d3KRtk[0] * tickMs / frames;
                    s_p3dsRep[1] = (double)g_d3KRtk[2] * tickMs / frames;
                    s_p3dsRep[2] = (double)g_d3KRtk[4] * tickMs / frames;
                    s_p3dsRep[3] = (double)g_d3KRtk[7] * tickMs / frames;
                    s_p3dsRep[4] = (double)g_d3KRtk[5] * tickMs / frames;
                    s_p3dsRep[5] = (double)g_d3KRn[8] / frames;
                    printf("\x1b[33m  kcant: rep=%.1f mtx=%lu vtx=%lu(v %lu) mw=%lu pol=%lu tri=%lu norm=%lu dib=%lu\x1b[0m\n",
                           (double)g_d3KRn[0] / frames,
                           (unsigned long)(g_d3KRn[1] / frames), (unsigned long)(g_d3KRn[2] / frames),
                           (unsigned long)(g_d3KRn[8] / frames), (unsigned long)(g_d3KRn[3] / frames),
                           (unsigned long)(g_d3KRn[4] / frames), (unsigned long)(g_d3KRn[5] / frames),
                           (unsigned long)(g_d3KRn[6] / frames), (unsigned long)(g_d3KRn[7] / frames));
                    printf("\x1b[33m  kfus: igual=%lu de %lu  norm: dl=%lu %.1fms cpu=%lu %.1fms\x1b[0m\n",
                           (unsigned long)(g_d3KRn[9] / frames), (unsigned long)(g_d3KRn[7] / frames),
                           (unsigned long)(g_d3KRn[10] / frames), (double)g_d3KRtk[9] * tickMs / frames,
                           (unsigned long)(g_d3KRn[11] / frames), (double)g_d3KRtk[10] * tickMs / frames);
                    extern uint32_t g_d3KSyncRun;
                    printf("\x1b[33m  kenv: estado=%.1f unif=%.1f dibujar=%.1f  ksprite: sync=%.1f(%lu ord, ejec %lu) run=%.1f\x1b[0m\n",
                           (double)g_c3dcDynTk[0] * tickMs / frames, (double)g_c3dcDynTk[1] * tickMs / frames,
                           (double)g_c3dcDynTk[2] * tickMs / frames,
                           (double)g_d3KRtk[11] * tickMs / frames, (unsigned long)(g_d3KRn[12] / frames),
                           (unsigned long)(g_d3KSyncRun / frames),
                           (double)g_d3KRtk[12] * tickMs / frames);
                    g_d3KSyncRun = 0;
                    {
                        extern int g_d3SprCompile;
                        extern uint32_t g_d3SprRep, g_d3SprRec, g_d3SprFail, g_d3SprCool;
                        printf("\x1b[33m  kspr(B)=%d rep=%.1f grab=%.1f fall=%.1f desc=%.1f\x1b[0m\n",
                               g_d3SprCompile, (double)g_d3SprRep / frames, (double)g_d3SprRec / frames,
                               (double)g_d3SprFail / frames, (double)g_d3SprCool / frames);
                        s_p3dsSpr[0] = (double)g_d3SprRep / frames; s_p3dsSpr[1] = (double)g_d3SprRec / frames;
                        s_p3dsSpr[2] = (double)g_d3SprFail / frames; s_p3dsSpr[3] = (double)g_d3SprCool / frames;
                        g_d3SprRep = g_d3SprRec = g_d3SprFail = g_d3SprCool = 0;
                        extern uint32_t g_d3SprWhy[6];
                        extern uint64_t g_d3SprRepTk;
                        printf("\x1b[33m  kscam: kart=%.1f fot=%.1f est=%.1f cont=%.1f igual=%.1f nuevo=%.1f  rep=%.1fms\x1b[0m\n",
                               (double)g_d3SprWhy[0] / frames, (double)g_d3SprWhy[1] / frames,
                               (double)g_d3SprWhy[2] / frames, (double)g_d3SprWhy[3] / frames,
                               (double)g_d3SprWhy[4] / frames, (double)g_d3SprWhy[5] / frames,
                               (double)g_d3SprRepTk * tickMs / frames);
                        memset(g_d3SprWhy, 0, sizeof(g_d3SprWhy));
                        {   /* kvtx: cargas de vértices iguales a la imagen anterior */
                            extern uint32_t g_d3KVtxN, g_d3KVtxSame, g_d3KVtxApp, g_d3KVtxKartSame;
                            extern uint64_t g_d3KVtxHashTk;
                            printf("\x1b[33m  kvtx: cargas=%lu iguales=%lu anex=%lu karts_igual=%.1f huella=%.2fms\x1b[0m\n",
                                   (unsigned long)(g_d3KVtxN / frames), (unsigned long)(g_d3KVtxSame / frames),
                                   (unsigned long)(g_d3KVtxApp / frames), (double)g_d3KVtxKartSame / frames,
                                   (double)g_d3KVtxHashTk * tickMs / frames);
                            g_d3KVtxN = g_d3KVtxSame = g_d3KVtxApp = g_d3KVtxKartSame = 0;
                            g_d3KVtxHashTk = 0;
                        }
                        {   /* kcache: karts enteros guardados (opción 1) */
                            extern int g_d3KCache;
                            extern uint32_t g_d3KCHit, g_d3KCBuild, g_d3KCMiss, g_d3KCBad;
                            printf("\x1b[33m  kcache=%d usa=%.1f guarda=%.1f cambia=%.1f malo=%.1f\x1b[0m\n",
                                   g_d3KCache, (double)g_d3KCHit / frames, (double)g_d3KCBuild / frames,
                                   (double)g_d3KCMiss / frames, (double)g_d3KCBad / frames);
                            g_d3KCHit = g_d3KCBuild = g_d3KCMiss = g_d3KCBad = 0;
                            extern uint32_t g_d3KCWhy[10];
                            printf("\x1b[33m  kcmal:");
                            for (int w = 0; w < 10; w++) printf(" %d=%.1f", w, (double)g_d3KCWhy[w] / frames);
                            printf("\x1b[0m\n");
                            memset(g_d3KCWhy, 0, sizeof(g_d3KCWhy));
                        }
                        g_d3SprRepTk = 0;
                    }
                    {   /* kest: reparto de poner el estado grabado (pista + karts) */
                        extern uint64_t g_c3dcApTk[4];
                        printf("\x1b[33m  kest: niebla=%.1f prof=%.1f tex=%.1f comb=%.1f\x1b[0m\n",
                               (double)g_c3dcApTk[0] * tickMs / frames, (double)g_c3dcApTk[1] * tickMs / frames,
                               (double)g_c3dcApTk[2] * tickMs / frames, (double)g_c3dcApTk[3] * tickMs / frames);
                        memset(g_c3dcApTk, 0, sizeof(g_c3dcApTk));
                    }
                    memset(g_c3dcDynTk, 0, sizeof(g_c3dcDynTk));
                    memset(g_d3KRtk, 0, sizeof(g_d3KRtk));
                    memset(g_d3KRn, 0, sizeof(g_d3KRn));
                }
            }
        }
        {   /* Escenario compilado (14/12): trozos repetidos / grabados /
             * fallidos / en descanso por imagen, dibujos repetidos, memoria. */
            extern int g_d3SegCompile;
            extern uint32_t g_d3SegRep, g_d3SegRec, g_d3SegFail, g_d3SegCool;
            extern uint32_t g_c3dcDraws, g_c3dcFull;
            extern int gfx_c3dc_vbo_kb(void), gfx_c3dc_recs(void);
            extern uint32_t g_c3dVboFull[2];
            if (g_c3dVboFull[0] || g_c3dVboFull[1])   /* 16/12: dibujos saltados por búfer lleno */
                printf("\x1b[31m  vbo LLENO: normal=%lu compacto=%lu\x1b[0m\n",
                       (unsigned long)g_c3dVboFull[0], (unsigned long)g_c3dVboFull[1]);
            g_c3dVboFull[0] = g_c3dVboFull[1] = 0;
            printf("\x1b[36m  compil=%d rep=%.1f grab=%.1f fall=%.1f desc=%.1f dib=%lu kb=%d reg=%d lleno=%lu\x1b[0m\n",
                   g_d3SegCompile,
                   (double)g_d3SegRep / frames, (double)g_d3SegRec / frames,
                   (double)g_d3SegFail / frames, (double)g_d3SegCool / frames,
                   (unsigned long)(g_c3dcDraws / frames), gfx_c3dc_vbo_kb(), gfx_c3dc_recs(),
                   (unsigned long)g_c3dcFull);
            g_d3SegRep = g_d3SegRec = g_d3SegFail = g_d3SegCool = 0;
            g_c3dcDraws = 0;
        }
        {   /* Vértices por GPU (14/12): triángulos por la GPU / por la CPU
             * estando activo, dibujos compactos, matrices nuevas, cortes de
             * lote por cambio de matriz/caras/uv, vértices perdidos. */
            extern int g_d3GpuVtx;
            extern uint32_t g_d3GpuTris, g_d3GpuCpuTris, g_d3GpuMtx, g_d3GpuLost, g_d3GpuSplit;
            extern uint32_t g_c3dGpuDraws;
            printf("\x1b[35m  gpuv=%d gtri=%lu cpu=%lu gdib=%lu mat=%lu corte=%lu perd=%lu\x1b[0m\n",
                   g_d3GpuVtx,
                   (unsigned long)(g_d3GpuTris / frames), (unsigned long)(g_d3GpuCpuTris / frames),
                   (unsigned long)(g_c3dGpuDraws / frames), (unsigned long)(g_d3GpuMtx / frames),
                   (unsigned long)(g_d3GpuSplit / frames), (unsigned long)g_d3GpuLost);
            g_d3GpuTris = g_d3GpuCpuTris = g_d3GpuMtx = g_d3GpuSplit = 0;
            g_c3dGpuDraws = 0;
        }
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
            s_p3dsRunMs = run;
            double vtxMs = (double)g_dkr3dsTicksVtx * tickMs / frames;
            double poliMs = (double)g_dkr3dsTicksPoly * tickMs / frames;
            double mat = (double)g_d3TkMtx * tickMs / frames;
            double car = (double)g_d3TkLoad * tickMs / frames;
            printf("\x1b[37m  run=%.1f mat=%.1f(%lu) car=%.1f(%lu) dl=%.1f\x1b[0m\n",
                   run, mat, (unsigned long)(g_d3NMtx / frames),
                   car, (unsigned long)(g_d3NLoad / frames),
                   run - vtxMs - poliMs - mat - car);
        }
        /* 14/12: repetir fps y cpu al final (la consola de abajo solo deja
         * ver las últimas líneas en las fotos). */
        {   /* 15/12 ">> run": reparto del recorrido de la lista (ms por imagen).
             * pista op/tr = escenario; olas; fx = partículas y objetos
             * transparentes; objop = bucle de objetos opacos (sombras, agua);
             * en esas zonas ya se restó lo de karts/otros; resto = cielo, HUD... */
            double z[5], sum = 0.0;
            for (int k = 0; k < 5; k++) {
                z[k] = s_p3dsZone[k] - s_p3dsZoneObj[k];
                if (z[k] < 0.0) z[k] = 0.0;
                sum += z[k];
            }
            printf("\x1b[33m  >> run=%.1f op=%.1f tr=%.1f olas=%.1f fx=%.1f objop=%.1f karts=%.1f otros=%.1f resto=%.1f\x1b[0m\n",
                   s_p3dsRunMs, z[0], z[1], z[2], z[3], z[4], s_p3dsKartsMs, s_p3dsOtrosMs,
                   s_p3dsRunMs - sum - s_p3dsKartsMs - s_p3dsOtrosMs);
            /* ">> otros": objetos que no son karts compilados (por imagen) y
             * los 4 tipos más caros: bhv=ms/cuántos(repetidos). */
            extern uint32_t g_d3ORep, g_d3ORec, g_d3OFail, g_d3OCool;
            extern uint64_t g_d3OBhvTk[256];
            extern uint32_t g_d3OBhvN[256], g_d3OBhvRep[256];
            extern int g_d3ObjMenu;
            extern int g_p3dsObjCull;
            extern unsigned g_p3dsObjCulled;
            extern unsigned g_p3dsDistCulled;
            extern int g_d3DrawLevel;
            printf("\x1b[33m  >> otros: n=%.1f rep=%.1f grab=%.1f fall=%.1f desc=%.1f menu=%d vista=%d fuera=%.1f dist%d=%.1f\x1b[0m\n",
                   s_p3dsOtrosN, (double)g_d3ORep / frames, (double)g_d3ORec / frames,
                   (double)g_d3OFail / frames, (double)g_d3OCool / frames, g_d3ObjMenu,
                   g_p3dsObjCull, (double)g_p3dsObjCulled / frames,
                   g_d3DrawLevel, (double)g_p3dsDistCulled / frames);
            g_p3dsObjCulled = 0;
            g_p3dsDistCulled = 0;
            g_d3ORep = g_d3ORec = g_d3OFail = g_d3OCool = 0;
            {   /* ">> omal": fallos al grabar (mix par sha cue map c3d otro), por
                 * qué cambia la huella (cont hered resto) y entradas en descanso
                 * (por fallos / por no repetirse). Por imagen. */
                extern uint32_t g_d3OWhy[7], g_d3OCam[3], g_d3OCoolIn[2];
                extern uint32_t g_d3OShadeRec, g_d3OColMiss;
                extern int g_d3ShadeOk;
                printf("\x1b[33m  >> taj: shade=%d grab=%.1f colcamb=%.1f\x1b[0m\n", g_d3ShadeOk,
                       (double)g_d3OShadeRec / frames, (double)g_d3OColMiss / frames);
                g_d3OShadeRec = g_d3OColMiss = 0;
                printf("\x1b[33m  >> omal: f=%.1f/%.1f/%.1f/%.1f/%.1f/%.1f/%.1f cam=%.1f/%.1f/%.1f dIn=%.1f/%.1f\x1b[0m\n",
                       (double)g_d3OWhy[0] / frames, (double)g_d3OWhy[1] / frames, (double)g_d3OWhy[2] / frames,
                       (double)g_d3OWhy[3] / frames, (double)g_d3OWhy[4] / frames, (double)g_d3OWhy[5] / frames,
                       (double)g_d3OWhy[6] / frames,
                       (double)g_d3OCam[0] / frames, (double)g_d3OCam[1] / frames, (double)g_d3OCam[2] / frames,
                       (double)g_d3OCoolIn[0] / frames, (double)g_d3OCoolIn[1] / frames);
                {   /* último fallo "cuenta": dibujos grabados / lotes contados (tipo) */
                    extern int g_d3OCntRec, g_d3OCntLot, g_d3OCntBhv;
                    if (g_d3OWhy[3] > 0)
                        printf("\x1b[33m  >> ocue: dib=%d lotes=%d bhv=%d\x1b[0m\n", g_d3OCntRec, g_d3OCntLot, g_d3OCntBhv);
                }
                memset(g_d3OWhy, 0, sizeof(g_d3OWhy));
                memset(g_d3OCam, 0, sizeof(g_d3OCam));
                memset(g_d3OCoolIn, 0, sizeof(g_d3OCoolIn));
                printf("\x1b[33m  >> orep: tot=%.1f vtx=%.1f tri=%.1f(env %.1f) norm=%.1f v=%.0f spr=%.1f/%.1f/%.1f/%.1f\x1b[0m\n",
                       s_p3dsRep[0], s_p3dsRep[1], s_p3dsRep[2], s_p3dsRep[3], s_p3dsRep[4], s_p3dsRep[5],
                       s_p3dsSpr[0], s_p3dsSpr[1], s_p3dsSpr[2], s_p3dsSpr[3]);
            }
            {
                int top[4] = { -1, -1, -1, -1 };
                for (int b = 0; b < 256; b++) {
                    if (g_d3OBhvTk[b] == 0) continue;
                    for (int t = 0; t < 4; t++) {
                        if (top[t] < 0 || g_d3OBhvTk[b] > g_d3OBhvTk[top[t]]) {
                            for (int u = 3; u > t; u--) top[u] = top[u - 1];
                            top[t] = b;
                            break;
                        }
                    }
                }
                extern uint32_t g_d3OBhvCool[256];
                extern uint8_t g_d3OBhvWhy[256], g_d3OBhvCam[256];
                printf("\x1b[33m  >> otop:");
                /* bhv=ms/cuántos r=repetidos d=en descanso w=último fallo (0 ninguno,
                 * 1..7 como omal f) c=último cambio de huella (0 ninguno, 1 cont,
                 * 2 heredado, 3 resto) */
                for (int t = 0; t < 4; t++)
                    if (top[t] >= 0)
                        printf(" %d=%.1f/%.1f r%.1f d%.1f w%d c%d", top[t], (double)g_d3OBhvTk[top[t]] * tickMs / frames,
                               (double)g_d3OBhvN[top[t]] / frames, (double)g_d3OBhvRep[top[t]] / frames,
                               (double)g_d3OBhvCool[top[t]] / frames, g_d3OBhvWhy[top[t]], g_d3OBhvCam[top[t]]);
                memset(g_d3OBhvCool, 0, sizeof(g_d3OBhvCool));
                memset(g_d3OBhvWhy, 0, sizeof(g_d3OBhvWhy));
                memset(g_d3OBhvCam, 0, sizeof(g_d3OBhvCam));
                printf("\x1b[0m\n");
                memset(g_d3OBhvTk, 0, sizeof(g_d3OBhvTk));
                memset(g_d3OBhvN, 0, sizeof(g_d3OBhvN));
                memset(g_d3OBhvRep, 0, sizeof(g_d3OBhvRep));
            }
        }
        {   /* 14/12 ">> logica": modo = mode_game entero; dentro: obj =
             * obj_update (ini / objs sueltos / corredores / resto) y esc =
             * render_scene (armar la lista); aud = sonido en este hilo. */
            extern unsigned long long g_p3dsObjPh[4];
            extern unsigned g_p3dsObjPhN[2];
            const double o0 = (double)g_p3dsObjPh[0] * tickMs / frames;
            const double o1 = (double)g_p3dsObjPh[1] * tickMs / frames;
            const double o2 = (double)g_p3dsObjPh[2] * tickMs / frames;
            printf("\x1b[33m  >> logica: pasos=%.2f modo=%.1f obj=%.1f(ini %.1f objs %.1f/%u corr %.1f/%u resto %.1f) esc=%.1f aud=%.1f\x1b[0m\n",
                   g_p3dsJTicks, g_p3dsJModo, g_p3dsJObj, o0, o1,
                   (unsigned)(g_p3dsObjPhN[0] / frames), o2, (unsigned)(g_p3dsObjPhN[1] / frames),
                   g_p3dsJObj - o0 - o1 - o2, g_p3dsJEsc,
                   (double)g_dkr3dsTicksAudio * tickMs / frames);
            memset(g_p3dsObjPh, 0, sizeof(g_p3dsObjPh));
            memset(g_p3dsObjPhN, 0, sizeof(g_p3dsObjPhN));
            /* ">> esc": dentro de render_scene: nivel = pista + objetos;
             * dentro de nivel: karts y otros objetos (armar su lista); hud. */
            {
                const double lv = (double)g_p3dsRLvlTk * tickMs / frames;
                const double rk = (double)g_p3dsRObjTk[0] * tickMs / frames;
                const double ro = (double)g_p3dsRObjTk[1] * tickMs / frames;
                {   /* scam: por qué no se repiten los trozos de pista */
                    extern uint32_t g_d3SegWhy[9];
                    static const char *const sn[9] = { "cont", "prim", "env", "niebla", "caras",
                                                       "fmul", "vista", "ajus", "tesc" };
                    {   /* 15/12: solo si hay algo (ahorra sitio en la pantalla de abajo) */
                        uint32_t any = 0;
                        for (int w = 0; w < 9; w++) any |= g_d3SegWhy[w];
                        if (any) {
                            printf("\x1b[33m  >> scam:");
                            for (int w = 0; w < 9; w++) printf(" %s=%.1f", sn[w], (double)g_d3SegWhy[w] / frames);
                            printf("\x1b[0m\n");
                        }
                    }
                    memset(g_d3SegWhy, 0, sizeof(g_d3SegWhy));
                    {
                        extern uint32_t g_d3SegDec[14];
                        printf("\x1b[33m  >> sdec:");
                        for (int w = 0; w < 14; w++) printf(" %d=%.1f", w, (double)g_d3SegDec[w] / frames);
                        printf("\x1b[0m\n");
                        memset(g_d3SegDec, 0, sizeof(g_d3SegDec));
                    }
                    {   /* sok: grabados que no valen + texturas borradas por imagen */
                        extern uint32_t g_c3dcOkWhy[3];
                        extern uint64_t gfx_dkr_texture_ids_deleted;
                        static uint64_t s_lastDel;
                        if (g_c3dcOkWhy[0] | g_c3dcOkWhy[1] | g_c3dcOkWhy[2] ||
                            gfx_dkr_texture_ids_deleted != s_lastDel)
                        printf("\x1b[33m  >> sok: epoca=%.1f texborr=%.1f texcamb=%.1f  borradas=%.1f\x1b[0m\n",
                               (double)g_c3dcOkWhy[0] / frames, (double)g_c3dcOkWhy[1] / frames,
                               (double)g_c3dcOkWhy[2] / frames,
                               (double)(gfx_dkr_texture_ids_deleted - s_lastDel) / frames);
                        s_lastDel = gfx_dkr_texture_ids_deleted;
                        memset(g_c3dcOkWhy, 0, sizeof(g_c3dcOkWhy));
                    }
                }
                printf("\x1b[33m  >> esc: nivel=%.1f(karts %.1f/%u [modelo %.1f] otros %.1f/%u pista+resto %.1f) hud=%.1f\x1b[0m\n",
                       lv, rk, (unsigned)(g_p3dsRObjN[0] / frames), (double)g_p3dsR3dTk * tickMs / frames,
                       ro, (unsigned)(g_p3dsRObjN[1] / frames),
                       lv - rk - ro, (double)g_p3dsRHudTk * tickMs / frames);
                g_p3dsR3dTk = 0;
                {   /* ">> modo": trozos de mode_game fuera de obj y esc */
                    static const char *const nm[10] = { "ia", "hudt", "cam", "orden", "anim",
                                                        "niebla", "pres", "auth", "cad", "hudg" };
                    double sum = 0.0;
                    printf("\x1b[33m  >> modo:");
                    for (int w = 0; w < 10; w++) {
                        const double v = (double)g_p3dsMG[w] * tickMs / frames;
                        sum += v;
                        printf(" %s=%.1f", nm[w], v);
                    }
                    printf(" sin=%.1f\x1b[0m\n", g_p3dsJModo - g_p3dsJObj - g_p3dsJEsc - sum);
                    memset(g_p3dsMG, 0, sizeof(g_p3dsMG));
                }
                g_p3dsRObjTk[0] = g_p3dsRObjTk[1] = g_p3dsRLvlTk = g_p3dsRHudTk = 0;
                g_p3dsRObjN[0] = g_p3dsRObjN[1] = 0;
            }
        }
        {   /* 15/12: sonido al final (distorsión en el mundo central, 2DS).
             * cortes/ovf/dspv/tir/salt son acumulados desde el arranque;
             * aud2 y esp, ms por imagen; hilo = modo del sonido. */
            extern void dkr_audio_out_3ds_extra(unsigned *ovf, unsigned *conc, unsigned *evicted);
            extern void dkr_audio_out_3ds_extra2(unsigned *, unsigned *, unsigned *, unsigned *);
            extern unsigned g_p3dsNdspEmpty;
            extern int g_p3dsAudThrUse;
            extern uint64_t g_p3dsIntWaitTicks;
            unsigned ovf, conc, ev, dr, sk, mf, fl;
            dkr_audio_out_3ds_extra(&ovf, &conc, &ev);
            dkr_audio_out_3ds_extra2(&dr, &sk, &mf, &fl);
            printf("\x1b[33m  >> son: cortes=%u ovf=%u ocu=%u dspv=%u tir=%u salt=%u cola=%u aud2=%.1f hilo=%d\x1b[0m\n",
                   dkr_audio_out_3ds_underruns(), ovf, conc, g_p3dsNdspEmpty, dr, sk, fl,
                   (double)g_dkr3dsTicksAudioCore * tickMs / frames, g_p3dsAudThrUse);
        }
        printf("\x1b[33m  >> fps=%.1f cpu=%.1f gfx=%.1f dorm=%.1f\x1b[0m\n",
               frames * 1000.0 / elapsedMs, cpu, gfx, sleepMs);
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
static void p3ds_fpslog_flush(void);
static void p3ds_fpslog_add(const char *fmt, ...);
extern volatile u32 g_p3dsBeat;
extern unsigned g_p3dsCntSky, g_p3dsCntGlyph, g_p3dsCntShadow;
extern volatile int g_p3dsWhere;
static void p3ds_saver_main(void *arg) {
    (void)arg;
    for (;;) {
        /* Despierta al pedir un guardado o cada 3 s para volcar el registro. */
        LightEvent_WaitTimeout(&s_saveEvent, 3000000000LL);
        p3ds_log_flush();
        p3ds_fpslog_flush();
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
            p3ds_fpslog_flush();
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
    if (!P3DS_LOGS) return;
    va_start(ap, fmt);
    n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    /* 19/12 (corte al cambiar de pista en el menú TRACKS, Old): las líneas de
     * las cargas de nivel también van a fps.txt, también en modo normal. */
    if (strstr(line, "carga") || strstr(line, "nivel ") || strstr(line, "pista:") ||
        strstr(line, "descarga")) {
        p3ds_fpslog_add("   CARGA%s", line);
        {   /* 19/12 vigía de la ROM: última carga, para el aviso */
            extern char g_p3dsLastCarga[96];
            snprintf(g_p3dsLastCarga, sizeof(g_p3dsLastCarga), "%s", line);
        }
    }
    /* Registro (tirones.txt) solo en modo técnico: en modo normal no se
     * escribe nada en la SD. */
    if (!g_p3dsDebugMode) return;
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

/* 19/12: registro de fps de fondo (sdmc:/3ds/dkr/fps.txt), solo en builds
 * LOGS=1. No se ve nada en pantalla. Una línea por segundo con: segundos
 * desde que se abrió el juego, consola, red (ANF/INV) o SOLO, modo del juego
 * (-1 intro, 0 juego/carrera, 1 menú, 2 sesión online), mapa (level_id), fps,
 * ms medios por imagen, la imagen más lenta del segundo y los ms que el juego
 * esperó los botones del otro por la red (net_match_3ds.c). Se guarda en
 * memoria (32 KB) y el hilo de fondo lo escribe cada 3 s y al salir. */
u32 g_p3dsNetWaitMs;   /* net_match_3ds.c suma aquí la espera de cada imagen */
#define P3DS_FPSLOG_CAP (32 * 1024)
static char s_fpsBuf[P3DS_FPSLOG_CAP];
static size_t s_fpsLen;
static int s_fpsFull;
static LightLock s_fpsLock;
static int s_fpsLockReady;
static void p3ds_fpslog_add(const char *fmt, ...) {
    va_list ap;
    char line[320];
    int n;
    va_start(ap, fmt);
    n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof(line) - 2) n = (int)sizeof(line) - 2;
    line[n++] = '\n';
    if (!s_fpsLockReady) { LightLock_Init(&s_fpsLock); s_fpsLockReady = 1; }
    LightLock_Lock(&s_fpsLock);
    if (s_fpsLen + (size_t)n <= P3DS_FPSLOG_CAP) {
        memcpy(s_fpsBuf + s_fpsLen, line, (size_t)n);
        s_fpsLen += (size_t)n;
    } else {
        s_fpsFull = 1;
    }
    LightLock_Unlock(&s_fpsLock);
    p3ds_saver_ensure();
}
static void p3ds_fpslog_flush(void) {
    static char out[P3DS_FPSLOG_CAP];
    size_t len;
    int full;
    FILE *f;
    if (!s_fpsLockReady) return;
    LightLock_Lock(&s_fpsLock);
    len = s_fpsLen;
    full = s_fpsFull;
    memcpy(out, s_fpsBuf, len);
    s_fpsLen = 0;
    s_fpsFull = 0;
    LightLock_Unlock(&s_fpsLock);
    if (len == 0 && !full) return;
    f = fopen("sdmc:/3ds/dkr/fps.txt", "a");
    if (f == NULL) return;
    fwrite(out, 1, len, f);
    if (full) fputs("(... lineas perdidas: memoria llena)\n", f);
    fclose(f);
}

/* 19/12 vigía en su propio hilo (núcleo 1, más prioridad que el juego): en la
 * prueba anterior el hilo de guardado (núcleo 0) no llegó a avisar, seguramente
 * porque el bucle del juego daba vueltas sin soltar el núcleo 0. */
static void p3ds_vigia_main(void *arg) {
    (void)arg;
    for (;;) {
        svcSleepThread(1000000000LL);
        {   /* 19/12 vigía v2: mira las IMÁGENES contadas (g_frameCounter), no
             * solo las vueltas. MEDIDO: al congelarse, el juego seguía pasando
             * por p3ds_frame_boundary (al cerrar desde HOME salió normal), pero
             * sin imágenes contadas ni dibujo. Apunta cuántas vueltas da. */
            static int lastFrames, reported;
            static u32 lastBeatSeen;
            static uint64_t lastMoveNs;
            uint64_t nowNs = platform_perf_monotonic_ns();
            int frames = g_frameCounter;
            u32 beat = g_p3dsBeat;
            if (frames != lastFrames || lastMoveNs == 0) {
                lastFrames = frames; lastMoveNs = nowNs; reported = 0;
            } else if (P3DS_LOGS && reported < 6 && nowNs - lastMoveNs > 2500000000ull) {
                extern void p3ds_audthr_state(char *, int);
                extern void p3ds_present_state(unsigned *, int *, int *);
                extern s32 gGameMode, gGfxTaskIsRunning;
                extern int g_p3dsNetMatch;
                extern s8 gDrawFrameTimer; extern s32 gCurrentMenuId;
                extern s8 gIsLoading;
                unsigned pend; int rel, sel;
                char st[220];
                p3ds_present_state(&pend, &rel, &sel);
                p3ds_fpslog_add("!!! SIN IMAGENES %.1f s: punto=%d vueltas+%lu modo=%d menu=%d cargando=%d saltarDibujo=%d red=%d dibujoEnCurso=%d | pendientes=%u sinDibujo=%d sinPantalla=%d",
                                (double)(nowNs - lastMoveNs) / 1e9, (int)g_p3dsWhere,
                                (unsigned long)(beat - lastBeatSeen),
                                (int)gGameMode, (int)gCurrentMenuId, (int)gIsLoading, (int)gDrawFrameTimer,
                                g_p3dsNetMatch, (int)gGfxTaskIsRunning, pend, rel, sel);
                if (reported == 0) {
                    extern int p3ds_shim_audio_lock_state(void);
                    p3ds_audthr_state(st, (int)sizeof(st));
                    p3ds_fpslog_add("!!! %s", st);
                    p3ds_fpslog_add("!!! candados: audioSDL=%d guardado=%d (1 = libre)",
                                    p3ds_shim_audio_lock_state(), (int)s_saveLock);
                }
                reported++;
                p3ds_fpslog_flush();
            }
            lastBeatSeen = beat;
        }
    }
}
static void p3ds_vigia_start(void) {
    static int started;
    s32 prio = 0x30;
    if (started) return;
    started = 1;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (threadCreate(p3ds_vigia_main, NULL, 32 * 1024, prio > 0x1A ? prio - 2 : prio, 1, true) == NULL)
        threadCreate(p3ds_vigia_main, NULL, 32 * 1024, prio > 0x1A ? prio - 2 : prio, -2, true);
}
static void p3ds_fpslog_frame(void) {
    static uint64_t startNs, lastNs, prevFrameNs;
    static uint32_t frames;
    static double worstMs;
    static u32 waitBase;
    extern int g_p3dsIsNew3DS, g_p3dsNetMatch, g_p3dsNetHost;
    extern s32 gGameMode;
    extern s32 level_id(void);
    uint64_t now;
    if (!P3DS_LOGS) return;
    p3ds_vigia_start();
    now = platform_perf_monotonic_ns();
    if (startNs == 0) {
        startNs = lastNs = prevFrameNs = now;
        waitBase = g_p3dsNetWaitMs;
        p3ds_fpslog_add("===== sesion nueva (%s) =====",
                        g_p3dsIsNew3DS ? "New 3DS" : "Old 3DS / 2DS");
        p3ds_fpslog_add("seg | red | modo | mapa | fps | media ms | peor ms | espera red ms | juego | dibujo | gpu | dormido (ms por imagen) | texturas ms | dibujos | triangulos | letras | sombras | cielo (por imagen)");
        return;
    }
    {
        double d = (double)(now - prevFrameNs) / 1e6;
        if (d > worstMs) worstMs = d;
        prevFrameNs = now;
    }
    frames++;
    if (now - lastNs >= 1000000000ull) {
        /* 19/12: reparto por imagen. Los contadores se acumulan siempre (el
         * medidor del modo técnico los pone a 0; aquí se usan diferencias). */
        extern unsigned long long g_p3dsModeTk;
        extern uint64_t g_c3dTicksBegin, g_c3dTicksRender, g_c3dTicksEnd;
        static unsigned long long pMode;
        static uint64_t pBeg, pRen, pEnd, pSleep, pUp;
        static uint32_t pDraws, pTris;
        extern uint64_t g_p3dsTicksUpload;
        extern uint32_t g_c3dDraws, g_c3dTris;
        uint64_t up = g_p3dsTicksUpload;
        uint32_t dr = g_c3dDraws, tr = g_c3dTris;
        const double tk = 1000.0 / (double)SYSCLOCK_ARM11;
        unsigned long long mode = g_p3dsModeTk;
        uint64_t beg = g_c3dTicksBegin, ren = g_c3dTicksRender, end = g_c3dTicksEnd, slp = s_statSleepNs;
        double fr = frames ? (double)frames : 1.0;
        double elapsedMs = (double)(now - lastNs) / 1e6;
        u32 wait = g_p3dsNetWaitMs - waitBase;
        p3ds_fpslog_add("%lu | %s | %d | %d | %.1f | %.1f | %.0f | %lu | %.1f | %.1f | %.1f | %.1f | %.1f | %lu | %lu | %lu | %lu | %lu",
                        (unsigned long)((now - startNs) / 1000000000ull),
                        g_p3dsNetMatch ? (g_p3dsNetHost ? "ANF" : "INV") : "SOLO",
                        (int)gGameMode, (int)level_id(),
                        frames * 1000.0 / elapsedMs, elapsedMs / frames,
                        worstMs, (unsigned long)wait,
                        mode >= pMode ? (double)(mode - pMode) * tk / fr : 0.0,
                        ren >= pRen ? (double)(ren - pRen) * tk / fr : 0.0,
                        (beg >= pBeg && end >= pEnd) ? (double)((beg - pBeg) + (end - pEnd)) * tk / fr : 0.0,
                        slp >= pSleep ? (double)(slp - pSleep) / 1e6 / fr : 0.0,
                        up >= pUp ? (double)(up - pUp) * tk / fr : 0.0,
                        (unsigned long)(dr >= pDraws ? (double)(dr - pDraws) / fr : 0.0),
                        (unsigned long)(tr >= pTris ? (double)(tr - pTris) / fr : 0.0),
                        (unsigned long)((double)g_p3dsCntGlyph / fr),
                        (unsigned long)((double)g_p3dsCntShadow / fr),
                        (unsigned long)((double)g_p3dsCntSky / fr));
        g_p3dsCntGlyph = g_p3dsCntShadow = g_p3dsCntSky = 0;
        pMode = mode; pBeg = beg; pRen = ren; pEnd = end; pSleep = slp;
        pUp = up; pDraws = dr; pTris = tr;
        {   /* 19/12 "carrera:": reparto del tiempo por imagen (ms) en carrera.
             * Usa los medidores del modo técnico (siempre se acumulan); aquí
             * diferencias, así el modo técnico (que los pone a 0) no estorba. */
            extern unsigned long long g_p3dsObjTk, g_p3dsSceneTk, g_p3dsRObjTk[2], g_p3dsRLvlTk,
                g_p3dsRHudTk, g_p3dsMG[10], g_p3dsR3dTk, g_p3dsObjPh[4];
            extern unsigned g_p3dsRObjN[2], g_p3dsObjPhN[2];
            enum { C_OBJ, C_INI, C_OBJS, C_CORR, C_ESC, C_LVL, C_KART, C_OTRO, C_MOD, C_HUD, C_MG0, C_N = C_MG0 + 10 };
            static unsigned long long prevC[C_N];
            static unsigned prevN[4];
            unsigned long long cur[C_N];
            unsigned curN[4];
            double v[C_N];
            int i;
            cur[C_OBJ] = g_p3dsObjTk; cur[C_INI] = g_p3dsObjPh[0]; cur[C_OBJS] = g_p3dsObjPh[1];
            cur[C_CORR] = g_p3dsObjPh[2]; cur[C_ESC] = g_p3dsSceneTk; cur[C_LVL] = g_p3dsRLvlTk;
            cur[C_KART] = g_p3dsRObjTk[0]; cur[C_OTRO] = g_p3dsRObjTk[1]; cur[C_MOD] = g_p3dsR3dTk;
            cur[C_HUD] = g_p3dsRHudTk;
            for (i = 0; i < 10; i++) cur[C_MG0 + i] = g_p3dsMG[i];
            curN[0] = g_p3dsObjPhN[0]; curN[1] = g_p3dsObjPhN[1]; curN[2] = g_p3dsRObjN[0]; curN[3] = g_p3dsRObjN[1];
            for (i = 0; i < C_N; i++) v[i] = cur[i] >= prevC[i] ? (double)(cur[i] - prevC[i]) * tk / fr : 0.0;
            if (gGameMode == 0) {
#define P3DS_DN(k) (curN[k] >= prevN[k] ? (unsigned long)((double)(curN[k] - prevN[k]) / fr) : 0ul)
                p3ds_fpslog_add("   carrera: logica obj=%.1f(ini %.1f objs %.1f/%lu corr %.1f/%lu) ia=%.1f cam=%.1f anim=%.1f orden=%.1f otros=%.1f | armar esc=%.1f(pista %.1f karts %.1f/%lu [modelo %.1f] objs %.1f/%lu hud %.1f)",
                                v[C_OBJ], v[C_INI], v[C_OBJS], P3DS_DN(0), v[C_CORR], P3DS_DN(1),
                                v[C_MG0 + 0], v[C_MG0 + 2], v[C_MG0 + 4], v[C_MG0 + 3],
                                v[C_MG0 + 1] + v[C_MG0 + 5] + v[C_MG0 + 6] + v[C_MG0 + 7] + v[C_MG0 + 8] + v[C_MG0 + 9],
                                v[C_ESC], v[C_LVL] - v[C_KART] - v[C_OTRO], v[C_KART], P3DS_DN(2), v[C_MOD],
                                v[C_OTRO], P3DS_DN(3), v[C_HUD]);
                {   /* 19/12: karts de la IA con menos detalle (1 jugador, Old) */
                    extern unsigned g_p3dsKartBumped;
                    p3ds_fpslog_add("   karts con menos detalle: %.1f por imagen", (double)g_p3dsKartBumped / fr);
                }
#undef P3DS_DN
            }
            for (i = 0; i < C_N; i++) prevC[i] = cur[i];
            for (i = 0; i < 4; i++) prevN[i] = curN[i];
            { extern unsigned g_p3dsKartBumped; g_p3dsKartBumped = 0; }
        }
        {   /* 19/12 (sonido roto tras salir del online): una línea de sonido
             * por segundo. Cantidades en este segundo, salvo cola/minimo/lim. */
            extern void dkr_audio_out_3ds_extra(unsigned *, unsigned *, unsigned *);
            extern void dkr_audio_out_3ds_extra2(unsigned *, unsigned *, unsigned *, unsigned *);
            extern unsigned g_p3dsNdspEmpty, g_p3dsNdspLow, g_p3dsAudDmaOut, g_p3dsAudThrHelped;
            extern int p3ds_audthr_limit, p3ds_audthr_core;
            extern int p3ds_audthr_active(void), p3ds_audthr_netlow(void);
            static unsigned qCut, qOvf, qConc, qDrop, qSkip, qEmpty, qLow, qDma, qHelp;
            extern uint64_t g_dkr3dsTicksAudio, g_dkr3dsTicksAudioCore, g_p3dsIntWaitTicks;
            static uint64_t qAud, qAud2, qEsp;
            uint64_t aud = g_dkr3dsTicksAudio, aud2 = g_dkr3dsTicksAudioCore, esp = g_p3dsIntWaitTicks;
            unsigned cut = dkr_audio_out_3ds_underruns(), ovf, conc, ev, drp, skp, mf, fl;
            unsigned emp = g_p3dsNdspEmpty, low = g_p3dsNdspLow, dma = g_p3dsAudDmaOut, hlp = g_p3dsAudThrHelped;
            dkr_audio_out_3ds_extra(&ovf, &conc, &ev);
            dkr_audio_out_3ds_extra2(&drp, &skp, &mf, &fl);
#define P3DS_D(a, b) ((a) >= (b) ? (a) - (b) : (a))
            p3ds_fpslog_add("   sonido: calc=%.1f hilo2=%.1f espera=%.1f ms/img | cortes=%u ocu=%u ovf=%u tirados=%u saltos=%u dspvacio=%u dsp1=%u dmafalta=%u ayuda=%u | cola=%u minimo=%u | hilo=%d nucleo=%d lim=%d redbajo=%d",
                            aud >= qAud ? (double)(aud - qAud) * tk / fr : 0.0,
                            aud2 >= qAud2 ? (double)(aud2 - qAud2) * tk / fr : 0.0,
                            esp >= qEsp ? (double)(esp - qEsp) * tk / fr : 0.0,
                            P3DS_D(cut, qCut), P3DS_D(conc, qConc), P3DS_D(ovf, qOvf),
                            P3DS_D(drp, qDrop), P3DS_D(skp, qSkip), P3DS_D(emp, qEmpty),
                            P3DS_D(low, qLow), P3DS_D(dma, qDma), P3DS_D(hlp, qHelp),
                            fl, mf, p3ds_audthr_active(), p3ds_audthr_core,
                            p3ds_audthr_limit, p3ds_audthr_netlow());
#undef P3DS_D
            qCut = cut; qOvf = ovf; qConc = conc; qDrop = drp; qSkip = skp;
            qEmpty = emp; qLow = low; qDma = dma; qHelp = hlp;
            qAud = aud; qAud2 = aud2; qEsp = esp;
        }
        lastNs = now;
        frames = 0;
        worstMs = 0.0;
        waitBase = g_p3dsNetWaitMs;
    }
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

unsigned g_p3dsCntSky, g_p3dsCntGlyph, g_p3dsCntShadow;  /* 19/12: piezas por tipo (fps.txt) */
volatile u32 g_p3dsBeat;     /* 19/12 vigía: sube en cada vuelta del bucle */
volatile int g_p3dsWhere;    /* 19/12 vigía: último punto del bucle (thread3_main.c) */
#ifdef __3DS__
/* 19/12 VIGÍA DE LA ROM (sonido roto "interferencia, faltan notas, hasta
 * reiniciar"). SUPUESTO: algo escribe por error dentro de la copia de la ROM
 * en memoria (g_romData, 12 MB): las muestras de sonido se leen de ahí todo el
 * rato, por eso el daño se oye y dura hasta reiniciar. Al arrancar se calcula
 * una huella por bloque de 32 KB; luego se revisa un bloque por imagen (vuelta
 * completa ~15 s). Si un bloque cambió: se compara con el archivo de la SD, se
 * apunta en fps.txt y errores.txt qué bytes cambiaron, y se REPARA. */
char g_p3dsLastCarga[96];
#define P3DS_ROMW_BLK 32768u
static uint32_t *s_romwHash;
static unsigned s_romwN, s_romwNext, s_romwReports, s_romwInitDone;
static uint32_t p3ds_romw_hash(const uint8_t *p) {
    const uint32_t *w = (const uint32_t *)p;
    uint32_t h = 0x811C9DC5u;
    unsigned i;
    for (i = 0; i < P3DS_ROMW_BLK / 4u; i++) h = (h ^ w[i]) * 16777619u;
    return h;
}
static void p3ds_romw_report(unsigned blk) {
    static uint8_t orig[P3DS_ROMW_BLK];
    uint8_t *cur = g_romData + (size_t)blk * P3DS_ROMW_BLK;
    unsigned i, diff = 0, first = 0, last = 0, shown = 0;
    char ej[160];
    int ejn = 0;
    FILE *f = fopen("sdmc:/3ds/dkr/baserom.us.v80.z64", "rb");
    s_romwReports++;
    if (f == NULL || fseek(f, (long)blk * (long)P3DS_ROMW_BLK, SEEK_SET) != 0 ||
        fread(orig, 1, P3DS_ROMW_BLK, f) != P3DS_ROMW_BLK) {
        if (f) fclose(f);
        p3ds_fpslog_add("!!! ROM DANADA bloque %u (0x%06X) - no se pudo leer la SD para comparar | ultima carga:%s",
                        blk, blk * P3DS_ROMW_BLK, g_p3dsLastCarga);
        p3ds_errores_log("ROM DANADA bloque %u (0x%06X) sin comparar; ultima carga:%s",
                         blk, blk * P3DS_ROMW_BLK, g_p3dsLastCarga);
        s_romwHash[blk] = p3ds_romw_hash(cur);
        return;
    }
    fclose(f);
    ej[0] = 0;
    for (i = 0; i < P3DS_ROMW_BLK; i += 4) {
        if (memcmp(cur + i, orig + i, 4) != 0) {
            if (diff == 0) first = i;
            last = i;
            diff++;
            if (shown < 4 && ejn < (int)sizeof(ej) - 40) {
                ejn += snprintf(ej + ejn, sizeof(ej) - (size_t)ejn, " +%X:%08X(era %08X)", i,
                                *(uint32_t *)(cur + i), *(uint32_t *)(orig + i));
                shown++;
            }
        }
    }
    p3ds_fpslog_add("!!! ROM DANADA bloque %u: %u palabras distintas, 0x%06X..0x%06X,%s | ultima carga:%s | REPARADO",
                    blk, diff, blk * P3DS_ROMW_BLK + first, blk * P3DS_ROMW_BLK + last, ej, g_p3dsLastCarga);
    p3ds_errores_log("ROM DANADA bloque %u: %u palabras, 0x%06X..0x%06X,%s | ultima carga:%s | reparado",
                     blk, diff, blk * P3DS_ROMW_BLK + first, blk * P3DS_ROMW_BLK + last, ej, g_p3dsLastCarga);
    memcpy(cur, orig, P3DS_ROMW_BLK);
}
static void p3ds_romw_tick(void) {
    if (!s_romwInitDone) {
        unsigned i;
        s_romwInitDone = 1;
        if (g_romData == NULL || g_romSize < P3DS_ROMW_BLK) return;
        s_romwN = g_romSize / P3DS_ROMW_BLK;
        s_romwHash = (uint32_t *)malloc(s_romwN * sizeof(uint32_t));
        if (s_romwHash == NULL) { s_romwN = 0; return; }
        for (i = 0; i < s_romwN; i++) s_romwHash[i] = p3ds_romw_hash(g_romData + (size_t)i * P3DS_ROMW_BLK);
        p3ds_fpslog_add("   vigia ROM: %u bloques de 32 KB vigilados", s_romwN);
        return;
    }
    if (s_romwN == 0 || s_romwReports >= 20) return;
    if (p3ds_romw_hash(g_romData + (size_t)s_romwNext * P3DS_ROMW_BLK) != s_romwHash[s_romwNext]) {
        p3ds_romw_report(s_romwNext);
    }
    if (++s_romwNext >= s_romwN) s_romwNext = 0;
}
#endif
static void p3ds_frame_boundary(int counted) {
#ifdef __3DS__
    g_p3dsBeat++;
    g_p3dsWhere = 0;
    if (!aptMainLoop()) {
        p3ds_request_exit_hard(0);
    }
    if ((hidKeysHeld() & (KEY_START | KEY_SELECT)) == (KEY_START | KEY_SELECT)) {
        /* START + SELECT a la vez = salir al Homebrew Launcher (también en red). */
        p3ds_request_exit_hard(0);
    }
#endif
    p3ds_input_pump();
    if (counted) {
#ifdef __3DS__
        p3ds_hitch_check();
        if (P3DS_LOGS) p3ds_romw_tick();   /* 19/12 vigía de la ROM */
        p3ds_fpslog_frame();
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
