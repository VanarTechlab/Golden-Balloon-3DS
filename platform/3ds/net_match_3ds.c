/*
 * Carrera en red local entre dos 3DS (multijugador, paso 3).
 *
 * Sustituye, solo en 3DS, a la capa C++ de PC (session_runtime.cpp /
 * match_live_adapter.cpp):
 *   1. El anfitrión arma la "ficha de la partida" (pista, semilla, personajes)
 *      y se la envía al invitado.
 *   2. Las dos consolas instalan esa ficha (roster + descriptor). Al arrancar,
 *      mode_intro() ve la ficha y entra directo en la carrera online de
 *      Golden Balloon (cada consola dibuja solo a su jugador).
 *   3. Una "fuente de botones" propia entrega a la carrera, en cada imagen,
 *      los botones de las dos consolas por turnos (lockstep, retardo
 *      NM_DELAY). Siempre son definitivos: el rollback nunca corrige nada.
 *
 * Además, cada 30 imágenes las dos consolas comparan la semilla de números
 * aleatorios del juego: si alguna vez es distinta, las carreras se han
 * separado. Resultado en sdmc:/3ds/dkr/red.txt (y en la consola del modo
 * técnico).
 */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdbool.h>

#include "netui_3ds.h"

int g_p3dsNetMatch; /* 1 = hay carrera en red (diagnósticos) */
int g_p3dsNetHost;  /* 1 = esta consola es la anfitriona */
P3dsNetUi g_p3dsNetUi;
int g_p3dsNetMenuHere;
int g_p3dsNetRacerBucket = 2; /* corredores en red: 0 = 2, 1 = 4, 2 = 6 (con IA) */
/* v0.90b: 1 = esta carrera en red va con 4 corredores porque alguna de las dos
 * consolas es una 3DS vieja. Lo decide el anfitrión y lo manda en la ficha de
 * la carrera, así las dos consolas usan siempre el mismo número. */
int g_p3dsNetFew = 0;
extern int g_p3dsIsNew3DS;
static int s_peerOld;               /* anfitrión: el invitado es una 3DS vieja */
static int s_rxDescFew;             /* invitado: decisión que vino con la ficha */

#if MDKR_ENABLE_ONLINE_BETA

#include "net/match_input_runtime.h"
#include "net/match_launch_descriptor.h"
#include "net/net_roster.h"
#include "net/net_roster_runtime.h"
#include "net/party_link.h"
#include "net/online_race_results.h"
#include "online/lobby_core.h"
#include "online/match_launch_builder.h"
#include "online/online_track_table.h"

extern int platform_source_field_hz(void);
extern int get_rng_seed(void);
extern unsigned long long gAuthoritativeRNGDraws; /* sorteos del azar hechos */
typedef struct Object Object;
extern Object **get_racer_objects(int *numRacers);

#define NM_COMM_ID   0x44524B33u   /* el mismo juego que la prueba de red */
#define NM_PASS      "dkr3ds-red-v1"
#define NM_CHANNEL   1
#define NM_MAGIC     0x444B524Du   /* 'DKRM' */
#define NM_T_DESC    1
#define NM_T_ACK     2
#define NM_T_INPUT   3
#define NM_T_LOBBY   4             /* anfitrión -> invitado: estado de la sala */
#define NM_T_INTENT  5             /* invitado -> anfitrión: lo que elige */
#define NM_T_INFO    6             /* invitado -> anfitrión: es 3DS vieja (v0.90b) */
#define NM_EP_HOST   0x484F5354ull /* 'HOST': id de la consola anfitriona */
#define NM_EP_GUEST  0x47554553ull /* 'GUES': id de la consola invitada */
#define NM_DELAY     2
#define NM_REPEAT    8
#define NM_RING      128
#define NM_CS_EVERY  30
#define NM_TRACK     5u            /* Ancient Lake (primera prueba) */

typedef struct {
    u32 magic;
    u8  type;
    u8  slot;
    u8  count;
    u8  race;     /* número de carrera (para no mezclar con la anterior) */
    u32 lastTick;
    u32 csTick;
    s32 cs;       /* semilla del azar (ojo: se repite cada 20 sorteos) */
    u32 csDraws;  /* cuántos sorteos del azar van */
    u32 csPos;    /* resumen de la posición de los corredores */
    MdkrPadSample in[NM_REPEAT];
} NmInputPkt;

typedef struct {
    u32 magic;
    u8  type;
    u8  pad[3];
    u8  desc[MDKR_MATCH_LAUNCH_DESCRIPTOR_BYTES];
} NmDescPkt;

typedef struct {
    u32 magic;
    u8  type;
    u8  pad[3];
    MdkrOnlineLobby lobby;
} NmLobbyPkt;

typedef struct {
    u32 magic;
    u8  type;
    u8  pad[3];
    MdkrPartyLinkLocalIntent intent;
} NmIntentPkt;

static udsBindContext s_ctx;

/* ---- Sala (menús de Golden Balloon) ---- */
static int s_lobbyMode;              /* 1 = partida con menús (botón táctil) */
static MdkrOnlineLobby s_lobby;      /* anfitrión: la sala; invitado: copia */
static bool s_haveLobby;
static bool s_lobbyDirty;
static u64 s_cmdId;
static MdkrOnlineCompatibilityV1 s_compat;
static MdkrPartyLinkDispatchState s_dsp[2];
static MdkrPartyLinkLocalIntent s_peerIntent, s_myIntent;
static bool s_havePeerIntent, s_haveMyIntent, s_peerIntentNew;
static u32 s_installedEpoch, s_peerAckEpoch, s_lobbyFrames;
static bool s_pendingDesc;
static MdkrMatchLaunchDescriptorV1 s_rxDesc;
static bool s_host;
static int s_me, s_peer;
static MdkrMatchLaunchDescriptorV1 s_desc;
static u8 s_descBytes[MDKR_MATCH_LAUNCH_DESCRIPTOR_BYTES];
static int s_ctxDummy;

static MdkrPadSample s_in[2][NM_RING];
static u32 s_have[2][NM_RING];       /* imagen + 1 */
static MdkrInputSet s_set[NM_RING];  /* lo entregado al juego por imagen */
static u32 s_setHave[NM_RING];
static s32 s_cs[NM_RING];
static u32 s_csDraws[NM_RING];
static u32 s_csPos[NM_RING];
static u32 s_csHave[NM_RING];
static u32 s_badSeed, s_badDraws, s_badPos;
static u32 s_localNewest;
static u8 s_race;          /* carrera actual (sube en cada imagen 1) */
static unsigned long long s_drawBase; /* sorteos al empezar la carrera */
static u32 s_lastCsTick = 0xFFFFFFFFu;
static u32 s_waitTotalMs, s_waitMaxMs, s_waits, s_csOk, s_csBad, s_firstBad;
static bool s_logged;

static bool nm_has(int slot, u32 tick) {
    return s_have[slot][tick % NM_RING] == tick + 1u;
}
static void nm_put(int slot, u32 tick, MdkrPadSample in) {
    s_in[slot][tick % NM_RING] = in;
    s_have[slot][tick % NM_RING] = tick + 1u;
}


/* Registros en la SD (tirones.txt, red_*.txt, arranque_cia.txt): solo en
 * builds de prueba (make LOGS=1). En la versión para distribuir no se escribe
 * nada en la SD. */
#ifndef P3DS_LOGS
#define P3DS_LOGS 0
#endif
extern int g_p3dsDebugMode;
static void nm_log(const char *fmt, ...) {
    char buf[256];
    va_list ap;
    FILE *f;
    /* red_anfitrion.txt / red_invitado.txt: en modo técnico, y desde el
     * 08/12 también en modo normal si el build es LOGS=1. */
    if (!g_p3dsDebugMode && !P3DS_LOGS) return;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (g_p3dsDebugMode) printf("%s\n", buf);
    if (!P3DS_LOGS) return;
    f = fopen(s_host ? "sdmc:/3ds/dkr/red_anfitrion.txt"
                     : "sdmc:/3ds/dkr/red_invitado.txt", s_logged ? "a" : "w");
    if (f) {
        fprintf(f, "%s\n", buf);
        fclose(f);
        s_logged = true;
    }
}

static void nm_send_desc(void) {
    NmDescPkt p;
    memset(&p, 0, sizeof(p));
    p.magic = NM_MAGIC;
    p.type = NM_T_DESC;
    p.pad[1] = (u8)(g_p3dsNetFew ? 1 : 0);   /* v0.90b: 4 corredores */
    memcpy(p.desc, s_descBytes, sizeof(p.desc));
    udsSendTo(UDS_BROADCAST_NETWORKNODEID, NM_CHANNEL, UDS_SENDFLAG_Default,
              &p, sizeof(p));
}

static void nm_send_ack(void) {
    u32 p[3] = { NM_MAGIC, NM_T_ACK, s_installedEpoch };
    udsSendTo(UDS_HOST_NETWORKNODEID, NM_CHANNEL, UDS_SENDFLAG_Default,
              p, sizeof(p));
}

static void nm_send_inputs(void) {
    NmInputPkt p;
    u32 n = s_localNewest + 1u < NM_REPEAT ? s_localNewest + 1u : NM_REPEAT;
    u32 t;
    memset(&p, 0, sizeof(p));
    p.magic = NM_MAGIC;
    p.type = NM_T_INPUT;
    p.slot = (u8)s_me;
    p.count = (u8)n;
    p.race = s_race;
    p.lastTick = s_localNewest;
    for (t = 0; t < n; t++) {
        u32 tk = s_localNewest - (n - 1u) + t;
        p.in[t] = s_in[s_me][tk % NM_RING];
    }
    p.csTick = s_lastCsTick;
    if (s_lastCsTick != 0xFFFFFFFFu) {
        p.cs = s_cs[s_lastCsTick % NM_RING];
        p.csDraws = s_csDraws[s_lastCsTick % NM_RING];
        p.csPos = s_csPos[s_lastCsTick % NM_RING];
    }
    udsSendTo(s_host ? UDS_BROADCAST_NETWORKNODEID : UDS_HOST_NETWORKNODEID,
              NM_CHANNEL, UDS_SENDFLAG_Default, &p, sizeof(p));
}

/* Lee todo lo recibido. *gotAck / *gotDesc pueden ser NULL. */
static void nm_pump(bool *gotAck, bool *gotDesc) {
    union { NmInputPkt in; NmDescPkt desc; NmLobbyPkt lob; NmIntentPkt it;
            u32 raw[400]; } u;
    size_t got;
    u16 src;
    u32 t;
    for (;;) {
        got = 0;
        if (R_FAILED(udsPullPacket(&s_ctx, &u, sizeof(u), &got, &src)) || got == 0)
            break;
        if (got < 8 || u.raw[0] != NM_MAGIC) continue;
        switch (((u8 *)&u)[4]) {
        case NM_T_ACK:
            if (gotAck) *gotAck = true;
            if (got >= 12 && u.raw[2] > s_peerAckEpoch) s_peerAckEpoch = u.raw[2];
            break;
        case NM_T_DESC:
            if (!s_host && got == sizeof(NmDescPkt)) {
                if (s_lobbyMode) {
                    /* Ficha de una carrera nueva (cada carrera sube la época). */
                    MdkrMatchLaunchDescriptorV1 d;
                    if (mdkr_match_launch_descriptor_decode(
                            u.desc.desc, sizeof(u.desc.desc), &d) &&
                        d.manifest.match_epoch > s_installedEpoch &&
                        !s_pendingDesc) {
                        s_rxDesc = d;
                        s_rxDescFew = u.desc.pad[1] ? 1 : 0;
                        s_pendingDesc = true;
                    }
                } else if (gotDesc && !*gotDesc &&
                    mdkr_match_launch_descriptor_decode(
                        u.desc.desc, sizeof(u.desc.desc), &s_desc)) {
                    *gotDesc = true;
                    g_p3dsNetFew = u.desc.pad[1] ? 1 : 0;
                }
                nm_send_ack(); /* también durante la carrera, por si se perdió */
            }
            break;
        case NM_T_LOBBY:
            if (!s_host && got == sizeof(NmLobbyPkt) &&
                mdkr_online_lobby_valid(&u.lob.lobby) &&
                (!s_haveLobby || u.lob.lobby.revision >= s_lobby.revision)) {
                s_lobby = u.lob.lobby;
                s_haveLobby = true;
            }
            break;
        case NM_T_INFO:
            if (s_host && got >= 8) s_peerOld = ((u8 *)&u)[5] ? 1 : 0;
            break;
        case NM_T_INTENT:
            if (s_host && got == sizeof(NmIntentPkt)) {
                s_peerIntent = u.it.intent;
                s_havePeerIntent = true;
                s_peerIntentNew = true;
            }
            break;
        case NM_T_INPUT:
            if (got != sizeof(NmInputPkt) || u.in.slot != (u8)s_peer ||
                u.in.count == 0 || u.in.count > NM_REPEAT ||
                u.in.race != s_race) break; /* de otra carrera: ignorar */
            for (t = 0; t < u.in.count; t++) {
                u32 tk = u.in.lastTick - (u.in.count - 1u) + t;
                if (!nm_has(s_peer, tk)) nm_put(s_peer, tk, u.in.in[t]);
            }
            if (u.in.csTick != 0xFFFFFFFFu &&
                s_csHave[u.in.csTick % NM_RING] == u.in.csTick + 1u) {
                {
                    u32 i = u.in.csTick % NM_RING;
                    bool bs = s_cs[i] != u.in.cs;
                    bool bd = s_csDraws[i] != u.in.csDraws;
                    bool bp = s_csPos[i] != u.in.csPos;
                    if (!bs && !bd && !bp) {
                        s_csOk++;
                    } else {
                        if (s_csBad == 0) s_firstBad = u.in.csTick;
                        s_csBad++;
                        if (bs) s_badSeed++;
                        if (bd) s_badDraws++;
                        if (bp) s_badPos++;
                        nm_log("DISTINTOS img %lu:%s%s%s  sorteos yo %lu otro %lu",
                               (unsigned long)u.in.csTick,
                               bs ? " semilla" : "", bd ? " sorteos" : "",
                               bp ? " POSICIONES" : "",
                               (unsigned long)s_csDraws[i],
                               (unsigned long)u.in.csDraws);
                    }
                }
                s_csHave[u.in.csTick % NM_RING] = 0;
            }
            break;
        default:
            break;
        }
    }
}

static s8 nm_clamp(int v) {
    if (v > 80) v = 80;
    if (v < -80) v = -80;
    return (s8)v;
}

/* ---- Fuente de botones para la carrera ---------------------------------- */

/* Deja el sistema de turnos como al principio (antes de cada carrera). */
static void nm_reset_turns(void) {
    unsigned t;
    memset(s_have, 0, sizeof(s_have));
    memset(s_setHave, 0, sizeof(s_setHave));
    memset(s_csHave, 0, sizeof(s_csHave));
    s_lastCsTick = 0xFFFFFFFFu;
    for (t = 0; t <= NM_DELAY; t++) {
        MdkrPadSample z;
        memset(&z, 0, sizeof(z));
        z.present = 1;
        nm_put(0, t, z);
        nm_put(1, t, z);
    }
    s_localNewest = NM_DELAY;
}

static bool nm_drain(void *context, uint32_t epoch, uint32_t tick,
                     const MdkrPadSample physical[MDKR_SESSION_MAX_PLAYERS],
                     unsigned count, MdkrInputSet *out) {
    MdkrPadSample local;
    u64 t0, lastSend;
    u32 waitedMs;
    int s;
    (void)context; (void)epoch; (void)count;

    /* 08/12: sonido en el hilo también en red (Old): antes de la lógica de
     * esta imagen, el sonido pedido hasta ahora tiene que estar hecho. */
    {
        extern void p3ds_audthr_wait_idle(void);
        p3ds_audthr_wait_idle();
    }

    /* Imagen 1 = empieza una carrera (la primera o una revancha). */
    if (tick == 1u) {
        s_race++;
        nm_reset_turns();
        /* Los sorteos se cuentan desde aquí: antes de la carrera cada consola
         * pudo pasar más o menos tiempo en los menús (y sortear más). */
        s_drawBase = gAuthoritativeRNGDraws;
        nm_log("== Carrera %u: empieza ==", (unsigned)s_race);
    }

    /* Mis botones de ahora valen para la imagen tick + NM_DELAY. */
    local = physical[0];
    local.stick_x = nm_clamp(local.stick_x);
    local.stick_y = nm_clamp(local.stick_y);
    local.present = 1;
    nm_put(s_me, tick + NM_DELAY, local);
    s_localNewest = tick + NM_DELAY;

    /* Semilla de números aleatorios al empezar esta imagen (para comparar). */
    if (tick % NM_CS_EVERY == 0) {
        u32 i = tick % NM_RING, h = 2166136261u;
        int n = 0, r;
        Object **racers = get_racer_objects(&n);
        for (r = 0; racers != NULL && r < n && r < 8; r++) {
            const u32 *pos = (const u32 *)((const u8 *)racers[r] + 0x0C);
            if (racers[r] == NULL) continue;
            h = (h ^ pos[0]) * 16777619u;
            h = (h ^ pos[1]) * 16777619u;
            h = (h ^ pos[2]) * 16777619u;
        }
        s_cs[i] = get_rng_seed();
        s_csDraws[i] = (u32)(gAuthoritativeRNGDraws - s_drawBase);
        s_csPos[i] = h;
        s_csHave[i] = tick + 1u;
        s_lastCsTick = tick;
    }

    nm_send_inputs();
    nm_pump(NULL, NULL);

    /* Esperar los botones del otro para esta imagen. */
    t0 = lastSend = svcGetSystemTick();
    while (!nm_has(s_peer, tick)) {
        u64 now = svcGetSystemTick();
        /* Al principio el otro puede tardar más en cargar la pista. */
        u64 limit = (tick <= NM_DELAY + 2u ? 60ull : 8ull) * SYSCLOCK_ARM11;
        if (now - t0 > limit || !aptMainLoop()) {
            nm_log("SIN SENAL del otro en la imagen %lu: fin de la carrera",
                   (unsigned long)tick);
            return false;
        }
        if (now - lastSend > SYSCLOCK_ARM11 / 60) {
            nm_send_inputs();
            if (s_host) nm_send_desc(); /* por si el invitado aún no la tiene */
            lastSend = now;
        }
        svcSleepThread(1000000LL); /* 1 ms */
        nm_pump(NULL, NULL);
    }
    waitedMs = (u32)((svcGetSystemTick() - t0) / (SYSCLOCK_ARM11 / 1000));
    if (waitedMs > 1) {
        s_waits++;
        s_waitTotalMs += waitedMs;
        if (waitedMs > s_waitMaxMs) s_waitMaxMs = waitedMs;
    }

    memset(out, 0, sizeof(*out));
    for (s = 0; s < 2; s++) {
        out->slots[s] = s_in[s][tick % NM_RING];
        out->slots[s].present = 1;
    }
    out->present_mask = 0x3;
    out->confirmed_mask = 0x3;
    s_set[tick % NM_RING] = *out;
    s_setHave[tick % NM_RING] = tick + 1u;

    if (tick % 300u == 0u) {
        nm_log("img %lu: esperas %lu (max %lu ms, total %lu ms) "
               "iguales %lu DISTINTOS %lu (semilla %lu sorteos %lu posic %lu)",
               (unsigned long)tick, (unsigned long)s_waits,
               (unsigned long)s_waitMaxMs, (unsigned long)s_waitTotalMs,
               (unsigned long)s_csOk, (unsigned long)s_csBad,
               (unsigned long)s_badSeed, (unsigned long)s_badDraws,
               (unsigned long)s_badPos);
    }
    return true;
}

static bool nm_for_tick(void *context, uint32_t epoch, uint32_t tick,
                        MdkrInputSet *out) {
    (void)context; (void)epoch;
    if (s_setHave[tick % NM_RING] != tick + 1u) return false;
    *out = s_set[tick % NM_RING];
    return true;
}

static bool nm_take_dirty(void *context, uint32_t epoch, uint32_t *tick) {
    (void)context; (void)epoch; (void)tick;
    return false; /* por turnos nunca hay que corregir nada */
}

static bool nm_ai_mask(void *context, uint32_t epoch, uint32_t tick,
                       uint8_t *mask) {
    (void)context; (void)epoch; (void)tick;
    *mask = 0;
    return true;
}

/* ---- Preparación ------------------------------------------------------- */

static void nm_build_desc(void) {
    MdkrMatchManifestV1 *m = &s_desc.manifest;
    int fieldHz = platform_source_field_hz();
    u64 seed = svcGetSystemTick();
    unsigned i;
    memset(&s_desc, 0, sizeof(s_desc));
    g_p3dsNetFew = (!g_p3dsIsNew3DS || s_peerOld) ? 1 : 0;
    s_desc.version = MDKR_MATCH_LAUNCH_DESCRIPTOR_VERSION;
    m->match_epoch = 1;
    m->protocol_version = 1;
    for (i = 0; i < sizeof(m->build_id); i++) m->build_id[i] = (u8)(0x30 + i);
    for (i = 0; i < sizeof(m->gameplay_digest); i++)
        m->gameplay_digest[i] = (u8)(0x80 + i);
    m->slot_owner[0] = 0x484F5354ull; /* 'HOST' */
    m->slot_owner[1] = 0x47554553ull; /* 'GUES' */
    m->rng_seed = seed ^ (seed << 17) ^ 0x9E3779B97F4A7C15ull;
    m->track_id = NM_TRACK;
    m->rom_revision = (fieldHz == 50) ? MDKR_ROM_EU_11 : MDKR_ROM_US_11;
    m->cadence_hz = (u8)(fieldHz / 2);
    m->slot_count = 2;
    m->rules = MDKR_MATCH_RULES_STANDARD_RACE;
    m->vehicle_mask = 0x7;
    m->input_delay = NM_DELAY;
    for (i = 0; i < MDKR_MATCH_SLOTS; i++) {
        s_desc.selections[i].selection_revision = 0;
        s_desc.selections[i].character_id = MDKR_MATCH_NO_CHARACTER;
        s_desc.selections[i].vehicle_id = MDKR_MATCH_NO_VEHICLE;
    }
    s_desc.selections[0].selection_revision = 1;
    s_desc.selections[0].character_id = 0;
    s_desc.selections[0].vehicle_id = 0;
    s_desc.selections[1].selection_revision = 1;
    s_desc.selections[1].character_id = 1;
    s_desc.selections[1].vehicle_id = 0;
}

static bool nm_connect(bool host) {
    Result r;
    if (host) {
        udsNetworkStruct net;
        udsGenerateDefaultNetworkStruct(&net, NM_COMM_ID, 0, 2);
        r = udsCreateNetwork(&net, NM_PASS, strlen(NM_PASS) + 1, &s_ctx,
                             NM_CHANNEL, UDS_DEFAULT_RECVBUFSIZE);
        if (R_FAILED(r)) {
            printf("\x1b[31mNo se pudo crear: %08lX\x1b[0m\n", (unsigned long)r);
            return false;
        }
        printf("Partida creada. Esperando al invitado...\n");
        return true;
    } else {
        static u8 scan[0x4000];
        int intento;
        for (intento = 1; intento <= 10 && aptMainLoop(); intento++) {
            udsNetworkScanInfo *nets = NULL;
            size_t total = 0;
            printf("Buscando partida (%d de 10)...\n", intento);
            memset(scan, 0, sizeof(scan));
            r = udsScanBeacons(scan, sizeof(scan), &nets, &total, NM_COMM_ID, 0,
                               NULL, false);
            if (R_SUCCEEDED(r) && total > 0 && nets != NULL) {
                r = udsConnectNetwork(&nets[0].network, NM_PASS, strlen(NM_PASS) + 1,
                                      &s_ctx, UDS_BROADCAST_NETWORKNODEID,
                                      UDSCONTYPE_Client, NM_CHANNEL,
                                      UDS_DEFAULT_RECVBUFSIZE);
                free(nets);
                if (R_FAILED(r)) {
                    printf("\x1b[31mNo se pudo unir: %08lX\x1b[0m\n", (unsigned long)r);
                    return false;
                }
                printf("Unido.\n");
                return true;
            }
            if (nets) free(nets);
            svcSleepThread(500000000LL);
        }
        printf("\x1b[31mNo se encontro ninguna partida.\x1b[0m\n");
        return false;
    }
}

/* Instala la partida ya acordada (s_desc): roster, turnos y fuente de
 * botones. Común al menú de arranque y al botón táctil del menú. */
static bool nm_install(void) {
    MdkrNetRoster roster;
    MdkrMatchInputSource src;
    u8 me;
    const bool host = s_host;
    me = (u8)s_me;
    /* Una partida por época: quitar la anterior antes de poner la nueva. */
    mdkr_match_input_runtime_clear();
    mdkr_net_roster_runtime_clear();
    if (!mdkr_net_roster_init(&roster, &s_desc.manifest) ||
        !mdkr_net_roster_configure_local(&roster, &me, 1) ||
        !mdkr_net_roster_set_viewports(&roster, &me, 1) ||
        !mdkr_net_roster_runtime_install_launch(&s_desc, &roster)) {
        printf("\x1b[31mNo se pudo instalar la partida (roster)\x1b[0m\n");
        return false;
    }

    s_race = 0;
    nm_reset_turns();

    /* Modo "residente" de Golden Balloon: al terminar, la pantalla de
     * resultados online y luego otra carrera en el mismo programa, en vez de
     * cerrar el juego (en PC lo haría la sala). */
    if (!s_lobbyMode) setenv("MDKR_TEST_ONLINE_RESIDENT", "99", 1);
    g_p3dsNetMatch = 1;

    memset(&src, 0, sizeof(src));
    src.version = MDKR_MATCH_INPUT_SOURCE_VERSION;
    src.match_epoch = s_desc.manifest.match_epoch;
    src.context = &s_ctxDummy;
    src.drain = nm_drain;
    src.inputs_for_tick = nm_for_tick;
    src.take_dirty = nm_take_dirty;
    src.ai_mask_for_tick = nm_ai_mask;
    if (!mdkr_match_input_runtime_install(&src)) {
        printf("\x1b[31mNo se pudo instalar la fuente de botones\x1b[0m\n");
        return false;
    }
    nm_log("Carrera en red lista: soy %s, pista %u, semilla %08lX%08lX",
           host ? "ANFITRION" : "INVITADO", (unsigned)s_desc.manifest.track_id,
           (unsigned long)(s_desc.manifest.rng_seed >> 32),
           (unsigned long)(u32)s_desc.manifest.rng_seed);
    return true;
}



/* ======================================================================== */
/*  Sala para los menús de Golden Balloon (personaje, pista, vehículo)       */
/* ======================================================================== */
/*
 * En PC la "sala" es un servicio por internet (capa C++). Aquí la consola
 * anfitriona hace de sala con el mismo código C de Golden Balloon
 * (lobby_core.c): aplica lo que elige cada jugador y reparte el estado.
 *   - Las pantallas online publican lo que elige el jugador local
 *     (party_link "intent"). El invitado se lo manda al anfitrión.
 *   - El anfitrión lo convierte en órdenes de sala (el mismo planificador que
 *     usa PC: mdkr_party_link_plan_dispatch) y manda la sala al invitado.
 *   - Cada consola publica la sala para sus pantallas (party_link snapshot).
 *   - Al pulsar empezar, la sala pasa a "cargando": el anfitrión arma la ficha
 *     de la carrera con lo elegido y se la manda al invitado (como antes).
 */
static u64 nl_my_ep(void) { return s_host ? NM_EP_HOST : NM_EP_GUEST; }

static void nl_compat_init(void) {
    int fieldHz = platform_source_field_hz();
    unsigned i;
    memset(&s_compat, 0, sizeof(s_compat));
    s_compat.protocol_version = MDKR_ONLINE_PROTOCOL_VERSION;
    for (i = 0; i < sizeof(s_compat.build_id); i++) s_compat.build_id[i] = (u8)(0x30 + i);
    for (i = 0; i < sizeof(s_compat.gameplay_digest); i++)
        s_compat.gameplay_digest[i] = (u8)(0x80 + i);
    s_compat.rom_revision = (fieldHz == 50) ? MDKR_ROM_EU_11 : MDKR_ROM_US_11;
    s_compat.cadence_hz = (u8)(fieldHz / 2);
}

static MdkrOnlineStep nl_cmd(u64 actor, MdkrOnlineCommandType type, u32 value,
                             u64 target) {
    MdkrOnlineCommand c;
    MdkrOnlineStep st;
    memset(&c, 0, sizeof(c));
    c.protocol_version = MDKR_ONLINE_PROTOCOL_VERSION;
    c.expected_revision = s_lobby.revision;
    c.command_id = ++s_cmdId;
    c.actor_endpoint_id = actor;
    c.type = type;
    c.value = value;
    c.target_endpoint_id = target;
    c.compatibility = s_compat;
    st = mdkr_online_lobby_dispatch(&s_lobby, &c);
    if (st.accepted) s_lobbyDirty = true;
    return st;
}

static int nl_seat_of(u64 ep) {
    unsigned i;
    for (i = 0; i < MDKR_ONLINE_MAX_SEATS; i++)
        if (s_lobby.seats[i].occupied && s_lobby.seats[i].endpoint_id == ep) return (int)i;
    return -1;
}

static void nl_local_view(u64 ep, MdkrPartyLinkLocalView *out) {
    MdkrPartyLinkSnapshot snap;
    unsigned i;
    memset(out, 0, sizeof(*out));
    out->character_id = MDKR_ONLINE_NO_CHARACTER;
    out->vehicle_id = MDKR_ONLINE_NO_VEHICLE;
    out->phase = (u8)s_lobby.phase;
    out->mode = s_lobby.mode;
    out->configured_track = s_lobby.configured_track;
    out->cup_id = s_lobby.cup_id;
    mdkr_party_link_snapshot_from_lobby(&snap, NULL, &s_lobby, ep);
    for (i = 0; i < MDKR_PARTY_LINK_SEATS; i++) {
        if (snap.seats[i].occupied && snap.seats[i].is_local) {
            out->have_seat = 1;
            out->is_host = snap.seats[i].is_host;
            out->character_id = snap.seats[i].character_id;
            out->vehicle_id = snap.seats[i].vehicle_id;
            out->ready = snap.seats[i].ready;
            break;
        }
    }
}

/* Vehículos permitidos en la pista que se va a correr (igual que PC). */
static unsigned nl_start_vehicle_mask(void) {
    unsigned mask = MDKR_ONLINE_PLAYER_VEHICLE_MASK;
    u16 track = s_lobby.mode == MDKR_ONLINE_MODE_TOURNAMENT
        ? (s_lobby.cup_id != MDKR_ONLINE_NO_CUP
               ? mdkr_online_cup_track_id(s_lobby.cup_id, s_lobby.race_index)
               : (u16)MDKR_ONLINE_NO_VOTE)
        : s_lobby.configured_track;
    const MdkrOnlineTrackInfo *t =
        track != MDKR_ONLINE_NO_VOTE ? mdkr_online_track_by_id(track) : NULL;
    if (t != NULL) mask = t->vehicle_mask;
    return mask;
}

/* Anfitrión: aplica lo que pide un jugador (0 = anfitrión, 1 = invitado). */
static void nl_apply_intent(int who, const MdkrPartyLinkLocalIntent *in) {
    const u64 actor = who ? NM_EP_GUEST : NM_EP_HOST;
    MdkrPartyLinkLocalView view;
    MdkrPartyLinkDispatchPlan plan;
    unsigned i;
    int seat = nl_seat_of(actor);
    nl_local_view(actor, &view);
    mdkr_party_link_plan_dispatch(&s_dsp[who], in, &view, &plan);
    for (i = 0; i < plan.count; i++) {
        const MdkrPartyLinkDispatchAction *a = &plan.actions[i];
        MdkrOnlineStep st;
        memset(&st, 0, sizeof(st));
        switch (a->kind) {
        case MDKR_PARTY_LINK_DISPATCH_CHOOSE_CHARACTER:
            st = nl_cmd(actor, MDKR_ONLINE_SET_CHARACTER, a->value, (u64)seat);
            break;
        case MDKR_PARTY_LINK_DISPATCH_CHOOSE_VEHICLE:
            st = nl_cmd(actor, MDKR_ONLINE_SET_VEHICLE, a->value, (u64)seat);
            break;
        case MDKR_PARTY_LINK_DISPATCH_CHANGE_SELECTION:
            st = nl_cmd(actor, MDKR_ONLINE_SET_READY, 0, 0);
            break;
        case MDKR_PARTY_LINK_DISPATCH_READY:
            st = nl_cmd(actor, MDKR_ONLINE_SET_READY, 1, 0);
            break;
        case MDKR_PARTY_LINK_DISPATCH_START_RACE:
            st = nl_cmd(actor, MDKR_ONLINE_BEGIN_LOADING, nl_start_vehicle_mask(), 0);
            break;
        case MDKR_PARTY_LINK_DISPATCH_SET_MODE:
            st = nl_cmd(actor, MDKR_ONLINE_SET_MODE, a->value, 0);
            break;
        case MDKR_PARTY_LINK_DISPATCH_SET_CONFIG_TRACK:
            st = nl_cmd(actor, MDKR_ONLINE_SET_CONFIG_TRACK, a->value, 0);
            break;
        case MDKR_PARTY_LINK_DISPATCH_SET_CUP:
            st = nl_cmd(actor, MDKR_ONLINE_SET_CUP, a->value, 0);
            break;
        case MDKR_PARTY_LINK_DISPATCH_REMATCH:
            st = nl_cmd(actor, MDKR_ONLINE_REMATCH, 0, 0);
            break;
        default:
            continue;
        }
        if (st.accepted) {
            mdkr_party_link_dispatch_mark_sent(&s_dsp[who], a);
        } else {
            /* Rechazada (p. ej. SET_MODE todavía en la fase de resultados,
             * antes de la revancha): dejar que se reintente en la próxima
             * revisión en vez de bloquearla ~30 s. */
            static unsigned rejLogs;
            if (rejLogs < 40) {
                rejLogs++;
                nm_log("sala: orden %u rechazada (error %u)", (unsigned)a->kind,
                       (unsigned)st.error);
            }
            mdkr_party_link_dispatch_note_refusal(&s_dsp[who], a->kind);
        }
    }
}

/* Anfitrión: la sala pasó a "cargando": armar la ficha de la carrera. */
static void nl_host_build_race(void) {
    MdkrMatchManifestV1 m;
    MdkrMatchLocalRosterV1 lr;
    MdkrMatchLaunchRefusal ref = MDKR_MATCH_LAUNCH_ADMITTED;
    u64 seed = svcGetSystemTick();
    unsigned i, n = 0;
    memset(&m, 0, sizeof(m));
    /* v0.90b: si alguna consola es una 3DS vieja, 4 corredores. */
    g_p3dsNetFew = (!g_p3dsIsNew3DS || s_peerOld) ? 1 : 0;
    m.match_epoch = s_lobby.match_epoch;
    m.protocol_version = 1;
    memcpy(m.build_id, s_compat.build_id, sizeof(m.build_id));
    memcpy(m.gameplay_digest, s_compat.gameplay_digest, sizeof(m.gameplay_digest));
    for (i = 0; i < MDKR_ONLINE_MAX_SEATS; i++)
        if (s_lobby.seats[i].occupied) m.slot_owner[n++] = s_lobby.seats[i].endpoint_id;
    m.rng_seed = seed ^ (seed << 17) ^ 0x9E3779B97F4A7C15ull;
    m.track_id = s_lobby.selected_track;
    m.rom_revision = s_compat.rom_revision;
    m.cadence_hz = s_compat.cadence_hz;
    m.slot_count = s_lobby.seat_count;
    m.rules = MDKR_MATCH_RULES_STANDARD_RACE;
    m.vehicle_mask = s_lobby.selected_vehicle_mask;
    m.input_delay = NM_DELAY;
    memset(&lr, 0, sizeof(lr));
    if (!mdkr_match_launch_descriptor_from_lobby(&s_lobby, &m, &lr, &s_desc, &ref) ||
        !mdkr_match_launch_descriptor_encode(&s_desc, s_descBytes, sizeof(s_descBytes))) {
        nm_log("sala: no se pudo armar la ficha (motivo %u)", (unsigned)ref);
        return;
    }
    if (nm_install()) {
        s_installedEpoch = s_desc.manifest.match_epoch;
        nm_log("sala: carrera %u lista (pista %u)", (unsigned)s_installedEpoch,
               (unsigned)s_desc.manifest.track_id);
    }
    /* Golden Balloon espera "cargado" de todos y "carrera empezada" antes de
     * poder publicar resultados. Por turnos no hace falta esperar más. */
    nl_cmd(NM_EP_HOST, MDKR_ONLINE_ACK_LOADED, 0, 0);
    nl_cmd(NM_EP_GUEST, MDKR_ONLINE_ACK_LOADED, 0, 0);
    nl_cmd(NM_EP_HOST, MDKR_ONLINE_BEGIN_RACE, 0, 0);
}

static void nl_send_lobby(void) {
    static NmLobbyPkt p;
    memset(&p, 0, sizeof(p));
    p.magic = NM_MAGIC;
    p.type = NM_T_LOBBY;
    p.lobby = s_lobby;
    udsSendTo(UDS_BROADCAST_NETWORKNODEID, NM_CHANNEL, UDS_SENDFLAG_Default,
              &p, sizeof(p));
}

static void nl_send_intent(void) {
    NmIntentPkt p;
    memset(&p, 0, sizeof(p));
    p.magic = NM_MAGIC;
    p.type = NM_T_INTENT;
    p.intent = s_myIntent;
    udsSendTo(UDS_HOST_NETWORKNODEID, NM_CHANNEL, UDS_SENDFLAG_Default,
              &p, sizeof(p));
}

static void nl_common_begin(void) {
    s_lobbyMode = 1;
    g_p3dsNetHost = s_host ? 1 : 0;
    if (P3DS_LOGS && g_p3dsDebugMode) {
        /* Modo técnico: los mensajes de las pantallas online de Golden Balloon
         * ("[online-session] ...", "[online-results] ...") van a un archivo,
         * para saber por qué se cierra o se queda esperando. */
        static char sErrBuf[16384];
        if (freopen(s_host ? "sdmc:/3ds/dkr/sesion_anfitrion.txt"
                           : "sdmc:/3ds/dkr/sesion_invitado.txt", "w", stderr)) {
            setvbuf(stderr, sErrBuf, _IOFBF, sizeof(sErrBuf)); /* se vuelca al cerrar */
        }
    }
    s_haveMyIntent = s_havePeerIntent = s_peerIntentNew = false;
    s_installedEpoch = s_peerAckEpoch = 0;
    s_pendingDesc = false;
    s_lobbyFrames = 0;
    mdkr_party_link_dispatch_state_reset(&s_dsp[0]);
    mdkr_party_link_dispatch_state_reset(&s_dsp[1]);
    mdkr_party_link_clear();
    (void)mdkr_party_link_install();
    mdkr_party_link_note_single_endpoint(true);
    /* Sin ficha instalada: la sesión online empieza "sin descriptor" y pasa
     * por las pantallas de elegir; la ficha llega al pulsar empezar. */
    mdkr_match_input_runtime_clear();
    mdkr_net_roster_runtime_clear();
    g_p3dsNetMatch = 1;
    if (s_haveLobby) {
        MdkrPartyLinkSnapshot snap;
        mdkr_party_link_snapshot_from_lobby(&snap, NULL, &s_lobby, nl_my_ep());
        mdkr_party_link_publish(&snap);
    }
}

/* Anfitrión: crear la sala con los dos jugadores. */
static bool nl_host_begin(void) {
    MdkrOnlineStep st;
    nl_compat_init();
    if (!mdkr_online_lobby_init(&s_lobby, 0x444B5233ull /* 'DKR3' */, NM_EP_HOST,
                                &s_compat, 1)) {
        return false;
    }
    s_cmdId = 0;
    st = nl_cmd(NM_EP_GUEST, MDKR_ONLINE_JOIN, 1, 0);
    if (!st.accepted) {
        nm_log("sala: el invitado no pudo entrar (error %u)", (unsigned)st.error);
        return false;
    }
    s_haveLobby = true;
    nl_common_begin();
    nl_send_lobby();
    nm_log("Sala creada (soy ANFITRION)");
    return true;
}

static void nl_guest_begin(void) {
    nl_compat_init();
    nl_common_begin();
    nm_log("Sala recibida (soy INVITADO)");
}

/* Cada imagen mientras hay sala. */
static void nl_frame(void) {
    MdkrPartyLinkLocalIntent in;
    MdkrPartyLinkSnapshot snap;
    s_lobbyFrames++;
    nm_pump(NULL, NULL);

    /* Lo que elige el jugador de esta consola. */
    if (mdkr_party_link_intent_poll(&in)) {
        s_myIntent = in;
        s_haveMyIntent = true;
        if (s_host) nl_apply_intent(0, &in);
        else nl_send_intent();
    } else if (!s_host && s_haveMyIntent && s_lobbyFrames % 10 == 0) {
        nl_send_intent(); /* repetir por si se perdió */
    }
    if (!s_host && s_lobbyFrames % 15 == 3) {
        /* v0.90b: decirle al anfitrión si esta consola es una 3DS vieja. */
        u8 info[8] = { 0 };
        const u32 mg = NM_MAGIC;
        memcpy(info, &mg, 4);
        info[4] = NM_T_INFO;
        info[5] = (u8)(g_p3dsIsNew3DS ? 0 : 1);
        udsSendTo(UDS_HOST_NETWORKNODEID, NM_CHANNEL, UDS_SENDFLAG_Default,
                  info, sizeof(info));
    }

    if (s_host) {
        const MdkrOnlinePhase before = s_lobby.phase;
        if (s_havePeerIntent && (s_peerIntentNew || s_lobbyFrames % 10 == 0)) {
            s_peerIntentNew = false;
            nl_apply_intent(1, &s_peerIntent);
        }
        /* Re-evaluar la propia intención cada poco (convergencia). */
        if (s_haveMyIntent && s_lobbyFrames % 10 == 5) nl_apply_intent(0, &s_myIntent);
        /* La sala pasó a "cargando" (por el START del anfitrión o tras
         * aplicar algo del invitado): armar la ficha una vez por época. */
        (void)before;
        if (s_lobby.phase == MDKR_ONLINE_LOADING &&
            s_installedEpoch != s_lobby.match_epoch) {
            s_installedEpoch = s_lobby.match_epoch; /* no repetir aunque falle */
            nl_host_build_race();
        }
        /* Resultados de la carrera (los publica el juego al terminar). */
        if (s_lobby.phase == MDKR_ONLINE_RACING) {
            u8 pl[MDKR_ONLINE_RACE_RESULT_SLOTS];
            if (mdkr_online_race_results_poll(pl)) {
                u32 v = 0;
                unsigned i, slot = 0;
                for (i = 0; i < MDKR_ONLINE_MAX_SEATS; i++) {
                    u32 val = MDKR_ONLINE_NO_PLACEMENT;
                    if (s_lobby.seats[i].occupied) val = pl[slot++];
                    v |= (val & 0xFFu) << (i * 8u);
                }
                {
                    MdkrOnlineStep st = nl_cmd(NM_EP_HOST, MDKR_ONLINE_PUBLISH_RESULTS, v, 0);
                    nm_log("sala: resultados %08lX %s", (unsigned long)v,
                           st.accepted ? "publicados" : "rechazados");
                }
            }
        }
        /* Ficha de la carrera al invitado hasta que la confirme. */
        if (s_installedEpoch > 0 && s_peerAckEpoch < s_installedEpoch &&
            s_lobbyFrames % 6 == 0) {
            nm_send_desc();
        }
        if (s_lobbyDirty || s_lobbyFrames % 8 == 0) {
            s_lobbyDirty = false;
            nl_send_lobby();
        }
    } else if (s_pendingDesc) {
        s_desc = s_rxDesc;
        g_p3dsNetFew = s_rxDescFew;
        s_pendingDesc = false;
        if (mdkr_match_launch_descriptor_encode(&s_desc, s_descBytes, sizeof(s_descBytes)) &&
            nm_install()) {
            s_installedEpoch = s_desc.manifest.match_epoch;
            nm_log("sala: carrera %u lista (pista %u)", (unsigned)s_installedEpoch,
                   (unsigned)s_desc.manifest.track_id);
        }
        nm_send_ack();
    }

    if (s_haveLobby) {
        mdkr_party_link_snapshot_from_lobby(&snap, NULL, &s_lobby, nl_my_ep());
        mdkr_party_link_publish(&snap);
    }
}

/* ======================================================================== */
/*  Botón táctil "MULTIJUGADOR INALAMBRICO" (menú de selección de juego)     */
/* ======================================================================== */

enum { NU_IDLE, NU_CHOOSE, NU_HOST_WAIT, NU_HOST_SEND, NU_JOIN_SCAN,
       NU_JOIN_WAIT, NU_ERROR, NU_READY };
static int s_nu = NU_IDLE;
static bool s_udsUp, s_netUp;
static u32 s_nuFrames;     /* imágenes en el estado actual */
static int s_startPending;
static char s_nuErr[36];

static void nu_state(int st) {
    s_nu = st;
    s_nuFrames = 0;
}

static void nu_error(const char *msg) {
    snprintf(s_nuErr, sizeof(s_nuErr), "%s", msg);
    nu_state(NU_ERROR);
}

static void nu_teardown(void) {
    if (s_netUp) {
        if (s_host) udsDestroyNetwork();
        else udsDisconnectNetwork();
        udsUnbind(&s_ctx);
        s_netUp = false;
    }
    if (s_udsUp) {
        udsExit();
        s_udsUp = false;
    }
}

/* Una búsqueda (bloquea un momento). 1 = unido, 0 = nada, -1 = error. */
static int nm_scan_once(void) {
    static u8 scan[0x4000];
    udsNetworkScanInfo *nets = NULL;
    size_t total = 0;
    Result r;
    memset(scan, 0, sizeof(scan));
    r = udsScanBeacons(scan, sizeof(scan), &nets, &total, NM_COMM_ID, 0, NULL, false);
    if (R_FAILED(r)) {
        if (nets) free(nets);
        return 0; /* se reintenta */
    }
    if (total == 0 || nets == NULL) {
        if (nets) free(nets);
        return 0;
    }
    r = udsConnectNetwork(&nets[0].network, NM_PASS, strlen(NM_PASS) + 1, &s_ctx,
                          UDS_BROADCAST_NETWORKNODEID, UDSCONTYPE_Client,
                          NM_CHANNEL, UDS_DEFAULT_RECVBUFSIZE);
    free(nets);
    return R_FAILED(r) ? -1 : 1;
}

static void nu_begin_role(bool host) {
    s_host = host;
    s_me = host ? 0 : 1;
    s_peer = host ? 1 : 0;
    memset(s_have, 0, sizeof(s_have));
    memset(s_setHave, 0, sizeof(s_setHave));
    memset(s_csHave, 0, sizeof(s_csHave));
    s_haveLobby = false;
    s_lobbyMode = 0;
}

static void nu_tick(void) {
    s_nuFrames++;
    switch (s_nu) {
    case NU_HOST_WAIT: {
        udsConnectionStatus st;
        if (R_SUCCEEDED(udsGetConnectionStatus(&st)) && st.total_nodes >= 2) {
            /* Ya está el invitado: crear la sala y pasar a los menús. */
            if (nl_host_begin()) { nu_state(NU_READY); s_startPending = 1; }
            else nu_error("NO SE PUDO CREAR LA SALA");
        }
        break;
    }
    case NU_HOST_SEND: {
        bool ack = false;
        if (s_nuFrames % 6 == 1) nm_send_desc();
        nm_pump(&ack, NULL);
        if (ack) {
            if (nm_install()) { nu_state(NU_READY); s_startPending = 1; }
            else nu_error("NO SE PUDO PREPARAR");
        } else if (s_nuFrames > 60 * 60) {
            nu_error("EL OTRO NO RESPONDE");
        }
        break;
    }
    case NU_JOIN_SCAN:
        if (s_nuFrames % 30 == 1) {
            int r = nm_scan_once();
            if (r > 0) { s_netUp = true; nu_state(NU_JOIN_WAIT); }
            else if (r < 0) nu_error("NO SE PUDO UNIR");
        }
        break;
    case NU_JOIN_WAIT:
        /* Esperar la sala del anfitrión y pasar a los menús. */
        nm_pump(NULL, NULL);
        if (s_haveLobby) {
            nl_guest_begin();
            nu_state(NU_READY);
            s_startPending = 1;
        } else if (s_nuFrames > 60 * 30) {
            nu_error("EL OTRO NO ENVIA LA SALA");
        }
        break;
    default:
        break;
    }
}

static void nu_button(int i, int x, int y, int w, int h, const char *t) {
    P3dsUiButton *b = &g_p3dsNetUi.btn[i];
    b->x = (short)x; b->y = (short)y; b->w = (short)w; b->h = (short)h;
    snprintf(b->text, sizeof(b->text), "%s", t);
}

static void nu_lines(const char *a, const char *b, const char *c) {
    const char *l[3] = { a, b, c };
    int i;
    g_p3dsNetUi.nline = 0;
    for (i = 0; i < 3; i++) {
        if (l[i] == NULL) continue;
        snprintf(g_p3dsNetUi.line[g_p3dsNetUi.nline++], 36, "%s", l[i]);
    }
}

/* Rellena lo que hay que dibujar según el estado. */
static void nu_layout(bool menuHere) {
    P3dsNetUi *u = &g_p3dsNetUi;
    u->nbtn = 0;
    u->nline = 0;
    u->modal = (s_nu != NU_IDLE);
    u->visible = u->modal || menuHere;
    if (!u->visible) return;
    switch (s_nu) {
    case NU_IDLE:
        nu_button(0, 10, 182, 300, 46, "MULTIJUGADOR INALAMBRICO");
        u->nbtn = 1;
        break;
    case NU_CHOOSE:
        nu_lines("MULTIJUGADOR INALAMBRICO", NULL, NULL);
        nu_button(0, 40, 62, 240, 44, "CREAR PARTIDA");
        nu_button(1, 40, 120, 240, 44, "UNIRSE");
        nu_button(2, 40, 178, 240, 44, "VOLVER");
        u->nbtn = 3;
        break;
    case NU_HOST_WAIT:
        nu_lines("PARTIDA CREADA", "ESPERANDO AL OTRO", "JUGADOR...");
        nu_button(0, 40, 178, 240, 44, "VOLVER");
        u->nbtn = 1;
        break;
    case NU_JOIN_SCAN:
        nu_lines("BUSCANDO PARTIDA...", NULL, NULL);
        nu_button(0, 40, 178, 240, 44, "VOLVER");
        u->nbtn = 1;
        break;
    case NU_HOST_SEND:
    case NU_JOIN_WAIT:
        nu_lines("CONECTANDO...", NULL, NULL);
        nu_button(0, 40, 178, 240, 44, "VOLVER");
        u->nbtn = 1;
        break;
    case NU_ERROR:
        nu_lines("ERROR:", s_nuErr, NULL);
        nu_button(0, 40, 178, 240, 44, "VOLVER");
        u->nbtn = 1;
        break;
    case NU_READY:
        nu_lines("CONECTADOS!", "EMPEZANDO CARRERA...", NULL);
        break;
    }
}

static int nu_hit(int tx, int ty) {
    int i;
    for (i = 0; i < g_p3dsNetUi.nbtn; i++) {
        const P3dsUiButton *b = &g_p3dsNetUi.btn[i];
        if (tx >= b->x && tx < b->x + b->w && ty >= b->y && ty < b->y + b->h)
            return i;
    }
    return -1;
}

int p3ds_netui_input(int touchDown, int tx, int ty) {
    bool menuHere;
    int consumed = 0;
    if (s_lobbyMode && s_nu == NU_IDLE) nl_frame(); /* sala de los menús online */
    menuHere = g_p3dsNetMenuHere > 0;
    if (g_p3dsNetMenuHere > 0) g_p3dsNetMenuHere--;
    if (s_nu == NU_IDLE && !menuHere) {
        g_p3dsNetUi.visible = 0;
        g_p3dsNetUi.modal = 0;
        return 0;
    }
    nu_tick();
    nu_layout(menuHere);
    if (touchDown && g_p3dsNetUi.visible) {
        int hit = nu_hit(tx, ty);
        consumed = (hit >= 0) || g_p3dsNetUi.modal;
        switch (s_nu) {
        case NU_IDLE:
            if (hit == 0) {
                if (!s_udsUp) {
                    if (R_FAILED(udsInit(0x3000, NULL))) {
                        nu_error("INALAMBRICO APAGADO?");
                        break;
                    }
                    s_udsUp = true;
                }
                nu_state(NU_CHOOSE);
            }
            break;
        case NU_CHOOSE:
            if (hit == 0) {
                nu_begin_role(true);
                if (nm_connect(true)) { s_netUp = true; nu_state(NU_HOST_WAIT); }
                else nu_error("NO SE PUDO CREAR");
            } else if (hit == 1) {
                nu_begin_role(false);
                nu_state(NU_JOIN_SCAN);
            } else if (hit == 2) {
                nu_teardown();
                nu_state(NU_IDLE);
            }
            break;
        case NU_HOST_WAIT:
        case NU_HOST_SEND:
        case NU_JOIN_SCAN:
        case NU_JOIN_WAIT:
        case NU_ERROR:
            if (hit == 0) {
                nu_teardown();
                nu_state(NU_IDLE);
            }
            break;
        default:
            break;
        }
        nu_layout(menuHere);
    }
    return consumed;
}

int p3ds_net_take_start(void) {
    if (!s_startPending) return 0;
    s_startPending = 0;
    nu_state(NU_IDLE);
    g_p3dsNetUi.visible = 0;
    g_p3dsNetUi.modal = 0;
    return 1;
}

/* Devuelve true si la carrera quedó lista (el juego debe arrancar). */
bool p3ds_net_match_setup(bool host) {
    u64 t0;

    s_host = host;
    s_me = host ? 0 : 1;
    s_peer = host ? 1 : 0;
    memset(s_have, 0, sizeof(s_have));
    memset(s_setHave, 0, sizeof(s_setHave));
    memset(s_csHave, 0, sizeof(s_csHave));

    if (!nm_connect(host)) return false;

    if (host) {
        bool ack = false;
        nm_build_desc();
        if (!mdkr_match_launch_descriptor_encode(&s_desc, s_descBytes,
                                                 sizeof(s_descBytes))) {
            printf("\x1b[31mFicha de partida no valida\x1b[0m\n");
            return false;
        }
        printf("Enviando la ficha de la partida...\n");
        t0 = svcGetSystemTick();
        while (!ack && aptMainLoop()) {
            nm_send_desc();
            svcSleepThread(100000000LL);
            nm_pump(&ack, NULL);
            hidScanInput();
            if (hidKeysDown() & KEY_START) return false;
            if (svcGetSystemTick() - t0 > 120ull * SYSCLOCK_ARM11) {
                printf("\x1b[31mEl invitado no responde\x1b[0m\n");
                return false;
            }
        }
    } else {
        bool desc = false;
        printf("Esperando la ficha de la partida...\n");
        t0 = svcGetSystemTick();
        while (!desc && aptMainLoop()) {
            svcSleepThread(50000000LL);
            nm_pump(NULL, &desc);
            hidScanInput();
            if (hidKeysDown() & KEY_START) return false;
            if (svcGetSystemTick() - t0 > 60ull * SYSCLOCK_ARM11) {
                printf("\x1b[31mEl anfitrion no envia la ficha\x1b[0m\n");
                return false;
            }
        }
        if (!mdkr_match_launch_descriptor_encode(&s_desc, s_descBytes,
                                                 sizeof(s_descBytes))) {
            printf("\x1b[31mFicha recibida no valida\x1b[0m\n");
            return false;
        }
    }

    return nm_install();
}

#else  /* sin ONLINE=1 */

int p3ds_netui_input(int touchDown, int tx, int ty) {
    (void)touchDown; (void)tx; (void)ty;
    g_p3dsNetUi.visible = 0;
    g_p3dsNetUi.modal = 0;
    return 0;
}

int p3ds_net_take_start(void) {
    return 0;
}

bool p3ds_net_match_setup(bool host) {
    (void)host;
    printf("\x1b[31mEste .3dsx no tiene el modo online.\n"
           "Compila con: ONLINE=1 ~/compilar_dkr3ds.sh\x1b[0m\n");
    return false;
}

#endif
