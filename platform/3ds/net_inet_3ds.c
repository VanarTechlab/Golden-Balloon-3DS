/*
 * Multijugador por internet con código (paso 2): transporte UDP.
 *
 * - socInit + un socket UDP (puerto 47700 si está libre).
 * - STUN (RFC 5389) para saber la dirección pública (IP:puerto) que ve
 *   internet; el código de 16 cifras la lleva (15 + 1 de control).
 * - Envío/recepción sin bloquear, y difusión en la red local por si las dos
 *   consolas están en la misma casa (muchos routers no dejan "volver" por la
 *   IP pública).
 * La lógica de la sala y la carrera sigue en net_match_3ds.c.
 */
#include <3ds.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

#define NI_PORT     47700
#define NI_SOC_SIZE 0x30000

static u32 *s_socBuf;
static int s_socUp, s_acUp;
static int s_fd = -1;
static u16 s_localPort;

int p3ds_inet_port(void) { return NI_PORT; }

/* 0 = conectada a internet, 1 = todavía no, -1 = error. Sin bloquear. */
int p3ds_inet_open(void);
static u32 s_acStatus = 0xFFFFFFFFu;
u32 p3ds_inet_ac_status(void) { return s_acStatus; }

int p3ds_inet_wifi_state(void) {
    u32 st = 0;
    if (!s_acUp) {
        if (R_FAILED(acInit())) return -1;
        s_acUp = 1;
    }
    if (R_FAILED(ACU_GetStatus(&st))) return 1;
    s_acStatus = st;
    return st == 3 ? 0 : 1;
}

/* 16/12: con algunas redes (zona Wi-Fi del teléfono, error 003-2101) el
 * sistema no da la conexión por buena aunque haya IP. 1 = hay socket e IP
 * local, así que se puede intentar igual. */
int p3ds_inet_try_anyway(void) {
    if (p3ds_inet_open() != 0) return 0;
    return gethostid() != 0;
}

void p3ds_inet_close(void) {
    if (s_fd >= 0) { close(s_fd); s_fd = -1; }
    if (s_socUp) { socExit(); s_socUp = 0; }
    if (s_socBuf) { free(s_socBuf); s_socBuf = NULL; }
    if (s_acUp) { acExit(); s_acUp = 0; }
}

/* 0 = listo; si no, un número negativo con el paso que falló. */
int p3ds_inet_open(void) {
    struct sockaddr_in a;
    int one = 1, fl;
    if (s_fd >= 0) return 0;
    if (!s_socUp) {
        s_socBuf = (u32 *)memalign(0x1000, NI_SOC_SIZE);
        if (!s_socBuf) return -1;
        if (R_FAILED(socInit(s_socBuf, NI_SOC_SIZE))) { free(s_socBuf); s_socBuf = NULL; return -2; }
        s_socUp = 1;
    }
    s_fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_fd < 0) return -3;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(NI_PORT);
    if (bind(s_fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
        a.sin_port = 0; /* puerto ocupado: uno cualquiera */
        if (bind(s_fd, (struct sockaddr *)&a, sizeof(a)) < 0) { close(s_fd); s_fd = -1; return -4; }
    }
    {
        socklen_t al = sizeof(a);
        if (getsockname(s_fd, (struct sockaddr *)&a, &al) == 0) s_localPort = ntohs(a.sin_port);
        else s_localPort = NI_PORT;
    }
    fl = fcntl(s_fd, F_GETFL, 0);
    fcntl(s_fd, F_SETFL, fl | O_NONBLOCK);
    setsockopt(s_fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
    return 0;
}

/* IP local de esta consola (orden de red). */
u32 p3ds_inet_local_ip(void) { return (u32)gethostid(); }
u16 p3ds_inet_local_port(void) { return s_localPort; }

int p3ds_inet_send(u32 ipNet, u16 port, const void *d, size_t n) {
    struct sockaddr_in a;
    if (s_fd < 0) return -1;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = ipNet;
    a.sin_port = htons(port);
    return (int)sendto(s_fd, d, n, 0, (struct sockaddr *)&a, sizeof(a));
}

/* Difusión en la red local (misma casa). */
int p3ds_inet_broadcast(const void *d, size_t n) {
    const u32 me = ntohl((u32)gethostid());
    int r = p3ds_inet_send(htonl(INADDR_BROADCAST), NI_PORT, d, n);
    /* Además a la difusión de la red de la casa (x.x.x.255, red /24). */
    if (me != 0) (void)p3ds_inet_send(htonl((me & 0xFFFFFF00u) | 0xFFu), NI_PORT, d, n);
    return r;
}

/* Un paquete recibido (sin bloquear): bytes, o 0 si no hay nada. */
int p3ds_inet_recv(void *buf, size_t cap, u32 *ipNet, u16 *port) {
    struct sockaddr_in a;
    socklen_t al = sizeof(a);
    int r;
    if (s_fd < 0) return 0;
    r = (int)recvfrom(s_fd, buf, cap, 0, (struct sockaddr *)&a, &al);
    if (r <= 0) return 0;
    if (ipNet) *ipNet = a.sin_addr.s_addr;
    if (port) *port = ntohs(a.sin_port);
    return r;
}

/* ---- STUN: dirección pública ------------------------------------------ */
static const struct { const char *host; u16 port; } k_stun[] = {
    { "stun.l.google.com", 19302 },
    { "stun.cloudflare.com", 3478 },
    { "stun1.l.google.com", 19302 },
};

static u32 rd32be(const u8 *p) { return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3]; }

/* Pregunta al servidor STUN número s. 1 = obtenida (ip en orden de red,
 * puerto normal). Bloquea como mucho ~1,5 s. */
/* 16/12: qué pasó con cada servidor STUN (para online.txt). */
static char s_stunDiag[200];
const char *p3ds_inet_stun_diag(void) { return s_stunDiag; }
static void sd_add(const char *fmt, ...) {
    size_t l = strlen(s_stunDiag);
    va_list ap;
    if (l >= sizeof(s_stunDiag) - 1) return;
    va_start(ap, fmt);
    vsnprintf(s_stunDiag + l, sizeof(s_stunDiag) - l, fmt, ap);
    va_end(ap);
}

static int ni_stun_one(unsigned s, u32 *ipNet, u16 *port) {
    if (s_fd < 0 || s >= sizeof(k_stun) / sizeof(k_stun[0])) return 0;
    {
        struct hostent *he = gethostbyname(k_stun[s].host);
        u32 sip;
        u8 req[20], tid[12], rsp[512];
        int tries, i;
        int other = 0;
        if (!he || !he->h_addr_list || !he->h_addr_list[0]) {
            sd_add("[%u DNS fallo] ", s);
            return 0;
        }
        memcpy(&sip, he->h_addr_list[0], 4);
        for (i = 0; i < 12; i++) tid[i] = (u8)(svcGetSystemTick() >> (i * 3)) ^ (u8)(i * 37 + s);
        memset(req, 0, sizeof(req));
        req[0] = 0x00; req[1] = 0x01;             /* Binding Request */
        req[4] = 0x21; req[5] = 0x12; req[6] = 0xA4; req[7] = 0x42; /* magic cookie */
        memcpy(req + 8, tid, 12);
        for (tries = 0; tries < 3; tries++) {
            int waited;
            p3ds_inet_send(sip, k_stun[s].port, req, sizeof(req));
            for (waited = 0; waited < 50; waited++) {
                u32 fip; u16 fport;
                int n = p3ds_inet_recv(rsp, sizeof(rsp), &fip, &fport);
                if (n > 0) other++;
                if (n >= 20 && fip == sip && rsp[0] == 0x01 && rsp[1] == 0x01 &&
                    memcmp(rsp + 8, tid, 12) == 0) {
                    int len = (rsp[2] << 8) | rsp[3], off = 20;
                    if (len > n - 20) len = n - 20;
                    while (off + 4 <= 20 + len) {
                        int at = (rsp[off] << 8) | rsp[off + 1];
                        int al = (rsp[off + 2] << 8) | rsp[off + 3];
                        const u8 *v = rsp + off + 4;
                        if (off + 4 + al > 20 + len) break;
                        if ((at == 0x0020 || at == 0x0001) && al >= 8 && v[1] == 0x01) {
                            u16 p = (u16)((v[2] << 8) | v[3]);
                            u32 ip = rd32be(v + 4);
                            if (at == 0x0020) { p ^= 0x2112; ip ^= 0x2112A442u; }
                            *port = p;
                            *ipNet = htonl(ip);
                            sd_add("[%u ok] ", s);
                            return 1;
                        }
                        off += 4 + ((al + 3) & ~3);
                    }
                }
                svcSleepThread(10000000LL); /* 10 ms */
            }
        }
        sd_add("[%u %08lX sin respuesta, %d paquetes otros] ", s, (unsigned long)sip, other);
    }
    return 0;
}

/* Dirección pública + tipo de router: se pregunta a dos servidores; si
 * los dos ven el mismo puerto, el router es "bueno" para conectar directo
 * (*nat = 1); si ven puertos distintos es "estricto" (*nat = 2, la conexión
 * directa probablemente falle); 0 = no se pudo comprobar. */
int p3ds_inet_stun(u32 *ipNet, u16 *port, int *nat) {
    u32 ip2 = 0;
    u16 port2 = 0;
    unsigned s, first = 99;
    *nat = 0;
    s_stunDiag[0] = 0;
    for (s = 0; s < sizeof(k_stun) / sizeof(k_stun[0]); s++)
        if (ni_stun_one(s, ipNet, port)) { first = s; break; }
    if (first == 99) return 0;
    for (s = first + 1; s < sizeof(k_stun) / sizeof(k_stun[0]); s++) {
        if (ni_stun_one(s, &ip2, &port2)) {
            *nat = (port2 == *port && ip2 == *ipNet) ? 1 : 2;
            break;
        }
    }
    return 1;
}

/* ---- Código: IP + puerto + cifra de control --------------------------
 * 16/12: si el puerto público es el normal (47700), 11 cifras: IP en 10
 * cifras + control. Si el router lo cambió, 16: IP y puerto en 15 + control. */
static int ni_check(const char *d, int n) {
    int i, s = 0;
    for (i = 0; i < n; i++) s += (d[i] - '0') * ((i % 2) ? 3 : 7);
    return s % 10;
}

void p3ds_inet_code_make(u32 ipNet, u16 port, char out[17]) {
    int n;
    if (port == NI_PORT) {
        snprintf(out, 17, "%010lu", (unsigned long)ntohl(ipNet));
        n = 10;
    } else {
        unsigned long long v = ((unsigned long long)ntohl(ipNet) << 16) | port;
        snprintf(out, 17, "%015llu", v);
        n = 15;
    }
    out[n] = (char)('0' + ni_check(out, n));
    out[n + 1] = 0;
}

/* 1 = código válido (11 o 16 cifras). */
int p3ds_inet_code_parse(const char *d, u32 *ipNet, u16 *port) {
    unsigned long long v = 0;
    const int len = (int)strlen(d);
    int i;
    if (len != 11 && len != 16) return 0;
    for (i = 0; i < len; i++) if (d[i] < '0' || d[i] > '9') return 0;
    if (ni_check(d, len - 1) != d[len - 1] - '0') return 0;
    for (i = 0; i < len - 1; i++) v = v * 10 + (unsigned)(d[i] - '0');
    if (len == 11) {
        if (v > 0xFFFFFFFFull) return 0;
        *port = NI_PORT;
        *ipNet = htonl((u32)v);
        return 1;
    }
    if (v >> 48) return 0;
    *port = (u16)(v & 0xFFFF);
    *ipNet = htonl((u32)(v >> 16));
    return *port != 0;
}

/* Muestra el código como 1234-5678-9012-3456. */
void p3ds_inet_code_pretty(const char *d, char out[24]) {
    int i, j = 0, n = (int)strlen(d);
    for (i = 0; i < n && j < 22; i++) {
        if (i > 0 && i % 4 == 0) out[j++] = '-';
        out[j++] = d[i];
    }
    out[j] = 0;
}

/* Nombre de usuario de la consola (para la sala). */
void p3ds_inet_my_name(char *out, size_t n) {
    u16 name16[14];
    char tmp[16];
    int i;
    memset(name16, 0, sizeof(name16));
    snprintf(out, n, "CONSOLE");
    if (R_FAILED(cfguInit())) return;
    if (R_SUCCEEDED(CFGU_GetConfigInfoBlk2(0x1C, 0x000A0000, name16))) {
        for (i = 0; i < 10 && name16[i]; i++) tmp[i] = name16[i] < 128 ? (char)name16[i] : ' ';
        tmp[i] = 0;
        if (tmp[0]) snprintf(out, n, "%s", tmp);
    }
    cfguExit();
}
