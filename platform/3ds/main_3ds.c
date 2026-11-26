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
static ssize_t p3ds_null_write(struct _reent *r, void *fd, const char *ptr, size_t len) {
    (void)r; (void)fd; (void)ptr;
    return (ssize_t)len;
}
static const devoptab_t s_nullOut = {
    .name = "null",
    .write_r = p3ds_null_write,
};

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
    {
        /* Prueba de red local (multijugador, paso 1): durante 1,5 s se puede
         * tocar la pantalla de abajo o pulsar L. En Azahar, tocar = hacer
         * clic con el ratón en la pantalla de abajo. */
        bool netTest = (hidKeysHeld() & KEY_L) != 0;
        int f;
        if (!netTest) {
            printf("Toca la pantalla de abajo (o L) para\nla prueba de red...\n");
            for (f = 0; f < 90 && aptMainLoop(); f++) {
                hidScanInput();
                if (hidKeysHeld() & (KEY_L | KEY_TOUCH)) { netTest = true; break; }
                gspWaitForVBlank();
            }
            printf("\x1b[2J");
        }
        if (!netTest) goto no_net_test;
    }
    {
        extern int p3ds_net_test(void);
        if (p3ds_net_test()) {
            /* Carrera en red lista: arrancar el juego (mode_intro entra
             * directo en la carrera online). */
            printf("\x1b[2J");
            goto no_net_test;
        }
        s_normalExit = true;
        gfxExit();
        return 0;
    }
no_net_test:
    cia_mark("4 despues de la pregunta de red");
    if (hidKeysHeld() & KEY_SELECT) {
        g_p3dsDebugMode = 1;
        g_p3dsBottomHud = 0;
    }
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
        g_d3DrawLevel = g_p3dsIsNew3DS ? 1 : 4; /* Old: 40 % (pedido 25/11) */
    }
    if (g_p3dsIsNew3DS) {
        osSetSpeedupEnable(true); /* New 3DS: 804 MHz + caché L2 */
    } else {
        extern int g_d3Fog;
        g_d3Fog = 0; /* 3DS vieja: sin niebla por ahora (A + tocar la activa) */
    }
    /* 3DS vieja: el sonido se queda a 22050 Hz. Se probó 16000 Hz (menos
     * trabajo) y se oía mal; g_dkr3dsOutputRate sigue disponible por si se
     * quiere volver a probar otra frecuencia. */

    signal(SIGABRT, on_abort_signal);
    atexit(on_exit_handler);

    printf("\x1b[33mGolden Balloon 3DS\x1b[0m v0.90\n");
    printf("Diddy Kong Racing - decomp DavidSM64\n");
    printf("Modo: %s\n", g_p3dsDebugMode
           ? "\x1b[36mtecnico\x1b[0m (consola y medidor)"
           : "normal (manten SELECT al abrir para el modo tecnico)");
    printf("Consola: %s\n\n", g_p3dsIsNew3DS
           ? "\x1b[32mNew 3DS\x1b[0m (804 MHz, mejoras activas)"
           : "\x1b[33m3DS / 2DS\x1b[0m (268 MHz, modo basico)");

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
    printf("Cargando ROM...\n");
    if (platformInitRom(DKR_3DS_ROM_PATH) != 0) {
        fatal_wait("La ROM no es valida (se necesita US 1.1 o EU 1.1).");
        s_normalExit = true;
        gfxExit();
        return 1;
    }
    printf("ROM OK\n");

    platform_input_init();

    cia_mark("6 iniciando audio");
    printf("Iniciando audio...\n");
    dkr_audio_out_init();
    cia_mark("7 audio OK");
    audioInitialized = true;

    printf("Iniciando renderer...\n");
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

    printf("Arrancando el juego...\n");
    printf("(START+SELECT = salir)\n\n");
    if (g_p3dsBottomHud) {
        /* A partir de aquí la pantalla inferior es del HUD. */
        devoptab_list[STD_OUT] = &s_nullOut;
        devoptab_list[STD_ERR] = &s_nullOut;
    }

    cia_mark("9 arrancando el juego");
    osInitialize();
    thread0_create();
    thread3_main(NULL); /* vuelve cuando se pide salir */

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
