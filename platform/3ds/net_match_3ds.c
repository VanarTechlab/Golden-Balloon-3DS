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
#include <stddef.h>

#include "netui_3ds.h"
/* Ventana RIVALS (rivals_3ds.c). */
extern void p3ds_sp_layout(P3dsNetUi *u, int *codes);
extern int p3ds_sp_tap(int code);
extern void p3ds_sp_record_result(int won);
extern void p3ds_rivals_open(void);   /* 20/12 RIVALS */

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
/* 16/12 paso 3b: hasta 4 consolas. Cada consola es un "punto" de la sala
 * según su número en la red inalámbrica: 1 = anfitrión (NM_EP_HOST), 2 =
 * NM_EP_GUEST (como antes), 3 y 4 = NM_EP_GUEST + 1 / + 2. */
#define NM_MAXP      4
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
static MdkrPartyLinkDispatchState s_dsp[NM_MAXP];          /* por consola (número de red - 1) */
static MdkrPartyLinkLocalIntent s_peerIntent[NM_MAXP], s_myIntent;
static bool s_havePeerIntent[NM_MAXP], s_haveMyIntent, s_peerIntentNew[NM_MAXP];
static u32 s_installedEpoch, s_peerAckEpoch, s_lobbyFrames;
static u32 s_ackEpoch[NM_MAXP];   /* anfitrión: última ficha confirmada por cada consola */
static u8 s_guestMask;            /* anfitrión: consolas (bit = número - 1) que entraron en la sala */
static bool s_pendingDesc;
static MdkrMatchLaunchDescriptorV1 s_rxDesc;
static bool s_host;
static int s_me, s_peer;
static u16 s_myNode = 1;          /* número de esta consola en la red (1 = anfitrión) */
static int s_nSlots = 2;          /* jugadores de la carrera (de la ficha) */
static MdkrMatchLaunchDescriptorV1 s_desc;
static u8 s_descBytes[MDKR_MATCH_LAUNCH_DESCRIPTOR_BYTES];
static int s_ctxDummy;

static MdkrPadSample s_in[NM_MAXP][NM_RING];
static u32 s_have[NM_MAXP][NM_RING];       /* imagen + 1 */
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

static u64 nm_ep_of_node(u16 node) {
    return node <= 1 ? NM_EP_HOST : NM_EP_GUEST + (u64)(node - 2u);
}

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

/* ======================================================================== */
/*  15/12 paso 2 online: transporte por internet (UDP) con código          */
/* ======================================================================== */
#define NM_T_HELLO   7             /* invitado -> anfitrión: quiero entrar */
#define NM_T_WELCOME 8             /* anfitrión -> invitado: entra / prueba */
extern int p3ds_inet_open(void);
extern void p3ds_inet_close(void);
extern int p3ds_inet_wifi_state(void);
extern int p3ds_inet_send(u32 ipNet, u16 port, const void *d, size_t n);
extern int p3ds_inet_broadcast(const void *d, size_t n);
extern int p3ds_inet_recv(void *buf, size_t cap, u32 *ipNet, u16 *port);
extern int p3ds_inet_stun(u32 *ipNet, u16 *port, int *nat);
extern u32 p3ds_inet_ac_status(void);
extern int p3ds_inet_try_anyway(void);
extern const char *p3ds_inet_stun_diag(void);
extern u32 p3ds_inet_local_ip(void);
extern void p3ds_inet_code_make(u32 ipNet, u16 port, char out[17]);
extern int p3ds_inet_code_parse(const char *d16, u32 *ipNet, u16 *port);
extern void p3ds_inet_code_pretty(const char *d, char out[24]);
extern void p3ds_inet_my_name(char *out, size_t n);

typedef struct {
    u32 magic;
    u8 type, ver, pad[2];
    u32 session;      /* sale del código del anfitrión */
    char name[14];
    u8 pad2[2];
    u32 nonce;        /* 16/12: identifica la consola (por si llega por dos caminos) */
} NmHelloPkt;          /* pad[0] en WELCOME: número de red del invitado (2..4) */

static int s_inet;                 /* 1 = la partida va por internet */
/* 16/12: hasta 3 invitados por internet. En el anfitrión el puesto k es el
 * número de red k + 2; en el invitado solo se usa el puesto 0 (el anfitrión). */
#define NI_MAXG (NM_MAXP - 1)
static bool s_niOn[NI_MAXG];
static u32 s_niIp[NI_MAXG];        /* orden de red */
static u16 s_niPort[NI_MAXG];
static u32 s_niNonceOf[NI_MAXG];
static u64 s_niRxMs[NI_MAXG];
static char s_niName[NI_MAXG][14];
static bool s_niAccepting;         /* anfitrión: aún pueden entrar invitados */
static u32 s_niTgtIp[NI_MAXG];     /* anfitrión: códigos de amigos que escribió */
static u16 s_niTgtPort[NI_MAXG];
static int s_niTgtN;
static u32 s_niNonce;              /* identificador de esta consola */
static int ni_count(void) {
    int k, n = 0;
    for (k = 0; k < NI_MAXG; k++) if (s_niOn[k]) n++;
    return n;
}
static int ni_find(u32 ip, u16 port) {
    int k;
    for (k = 0; k < NI_MAXG; k++) if (s_niOn[k] && s_niIp[k] == ip && s_niPort[k] == port) return k;
    return -1;
}
static void ni_reset(void) {
    memset(s_niOn, 0, sizeof(s_niOn));
    s_niTgtN = 0;
    s_niAccepting = false;
}
#define s_niPeerKnown (ni_count() > 0)
#define s_niPeerIp (s_niIp[0])
#define s_niPeerPort (s_niPort[0])
#define s_niPeerName (s_niName[0])
static u32 s_niSession;
static u64 s_niLastRxMs;
/* 15/12: reloj propio en milisegundos. NO usar osGetTime(): el juego (N64)
 * tiene su propia osGetTime en stubs_dkr.c que da otra escala y salta cuando
 * el juego llama osSetTime. Eso disparaba los "30 s sin noticias" al instante. */
static u64 ni_ms(void) { return svcGetSystemTick() / (SYSCLOCK_ARM11 / 1000); }
static char s_niMyCode[17], s_niMyName[14];
static u32 s_niTargetIp;           /* anfitrión: dirección del amigo (si la escribió) */
static u16 s_niTargetPort;         /* invitado: dirección pública del anfitrión */
static bool s_niHaveTarget;
static int s_niNat;                /* 0 sin comprobar, 1 bueno, 2 estricto */
static u32 s_niTx, s_niRx;         /* saludos enviados / recibidos */

/* Registro del modo online (siempre, también sin LOGS): sdmc:/3ds/dkr/online.txt */
static void ni_log(const char *fmt, ...) {
    FILE *f;
    va_list ap;
    if (!P3DS_LOGS) return;   /* 20/12: online.txt solo en builds LOGS=1 */
    f = fopen("sdmc:/3ds/dkr/online.txt", "a");
    if (!f) return;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static u32 ni_session_of(const char *code16) {
    u32 h = 2166136261u;
    int i;
    for (i = 0; i < 16 && code16[i]; i++) { h ^= (u8)code16[i]; h *= 16777619u; }
    return h ? h : 1;
}

static void ni_send_hello_n(u8 type, u32 ip, u16 port, bool lan, u8 node) {
    NmHelloPkt p;
    memset(&p, 0, sizeof(p));
    p.magic = NM_MAGIC;
    p.type = type;
    p.ver = 2;
    p.pad[0] = node;
    p.nonce = s_niNonce;
    p.session = s_niSession;
    snprintf(p.name, sizeof(p.name), "%s", s_niMyName);
    if (ip) p3ds_inet_send(ip, port, &p, sizeof(p));
    if (lan) p3ds_inet_broadcast(&p, sizeof(p));
    s_niTx++;
}
static void ni_send_hello(u8 type, u32 ip, u16 port, bool lan) { ni_send_hello_n(type, ip, port, lan, 0); }
/* Anfitrión: saludo a todos los invitados (cada uno con su número de red). */
static void ni_welcome_all(void) {
    int k;
    for (k = 0; k < NI_MAXG; k++)
        if (s_niOn[k]) ni_send_hello_n(NM_T_WELCOME, s_niIp[k], s_niPort[k], false, (u8)(k + 2));
}

/* Saludos: quién es el otro y por dónde llega. */
static void nu_clean_name(const char *in, char *out, size_t n);
/* 16/12: nombre recibido -> solo lo que la letra de la ventana sabe dibujar
 * (mayúsculas, cifras y unos signos; antes salían solo algunas letras). */
static void ni_store_name(char dst[14], const char *src) {
    char raw[15];
    memcpy(raw, src, 14);
    raw[14] = 0;
    nu_clean_name(raw, dst, 14);
}

static void ni_handshake(const void *buf, int n, u32 ip, u16 port) {
    const NmHelloPkt *h = (const NmHelloPkt *)buf;
    if (n != (int)sizeof(NmHelloPkt) || h->session != s_niSession) {
        ni_log("saludo ignorado de %08lX:%u (tamano %d, sesion distinta)", (unsigned long)ip, (unsigned)port, n);
        return;
    }
    s_niRx++;
    if (s_niRx <= 5 || s_niRx % 25 == 0)
        ni_log("saludo %lu tipo %u de %08lX:%u (enviados %lu)", (unsigned long)s_niRx, (unsigned)h->type,
               (unsigned long)ip, (unsigned)port, (unsigned long)s_niTx);
    if (s_host && h->type == NM_T_HELLO) {
        int k = ni_find(ip, port);
        if (k < 0) {
            int f;
            for (f = 0; f < NI_MAXG; f++)   /* la misma consola por otro camino: ignorar */
                if (s_niOn[f] && h->nonce != 0 && s_niNonceOf[f] == h->nonce) return;
            if (!s_niAccepting) return;     /* la partida ya empezó */
            for (k = 0; k < NI_MAXG && s_niOn[k]; k++) {}
            if (k >= NI_MAXG) return;       /* sala llena */
            s_niOn[k] = true;
            s_niIp[k] = ip;
            s_niPort[k] = port;
            s_niNonceOf[k] = h->nonce;
            ni_store_name(s_niName[k], h->name);
            nm_log("internet: entra %s desde %08lX:%u", s_niName[k], (unsigned long)ip, (unsigned)port);
            ni_log("anfitrion: ENTRA %s desde %08lX:%u (numero %d, %d invitados)", s_niName[k],
                   (unsigned long)ip, (unsigned)port, k + 2, ni_count());
        }
        s_niRxMs[k] = s_niLastRxMs = ni_ms();
        ni_send_hello_n(NM_T_WELCOME, ip, port, false, (u8)(k + 2));
    } else if (!s_host && h->type == NM_T_WELCOME) {
        if (!s_niOn[0]) {
            s_niOn[0] = true;
            s_niIp[0] = ip;
            s_niPort[0] = port;
            ni_store_name(s_niName[0], h->name);
            nm_log("internet: anfitrión %s en %08lX:%u", s_niName[0], (unsigned long)ip, (unsigned)port);
            ni_log("invitado: CONECTADO con %s en %08lX:%u", s_niName[0], (unsigned long)ip, (unsigned)port);
        }
        if (ip == s_niIp[0] && port == s_niPort[0]) {
            s_niRxMs[0] = s_niLastRxMs = ni_ms();
            if (h->pad[0] >= 2 && h->pad[0] <= NM_MAXP && s_myNode != h->pad[0]) {
                s_myNode = h->pad[0];
                ni_log("invitado: soy el numero %u", (unsigned)s_myNode);
            }
        }
    }
}

/* Enviar: por inalámbrico local o, en internet, a la otra consola. */
static void nt_send(u16 dst, const void *d, size_t n) {
    if (!s_inet) {
        udsSendTo(dst, NM_CHANNEL, UDS_SENDFLAG_Default, d, n);
        return;
    }
    if (s_host) {   /* 16/12: a todos o a un invitado concreto (número de red 2..4) */
        int k;
        for (k = 0; k < NI_MAXG; k++)
            if (s_niOn[k] && (dst == UDS_BROADCAST_NETWORKNODEID || dst == (u16)(k + 2)))
                p3ds_inet_send(s_niIp[k], s_niPort[k], d, n);
    } else if (s_niOn[0]) {   /* el invitado solo habla con el anfitrión */
        p3ds_inet_send(s_niIp[0], s_niPort[0], d, n);
    }
}

/* Recibir un paquete del juego (los saludos se atienden aquí mismo). */
static Result nt_pull(void *buf, size_t cap, size_t *got, u16 *src) {
    if (!s_inet) return udsPullPacket(&s_ctx, buf, cap, got, src);
    for (;;) {
        u32 ip = 0;
        u16 port = 0;
        int n = p3ds_inet_recv(buf, cap, &ip, &port);
        if (n <= 0) { *got = 0; return 0; }
        if (n < 8 || ((u32 *)buf)[0] != NM_MAGIC) continue;
        if (((u8 *)buf)[4] == NM_T_HELLO || ((u8 *)buf)[4] == NM_T_WELCOME) {
            ni_handshake(buf, n, ip, port);
            continue;
        }
        {
            const int k = ni_find(ip, port);
            if (k < 0) continue;
            s_niRxMs[k] = s_niLastRxMs = ni_ms();
            *got = (size_t)n;
            *src = s_host ? (u16)(k + 2) : 1;
            return 0;
        }
    }
}

/* Solo saludos (antes de que haya sala): vacía lo recibido. */
static void ni_pump_handshake(void) {
    u32 raw[64];
    size_t got;
    u16 src;
    do { got = 0; (void)nt_pull(raw, sizeof(raw), &got, &src); } while (got > 0);
}

static void nm_send_desc(void) {
    NmDescPkt p;
    memset(&p, 0, sizeof(p));
    p.magic = NM_MAGIC;
    p.type = NM_T_DESC;
    p.pad[1] = (u8)(g_p3dsNetFew ? 1 : 0);   /* v0.90b: 4 corredores */
    memcpy(p.desc, s_descBytes, sizeof(p.desc));
    nt_send(UDS_BROADCAST_NETWORKNODEID, &p, sizeof(p));
}

static void nm_send_ack(void) {
    u32 p[3] = { NM_MAGIC, NM_T_ACK, s_installedEpoch };
    nt_send(UDS_HOST_NETWORKNODEID, p, sizeof(p));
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
    /* 16/12: a todas las consolas (con más de 2, los invitados también se
     * necesitan entre ellos; el anfitrión además los reenvía). */
    nt_send(UDS_BROADCAST_NETWORKNODEID, &p, sizeof(p));
}

/* ======================================================================== */
/*  20/12 RIVALS: intercambio de tarjetas en la sala (antes de cada carrera  */
/*  y en resultados; nunca durante la carrera, para no tocar el lockstep).   */
/*  Cada consola manda su tarjeta (~18 KB como mucho) en trozos de 1 KB, un  */
/*  trozo cada 2 imágenes, a todos. Quien la completa (y la suma coincide)   */
/*  la guarda en la SD y contesta CARDOK; el que envía para cuando todas las */
/*  demás consolas de la sala la confirmaron (o tras 40 vueltas). Con más de */
/*  un invitado, el anfitrión reenvía lo de cada invitado a los demás (por   */
/*  internet los invitados solo hablan con el anfitrión).                    */
/* ======================================================================== */
#define NM_T_CARD    9
#define NM_T_CARDOK  10
#define NC_CHUNK     1024
#define NC_BODY_MAX  18432          /* >= SP_BODY_MAX (17432) */
#define NC_MAXN      (NC_BODY_MAX / NC_CHUNK)
#define NC_RX        (NM_MAXP - 1)
extern u64 p3ds_rival_my_id(void);
extern u32 p3ds_rival_card_build(u8 *out, u32 cap);
extern void p3ds_rival_card_refresh(u8 *b, u32 len);
extern int p3ds_rival_card_store(u64 owner, const u8 *b, u32 len);

typedef struct {
    u32 magic;
    u8  type, idx, n, pad;
    u64 owner;      /* de quién es la tarjeta */
    u32 crc;        /* suma de la tarjeta entera (cambia con cada versión) */
    u16 len;        /* tamaño de la tarjeta entera */
    u16 part;       /* bytes de este trozo */
    u8  d[NC_CHUNK];
} NcCardPkt;

typedef struct {
    u32 magic;
    u8  type, pad[3];
    u64 owner;      /* tarjeta confirmada */
    u64 from;       /* quién la confirma */
    u32 crc;
    u32 pad2;
} NcOkPkt;

typedef struct {
    u64 owner;
    u32 crc, got;   /* got: un bit por trozo recibido */
    u16 len;
    u8  n, done;
    u32 okFrame;    /* última vez que se contestó CARDOK */
    u32 useFrame;
    u8  buf[NC_BODY_MAX];
} NcRx;

static u8 s_ncMine[NC_BODY_MAX];
static u32 s_ncMineLen, s_ncMineCrc, s_ncNext, s_ncCycles;
static u64 s_ncMyId;
static u64 s_ncOkFrom[NM_MAXP];
static int s_ncOkN;
static NcRx s_ncRx[NC_RX];

static u32 nc_crc32(const u8 *p, u32 n) {
    u32 c = 0xFFFFFFFFu, k;
    while (n--) {
        c ^= *p++;
        for (k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

/* Al abrir la ventana MULTIPLAYER (menú del juego): armar la tarjeta. */
static void nc_build(void) {
    s_ncMyId = p3ds_rival_my_id();
    s_ncMineLen = p3ds_rival_card_build(s_ncMine, sizeof(s_ncMine));
    if (s_ncMineLen > NC_BODY_MAX) s_ncMineLen = 0;
    s_ncMineCrc = s_ncMineLen ? nc_crc32(s_ncMine, s_ncMineLen) : 0;
    s_ncNext = s_ncCycles = 0;
    s_ncOkN = 0;
}

/* Victorias/derrotas al día y volver a mandarla (versión nueva). */
static void nc_refresh(void) {
    if (!s_ncMineLen) return;
    p3ds_rival_card_refresh(s_ncMine, s_ncMineLen);
    s_ncMineCrc = nc_crc32(s_ncMine, s_ncMineLen);
    s_ncNext = s_ncCycles = 0;
    s_ncOkN = 0;
}

/* Al empezar una sala: olvidar lo recibido de la anterior. */
static void nc_session_begin(void) {
    memset(s_ncRx, 0, sizeof(s_ncRx));
    nc_refresh();
}

static void nc_send_ok(u64 owner, u32 crc) {
    NcOkPkt p;
    memset(&p, 0, sizeof(p));
    p.magic = NM_MAGIC;
    p.type = NM_T_CARDOK;
    p.owner = owner;
    p.from = s_ncMyId;
    p.crc = crc;
    nt_send(UDS_BROADCAST_NETWORKNODEID, &p, sizeof(p));
}

static int nc_guests(void) {
    int k, n = 0;
    for (k = 1; k < NM_MAXP; k++) if (s_guestMask & (1u << k)) n++;
    return n;
}

/* Un trozo recibido (nm_pump). */
static void nc_on_card(const NcCardPkt *c, size_t got, u16 src) {
    NcRx *r = NULL;
    int k;
    u32 bit, all;
    if (got != sizeof(NcCardPkt) || c->n == 0 || c->n > NC_MAXN || c->idx >= c->n ||
        c->len == 0 || c->len > NC_BODY_MAX || c->part > NC_CHUNK ||
        (u32)c->idx * NC_CHUNK + c->part > c->len) return;
    if (s_host && src != UDS_HOST_NETWORKNODEID && nc_guests() >= 2)
        nt_send(UDS_BROADCAST_NETWORKNODEID, c, sizeof(NcCardPkt));
    if (c->owner == 0 || c->owner == s_ncMyId) return;
    for (k = 0; k < NC_RX; k++) if (s_ncRx[k].owner == c->owner) { r = &s_ncRx[k]; break; }
    if (!r) {   /* hueco libre o el menos usado */
        r = &s_ncRx[0];
        for (k = 0; k < NC_RX; k++) {
            if (s_ncRx[k].owner == 0) { r = &s_ncRx[k]; break; }
            if (s_ncRx[k].useFrame < r->useFrame) r = &s_ncRx[k];
        }
        memset(r, 0, offsetof(NcRx, buf));
        r->owner = c->owner;
    }
    r->useFrame = s_lobbyFrames;
    if (r->crc != c->crc || r->len != c->len || r->n != c->n) {   /* versión nueva */
        r->crc = c->crc; r->len = c->len; r->n = c->n;
        r->got = 0; r->done = 0;
    }
    if (r->done) {   /* ya la tenemos: recordárselo (como mucho cada 15 imágenes) */
        if (s_lobbyFrames - r->okFrame >= 15) { r->okFrame = s_lobbyFrames; nc_send_ok(r->owner, r->crc); }
        return;
    }
    bit = 1u << c->idx;
    if (!(r->got & bit)) {
        memcpy(r->buf + (u32)c->idx * NC_CHUNK, c->d, c->part);
        r->got |= bit;
    }
    all = (r->n >= 32) ? 0xFFFFFFFFu : ((1u << r->n) - 1u);
    if ((r->got & all) == all) {
        if (nc_crc32(r->buf, r->len) == r->crc) {
            const int ok = p3ds_rival_card_store(r->owner, r->buf, r->len);
            r->done = 1;
            r->okFrame = s_lobbyFrames;
            nc_send_ok(r->owner, r->crc);
            nm_log("rivals: tarjeta de %016llX recibida (%u bytes)%s", (unsigned long long)r->owner,
                   (unsigned)r->len, ok ? "" : " pero NO se pudo guardar");
        } else {
            nm_log("rivals: tarjeta de %016llX con suma distinta, se pide otra vez", (unsigned long long)r->owner);
            r->got = 0;
        }
    }
}

static void nc_on_ok(const NcOkPkt *o, size_t got, u16 src) {
    int k;
    if (got != sizeof(NcOkPkt)) return;
    if (s_host && src != UDS_HOST_NETWORKNODEID && nc_guests() >= 2)
        nt_send(UDS_BROADCAST_NETWORKNODEID, o, sizeof(NcOkPkt));
    if (o->owner != s_ncMyId || o->crc != s_ncMineCrc || o->from == 0 || o->from == s_ncMyId) return;
    for (k = 0; k < s_ncOkN; k++) if (s_ncOkFrom[k] == o->from) return;
    if (s_ncOkN < NM_MAXP) s_ncOkFrom[s_ncOkN++] = o->from;
    nm_log("rivals: %016llX confirma mi tarjeta (%d)", (unsigned long long)o->from, s_ncOkN);
}

/* Cada imagen de la sala: mandar el siguiente trozo si hace falta. */
static void nc_tick(void) {
    static NcCardPkt p;
    int peers;
    u32 n, part;
    if (!s_ncMineLen || !s_haveLobby || s_lobbyFrames < 20 || (s_lobbyFrames & 1u)) return;
    if (s_lobby.phase != MDKR_ONLINE_LOBBY && s_lobby.phase != MDKR_ONLINE_RESULTS) return;
    peers = (int)s_lobby.member_count - 1;
    if (peers <= 0 || s_ncOkN >= peers || s_ncCycles >= 40) return;
    n = (s_ncMineLen + NC_CHUNK - 1) / NC_CHUNK;
    if (s_ncNext >= n) { s_ncNext = 0; s_ncCycles++; }
    part = s_ncMineLen - s_ncNext * NC_CHUNK;
    if (part > NC_CHUNK) part = NC_CHUNK;
    p.magic = NM_MAGIC;
    p.type = NM_T_CARD;
    p.idx = (u8)s_ncNext;
    p.n = (u8)n;
    p.pad = 0;
    p.owner = s_ncMyId;
    p.crc = s_ncMineCrc;
    p.len = (u16)s_ncMineLen;
    p.part = (u16)part;
    memcpy(p.d, s_ncMine + s_ncNext * NC_CHUNK, part);
    if (part < NC_CHUNK) memset(p.d + part, 0, NC_CHUNK - part);
    nt_send(UDS_BROADCAST_NETWORKNODEID, &p, sizeof(p));
    s_ncNext++;
}

/* Lee todo lo recibido. *gotAck / *gotDesc pueden ser NULL. */
static void nm_pump(bool *gotAck, bool *gotDesc) {
    union { NmInputPkt in; NmDescPkt desc; NmLobbyPkt lob; NmIntentPkt it;
            NcCardPkt nc; NcOkPkt ok; u32 raw[400]; } u;
    size_t got;
    u16 src;
    u32 t;
    for (;;) {
        got = 0;
        if (R_FAILED(nt_pull(&u, sizeof(u), &got, &src)) || got == 0)
            break;
        if (got < 8 || u.raw[0] != NM_MAGIC) continue;
        switch (((u8 *)&u)[4]) {
        case NM_T_ACK:
            if (gotAck) *gotAck = true;
            if (got >= 12 && u.raw[2] > s_peerAckEpoch) s_peerAckEpoch = u.raw[2];
            if (got >= 12 && src >= 1 && src <= NM_MAXP && u.raw[2] > s_ackEpoch[src - 1])
                s_ackEpoch[src - 1] = u.raw[2];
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
            if (s_host && got >= 8 && ((u8 *)&u)[5]) s_peerOld = 1;
            break;
        case NM_T_CARD:     /* 20/12 RIVALS */
            nc_on_card(&u.nc, got, src);
            break;
        case NM_T_CARDOK:
            nc_on_ok(&u.ok, got, src);
            break;
        case NM_T_INTENT:
            if (s_host && got == sizeof(NmIntentPkt) && src >= 2 && src <= NM_MAXP) {
                s_peerIntent[src - 1] = u.it.intent;
                s_havePeerIntent[src - 1] = true;
                s_peerIntentNew[src - 1] = true;
            }
            break;
        case NM_T_INPUT:
            if (got != sizeof(NmInputPkt) || u.in.slot == (u8)s_me ||
                u.in.slot >= (u8)s_nSlots ||
                u.in.count == 0 || u.in.count > NM_REPEAT ||
                u.in.race != s_race) break; /* propio, de otra carrera o raro: ignorar */
            /* 16/12: el anfitrión reenvía los botones de cada invitado a todos
             * (por si un invitado no recibe directamente a otro). */
            if (s_host && src != UDS_HOST_NETWORKNODEID && s_nSlots > 2)
                nt_send(UDS_BROADCAST_NETWORKNODEID, &u.in, sizeof(NmInputPkt));
            for (t = 0; t < u.in.count; t++) {
                u32 tk = u.in.lastTick - (u.in.count - 1u) + t;
                if (!nm_has(u.in.slot, tk)) nm_put(u.in.slot, tk, u.in.in[t]);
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
        for (int sl = 0; sl < NM_MAXP; sl++) nm_put(sl, t, z);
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
    for (;;) {
        int missing = 0;
        for (s = 0; s < s_nSlots; s++)
            if (s != s_me && !nm_has(s, tick)) { missing = 1; break; }
        if (!missing) break;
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
    {   /* 19/12: para fps.txt (platform_3ds.c, solo LOGS=1) */
        extern u32 g_p3dsNetWaitMs;
        g_p3dsNetWaitMs += waitedMs;
    }
    if (waitedMs > 1) {
        s_waits++;
        s_waitTotalMs += waitedMs;
        if (waitedMs > s_waitMaxMs) s_waitMaxMs = waitedMs;
    }

    memset(out, 0, sizeof(*out));
    for (s = 0; s < s_nSlots; s++) {
        out->slots[s] = s_in[s][tick % NM_RING];
        out->slots[s].present = 1;
    }
    out->present_mask = (u8)((1u << s_nSlots) - 1u);
    out->confirmed_mask = out->present_mask;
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
        udsGenerateDefaultNetworkStruct(&net, NM_COMM_ID, 0, NM_MAXP);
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
    /* 16/12: jugadores y puesto propio según la ficha (orden de la sala). */
    s_nSlots = s_desc.manifest.slot_count;
    if (s_nSlots < 1) s_nSlots = 1;
    if (s_nSlots > NM_MAXP) s_nSlots = NM_MAXP;
    {
        const u64 myEp = s_host ? NM_EP_HOST : nm_ep_of_node(s_myNode < 2 ? 2 : s_myNode);
        int i;
        for (i = 0; i < s_nSlots; i++)
            if (s_desc.manifest.slot_owner[i] == myEp) { s_me = i; break; }
    }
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
static u64 nl_my_ep(void) { return s_host ? NM_EP_HOST : nm_ep_of_node(s_myNode < 2 ? 2 : s_myNode); }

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

/* Anfitrión: aplica lo que pide un jugador (who = número de red - 1: 0 =
 * anfitrión, 1..3 = invitados). */
static void nl_apply_intent(int who, const MdkrPartyLinkLocalIntent *in) {
    const u64 actor = nm_ep_of_node((u16)(who + 1));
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
    /* Con alguna 3DS vieja (anfitrión o cualquier invitado), 4 corredores;
     * todas New, 6. 16/12: se probaron 6 con una 2DS (MEDIDO: la New esperó
     * a la 2DS 63 s de ~90 s de carrera) → Vanar eligió volver a 4. */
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
    for (i = 0; i < MDKR_ONLINE_MAX_SEATS; i++)
        if (s_lobby.seats[i].occupied)
            nl_cmd(s_lobby.seats[i].endpoint_id, MDKR_ONLINE_ACK_LOADED, 0, 0);
    nl_cmd(NM_EP_HOST, MDKR_ONLINE_BEGIN_RACE, 0, 0);
}

static void nl_send_lobby(void) {
    static NmLobbyPkt p;
    memset(&p, 0, sizeof(p));
    p.magic = NM_MAGIC;
    p.type = NM_T_LOBBY;
    p.lobby = s_lobby;
    nt_send(UDS_BROADCAST_NETWORKNODEID, &p, sizeof(p));
}

static void nl_send_intent(void) {
    NmIntentPkt p;
    memset(&p, 0, sizeof(p));
    p.magic = NM_MAGIC;
    p.type = NM_T_INTENT;
    p.intent = s_myIntent;
    nt_send(UDS_HOST_NETWORKNODEID, &p, sizeof(p));
}

static void nl_common_begin(void) {
    s_lobbyMode = 1;
    g_p3dsNetHost = s_host ? 1 : 0;
    if (P3DS_LOGS) {
        /* Builds LOGS=1 (15/12: también en modo normal, antes solo en modo
         * técnico): los mensajes de las pantallas online de Golden Balloon
         * ("[online-session] ...", "[online-results] ...") van a un archivo,
         * para saber por qué se cierra o se queda esperando. Se AÑADE ("a")
         * para no perder la partida anterior; se vuelca en p3ds_net_shutdown. */
        static char sErrBuf[16384];
        static int sErrOpen;
        if (!sErrOpen &&
            freopen(s_host ? "sdmc:/3ds/dkr/sesion_anfitrion.txt"
                           : "sdmc:/3ds/dkr/sesion_invitado.txt", "a", stderr)) {
            setvbuf(stderr, sErrBuf, _IOFBF, sizeof(sErrBuf));
            sErrOpen = 1;
        }
        fprintf(stderr, "===== sala nueva (%s) =====\n", s_host ? "anfitrion" : "invitado");
    }
    s_haveMyIntent = false;
    memset(s_havePeerIntent, 0, sizeof(s_havePeerIntent));
    memset(s_peerIntentNew, 0, sizeof(s_peerIntentNew));
    memset(s_ackEpoch, 0, sizeof(s_ackEpoch));
    s_installedEpoch = s_peerAckEpoch = 0;
    s_pendingDesc = false;
    s_lobbyFrames = 0;
    for (int k = 0; k < NM_MAXP; k++) mdkr_party_link_dispatch_state_reset(&s_dsp[k]);
    mdkr_party_link_clear();
    (void)mdkr_party_link_install();
    mdkr_party_link_note_single_endpoint(true);
    nc_session_begin();   /* 20/12 RIVALS */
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
    s_guestMask = 0;
    if (s_inet) {   /* 16/12 online: hasta 3 invitados (números de red 2..4) */
        int k, n = 0;
        for (k = 0; k < NI_MAXG; k++) {
            if (!s_niOn[k]) continue;
            st = nl_cmd(nm_ep_of_node((u16)(k + 2)), MDKR_ONLINE_JOIN, 1, 0);
            if (st.accepted) { s_guestMask |= (u8)(1u << (k + 1)); n++; }
            else nm_log("sala: %s no pudo entrar (error %u)", s_niName[k], (unsigned)st.error);
        }
        if (n == 0) return false;
        nm_log("sala: %d invitados (internet)", n);
        ni_log("anfitrion: sala con %d invitados", n);
    } else {   /* 16/12: entran todas las consolas conectadas (hasta 3 invitados). */
        udsConnectionStatus cs;
        int i, n = 0;
        if (R_FAILED(udsGetConnectionStatus(&cs))) return false;
        for (i = 1; i < NM_MAXP; i++) {   /* bit i = número de red i + 1 (bit 0 = anfitrión) */
            if (!(cs.node_bitmask & (1u << i))) continue;
            st = nl_cmd(nm_ep_of_node((u16)(i + 1)), MDKR_ONLINE_JOIN, 1, 0);
            if (st.accepted) { s_guestMask |= (u8)(1u << i); n++; }
            else nm_log("sala: la consola %d no pudo entrar (error %u)", i + 1, (unsigned)st.error);
        }
        if (n == 0) return false;
        nm_log("sala: %d invitados", n);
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
    nc_tick();   /* 20/12 RIVALS: trozo de la tarjeta (solo en sala/resultados) */
    /* 15/12 online: mantener abierto el camino por el router. */
    if (s_inet && s_lobbyFrames % 20 == 7) {
        if (s_host) ni_welcome_all();
        else ni_send_hello(NM_T_HELLO, s_niPeerIp, s_niPeerPort, false);
    }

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
        nt_send(UDS_HOST_NETWORKNODEID, info, sizeof(info));
    }

    if (s_host) {
        const MdkrOnlinePhase before = s_lobby.phase;
        for (int k = 1; k < NM_MAXP; k++) {
            if (!(s_guestMask & (1u << k)) || !s_havePeerIntent[k]) continue;
            if (s_peerIntentNew[k] || s_lobbyFrames % 10 == (u32)k) {
                s_peerIntentNew[k] = false;
                nl_apply_intent(k, &s_peerIntent[k]);
            }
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
        if (s_installedEpoch > 0 && s_lobbyFrames % 6 == 0) {
            int pending = 0;
            for (int k = 1; k < NM_MAXP; k++)
                if ((s_guestMask & (1u << k)) && s_ackEpoch[k] < s_installedEpoch) pending = 1;
            if (pending) nm_send_desc();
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

    /* 15/12 RIVALS: contar victorias y derrotas. Al llegar a la fase de
     * resultados, el puesto de esta consola (0 = primero) se anota una vez
     * por carrera. */
    {
        static u32 s_wlEpoch = 0xFFFFFFFFu;
        static u8 s_wlRace = 0xFF;
        if (s_haveLobby && s_lobby.phase == MDKR_ONLINE_RESULTS &&
            (s_lobby.match_epoch != s_wlEpoch || s_lobby.race_index != s_wlRace)) {
            const int seat = nl_seat_of(nl_my_ep());
            s_wlEpoch = s_lobby.match_epoch;
            s_wlRace = s_lobby.race_index;
            if (seat >= 0 && s_lobby.last_placements[seat] != 0xFF) {
                p3ds_sp_record_result(s_lobby.last_placements[seat] == 0);
                nc_refresh();   /* 20/12 RIVALS: mandar la tarjeta con el resultado nuevo */
                nm_log("rivals: puesto %u -> %s", (unsigned)s_lobby.last_placements[seat] + 1,
                       s_lobby.last_placements[seat] == 0 ? "victoria" : "derrota");
            }
        }
    }
}

/* ======================================================================== */
/*  Botón táctil "MULTIJUGADOR INALAMBRICO" (menú de selección de juego)     */
/* ======================================================================== */

enum { NU_IDLE, NU_CHOOSE, NU_HOST_ROOM, NU_HOST_SEND, NU_JOIN_SCAN,
       NU_JOIN_WAIT, NU_ERROR, NU_READY, NU_RIVALS /* ventana RIVALS */,
       NU_INET_MENU, NU_INET_WIFI, NU_INET_STUN, NU_INET_HOST, NU_INET_KEYPAD, NU_INET_JOIN,
       NU_LOCAL_MENU /* 16/12 */, NU_ENDED /* 16/12: fin de la sesión */ };

static int s_nu = NU_IDLE;
static bool s_udsUp, s_netUp;
static u32 s_nuFrames;     /* imágenes en el estado actual */
static int s_startPending;
static char s_nuErr[36];

/* ---- 15/12 paso 3a: sala con la lista de quién se conecta ----------------
 * El anfitrión abre su sala y ve las consolas conectadas (nombre de usuario
 * de cada una); empieza cuando pulsa EMPEZAR (antes empezaba solo en cuanto
 * entraba alguien). El invitado ve las partidas que hay y elige una (antes:
 * la primera encontrada). La carrera sigue siendo de 2 (NU_ROOM_NODES); el
 * paso 3b la sube a 4. */
#define NU_ROOM_NODES NM_MAXP   /* 16/12 paso 3b: hasta 4 */
#define NU_MAXFOUND   3
#define NU_MAXROOM    4
#define NU_NAME       14
static udsNetworkStruct s_found[NU_MAXFOUND];
static char s_foundName[NU_MAXFOUND][NU_NAME];
static u8 s_foundCount[NU_MAXFOUND], s_foundMax[NU_MAXFOUND];
static int s_nFound;
static bool s_scanned;
static char s_roomName[NU_MAXROOM][NU_NAME];
static bool s_roomMe[NU_MAXROOM];
static int s_roomN;
static char s_hostName[NU_NAME];
static u32 s_lostFrames;

/* Qué hace cada botón de la ventana (lo pone nu_layout). */
enum { NA_NONE, NA_OPEN, NA_HOST, NA_JOIN, NA_BACK, NA_START, NA_PICK0,
       NA_ONLINE = 51, NA_IHOST, NA_IJOIN, NA_ISTART, NA_IFRIEND,
       NA_KDEL, NA_KOK, NA_LOCAL = 90, NA_CLOSE = 91, NA_K0 = 70 /* .. NA_K0 + 9 */,
       NA_RIVALS = 92 /* 20/12 */,
       NA_SP0 = 100 /* + código de rivals_3ds.c */ };

/* 15/12 online: teclado de cifras y estado de la conexión. */
static char s_keyBuf[17];
static int s_keyLen;
static int s_keyForHost;      /* 1 = el anfitrión escribe el código del amigo */
static bool s_niWantHost;
static u32 s_niStartMs;
static int s_btnAct[P3DS_NETUI_MAX_BTN];

static void nu_state(int st) {
    s_nu = st;
    s_nuFrames = 0;
}

static void nu_error(const char *msg) {
    snprintf(s_nuErr, sizeof(s_nuErr), "%s", msg);
    nu_state(NU_ERROR);
}

static void nu_teardown(void) {
    if (s_inet) {   /* 15/12 online */
        p3ds_inet_close();
        s_inet = 0;
        ni_reset();
        s_niHaveTarget = false;
        s_netUp = false;
    }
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
    s_roomN = 0;
    s_nFound = 0;
    s_scanned = false;
}

/* Nombre para la letra de la ventana (solo A-Z, 0-9 y unos signos): las
 * minúsculas pasan a mayúsculas; acentos, kana, etc. se quitan. */
static void nu_clean_name(const char *in, char *out, size_t n) {
    size_t j = 0;
    for (; *in && j + 1 < n; in++) {
        unsigned char c = (unsigned char)*in;
        if (c >= 'a' && c <= 'z') c = (unsigned char)(c - 'a' + 'A');
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ' ||
            c == '-' || c == '.' || c == '!' || c == '?')
            out[j++] = (char)c;
    }
    while (j > 0 && out[j - 1] == ' ') j--;
    out[j] = 0;
    if (j == 0) snprintf(out, n, "CONSOLE");
}

static void nu_node_name(const udsNodeInfo *ni, char *out, size_t n) {
    char tmp[256];
    memset(tmp, 0, sizeof(tmp));
    if (ni == NULL || R_FAILED(udsGetNodeInfoUsername(ni, tmp))) tmp[0] = 0;
    nu_clean_name(tmp, out, n);
}

/* Quién está ahora en la red. Devuelve cuántos (o -1 si no se pudo mirar). */
static int nu_room_refresh(void) {
    udsConnectionStatus st;
    int i;
    s_roomN = 0;
    if (R_FAILED(udsGetConnectionStatus(&st))) return -1;
    for (i = 0; i < 16 && s_roomN < NU_MAXROOM; i++) {
        udsNodeInfo ni;
        if (!(st.node_bitmask & (1u << i))) continue;
        memset(&ni, 0, sizeof(ni));
        if (R_SUCCEEDED(udsGetNodeInformation((u16)(i + 1), &ni)))
            nu_node_name(&ni, s_roomName[s_roomN], NU_NAME);
        else
            snprintf(s_roomName[s_roomN], NU_NAME, "JUGADOR %d", i + 1);
        s_roomMe[s_roomN] = (st.cur_NetworkNodeID == (u16)(i + 1));
        if (s_roomMe[s_roomN]) s_myNode = st.cur_NetworkNodeID;
        s_roomN++;
    }
    return (int)st.total_nodes;
}

/* Una búsqueda de partidas (bloquea un momento). Si falla, se deja la lista
 * anterior. */
static void nu_scan(void) {
    static u8 scan[0x4000];
    udsNetworkScanInfo *nets = NULL;
    size_t total = 0, i;
    memset(scan, 0, sizeof(scan));
    if (R_FAILED(udsScanBeacons(scan, sizeof(scan), &nets, &total, NM_COMM_ID, 0,
                                NULL, false))) {
        if (nets) free(nets);
        return;
    }
    s_nFound = 0;
    for (i = 0; nets != NULL && i < total && s_nFound < NU_MAXFOUND; i++) {
        s_found[s_nFound] = nets[i].network;
        nu_node_name(&nets[i].nodes[0], s_foundName[s_nFound], NU_NAME);
        s_foundCount[s_nFound] = nets[i].network.total_nodes;
        s_foundMax[s_nFound] = nets[i].network.max_nodes;
        s_nFound++;
    }
    if (nets) free(nets);
    s_scanned = true;
}

/* 1 = unido, -1 = error, -2 = llena. */
static int nu_join(int k) {
    Result r;
    if (k < 0 || k >= s_nFound) return -1;
    if (s_foundMax[k] != 0 && s_foundCount[k] >= s_foundMax[k]) return -2;
    r = udsConnectNetwork(&s_found[k], NM_PASS, strlen(NM_PASS) + 1, &s_ctx,
                          UDS_BROADCAST_NETWORKNODEID, UDSCONTYPE_Client,
                          NM_CHANNEL, UDS_DEFAULT_RECVBUFSIZE);
    if (R_FAILED(r)) return -1;
    snprintf(s_hostName, sizeof(s_hostName), "%s", s_foundName[k]);
    return 1;
}

static void nu_begin_role(bool host) {
    s_host = host;
    s_me = host ? 0 : 1;
    s_peer = host ? 1 : 0;
    s_myNode = host ? 1 : 2;   /* el invitado lo corrige al unirse (nu_room_refresh) */
    s_peerOld = 0;
    memset(s_have, 0, sizeof(s_have));
    memset(s_setHave, 0, sizeof(s_setHave));
    memset(s_csHave, 0, sizeof(s_csHave));
    s_haveLobby = false;
    s_lobbyMode = 0;
    s_roomN = 0;
    s_nFound = 0;
    s_scanned = false;
    s_lostFrames = 0;
}

static void nu_tick_inner(void);

/* 15/12 online: diagnóstico. Una línea por segundo en online.txt mientras se
 * conecta (para ver si la ventana se congela) y aviso si un paso tarda. */
static void nu_tick(void) {
#if !P3DS_LOGS
    nu_tick_inner();   /* 20/12: el diagnóstico de abajo solo en builds LOGS=1 */
#else
    static u64 s_lastSecMs, s_lastTickMs;
    static u32 s_ticksThisSec;
    const bool inetState = s_inet || s_nu == NU_INET_HOST || s_nu == NU_INET_JOIN;
    u64 t0 = ni_ms(), t1;
    if (inetState && s_lastTickMs && t0 - s_lastTickMs > 1000)
        ni_log("  [diag] %llu ms sin pasar por la ventana (estado %d)", (unsigned long long)(t0 - s_lastTickMs), s_nu);
    s_lastTickMs = t0;
    nu_tick_inner();
    t1 = ni_ms();
    if (inetState && t1 - t0 > 500)
        ni_log("  [diag] un paso tardo %llu ms (estado %d)", (unsigned long long)(t1 - t0), s_nu);
    s_ticksThisSec++;
    if (inetState && t1 - s_lastSecMs >= 1000) {
        ni_log("  [diag] estado %d pasos/s %lu dentro %d enviados %lu recibidos %lu", s_nu,
               (unsigned long)s_ticksThisSec, ni_count(), (unsigned long)s_niTx, (unsigned long)s_niRx);
        s_lastSecMs = t1;
        s_ticksThisSec = 0;
    }
#endif
}

static void nu_tick_inner(void) {
    s_nuFrames++;
    switch (s_nu) {
    case NU_HOST_ROOM:
        /* La sala se mira cada medio segundo; se empieza con EMPEZAR. */
        if (s_nuFrames % 30 == 1) (void)nu_room_refresh();
        break;
    case NU_HOST_SEND: {
        bool ack = false;
        if (s_nuFrames % 6 == 1) nm_send_desc();
        nm_pump(&ack, NULL);
        if (ack) {
            if (nm_install()) { nu_state(NU_READY); s_startPending = 1; }
            else nu_error("COULD NOT PREPARE");
        } else if (s_nuFrames > 60 * 60) {
            nu_error("NO RESPONSE FROM PLAYER");
        }
        break;
    }
    case NU_JOIN_SCAN:
        if (s_nuFrames % 45 == 1) nu_scan();
        break;
    case NU_JOIN_WAIT:
        /* En la sala del anfitrión: esperar a que pulse EMPEZAR (llega la
         * sala de los menús). Sin límite de tiempo mientras siga la red. */
        nm_pump(NULL, NULL);
        if (s_haveLobby) {
            if (s_inet) ni_log("invitado: sala recibida, empieza");
            nl_guest_begin();
            nu_state(NU_READY);
            s_startPending = 1;
        } else if (s_inet) {   /* 15/12 online: saludar y vigilar al anfitrión */
            if (s_nuFrames % 15 == 1) ni_send_hello(NM_T_HELLO, s_niPeerIp, s_niPeerPort, false);
            if (ni_ms() - s_niLastRxMs > 30000) {
                ni_log("invitado: 30 s sin noticias del anfitrion (recibidos %lu, enviados %lu)",
                       (unsigned long)s_niRx, (unsigned long)s_niTx);
                nu_error("THE HOST CLOSED THE ROOM");
            }
        } else if (s_nuFrames % 30 == 1) {
            const int tn = nu_room_refresh();
            if (tn < 2) s_lostFrames += 30;
            else s_lostFrames = 0;
            if (s_lostFrames >= 180) nu_error("THE HOST CLOSED THE ROOM");
        }
        break;
    case NU_INET_WIFI: {
        /* Esperar a que la consola se conecte a internet (máx. 20 s). */
        const int w = p3ds_inet_wifi_state();
        if (w == 0) {
            const int r = p3ds_inet_open();
            if (r != 0) {
                char e[36];
                snprintf(e, sizeof(e), "NETWORK ERROR %d", r);
                nu_error(r == -1 ? "NOT ENOUGH MEMORY" : e);
            } else {
                nu_state(NU_INET_STUN);
            }
        } else if (w > 0 && s_nuFrames > 60 * 4 && s_nuFrames % 60 == 0 && p3ds_inet_try_anyway()) {
            /* 16/12: el sistema no la da por conectada (003-2101), pero hay IP: probar igual. */
            ni_log("wifi: sistema estado %lu, pero hay IP %08lX: se intenta igual",
                   (unsigned long)p3ds_inet_ac_status(), (unsigned long)p3ds_inet_local_ip());
            nu_state(NU_INET_STUN);
        } else if (w < 0 || s_nuFrames > 60 * 20) {
            ni_log("wifi: SIN INTERNET (respuesta %d, sistema estado %lu)", w,
                   (unsigned long)p3ds_inet_ac_status());
            nu_error("NO INTERNET. IS WI-FI ON?");
        }
        break;
    }
    case NU_INET_STUN:
        /* Se deja dibujar "GETTING YOUR CODE..." antes de bloquear. */
        if (s_nuFrames == 3) {
            u32 ip = 0;
            u16 port = 0;
            if (!p3ds_inet_stun(&ip, &port, &s_niNat)) {
                ni_log("STUN fallo: IP local %08lX, %s", (unsigned long)p3ds_inet_local_ip(), p3ds_inet_stun_diag());
                nu_error("COULD NOT GET YOUR CODE");
                break;
            }
            p3ds_inet_code_make(ip, port, s_niMyCode);
            s_niTx = s_niRx = 0;
            ni_log("== %s: codigo %s ip %08lX puerto %u router %s ==", s_niWantHost ? "ANFITRION" : "INVITADO",
                   s_niMyCode, (unsigned long)ip, (unsigned)port,
                   s_niNat == 1 ? "BUENO" : s_niNat == 2 ? "ESTRICTO" : "SIN COMPROBAR");
            nm_log("internet: mi código %s (%08lX:%u)", s_niMyCode, (unsigned long)ip, (unsigned)port);
            p3ds_inet_my_name(s_niMyName, sizeof(s_niMyName));
            {   /* 16/12: el propio nombre también, para la lista y para enviarlo */
                char raw[sizeof(s_niMyName)];
                memcpy(raw, s_niMyName, sizeof(raw));
                nu_clean_name(raw, s_niMyName, sizeof(s_niMyName));
            }
            s_niNonce = (u32)svcGetSystemTick() ^ (ip * 2654435761u) ^ ((u32)port << 7);
            if (s_niNonce == 0) s_niNonce = 1;
            if (s_niWantHost) {
                s_niSession = ni_session_of(s_niMyCode);
                nu_begin_role(true);
                s_inet = 1;
                s_niAccepting = true;
                nu_state(NU_INET_HOST);
            } else {
                s_keyLen = 0; s_keyBuf[0] = 0; s_keyForHost = 0;
                nu_state(NU_INET_KEYPAD);
            }
        }
        break;
    case NU_INET_HOST:
        ni_pump_handshake();
        /* Códigos de amigos escritos: abrir el camino hacia los que aún no entraron. */
        if (s_nuFrames % 15 == 1) {
            int t;
            for (t = 0; t < s_niTgtN; t++)
                if (ni_find(s_niTgtIp[t], s_niTgtPort[t]) < 0)
                    ni_send_hello(NM_T_WELCOME, s_niTgtIp[t], s_niTgtPort[t], false);
        }
        /* Ya dentro: seguir saludando para que los routers no cierren el paso. */
        if (s_nuFrames % 15 == 8) ni_welcome_all();
        if (s_niPeerKnown && s_nuFrames % 300 == 0) ni_log("anfitrion: %d invitados conectados", ni_count());
        {
            int k;
            for (k = 0; k < NI_MAXG; k++) {
                if (!s_niOn[k] || ni_ms() - s_niRxMs[k] <= 30000) continue;
                nm_log("internet: %s se fue", s_niName[k]);
                ni_log("anfitrion: %s SE FUE (30 s sin saludos; recibidos %lu, enviados %lu)", s_niName[k],
                       (unsigned long)s_niRx, (unsigned long)s_niTx);
                s_niOn[k] = false;
            }
        }
        break;
    case NU_INET_JOIN:
        ni_pump_handshake();
        if (s_niPeerKnown) {
            s_netUp = true;
            snprintf(s_hostName, sizeof(s_hostName), "%s", s_niPeerName);
            s_roomN = 2;
            snprintf(s_roomName[0], NU_NAME, "%s", s_niPeerName); s_roomMe[0] = false;
            snprintf(s_roomName[1], NU_NAME, "%s", s_niMyName); s_roomMe[1] = true;
            nu_state(NU_JOIN_WAIT);
            break;
        }
        if (s_nuFrames % 15 == 1)   /* por internet y por la red de la casa */
            ni_send_hello(NM_T_HELLO, s_niTargetIp, s_niTargetPort, true);
        if (s_nuFrames > 60 * 120) {
            ni_log("invitado: sin respuesta tras 120 s (enviados %lu, recibidos %lu)", (unsigned long)s_niTx, (unsigned long)s_niRx);
            nu_error("COULD NOT CONNECT");
        }
        break;
    default:
        break;
    }
}

static void nu_button(int i, int x, int y, int w, int h, const char *t, int act) {
    P3dsUiButton *b = &g_p3dsNetUi.btn[i];
    b->x = (short)x; b->y = (short)y; b->w = (short)w; b->h = (short)h;
    snprintf(b->text, sizeof(b->text), "%s", t);
    s_btnAct[i] = act;
}

static void nu_line(const char *t) {
    if (g_p3dsNetUi.nline >= P3DS_NETUI_MAX_LINE) return;
    snprintf(g_p3dsNetUi.line[g_p3dsNetUi.nline++], sizeof(g_p3dsNetUi.line[0]), "%s", t);
}

/* Lista de la sala: "1 NOMBRE" (y " -TU" en la propia consola). */
static void nu_room_lines(void) {
    char l[40];
    int i;
    for (i = 0; i < s_roomN; i++) {
        snprintf(l, sizeof(l), "%d %s%s", i + 1, s_roomName[i], s_roomMe[i] ? " -YOU" : "");
        nu_line(l);
    }
}

/* Rellena lo que hay que dibujar según el estado. */
static void nu_layout(bool menuHere) {
    P3dsNetUi *u = &g_p3dsNetUi;
    char l[40];
    int i;
    u->nbtn = 0;
    u->nline = 0;
    u->compact = 0;
    u->pic = NULL;
    u->lineGap = 0;
    u->lineStep = 0; u->lineH = 0;
    u->lineTop = 0; u->titleFun = 0; u->titleBig = 0;
    for (i = 0; i < P3DS_NETUI_MAX_BTN; i++) s_btnAct[i] = NA_NONE;
    u->modal = (s_nu != NU_IDLE);
    u->visible = u->modal || menuHere;
    if (!u->visible) return;
    switch (s_nu) {
    case NU_IDLE:
        /* 15/12: el botón ya no está aquí: es la tabla "3DS LOCAL" del menú
         * de modos del juego (menu.c), que llama a p3ds_net_open_local(). */
        u->nbtn = 0;
        break;
    case NU_CHOOSE:
        /* Menú: LOCAL / ONLINE / RIVALS / BACK. RIVALS = tarjetas de la
         * gente con la que se ha jugado (rivals_3ds.c). */
        nu_line("MULTIPLAYER");
        nu_button(0, 40, 44, 240, 38, "LOCAL", NA_LOCAL);
        nu_button(1, 40, 90, 240, 38, "ONLINE", NA_ONLINE);
        nu_button(2, 40, 136, 240, 38, "RIVALS", NA_RIVALS);
        nu_button(3, 40, 190, 240, 40, "BACK", NA_BACK);
        u->nbtn = 4;
        break;
    case NU_LOCAL_MENU:
        nu_line("LOCAL (WIRELESS)");
        nu_line("PLAY WITH CONSOLES NEARBY");
        nu_button(0, 40, 80, 240, 40, "HOST GAME", NA_HOST);
        nu_button(1, 40, 130, 240, 40, "JOIN GAME", NA_JOIN);
        nu_button(2, 40, 190, 240, 40, "BACK", NA_BACK);
        u->nbtn = 3;
        break;
    case NU_INET_MENU:
        nu_line("ONLINE (INTERNET)");
        nu_line("PLAY WITH A CODE");
        nu_button(0, 40, 80, 240, 40, "HOST GAME", NA_IHOST);
        nu_button(1, 40, 130, 240, 40, "JOIN GAME", NA_IJOIN);
        nu_button(2, 40, 190, 240, 40, "BACK", NA_BACK);
        u->nbtn = 3;
        break;
    case NU_INET_WIFI:
        nu_line("ONLINE");
        nu_line("CONNECTING TO INTERNET...");
        nu_button(0, 40, 190, 240, 40, "BACK", NA_BACK);
        u->nbtn = 1;
        break;
    case NU_INET_STUN:
        nu_line("ONLINE");
        nu_line("GETTING YOUR CODE...");
        break;
    case NU_INET_HOST: {
        char pretty[24];
        p3ds_inet_code_pretty(s_niMyCode, pretty);
        snprintf(l, sizeof(l), "YOUR CODE: %s", pretty);
        nu_line(l);
        nu_line(s_niNat == 1 ? "YOUR ROUTER: OK" : s_niNat == 2 ? "YOUR ROUTER: STRICT" : "YOUR ROUTER: ?");
        u->nbtn = 0;
        if (s_niPeerKnown) {   /* 16/12: lista de la sala (hasta 4) */
            int k, n = 1;
            snprintf(l, sizeof(l), "1 %s -YOU", s_niMyName);
            nu_line(l);
            for (k = 0; k < NI_MAXG; k++) {
                if (!s_niOn[k]) continue;
                snprintf(l, sizeof(l), "%d %s", ++n, s_niName[k]);
                nu_line(l);
            }
            if (n < NM_MAXP) {
                nu_button(u->nbtn++, 40, 146, 115, 40, "START", NA_ISTART);
                nu_button(u->nbtn++, 165, 146, 115, 40, "ADD CODE", NA_IFRIEND);
            } else {
                nu_button(u->nbtn++, 40, 146, 240, 40, "START", NA_ISTART);
            }
        } else {
            nu_line(s_niTgtN > 0 ? "CONNECTING TO FRIENDS..." : "SEND IT TO YOUR FRIENDS");
            nu_line("ON MOBILE DATA? ADD THEIR CODE");
            snprintf(l, sizeof(l), "SENT %lu  RECEIVED %lu", (unsigned long)s_niTx, (unsigned long)s_niRx);
            nu_line(l);
            nu_button(u->nbtn++, 40, 156, 240, 32, "FRIEND'S CODE", NA_IFRIEND);
        }
        nu_button(u->nbtn++, 40, 194, 240, 40, "BACK", NA_BACK);
        break;
    }
    case NU_INET_KEYPAD: {
        char shown[24], pretty[24];
        int k;
        {   /* 16/12: lo normal son 11 cifras; 16 si el router cambió el puerto */
            const int len = s_keyLen > 11 ? 16 : 11;
            for (k = 0; k < len; k++) shown[k] = k < s_keyLen ? s_keyBuf[k] : '-';
            shown[len] = 0;
        }
        p3ds_inet_code_pretty(shown, pretty);
        nu_line(s_keyForHost ? "YOUR FRIEND'S CODE" : "THE HOST'S CODE");
        nu_line(pretty);
        for (k = 1; k <= 9; k++)
            nu_button(k - 1, 30 + ((k - 1) % 3) * 90, 58 + ((k - 1) / 3) * 38, 80, 34,
                      (char[]){ (char)('0' + k), 0 }, NA_K0 + k);
        nu_button(9, 30, 172, 80, 34, "DEL", NA_KDEL);
        nu_button(10, 120, 172, 80, 34, "0", NA_K0);
        nu_button(11, 210, 172, 80, 34, "OK", NA_KOK);
        nu_button(12, 40, 210, 240, 26, "BACK", NA_BACK);
        u->nbtn = 13;
        break;
    }
    case NU_INET_JOIN: {
        char pretty[24];
        p3ds_inet_code_pretty(s_niMyCode, pretty);
        nu_line("CONNECTING...");
        nu_line("GIVE THE HOST YOUR CODE:");
        nu_line(pretty);
        nu_line(s_niNat == 1 ? "YOUR ROUTER: OK" : s_niNat == 2 ? "YOUR ROUTER: STRICT" : "YOUR ROUTER: ?");
        snprintf(l, sizeof(l), "SENT %lu  RECEIVED %lu", (unsigned long)s_niTx, (unsigned long)s_niRx);
        nu_line(l);
        nu_button(0, 40, 194, 240, 40, "BACK", NA_BACK);
        u->nbtn = 1;
        break;
    }
    case NU_RIVALS: {
        int codes[P3DS_NETUI_MAX_BTN];
        p3ds_sp_layout(u, codes);
        for (i = 0; i < u->nbtn; i++) s_btnAct[i] = NA_SP0 + codes[i];
        break;
    }
    case NU_HOST_ROOM:
        snprintf(l, sizeof(l), "YOUR ROOM: %d OF %d", s_roomN, NU_ROOM_NODES);
        nu_line(l);
        nu_room_lines();
        if (s_roomN < 2) {
            nu_line("WAITING FOR PLAYERS...");
        }
        u->nbtn = 0;
        if (s_roomN >= 2) nu_button(u->nbtn++, 40, 146, 240, 40, "START", NA_START);
        nu_button(u->nbtn++, 40, 194, 240, 40, "BACK", NA_BACK);
        break;
    case NU_JOIN_SCAN:
        nu_line(!s_scanned ? "SEARCHING FOR GAMES..." :
                s_nFound == 0 ? "NO GAMES YET. SEARCHING..." : "CHOOSE A GAME:");
        u->nbtn = 0;
        for (i = 0; i < s_nFound && i < NU_MAXFOUND; i++) {
            const bool full = s_foundMax[i] != 0 && s_foundCount[i] >= s_foundMax[i];
            snprintf(l, sizeof(l), "%s %d/%d%s", s_foundName[i], s_foundCount[i],
                     s_foundMax[i], full ? " FULL" : "");
            nu_button(u->nbtn++, 20, 40 + 50 * i, 280, 42, l, NA_PICK0 + i);
        }
        nu_button(u->nbtn++, 40, 194, 240, 40, "BACK", NA_BACK);
        break;
    case NU_HOST_SEND:
        nu_line("CONNECTING...");
        nu_button(0, 40, 194, 240, 40, "BACK", NA_BACK);
        u->nbtn = 1;
        break;
    case NU_JOIN_WAIT:
        snprintf(l, sizeof(l), "%s'S ROOM", s_hostName);
        nu_line(l);
        nu_room_lines();
        nu_line("WAITING FOR THE HOST...");
        nu_button(0, 40, 194, 240, 40, "BACK", NA_BACK);
        u->nbtn = 1;
        break;
    case NU_ENDED:   /* 16/12: de vuelta en el título: solo cerrar */
        nu_line("ONLINE GAME ENDED");
        nu_line("THANKS FOR PLAYING!");
        u->lineGap = 12;   /* 19/12 (Vanar): las dos líneas iban muy juntas */
        nu_button(0, 40, 178, 240, 44, "CLOSE", NA_CLOSE);
        u->nbtn = 1;
        break;
    case NU_ERROR:
        nu_line("ERROR:");
        nu_line(s_nuErr);
        nu_button(0, 40, 178, 240, 44, "BACK", NA_BACK);
        u->nbtn = 1;
        break;
    case NU_READY:
        nu_line("CONNECTED!");
        nu_line("STARTING...");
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

/* 19/12 (Vanar): la ventana también con el mando. Cruceta o analógico mueven
 * la selección al botón más cercano en esa dirección; A pulsa el elegido; B
 * pulsa VOLVER/CERRAR si la ventana tiene uno. */
static int s_nuSel = 0, s_nuSelState = -1, s_nuSelCount = -1;
static void nu_sel_move(int dx, int dy) {
    const P3dsNetUi *u = &g_p3dsNetUi;
    const P3dsUiButton *c = &u->btn[s_nuSel];
    int cx = c->x + c->w / 2, cy = c->y + c->h / 2, i, best = -1;
    long bestScore = 0;
    for (i = 0; i < u->nbtn; i++) {
        const P3dsUiButton *b = &u->btn[i];
        int bx = b->x + b->w / 2 - cx, by = b->y + b->h / 2 - cy;
        long along = dx ? (long)bx * dx : (long)by * dy;    /* avance en la dirección */
        long side = dx ? (by < 0 ? -by : by) : (bx < 0 ? -bx : bx);
        long score;
        if (i == s_nuSel || along <= 0) continue;
        score = along + side * 2;                          /* preferir lo que está en línea */
        if (best < 0 || score < bestScore) { best = i; bestScore = score; }
    }
    if (best >= 0) s_nuSel = best;
}
static int nu_keys(void) {
    P3dsNetUi *u = &g_p3dsNetUi;
    u32 kd;
    int i;
    if (!u->visible || !u->modal || u->nbtn <= 0) { u->sel = -1; return -1; }
    if (s_nuSelState != s_nu || s_nuSelCount != u->nbtn || s_nuSel >= u->nbtn) {
        s_nuSel = 0;   /* ventana nueva: el primer botón */
        s_nuSelState = s_nu;
        s_nuSelCount = u->nbtn;
    }
    u->sel = s_nuSel;
    if (s_nuFrames < 2) return -1;   /* el A que abrió la ventana no la pulsa */
    kd = hidKeysDown();
    if (kd & (KEY_DUP | KEY_CPAD_UP)) nu_sel_move(0, -1);
    else if (kd & (KEY_DDOWN | KEY_CPAD_DOWN)) nu_sel_move(0, 1);
    else if (kd & (KEY_DLEFT | KEY_CPAD_LEFT)) nu_sel_move(-1, 0);
    else if (kd & (KEY_DRIGHT | KEY_CPAD_RIGHT)) nu_sel_move(1, 0);
    u->sel = s_nuSel;
    if (kd & KEY_A) return s_nuSel;
    if (kd & KEY_B) {
        for (i = 0; i < u->nbtn; i++) {
            if (s_btnAct[i] == NA_BACK || s_btnAct[i] == NA_CLOSE) return i;
            /* 20/12: también el BACK de la ventana RIVALS */
            if (s_btnAct[i] >= NA_SP0 && strcmp(u->btn[i].text, "BACK") == 0) return i;
        }
    }
    return -1;
}

int p3ds_netui_input(int touchDown, int tx, int ty) {
    bool menuHere;
    int consumed = 0;
    int keyHit;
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
    keyHit = nu_keys();
    if ((touchDown && g_p3dsNetUi.visible) || keyHit >= 0) {
        const int hit = keyHit >= 0 ? keyHit : nu_hit(tx, ty);
        const int act = hit >= 0 ? s_btnAct[hit] : NA_NONE;
        consumed = (hit >= 0) || g_p3dsNetUi.modal;
        switch (act) {
        case NA_OPEN:
            nu_state(NU_CHOOSE);
            break;
        case NA_LOCAL:   /* 16/12: el inalámbrico local se enciende aquí */
            if (!s_udsUp) {
                if (R_FAILED(udsInit(0x3000, NULL))) {
                    nu_error("IS WIRELESS OFF?");
                    break;
                }
                s_udsUp = true;
            }
            nu_state(NU_LOCAL_MENU);
            break;
        case NA_HOST:
            nu_begin_role(true);
            if (nm_connect(true)) {
                s_netUp = true;
                (void)nu_room_refresh();
                nu_state(NU_HOST_ROOM);
            } else {
                nu_error("COULD NOT HOST");
            }
            break;
        case NA_JOIN:
            nu_begin_role(false);
            nu_state(NU_JOIN_SCAN);
            break;
        case NA_RIVALS:
            p3ds_rivals_open();
            nu_state(NU_RIVALS);
            break;
        case NA_ONLINE:
            /* Internet y el inalámbrico local no van a la vez: cerrar UDS. */
            nu_teardown();
            nu_state(NU_INET_MENU);
            break;
        case NA_IHOST:
        case NA_IJOIN:
            s_niWantHost = (act == NA_IHOST);
            ni_reset();
            s_niHaveTarget = false;
            s_niStartMs = (u32)ni_ms();
            nu_state(NU_INET_WIFI);
            break;
        case NA_IFRIEND:
            s_keyLen = 0; s_keyBuf[0] = 0; s_keyForHost = 1;
            nu_state(NU_INET_KEYPAD);
            break;
        case NA_KDEL:
            if (s_keyLen > 0) s_keyBuf[--s_keyLen] = 0;
            break;
        case NA_KOK: {
            u32 ip = 0;
            u16 port = 0;
            if ((s_keyLen != 11 && s_keyLen != 16) || !p3ds_inet_code_parse(s_keyBuf, &ip, &port)) {
                s_keyLen = 0; s_keyBuf[0] = 0;   /* código mal escrito: empezar de nuevo */
                break;
            }
            s_niTargetIp = ip;
            s_niTargetPort = port;
            s_niHaveTarget = true;
            ni_log("%s escribe codigo %s -> %08lX:%u", s_keyForHost ? "anfitrion" : "invitado",
                   s_keyBuf, (unsigned long)ip, (unsigned)port);
            if (s_keyForHost) {   /* 16/12: hasta 3 códigos de amigos */
                int t, dup = 0;
                for (t = 0; t < s_niTgtN; t++)
                    if (s_niTgtIp[t] == ip && s_niTgtPort[t] == port) dup = 1;
                if (!dup) {
                    if (s_niTgtN >= NI_MAXG) {   /* lleno: quitar el más viejo */
                        memmove(s_niTgtIp, s_niTgtIp + 1, sizeof(s_niTgtIp[0]) * (NI_MAXG - 1));
                        memmove(s_niTgtPort, s_niTgtPort + 1, sizeof(s_niTgtPort[0]) * (NI_MAXG - 1));
                        s_niTgtN = NI_MAXG - 1;
                    }
                    s_niTgtIp[s_niTgtN] = ip;
                    s_niTgtPort[s_niTgtN] = port;
                    s_niTgtN++;
                }
                nu_state(NU_INET_HOST);
            } else {
                s_niSession = ni_session_of(s_keyBuf);
                nu_begin_role(false);
                s_inet = 1;
                ni_reset();
                s_niHaveTarget = true;
                nu_state(NU_INET_JOIN);
            }
            break;
        }
        case NA_ISTART:
            if (s_nu == NU_INET_HOST && s_niPeerKnown) {
                s_niAccepting = false;   /* ya no entra nadie más */
                ni_log("anfitrion: START con %d invitados", ni_count());
                s_netUp = true;
                if (nl_host_begin()) { nu_state(NU_READY); s_startPending = 1; }
                else nu_error("COULD NOT CREATE THE ROOM");
            }
            break;
        case NA_START:
            /* Volver a mirar justo antes de empezar (alguien pudo irse). */
            if (s_nu == NU_HOST_ROOM && nu_room_refresh() >= 2) {
                /* 16/12: ya no entran más consolas en esta partida. */
                (void)udsSetNewConnectionsBlocked(true, true, false);
                if (nl_host_begin()) { nu_state(NU_READY); s_startPending = 1; }
                else nu_error("COULD NOT CREATE THE ROOM");
            }
            break;
        case NA_CLOSE:   /* 16/12: fin de la sesión: cerrar la ventana */
            nu_teardown();
            nu_state(NU_IDLE);
            break;
        case NA_BACK:
            if (s_nu == NU_INET_KEYPAD && s_keyForHost) {   /* volver a la sala */
                nu_state(NU_INET_HOST);
                break;
            }
            /* 16/12: BACK vuelve un paso atrás (antes cerraba todo). */
            switch (s_nu) {
            case NU_CHOOSE:
                nu_teardown();
                nu_state(NU_IDLE);
                break;
            case NU_HOST_ROOM:
            case NU_JOIN_SCAN:
            case NU_JOIN_WAIT:   /* de la sala local al menú LOCAL */
                nu_teardown();
                if (R_SUCCEEDED(udsInit(0x3000, NULL))) {
                    s_udsUp = true;
                    nu_state(NU_LOCAL_MENU);
                } else {
                    nu_state(NU_CHOOSE);
                }
                break;
            case NU_INET_WIFI:
            case NU_INET_HOST:
            case NU_INET_KEYPAD:
            case NU_INET_JOIN:   /* de la sala por internet al menú ONLINE */
                nu_teardown();
                nu_state(NU_INET_MENU);
                break;
            default:             /* LOCAL, ONLINE, error...: al menú principal */
                nu_teardown();
                nu_state(NU_CHOOSE);
                break;
            }
            break;
        default:
            if (act >= NA_K0 && act <= NA_K0 + 9 && s_nu == NU_INET_KEYPAD) {
                if (s_keyLen < 16) { s_keyBuf[s_keyLen++] = (char)('0' + (act - NA_K0)); s_keyBuf[s_keyLen] = 0; }
                break;
            }
            if (act >= NA_SP0 && s_nu == NU_RIVALS) {
                if (p3ds_sp_tap(act - NA_SP0)) nu_state(NU_CHOOSE);
                break;
            }
            if (act >= NA_PICK0 && act < NA_PICK0 + NU_MAXFOUND && s_nu == NU_JOIN_SCAN) {
                const int r = nu_join(act - NA_PICK0);
                if (r > 0) {
                    s_netUp = true;
                    s_lostFrames = 0;
                    (void)nu_room_refresh();
                    nu_state(NU_JOIN_WAIT);
                } else if (r == -2) {
                    nu_error("THAT GAME IS FULL");
                } else {
                    nu_error("COULD NOT JOIN");
                }
            }
            break;
        }
        nu_layout(menuHere);
    }
    return consumed;
}

/* 15/12: menu.c, tabla "3DS LOCAL" del menú de modos (botón A). Abre la
 * ventana inalámbrica (lo mismo que hacía el antiguo botón táctil). */
int p3ds_net_open_local(void) {
    if (s_nu != NU_IDLE) return 0;
    nc_build();   /* 20/12 RIVALS: la tarjeta se arma aquí (menú del juego) */
    nu_state(NU_CHOOSE);   /* 16/12: el inalámbrico se enciende al elegir LOCAL */
    return 1;
}

/* ---- 15/12: fin de la partida en red -> volver al menú ------------------ */
static int s_netEndPending;
/* platform_3ds.c: Golden Balloon pidió salir. 1 = era el fin de una partida
 * en red: no se sale, se vuelve al menú en la próxima imagen. */
int p3ds_net_soft_end(int code) {
    (void)code;
    if (!g_p3dsNetMatch && !s_lobbyMode) return 0;
    s_netEndPending = 1;
    nm_log("== Fin de la partida en red (codigo %d): volver al menu ==", code);
    {   /* 15/12: dejar siempre el motivo en online.txt (también sin LOGS). */
        extern unsigned long g_p3dsExitFrom;
        ni_log("== la partida en red termino: codigo %d desde 0x%08lX (internet %d, enviados %lu, recibidos %lu, %lu ms sin noticias) ==",
               code, g_p3dsExitFrom, s_inet, (unsigned long)s_niTx, (unsigned long)s_niRx,
               (unsigned long)(s_niLastRxMs ? ni_ms() - s_niLastRxMs : 0));
    }
    return 1;
}
int p3ds_net_end_pending(void) { return s_netEndPending; }
/* thread3_main.c: 1 (una vez) si hay que volver al menú. */
int p3ds_net_take_end(void) {
    if (!s_netEndPending) return 0;
    s_netEndPending = 0;
    return 1;
}
/* thread3_main.c: apaga todo lo de la red (después de cerrar la sesión). */
void p3ds_net_shutdown(void) {
    {   /* 19/12: soltar la memoria del rollback (~3,8 MB) al salir del online */
        extern void mdkr_rollback_game_runtime_release_3ds(void);
        mdkr_rollback_game_runtime_release_3ds();
    }
    mdkr_match_input_runtime_clear();
    mdkr_net_roster_runtime_clear();
    mdkr_party_link_clear();
    unsetenv("MDKR_TEST_ONLINE_RESIDENT");
    g_p3dsNetMatch = 0;
    g_p3dsNetHost = 0;
    s_lobbyMode = 0;
    s_haveLobby = false;
    s_pendingDesc = false;
    s_startPending = 0;
    s_installedEpoch = s_peerAckEpoch = 0;
    nu_teardown();
    /* 16/12: aviso con un solo botón CLOSE que cierra la ventana (antes era
     * un error con BACK, y BACK abría otra vez el menú multijugador). */
    nu_state(NU_ENDED);
    nm_log("Red apagada, de vuelta al menu");
    /* sesion_*.txt (stderr en modo técnico) solo se escribía al cerrar el
     * juego; ahora que no se cierra, volcarlo aquí. */
    fflush(stderr);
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

int p3ds_net_soft_end(int code) { (void)code; return 0; }
int p3ds_net_take_end(void) { return 0; }
int p3ds_net_end_pending(void) { return 0; }
void p3ds_net_shutdown(void) { }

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
