/*
 * RIVALS (Golden Balloon 3DS, 20/12/2026).
 *
 * Tarjeta de jugador que se intercambia sola al jugar por LOCAL u ONLINE
 * (net_match_3ds.c la manda en trozos durante la sala) y se guarda en la SD:
 * nombre y modelo de la consola, país, victorias/derrotas, corredor, mensaje y
 * hasta 4 fantasmas de Time Trial. Desde la ventana RIVALS del menú
 * MULTIPLAYER se ve la lista de rivales, su perfil y sus fantasmas, y se puede
 * correr contra un fantasma (racer.c / objects.c lo cargan en Time Trial).
 *
 * Archivos en la SD (sdmc:/3ds/dkr/):
 *   streetpass_perfil.bin   perfil propio (país, corredor, mensaje, pistas,
 *                           victorias/derrotas). El nombre viene de la
 *                           primera versión (StreetPass) y se mantiene para no
 *                           perder los perfiles existentes.
 *   streetpass_mensaje.txt  mensaje propio personalizado (opcional).
 *   rivales/<id>.bin        tarjeta de cada rival (formato abajo).
 *   rivales.txt             registro, solo en builds LOGS=1.
 *
 * 20/12 limpieza: quitado StreetPass (CECD); este archivo era streetpass_3ds.c.
 * Código propio.
 */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <dirent.h>
#include <sys/stat.h>
#include "netui_3ds.h"
#include "p3ds_flags.h"
#include "../ghost_bank.h"
#include "../user_paths.h"

#ifndef P3DS_LOGS
#define P3DS_LOGS 0
#endif

static u32 rd32(const u8 *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((u32)p[3] << 24); }
static void wr32(u8 *p, u32 v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static void wr16(u8 *p, u16 v) { p[0] = v; p[1] = v >> 8; }

#define SP_PROFILE  "sdmc:/3ds/dkr/streetpass_perfil.bin"
#define SP_CUSTOM   "sdmc:/3ds/dkr/streetpass_mensaje.txt"
#define SP_LOG      "sdmc:/3ds/dkr/rivales.txt"   /* solo con LOGS=1 */
#define SP_MAXG     4
#define SP_MAXLIST  40   /* fantasmas guardados que se listan */
#define SP_MAXCARDS 40   /* tarjetas (o rivales, 20/12) que se cargan */
#define SP_BODY_HDR 0x48
#define SP_GHOST_MAX (8 + 360 * 12)
#define SP_BODY_MAX (SP_BODY_HDR + SP_MAXG * (8 + SP_GHOST_MAX + 4))

typedef struct {
    u32 magic;            /* 'GBP1' */
    u8 flag, racer, msgIdx, pad;
    s8 slotLevel[SP_MAXG], slotVehicle[SP_MAXG];
    u16 wins, losses;
    u8 dirty;
} SpProfile;

typedef struct { s8 level, vehicle; u8 character; u16 time; } SpGhostInfo;

typedef struct {
    char name[21], msg[37];
    u8 flag, racer, console, nghosts;
    u16 wins, losses;
    SpGhostInfo g[SP_MAXG];
} SpCard;

static SpProfile s_prof;
static int s_profLoaded;
static SpGhostInfo s_list[SP_MAXLIST];
static int s_nList;
static SpCard s_cards[SP_MAXCARDS];
static int s_nCards, s_cardIdx;
static int s_spScreen;            /* 0 menú, 1 perfil, 2 pistas, 3 perfil del rival, 4 lista, 5 fantasmas, 6 fantasma listo */
static char s_spStatus[36];
static char s_myName[21];
static u8 s_myConsole;

static const char *const k_spPresets[] = {
    "HI! LET'S RACE!", "BEAT MY TIME!", "CATCH ME IF YOU CAN", "GOOD LUCK!",
    "SEE YOU ON THE TRACK", "TRY MY GHOST!", "BANANAS FOR ALL!", "I LOVE THIS GAME",
};
#define SP_NPRESETS ((int)(sizeof(k_spPresets) / sizeof(k_spPresets[0])))

static const char *const k_spRacers[] = {
    "KRUNCH", "BUMPER", "TIPTUP", "CONKER", "TIMBER",
    "BANJO", "DRUMSTICK", "PIPSY", "T.T.", "DIDDY",
};
static const char *const k_spConsoles[] = {
    "3DS", "3DS XL", "NEW 3DS", "2DS", "NEW 3DS XL", "NEW 2DS XL",
};
static const char *const k_spVehicles[] = { "CAR", "HOVER", "PLANE" };

/* 15/12: siglas del país (mismo orden que k_p3dsFlags; ya no se dibujan
 * banderas). */
static const char *const k_spCodes[] = {
    "---", "CHL", "ARG", "MEX", "ESP", "USA", "JPN", "FRA", "ITA", "DEU",
    "GBR", "BRA", "PER", "COL", "URY", "CAN", "VEN", "BOL", "ECU", "PRY",
};
#define SP_NCODES ((int)(sizeof(k_spCodes) / sizeof(k_spCodes[0])))
static const char *sp_code(int i) { return (i >= 0 && i < SP_NCODES) ? k_spCodes[i] : "---"; }

static const char *sp_track_name(int level) {
    switch (level) {
    case 3: return "FOSSIL CANYON";      case 4: return "PIRATE LAGOON";
    case 5: return "ANCIENT LAKE";       case 6: return "WALRUS COVE";
    case 7: return "HOT TOP VOLCANO";    case 8: return "WHALE BAY";
    case 9: return "SNOWBALL VALLEY";    case 10: return "CRESCENT ISLAND";
    case 11: return "FIRE MOUNTAIN";     case 13: return "EVERFROST PEAK";
    case 15: return "SPACEPORT ALPHA";   case 16: return "HORSESHOE GULCH";
    case 17: return "SPACEDUST ALLEY";   case 18: return "GREENWOOD VILLAGE";
    case 19: return "BOULDER CANYON";    case 20: return "WINDMILL PLAINS";
    case 25: return "SMOKEY CASTLE";     case 26: return "DARKWATER BEACH";
    case 27: return "ICICLE PYRAMID";    case 28: return "FROSTY VILLAGE";
    case 29: return "JUNGLE FALLS";      case 30: return "TREASURE CAVES";
    case 31: return "HAUNTED WOODS";     case 32: return "DARKMOON CAVERNS";
    case 33: return "STAR CITY";
    default: return "TRACK ?";
    }
}

static void sp_time_str(char *out, size_t n, u16 frames) {
    unsigned t = frames, m = t / 3600, sec = (t / 60) % 60, cs = (t % 60) * 100 / 60;
    snprintf(out, n, "%u:%02u.%02u", m, sec, cs);
}

/* Solo letras que tiene la letra de la ventana (A-Z, 0-9, signos). */
static void sp_clean(char *dst, size_t n, const char *src) {
    size_t j = 0;
    for (; *src && j + 1 < n; src++) {
        char c = *src;
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ' || c == '!' ||
            c == '?' || c == '.' || c == '-' || c == ':' || c == '/' || c == '\'')
            dst[j++] = c;
        else if (c == '\n' || c == '\r')
            break;
    }
    dst[j] = 0;
}

static void sp_log(const char *fmt, ...) {
    FILE *f;
    va_list ap;
    if (!P3DS_LOGS) return;   /* 20/12: en la versión normal no se escribe en la SD */
    f = fopen(SP_LOG, "a");
    if (!f) return;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static void sp_profile_save(void) {
    FILE *f = fopen(SP_PROFILE, "wb");
    if (!f) return;
    fwrite(&s_prof, sizeof(s_prof), 1, f);
    fclose(f);
}

static void sp_profile_load(void) {
    FILE *f;
    int i;
    if (s_profLoaded) return;
    s_profLoaded = 1;
    memset(&s_prof, 0, sizeof(s_prof));
    f = fopen(SP_PROFILE, "rb");
    if (f) {
        if (fread(&s_prof, sizeof(s_prof), 1, f) != 1 || s_prof.magic != 0x31504247)
            memset(&s_prof, 0, sizeof(s_prof));
        fclose(f);
    }
    if (s_prof.magic != 0x31504247) {
        s_prof.magic = 0x31504247;
        s_prof.flag = 0;
        s_prof.racer = 9; /* DIDDY */
        s_prof.msgIdx = 0;
        for (i = 0; i < SP_MAXG; i++) { s_prof.slotLevel[i] = -1; s_prof.slotVehicle[i] = -1; }
    }
    if (s_prof.flag >= P3DS_NUM_FLAGS) s_prof.flag = 0;
    if (s_prof.racer >= 10) s_prof.racer = 9;
}

/* Nombre de usuario y modelo de la consola (configuración del sistema). */
static void sp_read_console(void) {
    u16 name16[14]; /* bloque 0x000A0000 = 0x1C bytes */
    u8 model = 0;
    int i;
    memset(name16, 0, sizeof(name16));
    strcpy(s_myName, "PLAYER");
    if (R_SUCCEEDED(cfguInit())) {
        if (R_SUCCEEDED(CFGU_GetConfigInfoBlk2(0x1C, 0x000A0000, name16))) {
            char tmp[21];
            for (i = 0; i < 10 && name16[i]; i++) tmp[i] = name16[i] < 128 ? (char)name16[i] : '?';
            tmp[i] = 0;
            sp_clean(s_myName, sizeof(s_myName), tmp);
            if (!s_myName[0]) strcpy(s_myName, "PLAYER");
        }
        if (R_SUCCEEDED(CFGU_GetSystemModel(&model)) && model < 6) s_myConsole = model;
        cfguExit();
    }
}

/* Mensaje que se envía: el personalizado (archivo) o una frase. */
static void sp_my_message(char *out, size_t n) {
    if (s_prof.msgIdx == 0) {
        FILE *f = fopen(SP_CUSTOM, "r");
        char buf[80];
        if (f) {
            if (fgets(buf, sizeof(buf), f)) sp_clean(out, n, buf);
            else out[0] = 0;
            fclose(f);
            if (out[0]) return;
        }
        snprintf(out, n, "%s", k_spPresets[0]);
        return;
    }
    snprintf(out, n, "%s", k_spPresets[(s_prof.msgIdx - 1) % SP_NPRESETS]);
}

/* ---- Fantasmas guardados (banco de fantasmas del juego) ---------------- */
static int sp_ghost_path(char *out, size_t n, int level, int vehicle) {
    char dir[512];
    if (!mdkr_user_save_directory(dir, sizeof(dir))) return 0;
    return snprintf(out, n, "%s/ghost-bank/controller-1-ghost-%d-%d.mdg", dir, level, vehicle) < (int)n;
}

/* Los fantasmas de Time Trial están en la nota "DKRACING-GHOSTS" del
 * Controller Pak virtual (6 ranuras); el banco de la SD solo guarda los que
 * no caben. Funciones del propio juego (save_data.c). */
extern int get_si_device_status(int controllerIndex);
extern int start_reading_controller_data(int controllerIndex);
extern int get_file_number(int controllerIndex, char *fileName, char *fileExt, int *fileNumber);
extern int get_file_size(int controllerIndex, int fileNum, int *fileSize);
extern int read_data_from_controller_pak(int controllerIndex, int fileNum, unsigned char *data, int dataLength);

static size_t sp_ghost_read_bank(int level, int vehicle, u8 *payload, size_t cap);
static u8 s_window[0x8000];
static size_t s_windowLen;

static void sp_read_window(void) {
    int fn = -1, size = 0, st;
    s_windowLen = 0;
    st = get_si_device_status(0);
    if ((st & 0xFF) != 0) { start_reading_controller_data(0); sp_log("[sp] pak: estado %d", st & 0xFF); return; }
    st = get_file_number(0, "DKRACING-GHOSTS", "", &fn);
    if ((st & 0xFF) == 0 && (get_file_size(0, fn, &size) & 0xFF) == 0 &&
        size > 0 && size <= (int)sizeof(s_window) &&
        (read_data_from_controller_pak(0, fn, s_window, size) & 0xFF) == 0 &&
        mdkr_ghost_window_validate(s_window, (size_t)size) == MDKR_GHOST_BANK_OK) {
        s_windowLen = (size_t)size;
    } else {
        sp_log("[sp] pak: sin nota de fantasmas (estado %d)", st & 0xFF);
    }
    start_reading_controller_data(0);
}

/* Bytes reales de un fantasma: cabecera (8) + puntos (12 cada uno). */
static size_t sp_ghost_len(const u8 *payload, size_t len) {
    const int nodes = (s16)(payload[6] | (payload[7] << 8));
    size_t real;
    if (nodes < 0 || nodes > 360) return 0;
    real = 8 + (size_t)nodes * 12;
    return real <= len ? real : 0;
}

/* Lee un fantasma guardado. Devuelve los bytes (GhostHeader + puntos). */
static size_t sp_ghost_read(int level, int vehicle, u8 *payload, size_t cap) {
    if (s_windowLen > 0) {
        const int slot = mdkr_ghost_window_find(s_window, s_windowLen, level, vehicle);
        size_t len = 0;
        if (slot >= 0 &&
            mdkr_ghost_window_extract(s_window, s_windowLen, slot, payload, cap, &len) == MDKR_GHOST_BANK_OK &&
            len >= 8)
            return sp_ghost_len(payload, len);
    }
    return sp_ghost_read_bank(level, vehicle, payload, cap);
}

static size_t sp_ghost_read_bank(int level, int vehicle, u8 *payload, size_t cap) {
    static u8 image[MDKR_GHOST_BANK_RECORD_IMAGE_MAX];
    char path[600];
    FILE *f;
    size_t got, len = 0;
    int lv = 0, vh = 0;
    if (!sp_ghost_path(path, sizeof(path), level, vehicle)) return 0;
    f = fopen(path, "rb");
    if (!f) return 0;
    got = fread(image, 1, sizeof(image), f);
    fclose(f);
    if (mdkr_ghost_bank_record_decode(image, got, &lv, &vh, payload, cap, &len) != MDKR_GHOST_BANK_OK)
        return 0;
    if (len < 8) return 0;
    return sp_ghost_len(payload, len);
}

static void sp_list_add(int lv, int vh, const u8 *payload) {
    int i;
    for (i = 0; i < s_nList; i++)
        if (s_list[i].level == lv && s_list[i].vehicle == vh) return;
    if (s_nList >= SP_MAXLIST) return;
    s_list[s_nList].level = (s8)lv;
    s_list[s_nList].vehicle = (s8)vh;
    s_list[s_nList].character = payload[2];
    s_list[s_nList].time = (u16)(payload[4] | (payload[5] << 8));
    s_nList++;
}

static void sp_scan_ghosts(void) {
    char dir[512], gdir[600];
    DIR *d;
    struct dirent *e;
    static u8 payload[MDKR_GHOST_RECORD_MAX_BYTES];
    s_nList = 0;
    sp_read_window();
    if (s_windowLen > 0) {
        int slot, lv, vh;
        for (slot = 0; slot < MDKR_GHOST_WINDOW_SLOTS; slot++) {
            size_t len = 0;
            if (mdkr_ghost_window_pair_at(s_window, s_windowLen, slot, &lv, &vh) != MDKR_GHOST_BANK_OK) continue;
            if (mdkr_ghost_window_extract(s_window, s_windowLen, slot, payload, sizeof(payload), &len) != MDKR_GHOST_BANK_OK ||
                sp_ghost_len(payload, len) == 0) continue;
            sp_list_add(lv, vh, payload);
        }
        sp_log("[sp] fantasmas en el Controller Pak: %d", s_nList);
    }
    if (!mdkr_user_save_directory(dir, sizeof(dir))) return;
    snprintf(gdir, sizeof(gdir), "%s/ghost-bank", dir);
    d = opendir(gdir);
    if (!d) { sp_log("[sp] sin carpeta de fantasmas: %s", gdir); return; }
    while ((e = readdir(d)) != NULL && s_nList < SP_MAXLIST) {
        int ctl, lv, vh;
        size_t len;
        if (sscanf(e->d_name, "controller-%d-ghost-%d-%d.mdg", &ctl, &lv, &vh) != 3 || ctl != 1) continue;
        len = sp_ghost_read_bank(lv, vh, payload, sizeof(payload));
        if (len == 0) continue;
        sp_list_add(lv, vh, payload);
    }
    closedir(d);
    sp_log("[sp] fantasmas en total (pak + %s): %d", gdir, s_nList);
}

static int sp_list_find(int level, int vehicle) {
    int i;
    for (i = 0; i < s_nList; i++)
        if (s_list[i].level == level && s_list[i].vehicle == vehicle) return i;
    return -1;
}


/* Arma el cuerpo de la tarjeta. Devuelve su tamaño. */
static u32 sp_build_body(u8 *b) {
    static u8 payload[MDKR_GHOST_RECORD_MAX_BYTES];
    char msg[37];
    u32 off = SP_BODY_HDR;
    int i, ng = 0;
    memset(b, 0, SP_BODY_HDR);
    memcpy(b, "GBSP", 4);
    wr16(b + 4, 1);
    b[6] = s_prof.flag;
    b[7] = s_prof.racer;
    b[8] = s_myConsole;
    wr16(b + 10, s_prof.wins);
    wr16(b + 12, s_prof.losses);
    memcpy(b + 0x10, s_myName, strlen(s_myName));
    sp_my_message(msg, sizeof(msg));
    memcpy(b + 0x24, msg, strlen(msg));
    for (i = 0; i < SP_MAXG; i++) {
        size_t len;
        if (s_prof.slotLevel[i] < 0) continue;
        len = sp_ghost_read(s_prof.slotLevel[i], s_prof.slotVehicle[i], payload, sizeof(payload));
        if (len == 0 || len > SP_GHOST_MAX) continue;
        b[off + 0] = (u8)s_prof.slotLevel[i];
        b[off + 1] = (u8)s_prof.slotVehicle[i];
        b[off + 2] = payload[2];
        b[off + 3] = 0;
        b[off + 4] = payload[4];
        b[off + 5] = payload[5];
        wr16(b + off + 6, (u16)len);
        memcpy(b + off + 8, payload, len);
        off += 8 + (u32)((len + 3) & ~3u);
        ng++;
    }
    b[9] = (u8)ng;
    return off;
}

/* ======================================================================== */
/*  20/12 RIVALS: tarjeta que se intercambia al jugar por LOCAL u ONLINE     */
/*  (sin StreetPass ni servidor). net_match_3ds.c la manda en trozos         */
/*  durante la sala; aquí se arma, se guarda y se lista.                     */
/*  20/12: se llaman RIVALS en el juego.                                     */
/*  Archivo por rival: sdmc:/3ds/dkr/rivales/<id 16 cifras>.bin              */
/*    0x00 "GBAM", 0x04 versión (2), 0x08 id (u64), 0x10 última vez (u64,    */
/*    segundos desde 1970, time(NULL); la versión 1 usaba osGetTime, que en  */
/*    este port es el reloj del juego N64 (stubs_dkr.c) y no la fecha: se    */
/*    ignora), 0x18 tamaño del cuerpo, 0x1C 0, 0x20 cuerpo (formato "GBSP",  */
/*    el de sp_build_body).                                                  */
/* ======================================================================== */
#define FR_DIR    "sdmc:/3ds/dkr/rivales"
#define FR_PAGE   4                     /* rivales por página */
#define FR_HDR    0x20
static int s_frPage;                    /* página de la lista de rivales */
static u64 s_frTime[SP_MAXCARDS];       /* última partida de cada tarjeta mostrada */
static u64 s_frOwner[SP_MAXCARDS];      /* id de la consola de cada tarjeta */
/* 20/12 RIVALS: fantasma de rival elegido para Time Trial. */
static u8 s_rgPayload[SP_GHOST_MAX];
static u32 s_rgLen;
static int s_rgArmed;
static s8 s_rgLevel = -1, s_rgVehicle = -1;
static u16 s_rgTime;
static char s_rgName[21];

u64 p3ds_rival_my_id(void) {
    static u64 id;
    if (id) return id;
    if (R_SUCCEEDED(cfguInit())) {
        u64 h = 0;
        if (R_SUCCEEDED(CFGU_GenHashConsoleUnique(0x47423u, &h))) id = h;
        cfguExit();
    }
    if (!id) {   /* respaldo: número al azar guardado en la SD */
        FILE *f = fopen(FR_DIR "/mi_id.bin", "rb");
        if (f) { if (fread(&id, sizeof(id), 1, f) != 1) id = 0; fclose(f); }
        if (!id) {
            id = ((u64)svcGetSystemTick() << 20) ^ osGetTime() ^ 0x474241ull;
            mkdir(FR_DIR, 0777);
            f = fopen(FR_DIR "/mi_id.bin", "wb");
            if (f) { fwrite(&id, sizeof(id), 1, f); fclose(f); }
        }
    }
    if (!id) id = 1;
    return id;
}

/* Arma la tarjeta propia (lee el Controller Pak: llamar desde el menú, no en
 * plena sala). Devuelve el tamaño (0 = no cabe). */
u32 p3ds_rival_card_build(u8 *out, u32 cap) {
    if (cap < SP_BODY_MAX) return 0;
    sp_profile_load();
    sp_read_console();
    sp_read_window();
    return sp_build_body(out);
}

/* Pone en la tarjeta ya armada las victorias/derrotas actuales. */
void p3ds_rival_card_refresh(u8 *b, u32 len) {
    if (len < SP_BODY_HDR) return;
    sp_profile_load();
    wr16(b + 10, s_prof.wins);
    wr16(b + 12, s_prof.losses);
}

/* Lee la tarjeta de un cuerpo GBSP. 0 = no vale. */
static int fr_parse(SpCard *c, const u8 *b, u32 bsz) {
    char raw[40];
    u32 off;
    int k, n;
    if (bsz < SP_BODY_HDR || bsz > SP_BODY_MAX || memcmp(b, "GBSP", 4) != 0) return 0;
    memset(c, 0, sizeof(*c));
    c->flag = b[6] < P3DS_NUM_FLAGS ? b[6] : 0;
    c->racer = b[7] < 10 ? b[7] : 9;
    c->console = b[8] < 6 ? b[8] : 0;
    n = b[9] > SP_MAXG ? SP_MAXG : b[9];
    c->wins = (u16)(b[10] | (b[11] << 8));
    c->losses = (u16)(b[12] | (b[13] << 8));
    memcpy(raw, b + 0x10, 20); raw[20] = 0; sp_clean(c->name, sizeof(c->name), raw);
    memcpy(raw, b + 0x24, 36); raw[36] = 0; sp_clean(c->msg, sizeof(c->msg), raw);
    if (!c->name[0]) strcpy(c->name, "PLAYER");
    off = SP_BODY_HDR;
    for (k = 0; k < n && off + 8 <= bsz; k++) {
        const u32 len = (u32)(b[off + 6] | (b[off + 7] << 8));
        if (len > SP_GHOST_MAX || off + 8 + len > bsz) break;
        c->g[k].level = (s8)b[off];
        c->g[k].vehicle = (s8)b[off + 1];
        c->g[k].character = b[off + 2];
        c->g[k].time = (u16)(b[off + 4] | (b[off + 5] << 8));
        off += 8 + ((len + 3u) & ~3u);
    }
    c->nghosts = (u8)k;
    return 1;
}

/* Guarda (o actualiza) la tarjeta recibida de otra consola. 1 = guardada. */
int p3ds_rival_card_store(u64 owner, const u8 *b, u32 len) {
    static SpCard c;
    u8 h[FR_HDR];
    char path[64];
    u64 now = (u64)time(NULL);   /* NO osGetTime: en este port es el reloj del juego */
    FILE *f;
    if (owner == 0 || owner == p3ds_rival_my_id() || !fr_parse(&c, b, len)) return 0;
    mkdir(FR_DIR, 0777);
    snprintf(path, sizeof(path), FR_DIR "/%016llX.bin", (unsigned long long)owner);
    memset(h, 0, sizeof(h));
    memcpy(h, "GBAM", 4);
    wr32(h + 4, 2);
    memcpy(h + 8, &owner, 8);
    memcpy(h + 0x10, &now, 8);
    wr32(h + 0x18, len);
    f = fopen(path, "wb");
    if (!f) return 0;
    fwrite(h, 1, FR_HDR, f);
    fwrite(b, 1, len, f);
    fclose(f);
    if (P3DS_LOGS) sp_log("[rivals] guardada la tarjeta de %s (%lu bytes, %d fantasmas, hora %llu)",
                          c.name, (unsigned long)len, c.nghosts, (unsigned long long)now);
    return 1;
}

/* Lista los rivales guardados: los más recientes primero. */
static void fr_load(void) {
    static u8 m[FR_HDR + SP_BODY_MAX];
    DIR *d;
    struct dirent *e;
    int nTotal = 0;
    s_nCards = 0;
    d = opendir(FR_DIR);
    if (!d) return;
    while ((e = readdir(d)) != NULL) {
        char path[300];
        FILE *f;
        size_t got;
        u32 bsz;
        u64 t, own;
        SpCard c;
        int i, pos;
        if (strlen(e->d_name) != 20 || strcmp(e->d_name + 16, ".bin") != 0) continue;
        snprintf(path, sizeof(path), FR_DIR "/%s", e->d_name);
        f = fopen(path, "rb");
        if (!f) continue;
        got = fread(m, 1, sizeof(m), f);
        fclose(f);
        if (got < FR_HDR || memcmp(m, "GBAM", 4) != 0) continue;
        bsz = rd32(m + 0x18);
        if (bsz > got - FR_HDR || !fr_parse(&c, m + FR_HDR, bsz)) continue;
        memcpy(&t, m + 0x10, 8);
        if (rd32(m + 4) != 2) t = 0;   /* versión 1: hora no válida */
        memcpy(&own, m + 8, 8);
        nTotal++;
        /* insertar ordenado por fecha (más nueva primero) */
        for (pos = 0; pos < s_nCards && s_frTime[pos] >= t; pos++) {}
        if (pos >= SP_MAXCARDS) continue;
        if (s_nCards < SP_MAXCARDS) s_nCards++;
        for (i = s_nCards - 1; i > pos; i--) {
            s_cards[i] = s_cards[i - 1]; s_frTime[i] = s_frTime[i - 1]; s_frOwner[i] = s_frOwner[i - 1];
        }
        s_cards[pos] = c;
        s_frTime[pos] = t;
        s_frOwner[pos] = own;
    }
    closedir(d);
    if (P3DS_LOGS) sp_log("[rivals] rivales guardados: %d (mostrados %d)", nTotal, s_nCards);
}

/* Fecha de la última partida ("20 DEC 2026"). 20/12: cálculo propio (con
 * gmtime salía 01/01/1900) y mes en letras (la letra no tiene '/'). */
static void fr_date(char *out, size_t n, u64 sec1970) {
    static const char *const mon[12] = { "JAN", "FEB", "MAR", "APR", "MAY", "JUN",
                                         "JUL", "AUG", "SEP", "OCT", "NOV", "DEC" };
    /* días desde el 1/3/0000 (algoritmo de fechas civiles de H. Hinnant) */
    const long long z = (long long)(sec1970 / 86400ull) + 719468;
    const long long era = z / 146097;
    const long long doe = z - era * 146097;
    const long long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const long long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const long long mp = (5 * doy + 2) / 153;
    const int d = (int)(doy - (153 * mp + 2) / 5 + 1);
    const int m = (int)(mp < 10 ? mp + 3 : mp - 9);
    const int y = (int)(yoe + era * 400 + (m <= 2));
    if (sec1970 < 1577836800ull /* antes de 2020: sin fecha */) { snprintf(out, n, "?"); return; }
    snprintf(out, n, "%d %s %d", d, mon[m - 1], y);
}

/* 20/12 RIVALS: elegir el fantasma g del rival k para Time Trial (se vuelve a
 * leer su archivo: la lista no guarda los fantasmas). 1 = listo. */
static int fr_arm(int k, int g) {
    static u8 m[FR_HDR + SP_BODY_MAX];
    char path[64];
    FILE *f;
    size_t got;
    u32 bsz, off;
    int i, n;
    if (k < 0 || k >= s_nCards || g < 0) return 0;
    snprintf(path, sizeof(path), FR_DIR "/%016llX.bin", (unsigned long long)s_frOwner[k]);
    f = fopen(path, "rb");
    if (!f) return 0;
    got = fread(m, 1, sizeof(m), f);
    fclose(f);
    if (got < FR_HDR + SP_BODY_HDR || memcmp(m, "GBAM", 4) != 0) return 0;
    bsz = rd32(m + 0x18);
    if (bsz > got - FR_HDR || memcmp(m + FR_HDR, "GBSP", 4) != 0) return 0;
    {
        const u8 *b = m + FR_HDR;
        n = b[9] > SP_MAXG ? SP_MAXG : b[9];
        off = SP_BODY_HDR;
        for (i = 0; i < n && off + 8 <= bsz; i++) {
            const u32 len = (u32)(b[off + 6] | (b[off + 7] << 8));
            if (len > SP_GHOST_MAX || off + 8 + len > bsz) return 0;
            if (i == g) {
                if (len < 8 || sp_ghost_len(b + off + 8, len) == 0) return 0;
                memcpy(s_rgPayload, b + off + 8, len);
                s_rgLen = len;
                s_rgLevel = (s8)b[off];
                s_rgVehicle = (s8)b[off + 1];
                s_rgTime = (u16)(b[off + 4] | (b[off + 5] << 8));
                snprintf(s_rgName, sizeof(s_rgName), "%s", s_cards[k].name);
                s_rgArmed = 1;
                if (P3DS_LOGS) sp_log("[rivals] fantasma elegido: %s pista %d vehiculo %d (%lu bytes)",
                                      s_rgName, s_rgLevel, s_rgVehicle, (unsigned long)len);
                return 1;
            }
            off += 8 + ((len + 3u) & ~3u);
        }
    }
    return 0;
}

/* racer.c (Time Trial): fantasma del rival para esta pista y vehículo. */
int p3ds_rival_ghost(int level, int vehicle, const unsigned char **payload, unsigned *len) {
    if (!s_rgArmed || level != s_rgLevel || vehicle != s_rgVehicle || s_rgLen < 8) return 0;
    *payload = s_rgPayload;
    *len = s_rgLen;
    return 1;
}

/* game_ui.c: nombre del rival del fantasma elegido. */
const char *p3ds_rival_name(void) { return s_rgName[0] ? s_rgName : "RIVAL"; }

static const char *fr_vehicle(int v) { return (v >= 0 && v < 3) ? k_spVehicles[v] : "?"; }

/* Botón RIVALS del menú MULTIPLAYER. */
void p3ds_rivals_open(void) {
    sp_profile_load();
    sp_read_console();
    sp_scan_ghosts();
    fr_load();
    s_frPage = 0;
    s_spScreen = 0;
    s_cardIdx = 0;
    s_spStatus[0] = 0;
    if (s_nCards == 0) snprintf(s_spStatus, sizeof(s_spStatus), "RACE SOMEONE TO ADD RIVALS");
}

/* ---- API para el menú (net_match_3ds.c) -------------------------------- */
void p3ds_sp_record_result(int won) {
    sp_profile_load();
    if (won) s_prof.wins++;
    else s_prof.losses++;
    s_prof.dirty = 1;
    sp_profile_save();
}

/* Retrato del corredor (imagen del propio juego, sp_portraits.c). */
extern const unsigned char *p3ds_portrait_rgba(int character, int *w, int *h);

static void sp_set_pic(P3dsNetUi *u, int racer, int x, int y) {
    int w = 0, h = 0;
    const unsigned char *px = p3ds_portrait_rgba(racer, &w, &h);
    u->pic = px;
    if (!px) return;
    u->picW = (short)w; u->picH = (short)h;
    u->picX = (short)x; u->picY = (short)y;
    u->picDW = (short)(w * 3 / 2); u->picDH = (short)(h * 3 / 2);
    if (u->picDW > 60) { u->picDH = (short)(u->picDH * 60 / u->picDW); u->picDW = 60; }
}

static void sp_btn(P3dsNetUi *u, int *codes, int x, int y, int w, int h, const char *t, int code) {
    P3dsUiButton *b;
    if (u->nbtn >= P3DS_NETUI_MAX_BTN) return;
    b = &u->btn[u->nbtn];
    b->x = (short)x; b->y = (short)y; b->w = (short)w; b->h = (short)h;
    snprintf(b->text, sizeof(b->text), "%s", t);
    codes[u->nbtn++] = code;
}

static void sp_line(P3dsNetUi *u, const char *t) {
    if (u->nline >= P3DS_NETUI_MAX_LINE) return;
    snprintf(u->line[u->nline++], sizeof(u->line[0]), "%s", t);
}

/* Rellena la ventana. codes[i] = código del botón i (lo devuelve en tap). */
void p3ds_sp_layout(P3dsNetUi *u, int *codes) {
    char l[48], t[16];
    int i;
    u->compact = 1;
    u->pic = NULL;
    switch (s_spScreen) {
    case 0:   /* menú RIVALS */
        sp_line(u, "RIVALS");
        snprintf(l, sizeof(l), "%s (%s) - %s", s_myName, sp_code(s_prof.flag), k_spConsoles[s_myConsole]); sp_line(u, l);
        snprintf(l, sizeof(l), "WINS %u   LOSSES %u", s_prof.wins, s_prof.losses); sp_line(u, l);
        if (s_rgArmed) {
            snprintf(l, sizeof(l), "GHOST: %.10s %s", s_rgName, sp_track_name(s_rgLevel)); sp_line(u, l);
        } else if (s_spStatus[0]) sp_line(u, s_spStatus);
        u->lineStep = 19; u->lineH = 16;
        sp_btn(u, codes, 40, 98, 240, 30, "MY PROFILE", 1);
        sp_btn(u, codes, 40, 132, 240, 30, "MY TRACKS", 2);
        snprintf(l, sizeof(l), "MY RIVALS (%d)", s_nCards);
        sp_btn(u, codes, 40, 166, 240, 30, l, 40);
        sp_btn(u, codes, 40, 206, 240, 30, "BACK", 0);
        break;
    case 1: {
        char msg[37];
        sp_line(u, "MY PROFILE");
        snprintf(l, sizeof(l), "NAME: %s", s_myName); sp_line(u, l);
        snprintf(l, sizeof(l), "CONSOLE: %s", k_spConsoles[s_myConsole]); sp_line(u, l);
        snprintf(l, sizeof(l), "COUNTRY: %s", sp_code(s_prof.flag)); sp_line(u, l);
        sp_my_message(msg, sizeof(msg));
        sp_line(u, "MESSAGE:");
        sp_line(u, msg);
        if (s_prof.msgIdx == 0) sp_line(u, "YOURS: SD STREETPASS MENSAJE.TXT");
        sp_set_pic(u, s_prof.racer, 250, 34);
        snprintf(l, sizeof(l), "COUNTRY: %s %s", sp_code(s_prof.flag), s_prof.flag ? k_p3dsFlags[s_prof.flag].name : "");
        sp_btn(u, codes, 40, 124, 240, 26, l, 10);
        snprintf(l, sizeof(l), "RACER: %s", k_spRacers[s_prof.racer]);
        sp_btn(u, codes, 40, 152, 240, 26, l, 11);
        sp_btn(u, codes, 40, 180, 240, 26, "CHANGE MESSAGE", 12);
        sp_btn(u, codes, 40, 208, 240, 26, "BACK", 13);
        break;
    }
    case 2:
        sp_line(u, "MY TRACKS (UP TO 4)");
        snprintf(l, sizeof(l), "SAVED GHOSTS: %d", s_nList); sp_line(u, l);
        sp_line(u, s_nList ? "TAP A SLOT TO CHANGE IT" : "PLAY TIME TRIAL TO SAVE GHOSTS");
        for (i = 0; i < SP_MAXG; i++) {
            const int k = s_prof.slotLevel[i] < 0 ? -1 : sp_list_find(s_prof.slotLevel[i], s_prof.slotVehicle[i]);
            if (k < 0) snprintf(l, sizeof(l), "%d: ---", i + 1);
            else {
                sp_time_str(t, sizeof(t), s_list[k].time);
                snprintf(l, sizeof(l), "%d %s %s", i + 1, sp_track_name(s_list[k].level), t);
            }
            sp_btn(u, codes, 20, 82 + i * 30, 280, 27, l, 20 + i);
        }
        sp_btn(u, codes, 40, 208, 240, 26, "BACK", 24);
        break;
    case 4: {   /* 20/12 RIVALS: lista, 4 por página */
        const int pages = s_nCards ? (s_nCards + FR_PAGE - 1) / FR_PAGE : 1;
        if (s_frPage >= pages) s_frPage = pages - 1;
        if (s_frPage < 0) s_frPage = 0;
        if (s_nCards == 0) {
            sp_line(u, "MY RIVALS");
            sp_line(u, "NO RIVALS YET.");
            sp_line(u, "RACE SOMEONE IN LOCAL OR");
            sp_line(u, "ONLINE AND YOU WILL SWAP");
            sp_line(u, "CARDS AUTOMATICALLY.");
            sp_btn(u, codes, 40, 208, 240, 26, "BACK", 46);
            break;
        }
        snprintf(l, sizeof(l), "MY RIVALS  %d - PAGE %d/%d", s_nCards, s_frPage + 1, pages);
        sp_line(u, l);
        for (i = 0; i < FR_PAGE; i++) {
            const int k = s_frPage * FR_PAGE + i;
            if (k >= s_nCards) break;
            snprintf(l, sizeof(l), "%.15s (%s)", s_cards[k].name, sp_code(s_cards[k].flag));
            sp_btn(u, codes, 20, 36 + i * 42, 280, 36, l, 50 + i);
        }
        if (pages > 1) {
            sp_btn(u, codes, 10, 208, 95, 26, "PREV", 44);
            sp_btn(u, codes, 112, 208, 96, 26, "NEXT", 45);
            sp_btn(u, codes, 215, 208, 95, 26, "BACK", 46);
        } else {
            sp_btn(u, codes, 40, 208, 240, 26, "BACK", 46);
        }
        break;
    }
    case 5: {   /* 20/12 RIVALS: fantasmas del rival elegido (RACE n = correr contra él) */
        const SpCard *c = &s_cards[s_cardIdx < s_nCards ? s_cardIdx : 0];
        const int bw = c->nghosts > 0 ? (300 - (c->nghosts - 1) * 6) / c->nghosts : 0;
        snprintf(l, sizeof(l), "%s: GHOSTS", c->name); sp_line(u, l);
        u->titleBig = 1;
        u->lineTop = 38; u->lineStep = 17; u->lineH = 15;
        if (c->nghosts == 0) sp_line(u, "NO GHOSTS IN THIS CARD.");
        for (i = 0; i < c->nghosts; i++) {
            sp_time_str(t, sizeof(t), c->g[i].time);
            snprintf(l, sizeof(l), "%d %s", i + 1, sp_track_name(c->g[i].level)); sp_line(u, l);
            snprintf(l, sizeof(l), "  %s  %s", fr_vehicle(c->g[i].vehicle), t); sp_line(u, l);
            snprintf(l, sizeof(l), c->nghosts > 2 ? "RACE %d" : "RACE GHOST %d", i + 1);
            sp_btn(u, codes, 10 + i * (bw + 6), 172, bw, 30, l, 60 + i);
        }
        if (s_rgArmed) {
            sp_btn(u, codes, 10, 208, 145, 28, "STOP GHOST", 65);
            sp_btn(u, codes, 165, 208, 145, 28, "BACK", 49);
        } else {
            sp_btn(u, codes, 40, 208, 240, 28, "BACK", 49);
        }
        break;
    }
    case 6:   /* 20/12 RIVALS: fantasma listo */
        sp_line(u, "GHOST READY!");
        u->lineTop = 40; u->lineStep = 20; u->lineH = 15;
        sp_line(u, s_rgName);
        sp_line(u, sp_track_name(s_rgLevel));
        sp_time_str(t, sizeof(t), s_rgTime);
        snprintf(l, sizeof(l), "%s  %s", fr_vehicle(s_rgVehicle), t); sp_line(u, l);
        sp_line(u, "GO TO TRACKS, TURN ON");
        snprintf(l, sizeof(l), "TIME TRIAL AND PICK THE %s.", fr_vehicle(s_rgVehicle)); sp_line(u, l);
        sp_btn(u, codes, 40, 208, 240, 28, "OK", 66);
        break;
    case 3: {   /* 20/12 RIVALS: perfil del rival elegido */
        const SpCard *c = &s_cards[s_cardIdx < s_nCards ? s_cardIdx : 0];
        if (s_nCards == 0) { s_spScreen = 4; sp_line(u, "MY RIVALS"); sp_btn(u, codes, 40, 208, 240, 26, "BACK", 46); break; }
        sp_line(u, c->name);
        u->titleBig = 1;                        /* letra amarilla grande (números aparte) */
        u->lineTop = 46; u->lineStep = 20; u->lineH = 16;   /* más abajo y más grande */
        snprintf(l, sizeof(l), "COUNTRY: %s", sp_code(c->flag)); sp_line(u, l);
        snprintf(l, sizeof(l), "CONSOLE: %s", k_spConsoles[c->console]); sp_line(u, l);
        snprintf(l, sizeof(l), "RACER: %s", k_spRacers[c->racer]); sp_line(u, l);
        snprintf(l, sizeof(l), "WINS %u  LOSSES %u", c->wins, c->losses); sp_line(u, l);
        sp_line(u, c->msg);
        fr_date(t, sizeof(t), s_frTime[s_cardIdx]);
        snprintf(l, sizeof(l), "LAST RACE: %s", t); sp_line(u, l);
        sp_set_pic(u, c->racer, 250, 34);
        snprintf(l, sizeof(l), "SEE GHOSTS (%d)", c->nghosts);
        sp_btn(u, codes, 40, 174, 240, 30, l, 47);
        sp_btn(u, codes, 40, 208, 240, 28, "BACK", 48);
        break;
    }
    }
}

/* Botón pulsado. Devuelve 1 si hay que cerrar la ventana RIVALS. */
int p3ds_sp_tap(int code) {
    int i, k;
    switch (code) {
    case 0: return 1;
    case 1: s_spScreen = 1; break;
    case 2: sp_scan_ghosts(); s_spScreen = 2; break;
    /* 20/12 RIVALS */
    case 40: fr_load(); s_frPage = 0; s_spScreen = 4; break;           /* abrir la lista */
    case 44: {                                                          /* página anterior */
        const int pages = s_nCards ? (s_nCards + FR_PAGE - 1) / FR_PAGE : 1;
        s_frPage = (s_frPage + pages - 1) % pages;
        break;
    }
    case 45: {                                                          /* página siguiente */
        const int pages = s_nCards ? (s_nCards + FR_PAGE - 1) / FR_PAGE : 1;
        s_frPage = (s_frPage + 1) % pages;
        break;
    }
    case 50: case 51: case 52: case 53: {                               /* elegir rival */
        const int k = s_frPage * FR_PAGE + (code - 50);
        if (k < s_nCards) { s_cardIdx = k; s_spScreen = 3; }
        break;
    }
    case 46: s_spScreen = 0; break;                                     /* lista -> menú */
    case 47: s_spScreen = 5; break;                                     /* perfil -> fantasmas */
    case 48: s_spScreen = 4; break;                                     /* perfil -> lista */
    case 49: s_spScreen = 3; break;                                     /* fantasmas -> perfil */
    case 60: case 61: case 62: case 63:                                 /* correr contra el fantasma */
        if (fr_arm(s_cardIdx, code - 60)) s_spScreen = 6;
        else snprintf(s_spStatus, sizeof(s_spStatus), "GHOST DATA IS DAMAGED");
        break;
    case 65: s_rgArmed = 0; s_spStatus[0] = 0; break;                   /* quitar el fantasma del rival */
    case 66: s_spScreen = 0; break;                                     /* listo -> menú RIVALS */
    case 10: s_prof.flag = (u8)((s_prof.flag + 1) % P3DS_NUM_FLAGS); s_prof.dirty = 1; sp_profile_save(); break;
    case 11: s_prof.racer = (u8)((s_prof.racer + 1) % 10); s_prof.dirty = 1; sp_profile_save(); break;
    case 12: s_prof.msgIdx = (u8)((s_prof.msgIdx + 1) % (SP_NPRESETS + 1)); s_prof.dirty = 1; sp_profile_save(); break;
    case 13: case 24:
        s_spScreen = 0;
        break;
    case 20: case 21: case 22: case 23: {
        /* Pasar al siguiente fantasma guardado que no esté en otra ranura. */
        const int slot = code - 20;
        int cur = s_prof.slotLevel[slot] < 0 ? -1 : sp_list_find(s_prof.slotLevel[slot], s_prof.slotVehicle[slot]);
        for (k = cur + 1; k <= s_nList; k++) {
            int used = 0;
            if (k == s_nList) { cur = -1; break; }
            for (i = 0; i < SP_MAXG; i++)
                if (i != slot && s_prof.slotLevel[i] == s_list[k].level &&
                    s_prof.slotVehicle[i] == s_list[k].vehicle) used = 1;
            if (!used) { cur = k; break; }
        }
        if (cur < 0) { s_prof.slotLevel[slot] = -1; s_prof.slotVehicle[slot] = -1; }
        else { s_prof.slotLevel[slot] = s_list[cur].level; s_prof.slotVehicle[slot] = s_list[cur].vehicle; }
        s_prof.dirty = 1;
        sp_profile_save();
        break;
    }
    }
    return 0;
}
