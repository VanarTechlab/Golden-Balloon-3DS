/*
 * Prueba de conexión inalámbrica local (paso 1 del multijugador).
 *
 * Se entra manteniendo L al abrir el juego. No arranca la carrera: solo
 * comprueba que dos consolas (o dos Azahar en la misma sala) se encuentran
 * y se pasan mensajes, y mide cuántos llegan y cuánto tardan.
 *
 *   A     = crear partida (esta consola es el anfitrión)
 *   B     = unirse a una partida
 *   START = salir
 *
 * Cada consola envía un "ping" 30 veces por segundo (como el juego a 30 fps)
 * y contesta los pings del otro con un "pong". Con eso se mide:
 *   env/rec   mensajes enviados y recibidos
 *   perdidos  pings del otro que no llegaron (huecos en la numeración)
 *   ida y vuelta  tiempo desde que se envía un ping hasta que vuelve su pong
 */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NT_COMM_ID   0x44524B33u   /* 'DRK3': identifica a este juego */
#define NT_PASS      "dkr3ds-red-v1"
#define NT_CHANNEL   1
#define NT_MAGIC     0x444B5254u   /* 'DKRT' */
#define NT_PING      1
#define NT_PONG      2

typedef struct {
    u32 magic;
    u8  type;
    u8  pad[3];
    u32 id;     /* número al azar de la consola que envió el ping */
    u32 seq;
    u64 t;      /* svcGetSystemTick() del que envió el ping */
} NtPkt;

static udsBindContext s_ctx;
static u8 s_scanBuf[0x4000];

static void nt_wait_frames(int n) {
    while (n-- > 0 && aptMainLoop()) gspWaitForVBlank();
}

static bool nt_host(void) {
    udsNetworkStruct net;
    Result r;
    udsGenerateDefaultNetworkStruct(&net, NT_COMM_ID, 0, 2);
    r = udsCreateNetwork(&net, NT_PASS, strlen(NT_PASS) + 1, &s_ctx,
                         NT_CHANNEL, UDS_DEFAULT_RECVBUFSIZE);
    if (R_FAILED(r)) {
        printf("\x1b[31mNo se pudo crear la partida: %08lX\x1b[0m\n", (unsigned long)r);
        return false;
    }
    printf("\x1b[32mPartida creada.\x1b[0m Esperando a la otra consola...\n");
    return true;
}

static bool nt_join(void) {
    int intento;
    for (intento = 1; intento <= 10 && aptMainLoop(); intento++) {
        udsNetworkScanInfo *nets = NULL;
        size_t total = 0;
        Result r;
        printf("Buscando partida (intento %d de 10)...\n", intento);
        memset(s_scanBuf, 0, sizeof(s_scanBuf));
        r = udsScanBeacons(s_scanBuf, sizeof(s_scanBuf), &nets, &total,
                           NT_COMM_ID, 0, NULL, false);
        if (R_FAILED(r)) {
            printf("\x1b[31m  error al buscar: %08lX\x1b[0m\n", (unsigned long)r);
        } else if (total > 0 && nets != NULL) {
            r = udsConnectNetwork(&nets[0].network, NT_PASS, strlen(NT_PASS) + 1,
                                  &s_ctx, UDS_BROADCAST_NETWORKNODEID,
                                  UDSCONTYPE_Client, NT_CHANNEL,
                                  UDS_DEFAULT_RECVBUFSIZE);
            free(nets);
            if (R_FAILED(r)) {
                printf("\x1b[31m  no se pudo unir: %08lX\x1b[0m\n", (unsigned long)r);
                return false;
            }
            printf("\x1b[32mUnido a la partida.\x1b[0m\n");
            return true;
        }
        if (nets) free(nets);
        nt_wait_frames(30);
    }
    printf("\x1b[31mNo se encontro ninguna partida.\x1b[0m\n");
    return false;
}

#define NT_MS(t) ((u32)((t) / (SYSCLOCK_ARM11 / 1000)))

static void nt_loop(bool host) {
    u16 dst = host ? UDS_BROADCAST_NETWORKNODEID : UDS_HOST_NETWORKNODEID;
    u32 myId = (u32)svcGetSystemTick() ^ (host ? 0x5A5A0000u : 0xA5A50000u);
    u32 seq = 0, sent = 0, recv = 0, lost = 0, sendErr = 0, foreign = 0;
    u32 lastPeerSeq = 0;
    bool havePeerSeq = false;
    u64 rttSum = 0;
    u32 rttN = 0, rttMin = 0xFFFFFFFFu, rttMax = 0;
    u32 winRecv = 0, winSent = 0, winLoops = 0;
    u64 tkSendMax = 0, tkPullMax = 0, tkLoopMax = 0;
    u64 lastShow = svcGetSystemTick();
    u64 loopStart = svcGetSystemTick();
    int frame = 0;
    u8 nodes = 0;

    printf("\x1b[2J");
    while (aptMainLoop()) {
        NtPkt pkt;
        size_t got;
        u16 src;
        u64 now, t0, t1;

        hidScanInput();
        if (hidKeysDown() & KEY_START) break;
        winLoops++;

        /* Recibir todo lo que haya llegado. */
        for (;;) {
            Result pr;
            got = 0;
            t0 = svcGetSystemTick();
            pr = udsPullPacket(&s_ctx, &pkt, sizeof(pkt), &got, &src);
            t1 = svcGetSystemTick() - t0;
            if (t1 > tkPullMax) tkPullMax = t1;
            if (R_FAILED(pr) || got == 0) break;
            if (got != sizeof(pkt) || pkt.magic != NT_MAGIC) continue;
            recv++;
            winRecv++;
            if (pkt.type == NT_PING) {
                if (pkt.id == myId) { foreign++; continue; } /* mi propio ping */
                if (havePeerSeq && pkt.seq > lastPeerSeq + 1)
                    lost += pkt.seq - lastPeerSeq - 1;
                if (!havePeerSeq || pkt.seq > lastPeerSeq) lastPeerSeq = pkt.seq;
                havePeerSeq = true;
                pkt.type = NT_PONG; /* devolver tal cual: el otro mide */
                t0 = svcGetSystemTick();
                if (R_FAILED(udsSendTo(host ? src : UDS_HOST_NETWORKNODEID,
                                       NT_CHANNEL, UDS_SENDFLAG_Default,
                                       &pkt, sizeof(pkt)))) {
                    sendErr++;
                } else {
                    sent++; winSent++;
                }
                t1 = svcGetSystemTick() - t0;
                if (t1 > tkSendMax) tkSendMax = t1;
            } else if (pkt.type == NT_PONG) {
                u32 rtt;
                if (pkt.id != myId) { foreign++; continue; } /* no es mío */
                rtt = NT_MS(svcGetSystemTick() - pkt.t);
                rttSum += rtt;
                rttN++;
                if (rtt < rttMin) rttMin = rtt;
                if (rtt > rttMax) rttMax = rtt;
            }
        }

        /* Enviar un ping cada 2 imágenes (30 por segundo, como el juego). */
        if ((frame++ & 1) == 0) {
            memset(&pkt, 0, sizeof(pkt));
            pkt.magic = NT_MAGIC;
            pkt.type = NT_PING;
            pkt.id = myId;
            pkt.seq = ++seq;
            pkt.t = svcGetSystemTick();
            t0 = svcGetSystemTick();
            if (R_FAILED(udsSendTo(dst, NT_CHANNEL, UDS_SENDFLAG_Default,
                                   &pkt, sizeof(pkt)))) {
                sendErr++;
            } else {
                sent++; winSent++;
            }
            t1 = svcGetSystemTick() - t0;
            if (t1 > tkSendMax) tkSendMax = t1;
        }

        now = svcGetSystemTick();
        if (now - lastShow >= SYSCLOCK_ARM11) {
            udsConnectionStatus st;
            if (R_SUCCEEDED(udsGetConnectionStatus(&st))) nodes = st.total_nodes;
            /* Siempre en el mismo sitio de la pantalla (no se desplaza). */
            printf("\x1b[2J\x1b[1;1H\x1b[36m== Red: %s ==\x1b[0m\n",
                   host ? "ANFITRION (A)" : "INVITADO (B)");
            printf("conectadas: %u\n", (unsigned)nodes);
            printf("seg: env %lu rec %lu vueltas %lu\n",
                   (unsigned long)winSent, (unsigned long)winRecv,
                   (unsigned long)winLoops);
            printf("total: env %lu rec %lu\n",
                   (unsigned long)sent, (unsigned long)recv);
            printf("perd %lu errEnv %lu ajenos %lu\n",
                   (unsigned long)lost, (unsigned long)sendErr,
                   (unsigned long)foreign);
            if (rttN > 0) {
                printf("ida+vuelta ms: med %lu\n  min %lu max %lu\n",
                       (unsigned long)(rttSum / rttN), (unsigned long)rttMin,
                       (unsigned long)rttMax);
            } else {
                printf("ida+vuelta: sin respuesta\n");
            }
            printf("lento ms: env %lu rec %lu vuelta %lu\n",
                   (unsigned long)NT_MS(tkSendMax), (unsigned long)NT_MS(tkPullMax),
                   (unsigned long)NT_MS(tkLoopMax));
            printf("\nSTART = salir\n");
            rttSum = 0; rttN = 0; rttMin = 0xFFFFFFFFu; rttMax = 0;
            winRecv = 0; winSent = 0; winLoops = 0;
            tkSendMax = tkPullMax = tkLoopMax = 0;
            lastShow = now;
        }
        gspWaitForVBlank();
        {
            u64 tn = svcGetSystemTick();
            if (tn - loopStart > tkLoopMax) tkLoopMax = tn - loopStart;
            loopStart = tn;
        }
    }
}

/* ======================================================================== */
/*  Paso 2: botones por turnos (lockstep)                                   */
/* ======================================================================== */
/*
 * Simula el juego a 30 imágenes por segundo SIN la carrera:
 *  - En cada imagen t, cada consola lee SUS botones y los guarda para la
 *    imagen t + NL_DELAY (retardo), y los envía al otro.
 *  - La imagen t solo avanza cuando tiene los botones de LAS DOS consolas
 *    para t. Si faltan los del otro, espera (cuenta una "espera").
 *  - Cada mensaje repite los últimos NL_REPEAT botones, así si se pierde uno
 *    el siguiente lo recupera.
 *  - Un "estado" de prueba se calcula solo con los botones de las dos
 *    consolas. Cada segundo se compara con el del otro: si son iguales, las
 *    dos consolas van exactamente al mismo paso.
 */
#define NL_DELAY   2      /* imágenes de retardo de botones */
#define NL_REPEAT  8      /* botones repetidos en cada mensaje */
#define NL_RING    64
#define NL_INPUT   3
#define NL_CS_EVERY 30    /* comparar el estado cada 30 imágenes (1 s) */

typedef struct {
    u16 buttons;
    s8  sx, sy;
} NlInput;

typedef struct {
    u32 magic;
    u8  type;     /* NL_INPUT */
    u8  slot;     /* 0 = anfitrión, 1 = invitado */
    u8  count;    /* cuántos botones van (<= NL_REPEAT) */
    u8  pad;
    u32 lastTick; /* imagen del último botón del mensaje */
    u32 csTick;   /* imagen del estado que se informa (o 0xFFFFFFFF) */
    u32 cs;       /* estado en csTick */
    NlInput in[NL_REPEAT];
} NlPkt;

static NlInput s_nlIn[2][NL_RING];
static u32     s_nlHave[2][NL_RING]; /* imagen + 1 si está, 0 si no */
static u32     s_nlCs[NL_RING];
static u32     s_nlCsHave[NL_RING];

static bool nl_has(int slot, u32 tick) {
    return s_nlHave[slot][tick % NL_RING] == tick + 1;
}
static void nl_put(int slot, u32 tick, NlInput in) {
    s_nlIn[slot][tick % NL_RING] = in;
    s_nlHave[slot][tick % NL_RING] = tick + 1;
}

static NlInput nl_read_local(void) {
    NlInput in;
    circlePosition cp;
    u32 k = hidKeysHeld();
    hidCircleRead(&cp);
    in.buttons = (u16)(k & 0x0FFF); /* A B SELECT START flechas R L X Y */
    in.sx = (s8)(cp.dx / 2);
    in.sy = (s8)(cp.dy / 2);
    return in;
}

static void nl_loop(bool host) {
    const int me = host ? 0 : 1, peer = host ? 1 : 0;
    const u16 dst = host ? UDS_BROADCAST_NETWORKNODEID : UDS_HOST_NETWORKNODEID;
    u32 cur = 0;          /* próxima imagen a avanzar */
    u32 localNewest = 0;  /* última imagen con mis botones ya leídos */
    bool sampled = false; /* ya leí mis botones para esta imagen */
    bool pending = false; /* imagen atascada: reintentar cada vblank */
    u32 state = 2166136261u;
    u32 stalls = 0, winStalls = 0, winTicks = 0, sendErr = 0, recvPk = 0;
    u32 csOk = 0, csBad = 0, firstBad = 0xFFFFFFFFu;
    u32 peerNewest = 0;
    u64 lastPeerTk = 0, lastShow = svcGetSystemTick();
    bool gotPeer = false;
    int frame = 0;
    u32 lastCsTick = 0xFFFFFFFFu;
    NlInput lastMe = {0, 0, 0}, lastPeer = {0, 0, 0};
    u32 t;

    memset(s_nlHave, 0, sizeof(s_nlHave));
    memset(s_nlCsHave, 0, sizeof(s_nlCsHave));
    /* Las primeras NL_DELAY imágenes no tienen botones de nadie: neutras. */
    for (t = 0; t < NL_DELAY; t++) {
        NlInput z = {0, 0, 0};
        nl_put(0, t, z);
        nl_put(1, t, z);
    }
    localNewest = NL_DELAY - 1;

    printf("\x1b[2J");
    while (aptMainLoop()) {
        NlPkt pk;
        size_t got;
        u16 src;
        u64 now;

        hidScanInput();
        if ((hidKeysHeld() & (KEY_START | KEY_SELECT)) == (KEY_START | KEY_SELECT))
            break; /* START+SELECT = salir (START solo es un botón más) */

        /* 1. Recibir. */
        for (;;) {
            got = 0;
            if (R_FAILED(udsPullPacket(&s_ctx, &pk, sizeof(pk), &got, &src)) ||
                got == 0) {
                break;
            }
            if (got != sizeof(pk) || pk.magic != NT_MAGIC || pk.type != NL_INPUT ||
                pk.slot != (u8)peer || pk.count == 0 || pk.count > NL_REPEAT) {
                continue;
            }
            recvPk++;
            gotPeer = true;
            lastPeerTk = svcGetSystemTick();
            for (t = 0; t < pk.count; t++) {
                u32 tk = pk.lastTick - (pk.count - 1) + t;
                /* Solo imágenes que aún sirven y caben en el anillo. */
                if (tk >= cur && tk < cur + NL_RING && !nl_has(peer, tk))
                    nl_put(peer, tk, pk.in[t]);
            }
            if (pk.lastTick > peerNewest) peerNewest = pk.lastTick;
            if (pk.csTick != 0xFFFFFFFFu &&
                s_nlCsHave[pk.csTick % NL_RING] == pk.csTick + 1) {
                if (s_nlCs[pk.csTick % NL_RING] == pk.cs) {
                    csOk++;
                } else {
                    csBad++;
                    if (pk.csTick < firstBad) firstBad = pk.csTick;
                }
                s_nlCsHave[pk.csTick % NL_RING] = 0; /* comparar solo una vez */
            }
        }

        /* 2. Avanzar una imagen cada 2 vblanks (30 por segundo). */
        if ((frame & 1) == 0 || pending) {
            if (!sampled) {
                nl_put(me, cur + NL_DELAY, nl_read_local());
                localNewest = cur + NL_DELAY;
                sampled = true;
            }
            if (nl_has(0, cur) && nl_has(1, cur)) {
                const NlInput *a = &s_nlIn[0][cur % NL_RING];
                const NlInput *b = &s_nlIn[1][cur % NL_RING];
                /* "Juego" de prueba: estado = mezcla de los botones. */
                state = (state ^ (u32)a->buttons) * 16777619u;
                state = (state ^ (u32)(u8)a->sx ^ ((u32)(u8)a->sy << 8)) * 16777619u;
                state = (state ^ (u32)b->buttons) * 16777619u;
                state = (state ^ (u32)(u8)b->sx ^ ((u32)(u8)b->sy << 8)) * 16777619u;
                lastMe = s_nlIn[me][cur % NL_RING];
                lastPeer = s_nlIn[peer][cur % NL_RING];
                if (cur % NL_CS_EVERY == 0) {
                    s_nlCs[cur % NL_RING] = state;
                    s_nlCsHave[cur % NL_RING] = cur + 1;
                    lastCsTick = cur;
                }
                cur++;
                winTicks++;
                sampled = false;
                pending = false;
            } else {
                stalls++;
                winStalls++;
                pending = true;
            }
        }
        frame++;

        /* 3. Enviar mis últimos botones (cada vblank, por si se pierde uno). */
        {
            u32 n = localNewest + 1 < NL_REPEAT ? localNewest + 1 : NL_REPEAT;
            memset(&pk, 0, sizeof(pk));
            pk.magic = NT_MAGIC;
            pk.type = NL_INPUT;
            pk.slot = (u8)me;
            pk.count = (u8)n;
            pk.lastTick = localNewest;
            for (t = 0; t < n; t++) {
                u32 tk = localNewest - (n - 1) + t;
                pk.in[t] = s_nlIn[me][tk % NL_RING];
            }
            pk.csTick = lastCsTick;
            pk.cs = (lastCsTick != 0xFFFFFFFFu) ? s_nlCs[lastCsTick % NL_RING] : 0;
            if (R_FAILED(udsSendTo(dst, NT_CHANNEL, UDS_SENDFLAG_Default,
                                   &pk, sizeof(pk)))) {
                sendErr++;
            }
        }

        /* 4. Pantalla, una vez por segundo. */
        now = svcGetSystemTick();
        if (now - lastShow >= SYSCLOCK_ARM11) {
            udsConnectionStatus st;
            unsigned nodes = 0;
            if (R_SUCCEEDED(udsGetConnectionStatus(&st))) nodes = st.total_nodes;
            printf("\x1b[2J\x1b[1;1H\x1b[36m== Turnos: %s ==\x1b[0m\n",
                   host ? "ANFITRION (A)" : "INVITADO (B)");
            printf("conectadas %u  retardo %d img\n", nodes, NL_DELAY);
            if (!gotPeer) {
                printf("\x1b[33mesperando a la otra consola\x1b[0m\n");
            } else if (now - lastPeerTk > 3ull * SYSCLOCK_ARM11) {
                printf("\x1b[31mSIN SENAL del otro (3 s)\x1b[0m\n");
            } else {
                printf("\x1b[32mrecibiendo\x1b[0m (%lu mensajes)\n",
                       (unsigned long)recvPk);
            }
            printf("imagen %lu  (+%lu este seg)\n",
                   (unsigned long)cur, (unsigned long)winTicks);
            printf("esperas: %lu este seg, %lu total\n",
                   (unsigned long)winStalls, (unsigned long)stalls);
            printf("botones del otro hasta img %lu\n", (unsigned long)peerNewest);
            printf("estado: iguales %lu  DISTINTOS %lu\n",
                   (unsigned long)csOk, (unsigned long)csBad);
            if (csBad) printf("\x1b[31m  1.a diferencia en img %lu\x1b[0m\n",
                              (unsigned long)firstBad);
            printf("yo:   %04X %4d %4d\n", lastMe.buttons, lastMe.sx, lastMe.sy);
            printf("otro: %04X %4d %4d\n", lastPeer.buttons, lastPeer.sx, lastPeer.sy);
            printf("errEnv %lu\n", (unsigned long)sendErr);
            printf("\nPulsa botones y mueve el stick:\n"
                   "deben verse en la otra consola.\n"
                   "START+SELECT = salir\n");
            winTicks = 0;
            winStalls = 0;
            lastShow = now;
        }
        gspWaitForVBlank();
    }
}

extern bool p3ds_net_match_setup(bool host);

/* Devuelve 1 si hay que arrancar el juego en modo carrera en red. */
int p3ds_net_test(void) {
    Result r;
    int startRace = 0;
    printf("\x1b[2J\x1b[36m== Prueba de red local (DKR 3DS) ==\x1b[0m\n\n");
    r = udsInit(0x3000, NULL);
    if (R_FAILED(r)) {
        printf("\x1b[31mNo se pudo iniciar el inalambrico: %08lX\x1b[0m\n"
               "(¿Wi-Fi apagado o modo avion?)\nSTART = salir\n", (unsigned long)r);
        while (aptMainLoop()) {
            hidScanInput();
            if (hidKeysDown() & KEY_START) break;
            gspWaitForVBlank();
        }
        return 0;
    }
    printf("\x1b[33mARRIBA = crear CARRERA\n"
           "ABAJO  = unirse a CARRERA\x1b[0m\n\n"
           "A = crear partida (turnos)\nB = unirse (turnos)\n"
           "X = crear (ping)  Y = unirse (ping)\nSTART = salir\n\n");
    while (aptMainLoop()) {
        u32 k;
        hidScanInput();
        k = hidKeysDown();
        if (k & KEY_START) break;
        if (k & (KEY_DUP | KEY_DDOWN)) {
            if (p3ds_net_match_setup((k & KEY_DUP) != 0)) {
                startRace = 1; /* el inalámbrico queda abierto para la carrera */
                return startRace;
            }
            printf("START = salir\n");
            while (aptMainLoop()) {
                hidScanInput();
                if (hidKeysDown() & KEY_START) break;
                gspWaitForVBlank();
            }
            break;
        }
        if (k & (KEY_A | KEY_B | KEY_X | KEY_Y)) {
            bool host = (k & (KEY_A | KEY_X)) != 0;
            bool ping = (k & (KEY_X | KEY_Y)) != 0;
            bool ok = host ? nt_host() : nt_join();
            if (ok) {
                if (ping) nt_loop(host);
                else nl_loop(host);
                if (host) udsDestroyNetwork();
                else udsDisconnectNetwork();
                udsUnbind(&s_ctx);
            } else {
                printf("START = salir\n");
                while (aptMainLoop()) {
                    hidScanInput();
                    if (hidKeysDown() & KEY_START) break;
                    gspWaitForVBlank();
                }
            }
            break;
        }
        gspWaitForVBlank();
    }
    udsExit();
    return startRace;
}
