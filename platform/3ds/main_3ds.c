/*
 * Punto de entrada de Golden Balloon para Nintendo 3DS.
 *
 * Versión reducida de platform/main_pc.c:
 *   - Pantalla superior: el juego (citro3d, 400x240).
 *   - Pantalla inferior: consola de texto con los mensajes de arranque.
 *   - ROM en sdmc:/3ds/dkr/baserom.us.v80.z64 (US 1.1 o EU 1.1).
 *   - Modo de vídeo "Pure" (el aspecto original de la N64, sin extras de PC).
 *   - START + SELECT a la vez: salir.
 */
#include <3ds.h>

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <signal.h>
#include <errno.h>

#include "platform_os.h"
#include "display_config.h"
#include "video_config.h"
#include "audi_port_dkr.h"
#include "modern_character_runtime.h"
#include "camera_obstruction_runtime.h"
#include "fast3d/gfx_rendering_api.h"

#define DKR_3DS_DIR      "sdmc:/3ds/dkr"
#define DKR_3DS_ROM_PATH DKR_3DS_DIR "/baserom.us.v80.z64"

/*
 * Pila del hilo principal. libctru da 32 KB por defecto y DKR tiene recursión
 * profunda al arrancar y al recorrer las display lists (la versión web del
 * autor usa 2 MB). Con 32 KB la primera prueba se salía de la pila
 * (data abort en 0x07FFFFxx, justo debajo del heap).
 */
u32 __stacksize__ = 4 * 1024 * 1024;

/* 1 en New 3DS / New 2DS XL. Lo consultan las partes que usan hardware extra
 * (velocidad, núcleos adicionales). */
int g_p3dsIsNew3DS = 0;

/* 1 = la pantalla inferior muestra el HUD (minimapa, objeto) sobre nubes.
 * 0 = modo técnico: consola de texto con el medidor de rendimiento
 *     (se activa manteniendo SELECT pulsado al abrir el juego). */
int g_p3dsBottomHud = 1;
int g_p3dsDebugMode = 0;

/* Salida de texto que no hace nada (stdout/stderr en modo normal: escribir
 * en la consola costaría CPU y pintaría encima del HUD). */
#include <sys/iosupport.h>
#include <stdarg.h>
static ssize_t p3ds_null_write(struct _reent *r, void *fd, const char *ptr, size_t len) {
    (void)r; (void)fd; (void)ptr;
    return (ssize_t)len;
}
static const devoptab_t s_nullOut = {
    .name = "null",
    .write_r = p3ds_null_write,
};

/* 08/12 (multijugador): con LOGS=1, todo lo que el juego escribe en stderr
 * (mensajes [online-session], [ROLLBACK], [FATAL]...) se copia también en
 * sdmc:/3ds/dkr/errores.txt, en modo normal y en modo técnico. */
#ifndef P3DS_LOGS
#define P3DS_LOGS 0
#endif
void p3ds_errores_log(const char *fmt, ...) {
#if P3DS_LOGS
    char buf[300];
    va_list ap;
    FILE *f;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    f = fopen("sdmc:/3ds/dkr/errores.txt", "a");
    if (f) { fprintf(f, "%s\n", buf); fclose(f); }
#else
    (void)fmt;
#endif
}
#if P3DS_LOGS
static const devoptab_t *s_errPrev;
/* 08/12: MEDIDO en la 2DS que abrir/escribir/cerrar errores.txt en cada
 * trozo de stderr costaba 16-50 ms por llamada en el hilo del juego (cientos
 * de ms por carga de pista). Ahora las líneas se juntan en memoria y van a
 * tirones.txt ("err: ...") con el hilo de fondo, como el resto del registro. */
void p3ds_tirones_log(const char *fmt, ...);
static char s_errLine[256];
static size_t s_errLen;
static ssize_t p3ds_err_write(struct _reent *r, void *fd, const char *ptr, size_t len) {
    size_t i;
    for (i = 0; i < len; i++) {
        const char c = ptr[i];
        if (c == '\n' || s_errLen >= sizeof(s_errLine) - 1) {
            s_errLine[s_errLen] = 0;
            if (s_errLen) p3ds_tirones_log("err: %s", s_errLine);
            s_errLen = 0;
            if (c == '\n') continue;
        }
        s_errLine[s_errLen++] = c;
    }
    if (s_errPrev && s_errPrev->write_r) return s_errPrev->write_r(r, fd, ptr, len);
    return (ssize_t)len;
}
static devoptab_t s_errOut = { .name = "err", .write_r = p3ds_err_write };
/* 08/12 (tirones en menús de la Old): cada operación de la SD (abrir,
 * escribir, cerrar, renombrar, borrar) que tarde más de 15 ms se apunta en
 * tirones.txt con el archivo y si fue el hilo del juego o otro. */
extern void p3ds_tirones_log(const char *fmt, ...);
static devoptab_t s_sdmcWrap;
static const devoptab_t *s_sdmcOrig;
static char s_sdLastPath[96];
#define SDW_T0() const u64 sdwT0 = svcGetSystemTick()
#define SDW_LOG(op, path) do { \
        const double sdwMs = (double)(svcGetSystemTick() - sdwT0) / 268111.856; \
        /* solo el hilo del juego (el de fondo ya apunta sus guardados y es \
         * el que escribe tirones.txt) */ \
        if (sdwMs > 15.0 && threadGetCurrent() == NULL) \
            p3ds_tirones_log("SD lenta (juego): %s %s %.0f ms", op, (path) ? (path) : "?", sdwMs); \
    } while (0)
static int sdw_open(struct _reent *r, void *fs, const char *path, int flags, int mode) {
    SDW_T0(); int ret = s_sdmcOrig->open_r(r, fs, path, flags, mode);
    if (threadGetCurrent() == NULL) snprintf(s_sdLastPath, sizeof(s_sdLastPath), "%s", path ? path : "?");
    SDW_LOG((flags & 3) ? "abrir(esc)" : "abrir", path); return ret;
}
static int sdw_close(struct _reent *r, void *fd) {
    SDW_T0(); int ret = s_sdmcOrig->close_r(r, fd); SDW_LOG("cerrar", s_sdLastPath); return ret;
}
static ssize_t sdw_write(struct _reent *r, void *fd, const char *p, size_t n) {
    SDW_T0(); ssize_t ret = s_sdmcOrig->write_r(r, fd, p, n); SDW_LOG("escribir", s_sdLastPath); return ret;
}
static ssize_t sdw_read(struct _reent *r, void *fd, char *p, size_t n) {
    SDW_T0(); ssize_t ret = s_sdmcOrig->read_r(r, fd, p, n); SDW_LOG("leer", s_sdLastPath); return ret;
}
static int sdw_rename(struct _reent *r, const char *a, const char *b) {
    SDW_T0(); int ret = s_sdmcOrig->rename_r(r, a, b); SDW_LOG("renombrar", b); return ret;
}
static int sdw_unlink(struct _reent *r, const char *a) {
    SDW_T0(); int ret = s_sdmcOrig->unlink_r(r, a); SDW_LOG("borrar", a); return ret;
}
static void p3ds_sdwrap_install(void) {
    int idx = FindDevice("sdmc:");
    if (idx < 0) return;
    s_sdmcOrig = devoptab_list[idx];
    s_sdmcWrap = *s_sdmcOrig;
    if (s_sdmcOrig->open_r)   s_sdmcWrap.open_r = sdw_open;
    if (s_sdmcOrig->close_r)  s_sdmcWrap.close_r = sdw_close;
    if (s_sdmcOrig->write_r)  s_sdmcWrap.write_r = sdw_write;
    if (s_sdmcOrig->read_r)   s_sdmcWrap.read_r = sdw_read;
    if (s_sdmcOrig->rename_r) s_sdmcWrap.rename_r = sdw_rename;
    if (s_sdmcOrig->unlink_r) s_sdmcWrap.unlink_r = sdw_unlink;
    devoptab_list[idx] = &s_sdmcWrap;
}
static void p3ds_err_install(void) {
    p3ds_sdwrap_install();
    s_errPrev = devoptab_list[STD_ERR];
    devoptab_list[STD_ERR] = &s_errOut;
    p3ds_errores_log("--- sesion iniciada (%s, %s) ---",
                     g_p3dsIsNew3DS ? "New" : "Old",
                     g_p3dsDebugMode ? "tecnico" : "normal");
}
#endif

extern void osInitialize(void);
extern void thread0_create(void);
extern void thread3_main(void *arg);
extern bool gfx_init(struct GfxRenderingAPI *rapi);
extern void gfx_shutdown(void);
extern void gfx_set_dimensions(unsigned int width, unsigned int height);
extern struct GfxRenderingAPI gfx_citro3d_api;
extern void platform_present_config_apply(void);

/* Muestra un error en la pantalla inferior y espera a que se pulse START. */
static void fatal_wait(const char *msg) {
    printf("\n\x1b[31mERROR:\x1b[0m %s\n\nPulsa START para salir.\n", msg);
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) break;
        gspWaitForVBlank();
    }
}

/*
 * Si el port termina por su cuenta (abort() o exit() tras un error), los
 * mensajes de la pantalla inferior se perderían al volver al Homebrew
 * Launcher. Estas dos funciones paran y esperan a START para poder leerlos.
 */
static volatile bool s_normalExit = false;

static void wait_start_to_close(const char *why) {
    if (g_p3dsBottomHud) {
        /* La pantalla inferior era del HUD: volver a la consola de texto. */
        consoleInit(GFX_BOTTOM, NULL);
    }
    printf("\n\x1b[31m%s\x1b[0m\nHaz una foto de esta pantalla.\n"
           "Pulsa START para salir.\n", why);
    fflush(stdout);
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) break;
        gspWaitForVBlank();
    }
}

static void on_abort_signal(int sig) {
    (void)sig;
    wait_start_to_close("El programa se detuvo (abort).");
}

static void on_exit_handler(void) {
    if (!s_normalExit) {
        wait_start_to_close("El programa termino inesperadamente (exit).");
    }
}

/*
 * Solo en la version .cia: apunta en sdmc:/3ds/dkr/arranque_cia.txt hasta
 * donde llega el arranque (para saber donde se queda colgado). Con el
 * Homebrew Launcher (.3dsx) no hace nada.
 */
/* Cuelgue a proposito (solo .cia) para ver un codigo en la pantalla de error
 * de Luma: R0 = que fallo, R1 = codigo de error. */
static void __attribute__((noinline)) cia_crash(u32 what, u32 code) {
    __asm__ volatile("mov r0, %0\n\tmov r1, %1\n\tmov r2, #0\n\tstr r1, [r2]"
                     :: "r"(what), "r"(code) : "r0", "r1", "r2", "memory");
}


/* Registros en la SD (tirones.txt, red_*.txt, arranque_cia.txt): solo en
 * builds de prueba (make LOGS=1). En la versión para distribuir no se escribe
 * nada en la SD. */
#ifndef P3DS_LOGS
#define P3DS_LOGS 0
#endif
static void cia_mark(const char *what) {
    static int s_first = 1;
    FILE *f;
    if (!P3DS_LOGS || envIsHomebrew()) return;
    f = fopen("sdmc:/3ds/dkr/arranque_cia.txt", s_first ? "w" : "a");
    if (!f && s_first) cia_crash(0xC1A00002, (u32)errno); /* no se puede escribir en la SD */
    s_first = 0;
    if (!f) return;
    fprintf(f, "%s\n", what);
    fclose(f);
}

/*
 * Arranque de libctru (antes de main). Es el mismo que trae libctru
 * (srv, apt, hid, fs, sd), pero en la version .cia monta la SD primero para
 * poder apuntar en arranque_cia.txt cada paso. Con el .3dsx el orden es el
 * de siempre.
 */
extern Result archiveMountSdmc(void); /* libctru: monta sdmc:/ */
void __appInit(void) {
    if (envIsHomebrew()) {
        srvInit();
        aptInit();
        hidInit();
        fsInit();
        archiveMountSdmc();
        return;
    }
    {
        Result r = srvInit();
        if (R_FAILED(r)) cia_crash(0xC1A00010, (u32)r);
        r = fsInit();
        if (R_FAILED(r)) cia_crash(0xC1A00011, (u32)r);
        r = archiveMountSdmc();
        if (R_FAILED(r)) cia_crash(0xC1A00001, (u32)r); /* no se pudo montar la SD */
    }
    mkdir("sdmc:/3ds", 0777);
    mkdir(DKR_3DS_DIR, 0777);
    cia_mark("A srv + fs + SD OK");
    aptInit();
    cia_mark("B apt OK");
    hidInit();
    cia_mark("C hid OK");
}

static bool file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

int main(int argc, char **argv) {
    char *videoArgs[] = { (char *)"mdkr64", (char *)"--pure", NULL };
    bool audioInitialized = false;
    bool gfxReady = false;
    (void)argc;
    (void)argv;

    mkdir("sdmc:/3ds", 0777);
    mkdir(DKR_3DS_DIR, 0777);
    if (!envIsHomebrew()) {
        char m[96];
        snprintf(m, sizeof(m), "1 main (libre app %lu KB, linear %lu KB)",
                 (unsigned long)(osGetMemRegionFree(MEMREGION_APPLICATION) / 1024),
                 (unsigned long)(linearSpaceFree() / 1024));
        cia_mark(m);
    }
    gfxInitDefault();
    cia_mark("2 gfxInitDefault");
    consoleInit(GFX_BOTTOM, NULL);
    cia_mark("3 consola");
    hidScanInput();
    /* 16/12: quitada la prueba de red antigua (mantener L al abrir, net_test_3ds.c). */
    cia_mark("4 despues de la pregunta de red");
#if P3DS_LOGS
    /* Modo técnico (SELECT al abrir): solo en builds de prueba (LOGS=1).
     * 08/12: Vanar lo quita de las versiones de distribución. */
    if (hidKeysHeld() & KEY_SELECT) {
        g_p3dsDebugMode = 1;
        g_p3dsBottomHud = 0;
    }
#endif
#if P3DS_LOGS
    /* 07/12 (chasquidos): en modo técnico, si existe
     * sdmc:/3ds/dkr/grabar_sonido.txt, se graba el sonido calculado (lo que
     * va al altavoz) en sdmc:/3ds/dkr/sonido.wav (~5 MB por minuto). */
    /* 19/12: también sin modo técnico (en modo técnico la pantalla de abajo
     * no muestra la ventana del online). */
    {
        FILE *gs = fopen("sdmc:/3ds/dkr/grabar_sonido.txt", "r");
        if (gs != NULL) {
            fclose(gs);
            setenv("MDKR_AUDIO_DUMP", "sdmc:/3ds/dkr/sonido.wav", 1);
        }
    }
#endif
    {
        bool isNew = false;
        APT_CheckNew3DS(&isNew);
        g_p3dsIsNew3DS = isNew ? 1 : 0;
    }
    {
        /* Distancia de dibujo por defecto (solo lo que se ve; ver
         * g_d3DrawLevel en platform_3ds.c): New 3DS nivel 2 (objetos 65 %),
         * 3DS vieja nivel 3 (objetos 50 %). Cruceta abajo + tocar en modo
         * técnico la cambia. */
        extern int g_d3DrawLevel;
        g_d3DrawLevel = g_p3dsIsNew3DS ? 1 : 3; /* 15/12: Old nivel 3 = objetos 52 % (ahora sí se quitan, tracks.c) */
        {   /* 07/12: Old 3DS quita triángulos < 1 px (nivel 2). El nivel 3
             * (< 2 px) hacía ver los karts lejanos más pequeños (2DS). */
            extern int g_d3TinyCull;
            g_d3TinyCull = g_p3dsIsNew3DS ? 0 : 2;
        }
        {   /* 07/12: Old 3DS con 70 % de ganancia por voz (contra los
             * chasquidos por saturación medidos en la 2DS). New sin cambios. */
            extern int g_p3dsHeadroom;
            g_p3dsHeadroom = 32768;   /* 100 %: el 70 % NO quitó los chasquidos (2DS) */
        }
        {   /* 07/12: Old 3DS parte los bloques de sonido largos (chasquidos). */
            extern int g_p3dsAudSub;
            g_p3dsAudSub = g_p3dsIsNew3DS ? 0 : 736;
        }
        {   /* 08/12: Old 3DS, karts de la IA con menos detalle antes (x3). */
            extern float g_p3dsRacerLod;
            g_p3dsRacerLod = g_p3dsIsNew3DS ? 1.0f : 2.0f;   /* 14/12 prueba de oro: x2 (antes x3) */
        }
        {   /* 14/12: escenario compilado encendido en la Old (2DS: pista
             * 7,2 → 1,4 ms, sin fallos vistos). R + B + tocar lo cambia. */
            extern int g_d3SegCompile;
            g_d3SegCompile = g_p3dsIsNew3DS ? 0 : 1;
            {   /* Karts compilados (A2.2): encendidos por defecto en Old. */
                extern int g_d3ObjCompile;
                g_d3ObjCompile = g_p3dsIsNew3DS ? 0 : 1;
            }
            {   /* 15/12 (SIN PROBAR): personajes de la selección de personaje
                 * también compilados en la Old. R + Izquierda + tocar lo cambia. */
                extern int g_d3ObjMenu;
                g_d3ObjMenu = g_p3dsIsNew3DS ? 0 : 1;
            }
            {   /* 15/12 (SIN PROBAR): trozos transparentes de la pista también
                 * compilados en la Old (mundo central tr=6,4 ms). R + Derecha + tocar. */
                extern int g_d3SegCompileTr;
                /* 15/12 MEDIDO 2DS: con Taj acercándose sdec 1=9,2 5=7,3 y
                 * scam cont=5,3 (agua/cascadas que cambian cada imagen):
                 * se regraba sin parar y bajó a 8,4 fps → APAGADO. */
                g_d3SegCompileTr = 0;
            }
            {   /* 15/12 (SIN PROBAR): objetos guardados enteros también para
                 * los que no son karts (puertas, ranas...). R + Arriba + tocar. */
                extern int g_d3KCache;
                g_d3KCache = g_p3dsIsNew3DS ? 1 : 2;
            }
            {   /* 15/12 (SIN PROBAR): no dibujar decorado/objetos del mundo
                 * fuera de la vista (objects.c). R + Derecha + tocar. */
                extern int g_p3dsObjCull;
                g_p3dsObjCull = g_p3dsIsNew3DS ? 0 : 1;
            }
            {   /* 14/12 prueba de oro: la Old vuelve a dibujar los adornos que
                 * se quitaban como en multijugador (objects.c p3ds_old_drop_decor). */
                extern int g_p3dsOldDecor;
                g_p3dsOldDecor = 0;
            }
            {   /* 14/12: la Old no mide choques de cámara (solo medían; ~2,4 ms). */
                extern int g_p3dsCamObs;
                g_p3dsCamObs = 0;
            }
            {   /* Medidores finos (krep/kenv/kest...) solo en modo técnico. */
                extern int g_d3Fine;
                g_d3Fine = g_p3dsDebugMode;
            }
#if P3DS_FPS
            {   /* make FPS=1: contador de fps visible desde el arranque. */
                extern int g_p3dsShowFps;
                g_p3dsShowFps = 1;
            }
#endif
        }
    }
    if (g_p3dsIsNew3DS) {
        osSetSpeedupEnable(true); /* New 3DS: 804 MHz + caché L2 */
    } else {
        extern int g_d3Fog;
        g_d3Fog = 0; /* 08/12: Vanar quita la niebla en la Old (antes nivel 3). A + tocar la cambia en modo técnico. */
    }
    /* 3DS vieja: el sonido se queda a 22050 Hz. Se probó 16000 Hz (menos
     * trabajo) y se oía mal; g_dkr3dsOutputRate sigue disponible por si se
     * quiere volver a probar otra frecuencia. */

    signal(SIGABRT, on_abort_signal);
    atexit(on_exit_handler);

    /* Texto de arranque (versión, modo, New/Old 3DS): solo en modo técnico.
     * La detección New/Old se sigue haciendo, pero ya no se muestra. */
    if (g_p3dsDebugMode) {
        printf("\x1b[33mGolden Balloon 3DS\x1b[0m v1.0\n");
        printf("Diddy Kong Racing - decomp DavidSM64\n");
        printf("Modo: \x1b[36mtecnico\x1b[0m (consola y medidor)\n");
        printf("Consola: %s\n\n", g_p3dsIsNew3DS
               ? "\x1b[32mNew 3DS\x1b[0m (804 MHz, mejoras activas)"
               : "\x1b[33m3DS / 2DS\x1b[0m (268 MHz, modo basico)");
    }

    mkdir("sdmc:/3ds", 0777);
    mkdir(DKR_3DS_DIR, 0777);
    mkdir(DKR_3DS_DIR "/save", 0777); /* eeprom.bin y partidas guardadas */

    if (!file_exists(DKR_3DS_ROM_PATH)) {
        fatal_wait("No se encuentra la ROM.\n"
                   "Copiala como:\n  " DKR_3DS_ROM_PATH "\n"
                   "(Diddy Kong Racing US 1.1 o EU 1.1)");
        s_normalExit = true;
        gfxExit();
        return 1;
    }

    mdkr_display_config_init();
    mdkr_video_config_init(2, videoArgs);
    mdkr_video_config_publish();
    /* La pantalla superior es 5:3 (400x240). */
    mdkr_display_set_widescreen("1");
    (void)mdkr_display_set_aspect("5:3");

    cia_mark("5 cargando ROM");
    if (g_p3dsDebugMode) printf("Cargando ROM...\n");
    if (platformInitRom(DKR_3DS_ROM_PATH) != 0) {
        fatal_wait("La ROM no es valida (se necesita US 1.1 o EU 1.1).");
        s_normalExit = true;
        gfxExit();
        return 1;
    }
    if (g_p3dsDebugMode) printf("ROM OK\n");

    platform_input_init();

    cia_mark("6 iniciando audio");
    if (g_p3dsDebugMode) printf("Iniciando audio...\n");
    dkr_audio_out_init();
    cia_mark("7 audio OK");
    audioInitialized = true;

    if (g_p3dsDebugMode) printf("Iniciando renderer...\n");
    gfx_set_dimensions(400u, 240u);
    if (!gfx_init(&gfx_citro3d_api)) {
        fatal_wait("No se pudo iniciar citro3d.");
        goto shutdown;
    }
    gfxReady = true;
    cia_mark("8 renderer OK");
    (void)mdkr_modern_characters_init(NULL);

    mdkr_video_config_register_apply(MDKR_VIDEO_APPLY_PRESENTATION,
                                     platform_present_config_apply);
    camera_obstruction_runtime_install_config_apply();

    if (g_p3dsDebugMode) printf("Arrancando el juego...\n");
    if (g_p3dsDebugMode) printf("(START+SELECT = salir)\n\n");
    if (g_p3dsBottomHud) {
        /* A partir de aquí la pantalla inferior es del HUD. */
        devoptab_list[STD_OUT] = &s_nullOut;
        devoptab_list[STD_ERR] = &s_nullOut;
    }
#if P3DS_LOGS
    p3ds_err_install();
#endif

    cia_mark("9 arrancando el juego");
    osInitialize();
    thread0_create();
    thread3_main(NULL); /* vuelve cuando se pide salir */
    {   /* dibujo en el núcleo 1: esperar a que termine antes de cerrar */
        extern void p3ds_render_async_finish(void);
        p3ds_render_async_finish();
    }

shutdown:
    if (!platform_exit_requested()) {
        /* thread3_main volvió sin que nadie pidiera salir. */
        wait_start_to_close("El bucle del juego termino sin pedir salida.");
    }
    s_normalExit = true;
    {
        /* Terminar de escribir la partida en la SD antes de salir. */
        extern void p3ds_saver_shutdown(void);
        p3ds_saver_shutdown();
    }
    mdkr_video_config_register_apply(MDKR_VIDEO_APPLY_PRESENTATION, NULL);
    mdkr_video_config_register_apply(MDKR_VIDEO_APPLY_CAMERA, NULL);
    if (audioInitialized) {
        dkr_audio_out_shutdown();
    }
    if (gfxReady) {
        mdkr_modern_characters_shutdown();
        gfx_shutdown();
    }
    platform_rom_shutdown();
    gfxExit();
    return platform_exit_code();
}
